#include "avf/platforms/android/video_track_pump.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <chrono>
#include <utility>

#include "avf/core/logger.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::VideoTrackPump";

/**
 * 解码提前边界（ADR-0017 变速）。
 *
 * 预读量按 **timeline 时长** 衡量，而不是帧数：ring 里的帧是 timeline 时间戳的，
 * 变速后帧在 timeline 上的疏密随 speed 变化（2x 更密、0.5x 更疏）。若按帧数预读，
 * 同样的 16 帧在 2x 下只值 ~256ms、5x 下只值 ~51ms 缓冲，抗抖动余量随 speed 缩水；
 * 慢速则又会缓冲远超所需的 timeline。改成“保持 playhead 之后 kAheadNs 的 timeline”，
 * 任意 speed 都有一致的缓冲深度。
 *
 * kRingMaxFrames 仅作 **内存上限**（解码纹理数）：高 speed 想缓冲 kAheadNs 但被帧数
 * 顶住时，就缓冲到内存允许的上限为止；低 speed 在到达帧数上限前就先满足了 kAheadNs。
 */
constexpr int64_t kAheadNs        = 500'000'000LL;  // 预读 500ms timeline
constexpr size_t  kRingMaxFrames  = 24;             // 内存上限（纹理数）
// 保持一小段历史在播放头之后，以便在composition tick有小幅度后退时，仍然命中缓存的帧而不是冷样本。
constexpr int64_t kEvictMarginNs  = 120'000'000LL;  // 120ms
}  // namespace

struct VideoTrackPump::Impl {
    Impl(std::unique_ptr<VideoTrack> t, std::string n)
        : track(std::move(t)), name(std::move(n)) {}

    std::unique_ptr<VideoTrack> track;
    std::string            name;
    std::thread            thread;

    // 帧准备好回调。
    std::function<void()> frame_ready_cb;

    // --- command state (guarded by cmd_mu) ---------------------------------
    std::mutex              cmd_mu;
    std::condition_variable cmd_cv;
    std::condition_variable ready_cv;   // signalled when a seek preview lands
    bool      stop_         = false;
    bool      playing_      = false;
    bool      seek_pending_ = false;
    ClockTime seek_target_{0};
    uint64_t  seek_seq_     = 0;   // bumped on each seek()
    uint64_t  ready_seq_    = 0;   // last seek whose preview frame is in the ring

    // --- synchronous forward advance (paused frame-stepping, project grid) --
    // advance_to() posts a command here and blocks on adv_cv_ until the pump
    // thread runs do_advance(): decode forward via advance_next until the ring
    // covers the requested grid time (a frame with pts >= target), or EOS. The
    // consumer then hold-last samples the ring at the grid time, exactly like
    // playback. Backward stepping reuses seek() (a get_frame_at cache hit).
    bool                    adv_pending_ = false;
    ClockTime               adv_target_{0};
    bool                    adv_done_    = false;
    bool                    adv_ok_      = false;
    std::condition_variable adv_cv_;
    // Floor pts (ring frame <= target) the previous forward advance landed on.
    // If a forward advance fails to move it (a gappy cache made advance_next
    // skip past the intermediate frames, so every grid tick maps to the same
    // stale floor), do_advance forces an exact decode to break the freeze.
    int64_t                 last_adv_floor_ns = INT64_MIN;

    // open() handshake
    bool      open_done_ = false;
    bool      open_ok_   = false;
    std::condition_variable open_cv;

    // --- ring (guarded by ring_mu) -----------------------------------------
    std::mutex             ring_mu;
    std::deque<CachedFrame> ring;   // timeline-stamped, ascending pts

    std::atomic<int64_t> playhead_ns{0};
    std::atomic<bool>    eos{false};
    ClockTime            duration{kClockTimeNone};

    // Snapshot the ring's size and farthest (max) pts under ring_mu (caller must
    // NOT hold ring_mu). Drives the decode gate: `size` vs the memory ceiling and
    // `max_ns` vs the timeline-depth target. max_ns = INT64_MIN if the ring holds
    // no valid-pts frame.
    void ring_stats(size_t& size, int64_t& max_ns) {
        std::lock_guard<std::mutex> lk(ring_mu);
        size = ring.size();
        max_ns = INT64_MIN;
        for (const auto& e : ring) {
            if (!e.pts.is_valid()) continue;
            const int64_t p = e.pts.nanoseconds();
            if (p > max_ns) max_ns = p;
        }
    }

