#include "avf/platforms/android/mixer.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "avf/core/audio_mix_plan.h"
#include "avf/core/audio_time.h"
#include "avf/core/logger.h"
#include "avf/core/placed_clip_map.h"
#include "avf/platforms/android/audio_stretch.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::Mixer";

inline int64_t frames_to_ns(int64_t frames) { return avf::frames_to_ns(frames, kAudioRate); }

inline float soft_limit(float x) {
    const float ax = x < 0 ? -x : x;
    if (ax < 0.5f) return x;          // headroom passthrough
    return x / (1.0f + ax - 0.5f);    // smooth knee above 0.5
}
}  // namespace

/**
 * 包装一个AudioTrack，并提供一个pending缓冲区，用于存储未处理的音频数据。
 */
struct MixTrackPuller {
    std::string                 track_id;         // for in-place reconcile matching
    std::unique_ptr<AudioTrack> track;
    std::vector<float>          pending;          // interleaved canonical samples
    int64_t                     pending_frames = 0;
    bool                        eos = false;

    Result<void> open() {
        if (!track) return fail(ErrorCode::InvalidState, "MixTrackPuller: no track");
        return track->open();
    }
    void close() {
        if (track) track->close();
        pending.clear();
        pending_frames = 0;
        eos            = false;
    }
    // Drop buffered tail + EOS without touching the open decoder (used by the
    // in-place reconcile; the post-reconcile get_block_at re-anchors the track).
    void reset_buffer() {
        pending.clear();
        pending_frames = 0;
        eos            = false;
    }

    // (Re)position the underlying track at timeline T. Drops pending state.
    Result<void> rewind_to(ClockTime t) {
        pending.clear();
        pending_frames = 0;
        eos            = false;
        AudioBlock blk;
        if (auto rc = track->get_block_at(t, blk); !rc) return rc;
        stash_block(blk);
        return ok();
    }

    // 从pending缓冲区中提取wanted帧音频数据，并将其累加到sum_samples中。返回实际提取的帧数。
    int64_t pull_aligned(int64_t wanted,
                         std::vector<float>& sum_samples,
                         int64_t sum_offset_frames,
                         bool& any_non_silent_out) {
        int64_t got = 0;
        // Drain pending first.
        if (pending_frames > 0) {
            const int64_t take = std::min(wanted, pending_frames);
            const size_t  off  = static_cast<size_t>(sum_offset_frames) * kAudioChannels;
            for (size_t i = 0; i < static_cast<size_t>(take) * kAudioChannels; ++i) {
                const float s = pending[i];
                if (s != 0.0f) any_non_silent_out = true;
                sum_samples[off + i] += s;
            }
            pending.erase(pending.begin(),
                          pending.begin() + take * kAudioChannels);
            pending_frames -= take;
            got            += take;
        }
        // Then pump the track until satisfied or EOS.
        while (got < wanted && !eos) {
            AudioBlock blk;
            bool       blk_eos = false;
            if (auto rc = track->advance_next(blk, blk_eos); !rc) {
                AVF_WARN(TAG, "advance_next failed: %s", rc.error().message().c_str());
                eos = true;
                break;
            }
            eos = blk_eos;
            if (blk.frames <= 0) {
                if (eos) break;
                continue;  // shouldn't happen per AudioTrack contract, but be safe
            }
            const int64_t take = std::min(wanted - got, blk.frames);
            const size_t  off  =
                static_cast<size_t>(sum_offset_frames + got) * kAudioChannels;
            const bool blk_silent =
                blk.silent || blk.samples.empty();
            if (!blk_silent) {
                for (size_t i = 0; i < static_cast<size_t>(take) * kAudioChannels; ++i) {
                    const float s = blk.samples[i];
                    if (s != 0.0f) any_non_silent_out = true;
                    sum_samples[off + i] += s;
                }
            }
            // Stash the tail (canonical zero-fill if the block was silent).
            const int64_t left = blk.frames - take;
            if (left > 0) {
                if (blk_silent) {
                    pending.assign(static_cast<size_t>(left) * kAudioChannels, 0.0f);
                } else {
                    pending.assign(blk.samples.begin() + take * kAudioChannels,
                                   blk.samples.begin() + blk.frames * kAudioChannels);
                }
                pending_frames = left;
            }
            got += take;
        }
        return got;
    }

private:
    // Move a fresh block from the underlying track into `pending`. Silent
    // blocks materialise as canonical zeros so summing is branch-free.
    void stash_block(AudioBlock& blk) {
        if (blk.frames <= 0) return;
        if (blk.silent || blk.samples.empty()) {
            pending.assign(static_cast<size_t>(blk.frames) * kAudioChannels, 0.0f);
        } else {
            pending = std::move(blk.samples);
        }
        pending_frames = blk.frames;
    }
};

