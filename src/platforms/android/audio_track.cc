#include "avf/platforms/android/audio_track.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <utility>

#include "avf/core/logger.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::AudioTrack";

inline int64_t frames_to_ns(int64_t frames) {
    return frames * 1'000'000'000LL / kAudioRate;
}
inline int64_t ns_to_frames(int64_t ns) {
    return ns * kAudioRate / 1'000'000'000LL;
}
}  // namespace

struct AudioTrack::Impl {
    explicit Impl(std::string n) : name(std::move(n)) {}

    struct ClipRt {
        std::string source_uri;
        ClockTime   source_in{0};
        ClockTime   source_out{kClockTimeNone};
        ClockTime   timeline_start{0};
        ClockTime   timeline_end{0};
        float       gain = 1.0f;
    };

    std::string         name;
    std::vector<ClipRt> clips;

    // Bounded activation: the streaming clip (active) + a prefetched neighbour
    // (same <=2 budget as the VideoTrack).
    std::unique_ptr<AudioTrackSource> active_src;
    std::unique_ptr<AudioTrackSource> next_src;
    int     active_ci = -1;   // clip index being STREAMED (-1: none / in a gap)
    // Which clip active_src is actually loaded for, independent of active_ci.
    // active_ci is reset to -1 to force a reposition (open(), clip out-point),
    // but active_src stays open — so a seek back into the same clip must reuse
    // it (cheap demux seek) instead of tearing it down and re-opening (which
    // costs avformat_open_input + find_stream_info ≈ 400ms, the audible delay
    // on pause→seek→play).
    int     active_src_ci = -1;
    int     next_ci   = -1;   // clip index of next_src   (-1: none)
    int64_t cursor_ns = 0;    // timeline ns of the next sample to emit

    // --- helpers (mirror VideoTrack) -------------------------------------------
    ClockTime source_time_for(int ci, int64_t tl_ns) const {
        const auto& c = clips[ci];
        return c.source_in + (ClockTime(tl_ns) - c.timeline_start);
    }
    int find_clip_at(int64_t tl_ns) const {
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (tl_ns >= clips[i].timeline_start.nanoseconds() &&
                tl_ns <  clips[i].timeline_end.nanoseconds())
                return i;
        }
        return -1;
    }
    int next_clip_after(int64_t tl_ns) const {
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (clips[i].timeline_start.nanoseconds() > tl_ns) return i;
        }
        return -1;
    }

    std::unique_ptr<AudioTrackSource> make_source(int ci) {
        auto s = std::make_unique<AudioTrackSource>(name + ".clip" + std::to_string(ci));
        s->set_source_url(clips[ci].source_uri);
        if (auto rc = s->open(); !rc) {
            AVF_ERROR(TAG, "[%s] open clip %d (%s) failed: %s", name.c_str(), ci,
                      clips[ci].source_uri.c_str(), rc.error().message().c_str());
            return nullptr;
        }
        return s;
    }

    Result<void> activate(int ci) {
        // Reuse the already-open source for this clip even when active_ci was
        // reset to -1 (open()/out-point). A seek within the same clip is then a
        // cheap demux seek, not a teardown + avformat re-open.
        if (active_src && active_src_ci == ci) { active_ci = ci; prefetch(ci + 1); return ok(); }
        if (next_ci == ci && next_src) {
            active_src = std::move(next_src);
            active_src_ci = ci;
            next_ci = -1;
        } else {
            auto s = make_source(ci);
            if (!s) return fail(ErrorCode::IoFailed, "AudioTrack: clip open failed");
            active_src = std::move(s);
            active_src_ci = ci;
        }
        active_ci = ci;
        prefetch(ci + 1);
        return ok();
    }

    void prefetch(int ci) {
        if (ci < 0 || ci >= (int)clips.size()) { next_src.reset(); next_ci = -1; return; }
        if (next_ci == ci && next_src) return;
        next_src = make_source(ci);  // best-effort; activate retries on failure
        next_ci  = next_src ? ci : -1;
    }

    // Build a silent block of `frames` frames stamped at the cursor, advancing.
    void emit_silence(AudioBlock& out, int64_t frames) {
        out.samples.clear();
        out.frames = frames;
        out.pts    = ClockTime(cursor_ns);
        out.silent = true;
        cursor_ns += frames_to_ns(frames);
    }

    // 将活跃的音频块标记为输出块。If the clip's gain != 1.0, the sample slice
    // is scaled in-place during the copy (per-clip gain, ADR-0007); the Mixer
    // is responsible for soft-limiting after summing tracks so amplifying past
    // 1.0 here only erodes headroom, never wraps.
    bool stamp_active(AudioBlock& blk, AudioBlock& out, bool src_eos) {
        const auto& c = clips[active_ci];
        int64_t remaining =
            ns_to_frames(c.timeline_end.nanoseconds() - cursor_ns);
        if (remaining < 0) remaining = 0;
        int64_t n = blk.frames;
        bool ended = src_eos;
        bool at_boundary = false;
        if (n >= remaining) { n = remaining; ended = true; at_boundary = true; }
        // A source can legitimately deliver a silent block (clip with no audio
        // stream, or a gap) where frames > 0 but samples is empty. Copying from
        // such a block dereferences a null buffer (assign/gain memcpy from
        // begin()==nullptr). Treat it — and a muted clip (gain 0) — as silence:
        // emit an empty payload while still advancing frame count and pts.
        if (blk.silent || blk.samples.empty() || c.gain == 0.0f) {
            out.samples.clear();
            out.frames = n;
            out.pts    = ClockTime(cursor_ns);
            out.silent = true;
            cursor_ns += frames_to_ns(n);
            if (at_boundary) cursor_ns = c.timeline_end.nanoseconds();
            return ended;
        }
        const auto first = blk.samples.begin();
        const auto last  = blk.samples.begin() + n * kAudioChannels;
        if (c.gain == 1.0f) {
            out.samples.assign(first, last);
        } else {
            out.samples.resize(static_cast<size_t>(n) * kAudioChannels);
            const float g = c.gain;
            const size_t total = out.samples.size();
            for (size_t i = 0; i < total; ++i) {
                out.samples[i] = first[i] * g;
            }
        }
        out.frames = n;
        out.pts    = ClockTime(cursor_ns);
        out.silent = false;
        cursor_ns += frames_to_ns(n);
        // 如果到达边界，将 cursor_ns 设置为 clip 的结束时间
        if (at_boundary) cursor_ns = c.timeline_end.nanoseconds();
        return ended;
    }
};