    // 解码是否需要。预读量按 timeline 时长（kAheadNs）衡量，ring 帧数仅作内存上限
    // （kRingMaxFrames）——见文件头常量注释。
    bool decode_wanted() {
        if (eos.load(std::memory_order_relaxed)) return false;
        const int64_t ph = playhead_ns.load(std::memory_order_relaxed);
        size_t size; int64_t mx;
        ring_stats(size, mx);
        // timeline 缓冲深度 = 最远帧 pts - playhead（无帧/全落后则为 0）。
        const int64_t ahead_ns = (mx == INT64_MIN || mx <= ph) ? 0 : (mx - ph);
        const bool ring_full  = size >= kRingMaxFrames;   // memory ceiling
        const bool ahead_full = ahead_ns >= kAheadNs;     // timeline-depth ceiling
        return !(ring_full || ahead_full);
    }

    // 移除过时的帧，但始终保留当前覆盖播放头的帧（最新的pts <= ph的帧）以及它之后的所有帧。ring_mu由调用者持有。
    // 纯粹是播放头的函数：push_frame（解码推进时）与 set_playhead（播放头推进时）
    // 都会调用它，二者任一推进都能回收落后帧——这正是 ring-full 自锁的解药。
    void evict_locked() {
        const int64_t ph = playhead_ns.load(std::memory_order_relaxed);
        while (ring.size() > 1) {
            const auto& second = ring[1];
            const int64_t s_ns = second.pts.is_valid() ? second.pts.nanoseconds()
                                                        : INT64_MIN;
            // 如果下一个帧的pts仍然在播放头之前（ph - margin），则移除最早的帧。
            if (s_ns <= ph - kEvictMarginNs) ring.pop_front();
            else break;
        }
        while (ring.size() > kRingMaxFrames) ring.pop_front();
    }

    void push_frame(const CachedFrame& f) {
        {
            std::lock_guard<std::mutex> lk(ring_mu);
            ring.push_back(f);
            evict_locked();
        }
        // 唤醒时间线工作线程，以便一个暂停的 seek 图片可以从代理收敛到精确帧。
        if (frame_ready_cb) frame_ready_cb();
    }

    void do_decode_one() {
        CachedFrame f;
        bool        src_eos = false;
        auto rc = track->advance_next(f, src_eos);
        if (!rc) {
            AVF_WARN(TAG, "[%s] advance_next failed: %s", name.c_str(),
                     rc.error().message().c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return;
        }
        if (src_eos) {
            eos.store(true, std::memory_order_relaxed);
            AVF_INFO(TAG, "[%s] decode latched EOS", name.c_str());
            return;
        }
        push_frame(f);
    }

    void do_seek(ClockTime t, uint64_t seq) {
        {
            std::lock_guard<std::mutex> lk(ring_mu);
            ring.clear();
        }
        // A seek repositions the cursor: the next forward advance starts fresh,
        // so forget the previous step's floor (else it could false-trigger the
        // freeze guard on the first advance after a backward step / scrub).
        last_adv_floor_ns = INT64_MIN;
        eos.store(false, std::memory_order_relaxed);

        // Run the (blocking) decode to completion before checking liveness:
        // this is the "non-preemptive" half of latest-wins. Interrupting the
        // codec mid-flush stalls subsequent decodes far worse than just
        // running this one out and discarding the result.
        CachedFrame f;
        bool got = false;
        if (auto rc = track->get_frame_at(t, f); rc) {
            got = true;
        } else {
            AVF_WARN(TAG, "[%s] seek get_frame_at %lldms failed: %s", name.c_str(),
                     (long long)(t.is_valid() ? t.nanoseconds() / 1'000'000 : -1),
                     rc.error().message().c_str());
        }

        // Latest-wins: drop the frame if a newer seek superseded us during
        // the decode — pushing it would briefly flash an out-of-order picture
        // before the newer seek's frame lands. Older waiters in wait_ready()
        // are released implicitly when the newer seek's do_seek() bumps
        // ready_seq_ past their target seq.
        bool publish = false;
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            if (seq == seek_seq_) {
                publish    = got;
                ready_seq_ = seq;  // mark THIS seq complete (stale or not)
            }
        }
        if (publish) push_frame(f);   // fires frame_ready_cb on success
        ready_cv.notify_all();
    }

