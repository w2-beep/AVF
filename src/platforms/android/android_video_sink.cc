#include "avf/platforms/android/android_video_sink.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <chrono>
#include <cmath>
#include <cstdlib>

#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/message.h"
#include "avf/platforms/android/android_video_frame_meta.h"
#include "avf/system/clock.h"

namespace avf {
namespace android {

const char* const TAG = "avf::android::AndroidVideoSink";

namespace {

constexpr int64_t kDropLateUs = 40'000;

constexpr int64_t kRebaseGraceNs = 500'000'000;  // 500 ms

constexpr int64_t kEosTailGraceNs = 50'000'000;  // 50 ms (~1.5 vsync @ 30fps)

// Audio-master PLL knobs. The PLL nudges `base_time_` toward what the
// audio device clock says it should be, so SurfaceFlinger's wall-target
// schedule tracks the audio hardware's frame counter (which is what the
// listener actually hears) instead of CLOCK_MONOTONIC drifting against it.
//
// kPllHardResyncNs: if drift exceeds this, snap immediately. A perceptible
// one-shot judder is better than persistent desync — usually indicates an
// audio underrun, glitch, or seek inconsistency, not steady drift.
//
// kPllMaxSlewPerFrameNs: per-frame correction cap. 0.25 ms/frame at 30 fps
// is ~7.5 ms/s of correction headroom, enough to absorb the typical
// ±50 ppm AudioTrack vs CLOCK_MONOTONIC drift (~50 µs/s) with margin to
// recover from larger transient skews without a visible step.
constexpr int64_t kPllHardResyncNs      = 80'000'000;
constexpr int64_t kPllMaxSlewPerFrameNs = 250'000;

// NOTE on sink-side lead-time throttling — TRIED AND REVERTED.
//
// Plan was: when frame is early by >100ms, sleep in render() until the
// lead drops to the threshold, then release_at. Intent: cap pre-buffered
// frames in SurfaceFlinger's BufferQueue so seek/pause/rate respond
// faster.
//
// What actually happened (16:35:28 logs): the 30ms wait let q-v-render
// accumulate 5+ buffers, each still pinning a codec output slot in the
// DEQUEUED state. Codec pool (~8 slots) ran out → MediaCodec's ALooper
// wedged in dequeueBuffer for the next slot → our release_at, which
// dispatches through the same ALooper, deadlocked. Audio underrun and
// vdec input timeout followed within ~200ms.
//
// The throttle is sound in theory but needs a deeper codec output pool
// or a smaller q-v-render cap to be safe. Defer until we tackle
// seek/pause latency in earnest (better fix: codec.flush() on user
// input — that one *does* drain pending QUEUED buffers).

// Smallest rate we treat as a positive-direction play. Anything between
// (-kRateEpsilon, kRateEpsilon) is clamped to 1.0 to avoid divide-by-zero
// when a Segment event lands with an uninitialised rate.
constexpr double kRateEpsilon = 1e-6;

// running_time = base + (pts - start) / rate
//
// At rate=1.0 this is the trivial pipeline-time conversion. At rate=2.0
// (2x fast-forward) two PTS-adjacent frames (e.g. 33ms apart) get
// running-times only 16ms apart, so SurfaceFlinger displays them twice
// as fast. At rate=0.5 the opposite happens (frames spread out).
//
// Rate plumbing arrives via the Segment event — set by the demuxer at
// stream start and by Player::set_rate() (TODO) for live trick-play.
ClockTime running_time_for(const Segment& seg, ClockTime pts) noexcept {
    if (!pts.is_valid()) return kClockTimeNone;
    const ClockTime delta = seg.start.is_valid() ? (pts - seg.start) : pts;
    const ClockTime base  = seg.base.is_valid() ? seg.base : ClockTime(0);

    const double rate = (std::abs(seg.rate) < kRateEpsilon) ? 1.0 : seg.rate;
    if (std::abs(rate - 1.0) < kRateEpsilon) {
        return base + delta;
    }
    // Scale via seconds() to keep precision sane across the int64<->double
    // conversion (delta in ns can be ~10^12, well within double's 2^53).
    return base + ClockTime::from_seconds(delta.seconds() / rate);
}

}  // namespace

AndroidVideoSink::AndroidVideoSink(std::string name) : BaseSink(std::move(name)) {
    install_pad_callbacks();
}

AndroidVideoSink::~AndroidVideoSink() = default;

void AndroidVideoSink::install_pad_callbacks() {
    sink_pad_->set_chain_fn([](Pad* pad, BufferPtr buffer) {
        auto* self = static_cast<AndroidVideoSink*>(pad->owner());
        return self->current_state() == State::Playing ? self->render(buffer)
                                                       : self->preroll(buffer);
    });
    sink_pad_->set_event_fn(&AndroidVideoSink::on_event);
}

bool AndroidVideoSink::on_event(Pad* pad, EventPtr event) {
    auto* self = static_cast<AndroidVideoSink*>(pad->owner());
    if (!event) return false;
    // Unthrottled trace: pin down which events actually reach the sink. Cheap
    // because event traffic is sparse (caps/segment at start, eos/flush at
    // boundaries) compared to per-frame chain().
    AVF_INFO(TAG, "on_event type=%d", static_cast<int>(event->type()));
    switch (event->type()) {
        case EventType::Eos: {

            auto*         clk       = self->clock();
            const int64_t target_ns = self->last_render_ns_.load(std::memory_order_acquire);
            if (clk && target_ns > 0) {
                const int64_t now_ns  = clk->now().nanoseconds();
                const int64_t wait_ns = (target_ns + kEosTailGraceNs) - now_ns;
                AVF_INFO(TAG, "eos: target_ns=%lld now_ns=%lld wait_ms=%.1f",
                         (long long)target_ns, (long long)now_ns, wait_ns / 1e6);
                if (wait_ns > 0) {
                    std::unique_lock<std::mutex> lk(self->render_mu_);
                    self->render_cv_.wait_for(
                        lk, std::chrono::nanoseconds(wait_ns),
                        [self] {
                            return self->flushing_.load(std::memory_order_acquire);
                        });
                }
            } else {
                AVF_INFO(TAG, "eos: posting immediately (no frames rendered)");
            }
            AVF_INFO(TAG, "eos: posting Message::Eos");
            self->post_message(Message::make_eos(self));
            return true;
        }
        case EventType::FlushStart:
            // Mark flushing first, then wake any in-flight render()/EOS sleep
            // so the q-v-render task can drain ahead of the codec flush.
            {
                std::lock_guard<std::mutex> lk(self->render_mu_);
                self->flushing_.store(true, std::memory_order_release);
            }
            self->render_cv_.notify_all();
            self->frames_rendered_.store(0, std::memory_order_release);
            self->frames_dropped_.store(0, std::memory_order_release);
            return true;
        case EventType::FlushStop:
            self->need_rebase_.store(true, std::memory_order_release);
            self->last_flush_seqnum_.store(event->seqnum(),
                                           std::memory_order_release);
            self->pending_async_done_.store(true, std::memory_order_release);
            // Re-arm the preroll gate so the first frame at the seek target
            // gets surfaced immediately (mirrors prepare-time behaviour).
            // async_done from that preroll carries the seek's seqnum which
            // Player matches against pending_seek_complete.
            self->first_preroll_done_.store(false, std::memory_order_release);
            // Re-arm rendering and wake any preroll parked since the seek
            // started so the codec slot it holds drains before the new
            // segment arrives.
            {
                std::lock_guard<std::mutex> lk(self->render_mu_);
                self->flushing_.store(false, std::memory_order_release);
            }
            self->render_cv_.notify_all();
            return true;
        case EventType::Segment: {
            // A fresh Segment is a stream-time discontinuity. Re-rebase so
            // the next render() picks a wall_target consistent with the
            // new (rate / start / base) values — otherwise a mid-stream
            // rate change (Player::set_rate) would visibly jump.
            {
                std::lock_guard<std::mutex> lk(self->pos_mu_);
                self->segment_ = event->segment();
            }
            self->need_rebase_.store(true, std::memory_order_release);
            return true;
        }
        default:
            return true;
    }
}

StateChangeReturn AndroidVideoSink::change_state_ready_to_paused() {
    flushing_.store(false, std::memory_order_release);
    first_preroll_done_.store(false, std::memory_order_release);
    pending_async_done_.store(true, std::memory_order_release);
    last_flush_seqnum_.store(0, std::memory_order_release);
    return StateChangeReturn::Async;
}

StateChangeReturn AndroidVideoSink::change_state_paused_to_playing() {
    // Rebase: render() picks the wall clock for the next buffer based on
    // "now". Without this, frames decoded during preview would keep their
    // original (now-stale) base_time and all be flagged late on resume.
    need_rebase_.store(true, std::memory_order_release);
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidVideoSink::change_state_playing_to_paused() {
    // User pause: chain_fn routes incoming buffers to preroll() while in
    // PAUSED. preroll() drops them with render=false, so the on-screen
    // image stays whatever SurfaceFlinger last latched (i.e. freezes on
    // the current frame). first_preroll_done_ stays true so we don't
    // re-fire on_first_frame_rendered.
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidVideoSink::change_state_paused_to_ready() {
    frames_rendered_.store(0, std::memory_order_release);
    frames_dropped_.store(0, std::memory_order_release);
    last_render_ns_.store(0, std::memory_order_release);
    last_shown_pts_ns_.store(-1, std::memory_order_release);
    rebase_time_ns_.store(0, std::memory_order_release);
    pending_async_done_.store(false, std::memory_order_release);
    last_flush_seqnum_.store(0, std::memory_order_release);
    first_preroll_done_.store(false, std::memory_order_release);
    pll_initialised_    = false;
    pll_base_offset_ns_ = 0;
    pll_resyncs_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_ = kClockTimeNone;
        segment_   = Segment{};
    }
    // 唤醒任何正在 render()/EOS 中休眠的逻辑，让上游任务在销毁过程中能够
    // 干净地排空。在翻转标志时持有 render_mu_，是为了堵住和 wait_for
    // 谓词检查之间的丢失唤醒竞态。
    {
        std::lock_guard<std::mutex> lk(render_mu_);
        flushing_.store(true, std::memory_order_release);
    }
    render_cv_.notify_all();
    return StateChangeReturn::Success;
}

FlowReturn AndroidVideoSink::preroll(const BufferPtr& buffer) {
    // First buffer in PAUSED: surface it as the preview frame and fire
    // async_done so Player::on_first_frame_rendered runs.
    if (!first_preroll_done_.load(std::memory_order_acquire)) {
        if (auto* meta = find_meta<AndroidVideoFrameMeta>(buffer)) {
            meta->release_now(/*render=*/true);
            frames_rendered_.fetch_add(1, std::memory_order_release);
        }
        if (buffer->pts.is_valid()) {
            last_shown_pts_ns_.store(buffer->pts.nanoseconds(),
                                     std::memory_order_release);
        }
        first_preroll_done_.store(true, std::memory_order_release);
        if (pending_async_done_.exchange(false, std::memory_order_acq_rel)) {
            const uint32_t seq = last_flush_seqnum_.load(std::memory_order_acquire);
            post_message(Message::make_async_done(this, seq));
            AVF_INFO(TAG, "preroll: first frame on surface, async_done seq=%u", seq);
        }
        return FlowReturn::Ok;
    }

    // Subsequent buffers in PAUSED. We MUST NOT block the chain thread
    // here: q-v-render is the only consumer of MediaCodec output slots
    // (the codec pool is ~9 GraphicBuffers), and AMediaCodec_release*
    // dispatches through the codec's ALooper. If we sit and wait, vdec's
    // codec callback ends up blocked inside q-v-render.push() (queue
    // backpressure) on that same ALooper, and the first release_at() at
    // play() time deadlocks against it. See "TRIED AND REVERTED" note
    // above for the original trace.
    //
    // Two flavours arrive in practice:
    //   1. Preview mode: demuxer self-paused after one keyframe, so we
    //      normally don't get a second buffer here at all. Defensive drop
    //      in case the codec spit out an extra frame (B-frame reorder,
    //      SPS/PPS pre-roll) before pausing took effect.
    //   2. User pause (PLAYING -> PAUSED while playing): freeze on the
    //      currently displayed frame. Dropping incoming frames is fine —
    //      they'd be late anyway when we resume; render() drops late
    //      frames on its own (kDropLateUs).
    //
    // Releasing with render=false returns the codec slot without queueing
    // to SurfaceFlinger, so the on-screen image stays whatever was last
    // latched (the preview frame, or the frame at user-pause time).
    if (auto* meta = find_meta<AndroidVideoFrameMeta>(buffer)) {
        meta->release_now(/*render=*/false);
    }
    return FlowReturn::Ok;
}

FlowReturn AndroidVideoSink::render(const BufferPtr& buffer) {
    if (!buffer) return FlowReturn::Ok;

    auto* meta = find_meta<AndroidVideoFrameMeta>(buffer);
    auto* clk  = clock();

    // Throttled diagnostic: confirm video frames reach the sink during PLAYING.
    const uint64_t n = render_calls_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 30) == 0) {
        AVF_INFO(TAG, "render #%llu pts=%lldns meta=%p clk=%p",
                 (unsigned long long)n,
                 (long long)(buffer->pts.is_valid() ? buffer->pts.nanoseconds() : -1),
                 (void*)meta, (void*)clk);
    }