AudioTrack::AudioTrack(std::string name)
    : impl_(std::make_unique<Impl>(std::move(name))) {}
AudioTrack::~AudioTrack() { close(); }

void AudioTrack::set_clips(std::vector<TrackClip> clips) {
    impl_->clips.clear();
    impl_->clips.reserve(clips.size());
    for (auto& c : clips) {
        Impl::ClipRt rt;
        rt.source_uri     = std::move(c.source_uri);
        rt.source_in      = c.source_in;
        rt.source_out     = c.source_out;
        rt.timeline_start = c.timeline_start;
        rt.gain           = c.gain;
        impl_->clips.push_back(std::move(rt));
    }
    std::sort(impl_->clips.begin(), impl_->clips.end(),
              [](const Impl::ClipRt& a, const Impl::ClipRt& b) {
                  return a.timeline_start < b.timeline_start;
              });
}

Result<void> AudioTrack::open() {
    if (impl_->clips.empty()) return fail(ErrorCode::InvalidState, "AudioTrack: no clips");
    if (auto rc = impl_->activate(0); !rc) return rc;
    if (!impl_->clips[0].source_out.is_valid()) {
        impl_->clips[0].source_out = impl_->active_src->duration();
    }
    for (auto& c : impl_->clips) {
        if (!c.source_out.is_valid()) {
            return fail(ErrorCode::InvalidArgument,
                        "AudioTrack: clip missing source_out (required for multi-clip)");
        }
        c.timeline_end = c.timeline_start + (c.source_out - c.source_in);
    }
    impl_->cursor_ns = impl_->clips[0].timeline_start.nanoseconds();
    impl_->active_ci = -1;  // not yet streaming; first advance_next jumps in
    return ok();
}

void AudioTrack::close() {
    impl_->active_src.reset();
    impl_->next_src.reset();
    impl_->active_ci = impl_->active_src_ci = impl_->next_ci = -1;
}