    // Synchronous forward advance to a grid time: decode forward sequentially
    // (advance_next — the cheap presentation-order successor, continues the
    // decode without a keyframe re-seek) until the ring holds a frame at/after
    // `grid_t`, or the track ends. The ring is NOT cleared — earlier frames are
    // trimmed by eviction, and the floor frame (<= grid_t) stays resident so a
    // hold-last sample at grid_t lands on it. Usually decodes 1 frame per step.
    void do_advance(ClockTime grid_t) {
        const int64_t target = grid_t.is_valid() ? grid_t.nanoseconds() : 0;
        bool          ok_    = true;
        auto covered = [&]() -> bool {
            std::lock_guard<std::mutex> lk(ring_mu);
            for (const auto& e : ring) {
                if (e.pts.is_valid() && e.pts.nanoseconds() >= target) return true;
            }
            return false;
        };
        const bool covered_on_entry = covered();
        int        decoded          = 0;
        int        budget = 480;   // safety cap on frames decoded in one step
        while (!covered() && budget-- > 0) {
            CachedFrame f;
            bool        src_eos = false;
            auto rc = track->advance_next(f, src_eos);
            if (!rc) {
                AVF_WARN(TAG, "[%s] advance_to(%lldms) advance_next failed: %s",
                         name.c_str(), (long long)(target / 1'000'000),
                         rc.error().message().c_str());
                ok_ = false;
                break;
            }
            if (src_eos) {
                // Ran off the end before reaching grid_t: latch EOS and let the
                // ring's last frame hold. Not an error.
                eos.store(true, std::memory_order_relaxed);
                break;
            }
            push_frame(f);   // evicts stale frames + fires frame_ready_cb
            ++decoded;
        }

        auto ring_floor = [&]() -> int64_t {
            std::lock_guard<std::mutex> lk(ring_mu);
            int64_t fl = INT64_MIN;
            for (const auto& e : ring) {
                if (!e.pts.is_valid()) continue;
                const int64_t p = e.pts.nanoseconds();
                if (p <= target && p > fl) fl = p;
            }
            return fl;
        };
        int64_t floor_ns = ring_floor();

        // Freeze guard: a forward advance that did NOT move the floor frame
        // (advance_next skipped across a cache hole, so the ring's only frame
        // <= target is the same stale one as last tick) — or has no frame at/
        // below target at all — forces an exact decode at the grid time so the
        // step always advances. Costs one keyframe seek to refill the cache
        // contiguously; subsequent steps go back to cheap sequential decode.
        // Skipped at EOS (the floor legitimately stops moving past the end).
        const bool stuck = !eos.load(std::memory_order_relaxed) &&
                           (floor_ns == INT64_MIN || floor_ns == last_adv_floor_ns);
        bool forced = false;
        if (stuck) {
            CachedFrame f;
            if (auto rc = track->get_frame_at(grid_t, f, /*force_decode=*/true);
                rc && f.texture != 0) {
                std::lock_guard<std::mutex> lk(ring_mu);
                ring.clear();
                ring.push_back(f);
                forced = true;
            } else if (!rc) {
                AVF_WARN(TAG, "[%s] advance_to(%lldms) forced get_frame_at failed: %s",
                         name.c_str(), (long long)(target / 1'000'000),
                         rc.error().message().c_str());
            }
            floor_ns = ring_floor();
        }
        last_adv_floor_ns = floor_ns;

        // --- step diagnostic (transient): floor should advance every tick. ----
        {
            std::lock_guard<std::mutex> lk(ring_mu);
            int64_t max_ns = INT64_MIN, min_ns = INT64_MAX;
            for (const auto& e : ring) {
                if (!e.pts.is_valid()) continue;
                const int64_t p = e.pts.nanoseconds();
                if (p > max_ns) max_ns = p;
                if (p < min_ns) min_ns = p;
            }
            AVF_INFO(TAG,
                     "[%s] advance_to(%lldms): covered_entry=%d decoded=%d "
                     "forced=%d ring=%zu floor=%lldms min=%lldms max=%lldms eos=%d",
                     name.c_str(), (long long)(target / 1'000'000),
                     covered_on_entry ? 1 : 0, decoded, forced ? 1 : 0, ring.size(),
                     floor_ns == INT64_MIN ? -1 : (long long)(floor_ns / 1'000'000),
                     min_ns == INT64_MAX ? -1 : (long long)(min_ns / 1'000'000),
                     max_ns == INT64_MIN ? -1 : (long long)(max_ns / 1'000'000),
                     eos.load(std::memory_order_relaxed) ? 1 : 0);
        }
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            adv_ok_   = ok_;
            adv_done_ = true;
        }
        adv_cv_.notify_all();
    }

    void loop() {
        auto rc = track->open();
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            open_ok_   = static_cast<bool>(rc);
            open_done_ = true;
        }
        open_cv.notify_all();
        if (!rc) {
            AVF_ERROR(TAG, "[%s] VideoTrack open failed: %s", name.c_str(),
                      rc.error().message().c_str());
            return;
        }
        duration = track->duration();

        for (;;) {
            bool      do_seek_now = false;
            bool      do_adv_now  = false;
            ClockTime seek_t{0};
            ClockTime adv_t{0};
            uint64_t  seek_s = 0;
            {
                std::unique_lock<std::mutex> lk(cmd_mu);
                cmd_cv.wait(lk, [this] {
                    return stop_ || seek_pending_ || adv_pending_ ||
                           (playing_ && decode_wanted());
                });
                if (stop_) break;
                // Seek (random reposition) takes precedence over a queued
                // forward advance.
                if (seek_pending_) {
                    do_seek_now  = true;
                    seek_t       = seek_target_;
                    seek_s       = seek_seq_;
                    seek_pending_ = false;
                } else if (adv_pending_) {
                    do_adv_now   = true;
                    adv_t        = adv_target_;
                    adv_pending_ = false;
                }
            }
            if (do_seek_now) {
                do_seek(seek_t, seek_s);
                continue;
            }
            if (do_adv_now) {
                do_advance(adv_t);
                continue;
            }
            do_decode_one();
        }
        track->close();
    }
};