struct Mixer::Impl {
    explicit Impl(std::string name) : name(std::move(name)) {}

    std::string                                  name;
    std::vector<TrackClip>                       clips;
    std::vector<std::unique_ptr<MixTrackPuller>> pullers;
    int64_t                                      cursor_ns = 0;  // Mixer's own
    AudioDecodeMode                              decode_mode = AudioDecodeMode::Software;  // ADR-0047
    int diag_last_eos_count = -1;
    int diag_last_non_silent = -1;
};

Mixer::Mixer(std::string name) : impl_(std::make_unique<Impl>(std::move(name))) {}
Mixer::~Mixer() { close(); }

void Mixer::set_clips(std::vector<TrackClip> clips) {
    impl_->clips = std::move(clips);
}

void Mixer::set_decode_mode(AudioDecodeMode mode) {
    impl_->decode_mode = mode;
}

Result<void> Mixer::open() {
    if (!impl_->pullers.empty()) return ok();  // idempotent

    // 将clips按track_id分组
    std::map<std::string, std::vector<TrackClip>> by_track;
    for (auto& c : impl_->clips) {
        by_track[c.track_id].push_back(c);
    }
    if (by_track.empty()) {
        return fail(ErrorCode::InvalidState, "Mixer: no clips");
    }

    impl_->pullers.reserve(by_track.size());
    int idx = 0;
    for (auto& [track_id, tclips] : by_track) {
        auto puller = std::make_unique<MixTrackPuller>();
        const std::string aname =
            impl_->name + ".track" + std::to_string(idx++) +
            (track_id.empty() ? "" : "[" + track_id + "]");
        puller->track_id = track_id;
        puller->track = std::make_unique<AudioTrack>(aname);
        puller->track->set_decode_mode(impl_->decode_mode);
        puller->track->set_clips(std::move(tclips));
        if (auto rc = puller->open(); !rc) {
            AVF_ERROR(TAG, "[%s] %s open failed: %s", impl_->name.c_str(),
                      aname.c_str(), rc.error().message().c_str());
            // 关闭所有已打开的puller
            for (auto& p : impl_->pullers) p->close();
            impl_->pullers.clear();
            return rc;
        }
        impl_->pullers.push_back(std::move(puller));
    }

    impl_->cursor_ns = 0;
    AVF_INFO(TAG, "[%s] open: %zu track(s) over %zu clip(s)",
             impl_->name.c_str(), impl_->pullers.size(), impl_->clips.size());
    return ok();
}