    ClockTime base_time_local;
    Segment   segment_local;
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_local = base_time_;
        segment_local   = segment_;
    }

    const ClockTime running = running_time_for(segment_local, buffer->pts);

    if (!meta || !clk || !running.is_valid()) {
        if (meta) meta->release_now(/*render=*/true);
        frames_rendered_.fetch_add(1, std::memory_order_release);
        if (buffer->pts.is_valid()) {
            last_shown_pts_ns_.store(buffer->pts.nanoseconds(),
                                     std::memory_order_release);
        }
        return FlowReturn::Ok;
    }

    if (need_rebase_.exchange(false, std::memory_order_acq_rel) ||
        !base_time_local.is_valid()) {
        const ClockTime now_rebase = clk->now();
        base_time_local            = now_rebase - running;
        {
            std::lock_guard<std::mutex> lk(pos_mu_);
            base_time_ = base_time_local;
        }
        rebase_time_ns_.store(now_rebase.nanoseconds(),
                              std::memory_order_release);
        // Force the PLL to re-capture the initial offset against whatever
        // audio anchor it sees next. Otherwise a post-seek rebase would
        // inherit the pre-seek offset and slew the brand-new base_time
        // back toward it.
        pll_initialised_ = false;
    }

    // Audio-master PLL slew. Polls the (possibly-audio) clock for a fresh
    // (system_ns, frame_pos) anchor; computes the wall time at which the
    // audio device thinks PTS=0 of the current segment should display
    // ("audio_origin"); nudges base_time_local so it matches modulo the
    // initial A/V offset captured on the first sample after rebase.
    //
    // No-op when the clock has no anchor (SystemClock, paused audio, …).
    int64_t pll_drift_ns = 0;
    bool    pll_active   = false;
    {
        int64_t a_sys = 0, a_pos = 0;
        int32_t a_rate = 0;
        if (clk->sync_anchor(&a_sys, &a_pos, &a_rate) && a_rate > 0) {
            const int64_t audio_elapsed_ns = (a_pos * 1'000'000'000LL) / a_rate;
            const int64_t audio_origin_ns  = a_sys - audio_elapsed_ns;
            const int64_t cur_base_ns      = base_time_local.nanoseconds();

            if (!pll_initialised_) {
                pll_base_offset_ns_ = cur_base_ns - audio_origin_ns;
                pll_initialised_    = true;
            }

            const int64_t expected_base_ns = audio_origin_ns + pll_base_offset_ns_;
            pll_drift_ns                   = cur_base_ns - expected_base_ns;
            pll_active                     = true;
            int64_t new_base_ns            = cur_base_ns;
            if (pll_drift_ns >  kPllHardResyncNs ||
                pll_drift_ns < -kPllHardResyncNs) {
                new_base_ns = expected_base_ns;
                pll_resyncs_.fetch_add(1, std::memory_order_relaxed);
            } else if (pll_drift_ns > 0) {
                new_base_ns -= std::min<int64_t>(pll_drift_ns,
                                                 kPllMaxSlewPerFrameNs);
            } else if (pll_drift_ns < 0) {
                new_base_ns += std::min<int64_t>(-pll_drift_ns,
                                                 kPllMaxSlewPerFrameNs);
            }
            if (new_base_ns != cur_base_ns) {
                base_time_local = ClockTime(new_base_ns);
                std::lock_guard<std::mutex> lk(pos_mu_);
                base_time_ = base_time_local;
            }
        }
    }

    const ClockTime wall_target = base_time_local + running;
    const ClockTime now_t       = clk->now();
    const int64_t   late_us     = (now_t - wall_target).microseconds();

    const int64_t rebase_ns = rebase_time_ns_.load(std::memory_order_acquire);
    const bool    in_grace  = rebase_ns != 0 &&
                              (now_t.nanoseconds() - rebase_ns) < kRebaseGraceNs;

    if (late_us > kDropLateUs && !in_grace) {
        meta->release_now(/*render=*/false);
        frames_dropped_.fetch_add(1, std::memory_order_release);
        emit_qos(now_t - wall_target);
        return FlowReturn::Ok;
    }

    // Always hand the frame back to the codec immediately with the target
    // presentation timestamp; SurfaceFlinger paces the on-screen flip at
    // wall_target. We must NOT sleep here even when the frame is early:
    // every buffer in flight on this thread (or sitting in q-v-render
    // behind us) still pins a codec output slot in the DEQUEUED state, and
    // the codec pool is shallow (~8). Holding slots while waiting starves
    // codec's dequeueBuffer → its ALooper wedges → our release_at, which
    // dispatches through the same ALooper, deadlocks. See banned-throttle
    // comment in anonymous namespace above for the trace.
    //
    // Lead-time control (for seek / pause / rate-change latency) belongs
    // elsewhere — codec.flush() on user input drains the pending QUEUED
    // buffers cleanly without touching the pool while playing.
    const int64_t target_ns = wall_target.nanoseconds();

    // Diag: bracket release_at so a stuck pipeline is triaged from one log.
    // Capture idx before the call (release flips it to -1 on success).
    const uint64_t r_next  = frames_rendered_.load(std::memory_order_relaxed) + 1;
    const bool     log_dbg = (r_next <= 10);
    const int32_t  idx_dbg = log_dbg ? meta->index : -2;
    if (log_dbg) {
        AVF_INFO(TAG, "render #%llu before release_at idx=%d target_ns=%lld",
                 (unsigned long long)r_next, idx_dbg, (long long)target_ns);
    }
    meta->release_at(target_ns);
    if (log_dbg) {
        AVF_INFO(TAG, "render #%llu after  release_at (idx_was=%d)",
                 (unsigned long long)r_next, idx_dbg);
    }
    const uint64_t r = frames_rendered_.fetch_add(1, std::memory_order_release) + 1;
    if (r <= 10 || (r % 30) == 0) {
        AVF_INFO(TAG,
                 "render #%llu target_ns=%lld late_us=%lld rate=%.2f "
                 "pll_active=%d drift_us=%lld resyncs=%llu",
                 (unsigned long long)r,
                 (long long)target_ns,
                 (long long)late_us,
                 segment_local.rate,
                 pll_active ? 1 : 0,
                 (long long)(pll_drift_ns / 1000),
                 (unsigned long long)pll_resyncs_.load(
                     std::memory_order_relaxed));
    }
    last_render_ns_.store(target_ns, std::memory_order_release);
    if (buffer->pts.is_valid()) {
        last_shown_pts_ns_.store(buffer->pts.nanoseconds(),
                                 std::memory_order_release);
    }

    if (pending_async_done_.exchange(false, std::memory_order_acq_rel)) {
        const uint32_t seq = last_flush_seqnum_.load(std::memory_order_acquire);
        post_message(Message::make_async_done(this, seq));
    }
    return FlowReturn::Ok;
}

ClockTime AndroidVideoSink::current_position() const noexcept {
    // While not actively playing (preview before first play, or a user
    // pause) the playback clock keeps advancing for video-only sources, so
    // the clock-derived position below would drift even though the on-screen
    // frame is frozen. Report the PTS of the last frame surfaced instead, so
    // the progress bar holds — and follows seek-while-paused, since preroll()
    // updates it when the new preview frame is rendered.
    if (current_state() != State::Playing) {
        const int64_t shown = last_shown_pts_ns_.load(std::memory_order_acquire);
        if (shown >= 0) return ClockTime(shown);
    }

    auto* clk = clock();
    if (!clk) return kClockTimeNone;

    ClockTime base_time_local;
    Segment   segment_local;
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_local = base_time_;
        segment_local   = segment_;
    }
    if (!base_time_local.is_valid()) return kClockTimeNone;

    const ClockTime now_t   = clk->now();
    const ClockTime running = now_t - base_time_local;

    const ClockTime seg_base  = segment_local.base.is_valid()  ? segment_local.base  : ClockTime(0);
    const ClockTime seg_start = segment_local.start.is_valid() ? segment_local.start : ClockTime(0);
    if (running < seg_base) return seg_start;

    // Inverse of running_time_for: stream_time = seg_start + (running - seg_base) * rate.
    // Keep precision via seconds() for the same reason as the forward formula.
    const ClockTime running_in_seg = running - seg_base;
    const double    rate = (std::abs(segment_local.rate) < kRateEpsilon)
                               ? 1.0 : segment_local.rate;
    if (std::abs(rate - 1.0) < kRateEpsilon) {
        return seg_start + running_in_seg;
    }
    return seg_start + ClockTime::from_seconds(running_in_seg.seconds() * rate);
}

void AndroidVideoSink::emit_qos(ClockTime jitter_ns) {
    if (!sink_pad_) return;
    QosInfo info;
    info.proportion = 1.0;
    info.diff       = jitter_ns;
    info.timestamp  = clock() ? clock()->now() : kClockTimeNone;
    sink_pad_->send_event(Event::make_qos(info));
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