VideoTrackPump::VideoTrackPump(std::unique_ptr<VideoTrack> track, std::string name)
    : impl_(std::make_unique<Impl>(std::move(track), std::move(name))) {}

VideoTrackPump::~VideoTrackPump() { stop(); }

Result<void> VideoTrackPump::start() {
    if (impl_->thread.joinable()) return ok();  // already started
    impl_->thread = std::thread([impl = impl_.get()] { impl->loop(); });
    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->open_cv.wait(lk, [this] { return impl_->open_done_; });
    if (!impl_->open_ok_) {
        return fail(ErrorCode::IoFailed, "VideoTrackPump: VideoTrack open failed");
    }
    return ok();
}

void VideoTrackPump::stop() {
    if (!impl_->thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->stop_ = true;
    }
    impl_->cmd_cv.notify_all();
    impl_->ready_cv.notify_all();
    impl_->adv_cv_.notify_all();
    impl_->thread.join();
}

void VideoTrackPump::play() {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->playing_ = true;
    }
    AVF_INFO(TAG, "[%s] pump play()", impl_->name.c_str());
    impl_->cmd_cv.notify_all();
}

void VideoTrackPump::pause() {
    std::lock_guard<std::mutex> lk(impl_->cmd_mu);
    impl_->playing_ = false;
    AVF_INFO(TAG, "[%s] pump pause()", impl_->name.c_str());
}

void VideoTrackPump::seek(ClockTime timeline_t) {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->seek_pending_ = true;
        impl_->seek_target_  = timeline_t;
        ++impl_->seek_seq_;
    }
    impl_->cmd_cv.notify_all();
}

bool VideoTrackPump::wait_ready(int timeout_ms) {
    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    const uint64_t want = impl_->seek_seq_;
    return impl_->ready_cv.wait_for(
        lk, std::chrono::milliseconds(timeout_ms),
        [this, want] { return impl_->stop_ || impl_->ready_seq_ >= want; }) &&
           !impl_->stop_;
}

Result<void> VideoTrackPump::advance_to(ClockTime grid_t) {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->adv_pending_ = true;
        impl_->adv_target_  = grid_t;
        impl_->adv_done_    = false;
    }
    impl_->cmd_cv.notify_all();

    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->adv_cv_.wait(lk, [this] {
        return impl_->stop_ || impl_->adv_done_;
    });
    if (impl_->stop_) {
        return fail(ErrorCode::Cancelled, "VideoTrackPump: stopped during advance");
    }
    return impl_->adv_ok_
               ? ok()
               : fail(ErrorCode::Internal, "VideoTrackPump: advance decode failed");
}