Result<void> Mixer::reconcile(std::vector<TrackClip> clips, ClockTime landing) {
    if (impl_->pullers.empty()) {
        return fail(ErrorCode::NotSupported, "Mixer::reconcile: not open");
    }
    if (clips.empty()) {
        return fail(ErrorCode::NotSupported, "Mixer::reconcile: empty timeline");
    }

    // Bucket desired clips by RAW track_id (matching open()'s grouping).
    std::map<std::string, std::vector<TrackClip>> by_track;
    for (auto& c : clips) by_track[c.track_id].push_back(c);

    // ADR-0041: the track SET may differ by ADDED tracks (a new lane — e.g. a
    // text overlay, which opens a silent AudioTrack mirroring Compositor's add)
    // and/or REMOVED tracks (a lane moved/deleted empty). Kept tracks reuse their
    // open decoders in place; AudioTrack::reconcile still fails if a kept track's
    // active clip vanished / changed source, degrading the whole edit to rebuild.

    // (a) Re-parameterise kept tracks in place; mark vanished tracks for drop.
    std::vector<size_t> drop_idx;
    for (size_t i = 0; i < impl_->pullers.size(); ++i) {
        auto&      p  = impl_->pullers[i];
        const auto it = by_track.find(p->track_id);
        if (it == by_track.end()) {   // removed track
            drop_idx.push_back(i);
            continue;
        }
        auto desired = it->second;
        if (auto rc = p->track->reconcile(std::move(desired)); !rc) {
            AVF_ERROR(TAG, "[%s] reconcile: track '%s' failed (%s) — caller rebuilds",
                      impl_->name.c_str(), p->track_id.c_str(),
                      rc.error().message().c_str());
            return rc;
        }
        p->reset_buffer();
    }
    // (b) Drop removed tracks back-to-front (close joins the decode thread).
    for (auto rit = drop_idx.rbegin(); rit != drop_idx.rend(); ++rit) {
        impl_->pullers[*rit]->close();
        impl_->pullers.erase(impl_->pullers.begin() + static_cast<long>(*rit));
    }
    // (c) Build + open a puller for each newly added track (silent for a text
    // lane). Mirrors open()'s per-track body so an added track matches rebuild.
    size_t added = 0;
    int    idx   = static_cast<int>(impl_->pullers.size());
    for (auto& [track_id, tclips] : by_track) {
        const std::string tid = track_id;  // C++17: don't capture a binding
        const bool exists = std::any_of(
            impl_->pullers.begin(), impl_->pullers.end(),
            [&tid](const std::unique_ptr<MixTrackPuller>& p) {
                return p->track_id == tid;
            });
        if (exists) continue;
        auto puller = std::make_unique<MixTrackPuller>();
        const std::string aname =
            impl_->name + ".track" + std::to_string(idx++) +
            (track_id.empty() ? "" : "[" + track_id + "]");
        puller->track_id = track_id;
        puller->track    = std::make_unique<AudioTrack>(aname);
        puller->track->set_decode_mode(impl_->decode_mode);
        puller->track->set_clips(tclips);
        if (auto rc = puller->open(); !rc) {
            AVF_ERROR(TAG, "[%s] reconcile: add track '%s' open failed (%s)",
                      impl_->name.c_str(), track_id.c_str(),
                      rc.error().message().c_str());
            return rc;
        }
        impl_->pullers.push_back(std::move(puller));
        ++added;
    }
    impl_->clips     = std::move(clips);
    impl_->cursor_ns = landing.is_valid() ? landing.nanoseconds() : 0;
    AVF_INFO(TAG, "[%s] reconcile: in-place %zu track(s) (+%zu added, -%zu removed)",
             impl_->name.c_str(), impl_->pullers.size(), added, drop_idx.size());
    return ok();
}

void Mixer::close() {
    for (auto& p : impl_->pullers) p->close();
    impl_->pullers.clear();
}

Result<void> Mixer::get_block_at(ClockTime timeline_time, AudioBlock& out) {
    if (impl_->pullers.empty()) {
        return fail(ErrorCode::InvalidState, "Mixer: not open");
    }
    impl_->cursor_ns =
        timeline_time.is_valid() ? timeline_time.nanoseconds() : 0;

    // 将每个track重新锚定到T
    for (auto& p : impl_->pullers) {
        if (auto rc = p->rewind_to(ClockTime(impl_->cursor_ns)); !rc) return rc;
    }
    bool eos_dummy = false;  // get_block_at never reports EOS — it's a seek
    return advance_next(out, eos_dummy);
}

