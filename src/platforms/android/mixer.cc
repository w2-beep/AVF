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

#include "avf/core/logger.h"
#include "avf/platforms/android/audio_stretch.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::Mixer";

inline int64_t frames_to_ns(int64_t frames) {
    return frames * 1'000'000'000LL / kAudioRate;
}

inline int64_t ns_to_frames(int64_t ns) {
    return ns * kAudioRate / 1'000'000'000LL;
}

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
};

Mixer::Mixer(std::string name) : impl_(std::make_unique<Impl>(std::move(name))) {}
Mixer::~Mixer() { close(); }

void Mixer::set_clips(std::vector<TrackClip> clips) {
    impl_->clips = std::move(clips);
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
        puller->track = std::make_unique<AudioTrack>(aname);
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

    // Group clips by track_id in the SAME stable order as open() (std::map is
    // sorted by track_id), so the cross-track summation order — and therefore
    // the floating-point result — matches the serial mixer exactly.
    std::map<std::string, std::vector<TrackClip>> by_track;
    for (auto& c : impl_->clips) by_track[c.track_id].push_back(c);

    // One job per (track, clip). Each renders a single-clip AudioTrack — whose
    // entry cursor is the clip's timeline_start, identical to how the serial
    // multi-clip advance_next enters this clip — so its samples are bit-exact.
    struct Job {
        TrackClip          clip;
        std::string        name;
        int64_t            ts_ns  = 0;   // clip timeline_start
        int64_t            te_ns  = 0;   // clip timeline_end (resolved at open)
        int64_t            frames = 0;   // produced timeline frames
        std::vector<float> pcm;          // interleaved, kAudioChannels-major
        bool               ok = false;
        std::string        err;
    };
    std::vector<Job> jobs;
    std::vector<std::vector<int>> track_jobs;  // job indices per track, ts-sorted
    int tidx = 0;
    for (auto& [tid, tclips] : by_track) {
        std::sort(tclips.begin(), tclips.end(),
                  [](const TrackClip& a, const TrackClip& b) {
                      return a.timeline_start < b.timeline_start;
                  });
        std::vector<int> idxs;
        int ci = 0;
        for (auto& c : tclips) {
            Job j;
            j.clip  = c;
            j.ts_ns = c.timeline_start.nanoseconds();
            j.name  = impl_->name + ".ptrack" + std::to_string(tidx) +
                      (tid.empty() ? "" : "[" + tid + "]") + ".clip" +
                      std::to_string(ci++);
            idxs.push_back(static_cast<int>(jobs.size()));
            jobs.push_back(std::move(j));
        }
        track_jobs.push_back(std::move(idxs));
        ++tidx;
    }

    auto render_one = [](Job& j) {
        AudioTrack at(j.name);
        std::vector<TrackClip> one;
        one.push_back(j.clip);
        at.set_clips(std::move(one));
        if (auto rc = at.open(); !rc) { j.err = rc.error().message(); return; }
        j.te_ns = at.duration().nanoseconds();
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
    std::atomic<size_t> next{0};
    auto worker = [&]() {
        for (;;) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs.size()) break;
            render_one(jobs[i]);
        }
    };
    // Touch one AudioStretch on THIS thread before fanning out, so any
    // process-wide lazy init inside Signalsmith (window/twiddle tables) happens
    // once and is not raced by the workers. Each job still owns its own stretch
    // instance (documented single-thread-per-instance), so this is the only
    // shared-state hazard, and this removes it.
    if (pool > 1) {
        AudioStretch warm(impl_->name + ".warmup");
        warm.open();
    }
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

    // Stitch each track's clips into a contiguous per-track stream. Back-to-back
    // clips concatenate directly (byte-exact); a real gap inserts ns-derived
    // silence (the only place a <=1 frame rounding vs serial can appear).
    std::vector<std::vector<float>> track_bufs(track_jobs.size());
    int64_t max_frames = 0;
    for (size_t t = 0; t < track_jobs.size(); ++t) {
        auto&   buf        = track_bufs[t];
        int64_t prev_te_ns = 0;
        for (int ji : track_jobs[t]) {
            Job& j = jobs[ji];
            const int64_t sil_ns = j.ts_ns - prev_te_ns;
            if (sil_ns > 0) {
                const int64_t sf = ns_to_frames(sil_ns);
                if (sf > 0) {
                    buf.resize(buf.size() + static_cast<size_t>(sf) * kAudioChannels,
                               0.0f);
                }
            }
            buf.insert(buf.end(), j.pcm.begin(), j.pcm.end());
            prev_te_ns = j.te_ns;
        }
        max_frames = std::max<int64_t>(
            max_frames, static_cast<int64_t>(buf.size() / kAudioChannels));
    }

    // Sum tracks (in by_track order) then soft-limit — mirrors advance_next.
    total_frames = max_frames;
    mixed.assign(static_cast<size_t>(max_frames) * kAudioChannels, 0.0f);
    for (auto& buf : track_bufs) {
        const size_t n = buf.size();
        for (size_t i = 0; i < n; ++i) mixed[i] += buf[i];
    }
    for (auto& s : mixed) s = soft_limit(s);

    AVF_INFO(TAG, "[%s] render_parallel: %d job(s) over %zu track(s), %lld frames",
             impl_->name.c_str(), (int)jobs.size(), track_jobs.size(),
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