void VideoTrackPump::set_playhead(ClockTime t) noexcept {
    {
        // Store under cmd_mu so the pump's wait predicate (also under cmd_mu)
        // can't miss the wakeup when the moved playhead re-opens the
        // decode-ahead window.
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->playhead_ns.store(t.is_valid() ? t.nanoseconds() : 0,
                                 std::memory_order_relaxed);

        // Eviction tracks the playhead, not decode. A moved playhead retires the
        // frames that fell behind it, freeing ring slots right here. Without this
        // the ring would only drain inside push_frame — and at speed>1 the
        // timeline-stamped frames pack denser, so the ring hits kRingMaxFrames
        // *before* the kAheadNs depth target. The ring-full gate then stops
        // decode, no push fires, nothing evicts, and the pump self-locks (video
        // freezes while audio keeps playing). Draining on the playhead keeps the
        // ahead-depth the sole steady-state gate at any speed. Lock order matches
        // the pump's wait predicate (cmd_mu → ring_mu), so no deadlock.
        std::lock_guard<std::mutex> rlk(impl_->ring_mu);
        impl_->evict_locked();
    }
    impl_->cmd_cv.notify_all();
}

bool VideoTrackPump::sample(ClockTime t, CachedFrame& out, bool* bracketed) {
    const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
    std::lock_guard<std::mutex> lk(impl_->ring_mu);
    if (bracketed) *bracketed = false;
    if (impl_->ring.empty()) return false;
    const CachedFrame* best = nullptr;
    bool has_after = false;   // a decoded frame strictly after t is resident
    for (const auto& e : impl_->ring) {
        const int64_t e_ns = e.pts.is_valid() ? e.pts.nanoseconds() : INT64_MIN;
        if (e_ns <= tn) {
            if (!best || e_ns > best->pts.nanoseconds()) best = &e;
        } else {
            has_after = true;
        }
    }
    // None at/before t (t precedes everything we have): hold the earliest frame
    // rather than flashing black.
    if (!best) {
        best = &impl_->ring.front();
    } else if (bracketed) {
        // best.pts <= t AND a frame > t exists ⇒ t falls strictly inside the
        // decoded ring's covered span. `best` is then *exactly* the frame that
        // should be on screen at t (it holds until the next decoded frame),
        // regardless of how far t is from best.pts — which is what makes the
        // exact-vs-proxy decision speed-agnostic (slow-mo frames legitimately
        // sit >100s of ms apart in timeline). Only an unbracketed sample (t at
        // or beyond ring max) is a possible underrun where a tolerance applies.
        *bracketed = has_after;
    }
    out = *best;
    return true;
}

bool VideoTrackPump::scrub_sample(ClockTime t, bool prefer_after,
                                  CachedFrame& out) const {
    return impl_->track ? impl_->track->scrub_sample(t, prefer_after, out) : false;
}

void VideoTrackPump::set_frame_ready_callback(std::function<void()> cb) {
    impl_->frame_ready_cb = std::move(cb);
}

std::size_t VideoTrackPump::scrub_proxy_count() const {
    return impl_->track ? impl_->track->scrub_proxy_count() : 0;
}

void VideoTrackPump::set_scrub_center(ClockTime timeline_time) {
    if (impl_->track) impl_->track->set_scrub_center(timeline_time);
}

void VideoTrackPump::set_scrub_geometry(int64_t dense_span_ns,
                                        int64_t dense_interval_ns,
                                        int64_t coarse_interval_ns) {
    if (impl_->track)
        impl_->track->set_scrub_geometry(dense_span_ns, dense_interval_ns,
                                         coarse_interval_ns);
}

void VideoTrackPump::set_scrub_byte_budget(std::size_t bytes) {
    if (impl_->track) impl_->track->set_scrub_byte_budget(bytes);
}

void VideoTrackPump::set_scrub_fill_active(bool active) {
    if (impl_->track) impl_->track->set_scrub_fill_active(active);
}

bool VideoTrackPump::open_ok() const noexcept { return impl_->open_ok_; }

ClockTime VideoTrackPump::duration() const noexcept { return impl_->duration; }

bool VideoTrackPump::reached_eos() const noexcept {
    return impl_->eos.load(std::memory_order_relaxed);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