Result<void> Mixer::advance_next(AudioBlock& out, bool& reached_eos) {
    if (impl_->pullers.empty()) {
        return fail(ErrorCode::InvalidState, "Mixer: not open");
    }
    reached_eos = false;

    const int64_t wanted = kAudioBlockFrames;
    out.samples.assign(static_cast<size_t>(wanted) * kAudioChannels, 0.0f);
    out.frames = 0;
    out.pts    = ClockTime(impl_->cursor_ns);
    out.silent = true;

    bool any_non_silent = false;
    int64_t produced_max = 0;
    int     eos_count    = 0;
    for (auto& p : impl_->pullers) {
        if (p->eos && p->pending_frames == 0) {
            ++eos_count;
            continue;
        }
        const int64_t got =
            p->pull_aligned(wanted, out.samples, /*sum_offset_frames=*/0, any_non_silent);
        if (got > produced_max) produced_max = got;
        if (p->eos && p->pending_frames == 0) ++eos_count;
    }

    {
        const int ns_now = any_non_silent ? 1 : 0;
        if (eos_count != impl_->diag_last_eos_count ||
            ns_now != impl_->diag_last_non_silent) {
            std::string eos_flags;
            for (size_t i = 0; i < impl_->pullers.size(); ++i) {
                if (i) eos_flags += ',';
                const auto& p = impl_->pullers[i];
                eos_flags += std::to_string(i) + ":" + (p->eos ? "E" : "_") +
                             std::to_string(p->pending_frames);
            }
            AVF_INFO(TAG,
                     "[%s] mix state cursor=%lldms produced=%lld eos=%d/%zu "
                     "nonSilent=%d pullers=[%s]",
                     impl_->name.c_str(),
                     (long long)(impl_->cursor_ns / 1'000'000),
                     (long long)produced_max, eos_count, impl_->pullers.size(),
                     ns_now, eos_flags.c_str());
            impl_->diag_last_eos_count = eos_count;
            impl_->diag_last_non_silent = ns_now;
        }
    }

    if (produced_max == 0) {
        // Nothing left to mix anywhere → end of timeline.
        reached_eos = (eos_count == static_cast<int>(impl_->pullers.size()));
        out.samples.clear();
        out.frames = 0;
        return ok();
    }

    out.frames = produced_max;
    out.silent = !any_non_silent;
    if (out.silent) {
        // 清空所有零值样本
        out.samples.clear();
    } else {
        // 将样本软限制到[-1, 1]之间
        out.samples.resize(static_cast<size_t>(produced_max) * kAudioChannels);
        for (auto& s : out.samples) s = soft_limit(s);
    }
    impl_->cursor_ns += frames_to_ns(produced_max);
    return ok();
}