Result<void> AudioTrack::get_block_at(ClockTime timeline_time, AudioBlock& out) {
    auto& I = *impl_;
    I.cursor_ns = timeline_time.is_valid() ? timeline_time.nanoseconds() : 0;
    // NOTE: do NOT reset active_ci here. activate(ci) below reuses the already-
    // open AudioTrackSource when the target time lands on the same clip and
    // just seeks within it (cheap demux seek). Forcing active_ci = -1 defeated
    // that reuse, so every get_block_at — i.e. every pause→resume re-anchor —
    // tore down and re-opened the source (avformat_find_stream_info, ~40-60ms
    // of silence), which was audible as a hiccup on each resume. The seek
    // itself is done by AudioTrackSource::get_block_at on the open source.

    const int ci = I.find_clip_at(I.cursor_ns);
    if (ci < 0) {
        // Gap (or before first / after last): emit silence up to the next clip.
        const int n = I.next_clip_after(I.cursor_ns);
        const int64_t gap_end = (n >= 0) ? I.clips[n].timeline_start.nanoseconds()
                                         : I.cursor_ns + frames_to_ns(kAudioBlockFrames);
        int64_t frames = std::min<int64_t>(kAudioBlockFrames,
                                           ns_to_frames(gap_end - I.cursor_ns));
        if (frames <= 0) frames = kAudioBlockFrames;
        I.emit_silence(out, frames);
        return ok();
    }
    if (auto rc = I.activate(ci); !rc) return rc;
    AudioBlock blk;
    if (auto rc = I.active_src->get_block_at(I.source_time_for(ci, I.cursor_ns), blk); !rc)
        return rc;
    I.active_ci = ci;
    (void)I.stamp_active(blk, out, /*src_eos=*/false);
    return ok();
}

Result<void> AudioTrack::advance_next(AudioBlock& out, bool& reached_eos) {
    auto& I = *impl_;
    reached_eos = false;

    // 循环读取下一帧，直到到达 EOS 或达到最大循环次数
    for (int guard = 0; guard <= (int)I.clips.size() + 1; ++guard) {
        // 活跃的音频块，继续读取下一帧
        if (I.active_ci >= 0) {
            if (I.cursor_ns >= I.clips[I.active_ci].timeline_end.nanoseconds()) {
                I.active_ci = -1;  // out-point reached exactly; fall through
            } else {
                AudioBlock blk;
                bool src_eos = false;
                if (auto rc = I.active_src->advance_next(blk, src_eos); !rc) return rc;
                if (blk.frames > 0) {
                    const bool ended = I.stamp_active(blk, out, src_eos);
                    if (!ended) return ok();
                    // Emitted the clip's tail. If the tail was sub-frame (0
                    // frames), keep going to the next clip; otherwise deliver it.
                    I.active_ci = -1;
                    if (out.frames > 0) return ok();
                    continue;
                }
                // No frames + EOS: clip produced nothing more.
                I.cursor_ns = I.clips[I.active_ci].timeline_end.nanoseconds();
                I.active_ci = -1;
            }
        }

        // Not streaming: decide what is at the cursor — a clip, a gap, or end.
        const int ci = I.find_clip_at(I.cursor_ns);
        if (ci >= 0) {
            if (auto rc = I.activate(ci); !rc) return rc;
            AudioBlock blk;
            if (auto rc = I.active_src->get_block_at(I.source_time_for(ci, I.cursor_ns),
                                                     blk); !rc)
                return rc;
            I.active_ci = ci;
            (void)I.stamp_active(blk, out, /*src_eos=*/false);
            if (out.frames > 0) return ok();
            // Landed exactly on this clip's out-point (sub-frame remainder):
            // the cursor was snapped to timeline_end; resolve the next clip.
            continue;
        }

        const int n = I.next_clip_after(I.cursor_ns);
        if (n < 0) { reached_eos = true; out = AudioBlock{}; return ok(); }

        // Gap before clip n: emit silence up to its start (clamped per block).
        const int64_t gap_end = I.clips[n].timeline_start.nanoseconds();
        int64_t frames = std::min<int64_t>(kAudioBlockFrames,
                                           ns_to_frames(gap_end - I.cursor_ns));
        if (frames <= 0) frames = 1;  // guard; never stall the cursor
        I.emit_silence(out, frames);
        return ok();
    }

    // Degenerate fallback: never spin; report end so the worker can settle.
    reached_eos = true;
    out = AudioBlock{};
    return ok();
}

ClockTime AudioTrack::duration() const noexcept {
    ClockTime d{0};
    for (const auto& c : impl_->clips) {
        if (c.timeline_end > d) d = c.timeline_end;
    }
    return impl_->clips.empty() ? kClockTimeNone : d;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