Result<void> Mixer::render_parallel(std::vector<float>& mixed,
                                    int64_t& total_frames, int max_threads) {
    mixed.clear();
    total_frames = 0;
    if (impl_->clips.empty()) {
        return fail(ErrorCode::InvalidState, "Mixer: no clips");
    }

    // Render each (track, clip) on its own single-clip AudioTrack. The single
    // clip's entry cursor is its timeline_start — identical to how the serial
    // multi-clip advance_next enters this clip — so its samples reproduce that
    // clip's portion of a serial walk (ADR-0019).
    struct Job {
        TrackClip          clip;
        std::string        name;
        PlacedClipMap      placed;       // RESOLVED placement (filled at open())
        int64_t            frames = 0;   // produced timeline frames
        std::vector<float> pcm;          // interleaved, kAudioChannels-major
        bool               ok = false;
        std::string        err;
    };
    std::vector<Job> jobs;
    jobs.reserve(impl_->clips.size());
    for (size_t i = 0; i < impl_->clips.size(); ++i) {
        Job j;
        j.clip = impl_->clips[i];
        j.name = impl_->name + ".pclip" + std::to_string(i);
        jobs.push_back(std::move(j));
    }

    auto render_one = [](Job& j) {
        AudioTrack at(j.name);
        std::vector<TrackClip> one;
        one.push_back(j.clip);
        at.set_clips(std::move(one));
        if (auto rc = at.open(); !rc) { j.err = rc.error().message(); return; }
        // Reuse the placement AudioTrack resolved (its source_out may have been
        // unresolved "to end"); never re-derive from the raw clip's source_out.
        j.placed = at.clip_placement(0);
        for (;;) {
            AudioBlock blk;
            bool       eos = false;
            if (auto rc = at.advance_next(blk, eos); !rc) {
                j.err = rc.error().message();
                return;
            }
            if (blk.frames > 0) {
                const size_t base = j.pcm.size();
                const size_t cnt  =
                    static_cast<size_t>(blk.frames) * kAudioChannels;
                j.pcm.resize(base + cnt, 0.0f);
                if (!blk.silent && !blk.samples.empty()) {
                    const size_t n = std::min(cnt, blk.samples.size());
                    std::copy(blk.samples.begin(),
                              blk.samples.begin() + static_cast<long>(n),
                              j.pcm.begin() + static_cast<long>(base));
                }
                j.frames += blk.frames;
            }
            if (eos) break;
        }
        j.ok = true;
    };

    // Thread pool: a worker grabs jobs by atomic index; this thread joins in.
    int hw = max_threads > 0 ? max_threads
                             : static_cast<int>(std::thread::hardware_concurrency());
    if (hw < 1) hw = 1;
    const int pool = std::min<int>(hw, static_cast<int>(jobs.size()));
    // Touch one AudioStretch on THIS thread before fanning out, so any
    // process-wide lazy init inside Signalsmith (window/twiddle tables) happens
    // once and is not raced by the workers. Each job owns its own stretch
    // instance (documented single-thread-per-instance), so this is the only
    // shared-state hazard, and this removes it.
    if (pool > 1) {
        AudioStretch warm(impl_->name + ".warmup");
        warm.open();
    }
    std::atomic<size_t> next{0};
    auto worker = [&]() {
        for (;;) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs.size()) break;
            render_one(jobs[i]);
        }
    };
    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(std::max(0, pool - 1)));
    for (int t = 1; t < pool; ++t) threads.emplace_back(worker);
    worker();
    for (auto& th : threads) th.join();

    for (auto& j : jobs) {
        if (!j.ok) {
            return fail(ErrorCode::Internal,
                        "Mixer::render_parallel: " + j.name + ": " + j.err);
        }
    }

    // Plan the assembly in core (pure, host-tested AudioMixPlan): where each
    // clip's PCM lands per track, each track length, total, and the sum order.
    // The placement comes from AudioTrack's RESOLVED PlacedClipMap (so a clip
    // whose source_out was "to end" has a correct timeline_end for sizing the
    // next clip's gap); produced_frames is the actual render output.
    std::vector<AudioMixInput> inputs;
    inputs.reserve(jobs.size());
    for (auto& j : jobs) {
        inputs.push_back(AudioMixInput{j.clip.track_id, j.placed, j.frames});
    }
    const AudioMixPlan plan = plan_audio_mix(inputs, kAudioRate);

    // Execute the plan: blit each clip's PCM into its track buffer at the planned
    // offset, then sum tracks (in plan order) and soft-limit — mirrors the serial
    // Mixer's per-block sum (ADR-0007).
    std::vector<std::vector<float>> track_bufs(plan.track_lengths.size());
    for (size_t t = 0; t < track_bufs.size(); ++t) {
        track_bufs[t].assign(
            static_cast<size_t>(plan.track_lengths[t]) * kAudioChannels, 0.0f);
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
        const auto& pl  = plan.placements[i];
        const auto& pcm = jobs[i].pcm;
        if (pcm.empty()) continue;
        auto&        buf = track_bufs[static_cast<size_t>(pl.track_index)];
        const size_t dst = static_cast<size_t>(pl.dst_frame) * kAudioChannels;
        if (dst >= buf.size()) continue;
        const size_t n = std::min(pcm.size(), buf.size() - dst);
        std::copy(pcm.begin(), pcm.begin() + static_cast<long>(n),
                  buf.begin() + static_cast<long>(dst));
    }

    total_frames = plan.total_frames;
    mixed.assign(static_cast<size_t>(total_frames) * kAudioChannels, 0.0f);
    for (auto& buf : track_bufs) {
        const size_t n = buf.size();
        for (size_t i = 0; i < n; ++i) mixed[i] += buf[i];
    }
    for (auto& s : mixed) s = soft_limit(s);

    AVF_INFO(TAG, "[%s] render_parallel: %d clip(s) over %zu track(s), %lld frames",
             impl_->name.c_str(), (int)jobs.size(), track_bufs.size(),
             (long long)total_frames);
    return ok();
}

ClockTime Mixer::duration() const noexcept {
    if (impl_->pullers.empty()) return kClockTimeNone;
    ClockTime d{0};
    for (const auto& p : impl_->pullers) {
        if (!p->track) continue;
        const ClockTime td = p->track->duration();
        if (td.is_valid() && td > d) d = td;
    }
    return d;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
