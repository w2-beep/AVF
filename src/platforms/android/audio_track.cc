#include "avf/platforms/android/audio_track.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "avf/core/audio_block_math.h"
#include "avf/core/audio_time.h"
#include "avf/core/logger.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/still_clip.h"
#include "avf/platforms/android/audio_stretch.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::AudioTrack";

inline int64_t frames_to_ns(int64_t frames) { return avf::frames_to_ns(frames, kAudioRate); }
inline int64_t ns_to_frames(int64_t ns)     { return avf::ns_to_frames(ns, kAudioRate); }
}  // namespace

struct AudioTrack::Impl {
    explicit Impl(std::string n) : name(std::move(n)) {}

    struct ClipRt {
        std::string id;          // Clip Identity (ADR-0002): re-adopt active src by id
        std::string source_uri;
        ClockTime   source_in{0};
        ClockTime   source_out{kClockTimeNone};
        ClockTime   timeline_start{0};
        ClockTime   timeline_duration{kClockTimeNone};
        float       gain  = 1.0f;
        double      speed = 1.0;      // per-clip Speed (ADR-0017)
        bool        pitch_follow = false;  // 声音变调 (ADR-0017 / M1-03)
        // Animated Gain (Property Curve, ADR-0033). Empty = use the scalar `gain`
        // as a constant; non-empty overrides it, evaluated per block as a ramp.
        PropertyCurve gain_curve;
        // Still clip stored duration (ADR-0032 Freeze / ADR-0036 Text Clip). When
        // valid (> 0) the clip is silent across its stored timeline span
        // (`still_duration`) — Freeze and Text Clip are both silent — so the
        // AudioTrack treats it like a gap and never decodes its source.
        ClockTime   still_duration{kClockTimeNone};
        // Placement + Speed remap; built in open() once source_out is resolved.
        // Single source of truth for timeline_end and the absolute remap (ADR-0017).
        PlacedClipMap placed;

        // Thin wrappers over the shared core predicates (still_clip.h) so the
        // still/silent rule stays identical to the VideoTrack and the validator.
        bool is_still() const noexcept { return still_span_is_valid(still_duration); }
        bool is_silent() const noexcept {
            return audio_clip_is_silent(still_duration, !source_uri.empty());
        }
    };

    std::string         name;
    std::vector<ClipRt> clips;

    // Audio decode backend for every source this track opens (ADR-0047).
    AudioDecodeMode     decode_mode = AudioDecodeMode::Software;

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

    // Per-clip time-stretch (ADR-0017). One instance serves the active clip; a
    // session spans one continuous decode run and is reset() at every seek /
    // clip switch (a discontinuity breaks the algorithm's continuity). Output
    // is in TIMELINE frames, so stamp_active's timeline accounting is unchanged.
    AudioStretch stretch{name + ".stretch"};
    bool         stretch_open = false;

    // Clip whose stretch latency tail still needs draining (M1-05). Set when a
    // clip's source reaches EOS before its timeline frame budget is met: the
    // missing frames are the algorithm's output latency still buffered inside
    // the stretcher. The next advance_next() flush()es them so the clip's audio
    // is whole instead of snapping the cursor forward (an audible boundary gap).
    // -1 = nothing pending. Cleared on seek (a discontinuity discards the tail).
    int          pending_flush_ci = -1;

    // --- helpers (mirror VideoTrack) -------------------------------------------
    // timeline time (absolute) -> source time, via the clip's Speed map.
    ClockTime source_time_for(int ci, int64_t tl_ns) const {
        const auto& c = clips[ci];
        return c.placed.source_at_timeline(ClockTime(tl_ns));
    }

    // (Re)start a stretch session for clip ci and ZERO its startup latency via
    // pre-roll (ADR-0017). Called at every seek / clip switch — NOT between
    // consecutive streaming blocks (continuity is kept there).
    //
    // A phase vocoder, right after reset(), needs ~outputLatency() output frames
    // before it emits aligned content, which reads as a constant audio-behind-
    // video offset. Pre-roll removes it: we feed the source region that ENDS at
    // the seek point P (= the trimmed-away pre-in material, NOT clip output) so
    // the next process() output is aligned to P. No clip content is dropped.
    //
    // The pre-roll read seeks active_src backward to [P-L, P); the CALLER must
    // reposition it to P (a cheap demux seek) afterward before streaming. On any
    // failure / when no pre-roll is needed we fall back to a plain reset(), i.e.
    // the previous (latency-offset) behaviour — never worse than before.
    void prime_stretch(int ci) {
        if (!stretch_open) {
            stretch.open(kAudioRate, kAudioChannels);
            stretch_open = true;
        }
        const double spd = clips[ci].placed.speed_at_timeline(ClockTime(cursor_ns));
        // Pitch Follow (声音变调, M1-03): off (default) preserves pitch across
        // Speed; on makes pitch track Speed via a 12·log2(Speed)-semitone
        // transpose on the SAME AudioStretch path, so the output frame count —
        // and therefore A/V timing — is identical to the off case. Uniform Speed
        // (M1) is constant per clip, so setting it once per session here is exact.
        stretch.set_pitch_semitones(
            clips[ci].pitch_follow ? 12.0 * std::log2(spd) : 0.0);
        const int64_t L = stretch.preroll_frames(spd);  // source frames to feed
        if (L <= 0 || !active_src) {
            stretch.reset();
            return;
        }

        // Pre-roll source region [real_start, P); silence-pad the front when
        // fewer than L real frames exist before P (clip near the source start).
        const int64_t P_ns = source_time_for(ci, cursor_ns).nanoseconds();
        // Pre-roll region geometry (core/audio_block_math, host-tested).
        const AudioPrerollPlan pp = audio_preroll_plan(P_ns, L, kAudioRate);
        const int64_t real_start  = pp.real_start_ns;
        const int64_t real_frames = pp.real_frames;
        const int64_t silence_pad = pp.silence_pad;

        std::vector<float> buf(static_cast<size_t>(L) * kAudioChannels, 0.0f);

        if (real_frames > 0) {
            AudioBlock blk;
            auto rc = active_src->get_block_at(ClockTime(real_start), blk);
            if (!rc) {
                // Couldn't fetch the real pre-roll region: fall back to a plain
                // reset() (the latency-offset behaviour) rather than priming the
                // stretcher with the zero-filled buffer, which would feed audible
                // silence across the whole pre-roll span (header note / ADR-0017).
                stretch.reset();
                return;
            }
            int64_t got   = 0;
            bool    first = true;
            bool    eos   = false;
            for (;;) {
                if (!first) {
                    if (auto rc2 = active_src->advance_next(blk, eos); !rc2) break;
                }
                first = false;
                if (blk.frames > 0) {
                    const int64_t take =
                        std::min<int64_t>(blk.frames, real_frames - got);
                    if (take > 0 && !blk.silent && !blk.samples.empty()) {
                        const size_t dst0 =
                            (static_cast<size_t>(silence_pad) + got) * kAudioChannels;
                        const size_t cnt = static_cast<size_t>(take) * kAudioChannels;
                        std::copy(blk.samples.begin(), blk.samples.begin() + cnt,
                                  buf.begin() + dst0);
                    }
                    got += (take > 0 ? take : 0);
                }
                if (got >= real_frames || eos) break;
            }
        }

        // prime() runs its own reset() + outputSeek(); after it the next
        // process() output is aligned to P. The caller re-seeks active_src to P.
        stretch.prime(buf.data(), L, spd);
    }

    // Transform one SOURCE block into a TIMELINE-frame block for clip ci. A
    // silent block is scaled by 1/speed without invoking the vocoder; otherwise
    // it runs through AudioStretch at the block's instantaneous Speed (constant
    // for uniform M1; map slope for an M2 curve).
    void stretch_into(int ci, const AudioBlock& src, AudioBlock& tl) {
        const double spd = clips[ci].placed.speed_at_timeline(ClockTime(cursor_ns));
        if (src.silent || src.samples.empty()) {
            const int64_t out_frames = audio_speed_scaled_frames(src.frames, spd);
            tl.samples.clear();
            tl.frames = out_frames;
            tl.silent = true;
            tl.pts    = src.pts;
            return;
        }
        stretch.set_speed(spd);
        stretch.process(src, tl);  // tl.frames = round(src.frames / spd)
    }
    int find_clip_at(int64_t tl_ns) const {
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (clips[i].placed.contains(ClockTime(tl_ns))) return i;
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
        // Visual-only / silent clip (empty audio URI, e.g. an Image clip): no
        // audio source to open. Return null quietly — the playback path treats
        // it as a silent span — instead of logging an open failure every block.
        if (clips[ci].is_silent()) return nullptr;
        auto s = std::make_unique<AudioTrackSource>(name + ".clip" + std::to_string(ci));
        s->set_source_url(clips[ci].source_uri);
        s->set_decode_mode(decode_mode);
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
    bool stamp_active(int ci, AudioBlock& blk, AudioBlock& out, bool src_eos) {
        const auto& c = clips[ci];
        // Clip-boundary trim (core/audio_block_math, host-tested).
        const int64_t remaining =
            ns_to_frames(c.placed.timeline_end().nanoseconds() - cursor_ns);
        const AudioBlockTrim trim =
            audio_block_trim(blk.frames, remaining, src_eos);
        const int64_t n          = trim.frames;
        const bool    ended      = trim.ended;
        const bool    at_boundary = trim.at_boundary;
        // A source can legitimately deliver a silent block (clip with no audio
        // stream, or a gap) where frames > 0 but samples is empty. Copying from
        // such a block dereferences a null buffer (assign/gain memcpy from
        // begin()==nullptr). Treat it — and a muted clip (gain 0) — as silence:
        // emit an empty payload while still advancing frame count and pts.
        if (blk.silent || blk.samples.empty() || audio_gain_is_silent(c.gain)) {
            out.samples.clear();
            out.frames = n;
            out.pts    = ClockTime(cursor_ns);
            out.silent = true;
            cursor_ns += frames_to_ns(n);
            if (at_boundary) cursor_ns = c.placed.timeline_end().nanoseconds();
            return ended;
        }
        const auto first = blk.samples.begin();
        const auto last  = blk.samples.begin() + n * kAudioChannels;
        const size_t total = static_cast<size_t>(n) * kAudioChannels;
        if (!c.gain_curve.empty()) {
            // Animated Gain (ADR-0033): ramp the gain across the block from its
            // start to its end source-time so an animated envelope is smooth (no
            // zipper at block edges). The curve overrides the scalar `gain`.
            const int64_t blk_end_tl = cursor_ns + frames_to_ns(n);
            const float g0 = c.gain_curve.value_at(source_time_for(ci, cursor_ns));
            const float g1 = c.gain_curve.value_at(source_time_for(ci, blk_end_tl));
            out.samples.resize(total);
            audio_apply_gain_ramp(&*first, out.samples.data(),
                                  static_cast<size_t>(n), kAudioChannels, g0, g1);
        } else if (audio_gain_is_unity(c.gain)) {
            out.samples.assign(first, last);
        } else {
            out.samples.resize(total);
            audio_apply_gain(&*first, out.samples.data(), total, c.gain);
        }
        out.frames = n;
        out.pts    = ClockTime(cursor_ns);
        out.silent = false;
        cursor_ns += frames_to_ns(n);
        // 如果到达边界，将 cursor_ns 设置为 clip 的结束时间
        if (at_boundary) cursor_ns = c.placed.timeline_end().nanoseconds();
        return ended;
    }
};

AudioTrack::AudioTrack(std::string name)
    : impl_(std::make_unique<Impl>(std::move(name))) {}
AudioTrack::~AudioTrack() { close(); }

void AudioTrack::set_decode_mode(AudioDecodeMode mode) {
    impl_->decode_mode = mode;
}

void AudioTrack::set_clips(std::vector<TrackClip> clips) {
    impl_->clips.clear();
    impl_->clips.reserve(clips.size());
    for (auto& c : clips) {
        Impl::ClipRt rt;
        rt.id              = std::move(c.id);
        rt.source_uri      = std::move(c.source_uri);
        rt.source_in       = c.source_in;
        rt.source_out      = c.source_out;
        rt.timeline_start  = c.timeline_start;
        rt.timeline_duration = c.timeline_duration;
        rt.gain            = c.gain;
        rt.gain_curve      = std::move(c.gain_curve);  // animated Gain (ADR-0033)
        rt.speed           = c.speed;
        rt.pitch_follow    = c.pitch_follow;
        rt.still_duration = c.still_duration;   // Freeze frame (ADR-0032)
        impl_->clips.push_back(std::move(rt));
    }
    std::sort(impl_->clips.begin(), impl_->clips.end(),
              [](const Impl::ClipRt& a, const Impl::ClipRt& b) {
                  return a.timeline_start < b.timeline_start;
              });
}

Result<void> AudioTrack::reconcile(std::vector<TrackClip> clips) {
    auto& I = *impl_;

    // Not opened yet: degenerate to set_clips (no live source to keep).
    if (!I.active_src && I.active_src_ci < 0 && I.clips.empty()) {
        set_clips(std::move(clips));
        return ok();
    }
    if (clips.empty()) {
        return fail(ErrorCode::InvalidArgument, "AudioTrack::reconcile: no clips");
    }

    // Identity + source the live active source currently serves; re-adopt it by
    // id after the swap. active_src may legitimately be null (a gap landing).
    const bool        had_active = (I.active_src_ci >= 0 && I.active_src &&
                             I.active_src_ci < (int)I.clips.size());
    const std::string active_id  = had_active ? I.clips[I.active_src_ci].id : "";
    const std::string active_uri = had_active ? I.clips[I.active_src_ci].source_uri : "";

    // Drop the prefetched neighbour: it is re-armed lazily by the post-reconcile
    // get_block_at; only the visible active source must survive for seamlessness.
    if (I.next_src) { I.next_src.reset(); }
    I.next_ci = -1;

    // Build the fresh clip set (mirrors set_clips: copy fields, sort by start).
    std::vector<Impl::ClipRt> next;
    next.reserve(clips.size());
    for (auto& c : clips) {
        Impl::ClipRt rt;
        rt.id             = c.id;
        rt.source_uri     = c.source_uri;
        rt.source_in      = c.source_in;
        rt.source_out     = c.source_out;
        rt.timeline_start = c.timeline_start;
        rt.timeline_duration = c.timeline_duration;
        rt.gain           = c.gain;
        rt.gain_curve     = c.gain_curve;
        rt.speed          = c.speed;
        rt.pitch_follow   = c.pitch_follow;
        rt.still_duration = c.still_duration;
        next.push_back(std::move(rt));
    }
    std::sort(next.begin(), next.end(),
              [](const Impl::ClipRt& a, const Impl::ClipRt& b) {
                  return a.timeline_start < b.timeline_start;
              });

    // Re-adopt the active source by identity in the NEW ordering, and resolve
    // each clip's placement (mirror open()).
    int new_active_ci = -1;
    for (int i = 0; i < (int)next.size(); ++i) {
        if (had_active && next[i].id == active_id) new_active_ci = i;
    }
    if (had_active && new_active_ci < 0) {
        // Active audio clip deleted (ripple-delete under the playhead). Mirror
        // VideoTrack::reconcile: drop only this source and let the post-reconcile
        // get_block_at re-activate the clip now at the landing playhead. Every
        // other decoder stays in-place; audio re-anchors on the landing seek
        // anyway, so the brief re-decode is the same one a normal seek incurs.
        AVF_INFO(TAG, "[%s] reconcile: active clip deleted; dropping source, "
                      "landing seek will re-activate", I.name.c_str());
        I.active_src.reset();
        I.active_src_ci = -1;
        // new_active_ci stays -1: committed below as "no active source".
    } else if (had_active) {
        if (next[new_active_ci].source_uri != active_uri) {
            return fail(ErrorCode::InvalidState,
                        "AudioTrack::reconcile: active clip source changed");
        }
        if (!next[new_active_ci].is_still() &&
            !next[new_active_ci].source_out.is_valid()) {
            next[new_active_ci].source_out = I.active_src->duration();
        }
    }
    for (auto& c : next) {
        if (c.is_still()) {
            const ClockTime still = c.timeline_duration.is_valid()
                                                    ? c.timeline_duration
                                                    : c.still_duration;
            c.placed = PlacedClipMap::freeze(c.source_in, still,
                                c.timeline_start);
            continue;
        }
        if (!c.source_out.is_valid()) {
            return fail(ErrorCode::InvalidArgument,
                        "AudioTrack::reconcile: clip missing source_out");
        }
        c.placed = PlacedClipMap(c.source_in, c.source_out, c.speed,
                                 c.timeline_start, c.timeline_duration);
    }

    // Commit the new clip set, keeping the live active source bound to its new
    // index. active_ci is left to the post-reconcile get_block_at, which
    // re-derives it from the landing time; the stretch session is discontinuous
    // across the swap so reset it (the landing re-primes via prime_stretch).
    I.clips          = std::move(next);
    I.active_src_ci  = new_active_ci;   // -1 when there was no active source
    I.active_ci      = -1;             // re-derived by the upcoming get_block_at
    I.pending_flush_ci = -1;
    I.stretch.reset();

    AVF_INFO(TAG, "[%s] reconcile: %zu clip(s) re-parameterised in place "
                  "(active_ci=%d, decoders kept)",
             I.name.c_str(), I.clips.size(), new_active_ci);
    return ok();
}

Result<void> AudioTrack::open() {
    if (impl_->clips.empty()) return fail(ErrorCode::InvalidState, "AudioTrack: no clips");
    // Open the first clip to resolve a missing source_out (single non-Freeze
    // clip "to end" case). A Freeze (ADR-0032) ignores source_out and decodes no
    // audio, so don't open a source for it.
    if (!impl_->clips[0].is_silent()) {
        if (auto rc = impl_->activate(0); !rc) return rc;
        if (!impl_->clips[0].source_out.is_valid()) {
            impl_->clips[0].source_out = impl_->active_src->duration();
        }
    }
    for (auto& c : impl_->clips) {
        if (c.is_still()) {
            // Silent span: the constant freeze map gives the right timeline_end
            // (still_duration) for gap sizing; no source is decoded.
            const ClockTime still = c.timeline_duration.is_valid()
                        ? c.timeline_duration
                        : c.still_duration;
            c.placed = PlacedClipMap::freeze(c.source_in, still,
                                c.timeline_start);
            continue;
        }
        if (!c.source_out.is_valid()) {
            return fail(ErrorCode::InvalidArgument,
                        "AudioTrack: clip missing source_out (required for multi-clip)");
        }
        c.placed = PlacedClipMap(c.source_in, c.source_out, c.speed,
            c.timeline_start, c.timeline_duration);
    }
    // Clip layout (one line per clip, at open() only): authored Speed vs the
    // effective source-span/timeline-span ratio — a cross-check that the Speed
    // map is actually applied (ratio should ≈ speed).
    for (int i = 0; i < (int)impl_->clips.size(); ++i) {
        const auto& c = impl_->clips[i];
        if (c.is_still()) {
            AVF_INFO(TAG, "[%s] clip %d layout: FREEZE (silent) tl=[%lld,%lld]ms",
                     impl_->name.c_str(), i,
                     (long long)(c.timeline_start.nanoseconds() / 1'000'000),
                     (long long)(c.placed.timeline_end().nanoseconds() / 1'000'000));
            continue;
        }
        const int64_t src_ms = (c.source_out.nanoseconds() - c.source_in.nanoseconds()) / 1'000'000;
        const int64_t tl0_ms = c.timeline_start.nanoseconds() / 1'000'000;
        const int64_t tl1_ms = c.placed.timeline_end().nanoseconds() / 1'000'000;
        const int64_t tl_ms  = tl1_ms - tl0_ms;
        AVF_INFO(TAG,
                 "[%s] clip %d layout: speed=%.3f src=[%lld,%lld]ms (%lldms) "
                 "tl=[%lld,%lld]ms (%lldms) ratio=%.3f",
                 impl_->name.c_str(), i, c.speed,
                 (long long)(c.source_in.nanoseconds() / 1'000'000),
                 (long long)(c.source_out.nanoseconds() / 1'000'000),
                 (long long)src_ms, (long long)tl0_ms, (long long)tl1_ms, (long long)tl_ms,
                 tl_ms > 0 ? (double)src_ms / (double)tl_ms : 0.0);
    }
    impl_->cursor_ns = impl_->clips[0].timeline_start.nanoseconds();
    impl_->active_ci = -1;  // not yet streaming; first advance_next jumps in
    impl_->pending_flush_ci = -1;
    return ok();
}

void AudioTrack::close() {
    impl_->active_src.reset();
    impl_->next_src.reset();
    impl_->active_ci = impl_->active_src_ci = impl_->next_ci = -1;
    impl_->pending_flush_ci = -1;
}

Result<void> AudioTrack::get_block_at(ClockTime timeline_time, AudioBlock& out) {
    auto& I = *impl_;
    I.cursor_ns = timeline_time.is_valid() ? timeline_time.nanoseconds() : 0;
    // A seek is a discontinuity: any pending boundary tail belongs to the old
    // position and must not bleed into the new one (M1-05).
    I.pending_flush_ci = -1;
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
        I.active_ci = -1;
        I.emit_silence(out, frames);
        return ok();
    }
    if (I.clips[ci].is_silent()) {
        // Freeze (ADR-0032) or a visual-only Image clip (empty audio URI): silent
        // across its span. Treat like a gap — emit silence up to the clip's end,
        // decoding no audio. Leave active_ci=-1 so the next advance_next
        // re-resolves (and keeps emitting silence).
        const int64_t end = I.clips[ci].placed.timeline_end().nanoseconds();
        int64_t frames = std::min<int64_t>(kAudioBlockFrames,
                                           ns_to_frames(end - I.cursor_ns));
        if (frames <= 0) frames = kAudioBlockFrames;
        I.active_ci = -1;
        I.emit_silence(out, frames);
        return ok();
    }
    if (auto rc = I.activate(ci); !rc) return rc;
    I.active_ci = ci;
    // Seek/re-anchor: prime the stretch with pre-roll (moves active_src back to
    // [P-L, P)), THEN reposition to P and stream — first output aligns to P.
    I.prime_stretch(ci);
    AudioBlock blk;
    if (auto rc = I.active_src->get_block_at(I.source_time_for(ci, I.cursor_ns), blk); !rc)
        return rc;
    AudioBlock tblk;
    I.stretch_into(ci, blk, tblk);
    (void)I.stamp_active(ci, tblk, out, /*src_eos=*/false);
    return ok();
}

Result<void> AudioTrack::advance_next(AudioBlock& out, bool& reached_eos) {
    auto& I = *impl_;
    reached_eos = false;

    // 循环读取下一帧，直到到达 EOS 或达到最大循环次数。每个 clip 边界最多额外
    // 引入一次 flush 的 continue（M1-05），故上限放宽到 2·clips + 2。
    for (int guard = 0; guard <= 2 * (int)I.clips.size() + 2; ++guard) {
        // A clip's source ended short of its frame budget: drain the stretch
        // latency tail so the clip's audio is whole, then pad the cursor to the
        // exact budget before moving on (M1-05). One flush() yields the whole
        // tail; trim it to the remaining budget. Done BEFORE any activate/prime
        // (which would reset the stretcher and lose the tail).
        if (I.pending_flush_ci >= 0) {
            const int fc = I.pending_flush_ci;
            I.pending_flush_ci = -1;
            const int64_t end_ns = I.clips[fc].placed.timeline_end().nanoseconds();
            AudioBlock tail;
            I.stretch.flush(tail);
            if (tail.frames > 0) {
                I.stamp_active(fc, tail, out, /*src_eos=*/true);
            } else {
                out = AudioBlock{};
            }
            const int64_t pad_frames = ns_to_frames(end_ns - I.cursor_ns);
            if (pad_frames > 0) {
                if (out.frames == 0 || out.silent || out.samples.empty()) {
                    out.samples.clear();
                    out.silent = true;
                    if (out.frames == 0) out.pts = ClockTime(I.cursor_ns);
                    out.frames += pad_frames;
                } else {
                    out.samples.resize(
                        static_cast<size_t>(out.frames + pad_frames) * kAudioChannels,
                        0.0f);
                    out.frames += pad_frames;
                }
            }
            I.cursor_ns = end_ns;  // pad to the exact frame budget
            I.active_ci = -1;
            if (out.frames > 0) return ok();
            continue;
        }
        // 活跃的音频块，继续读取下一帧
        if (I.active_ci >= 0) {
            if (I.cursor_ns >= I.clips[I.active_ci].placed.timeline_end().nanoseconds()) {
                I.active_ci = -1;  // out-point reached exactly; fall through
            } else {
                AudioBlock blk;
                bool src_eos = false;
                if (auto rc = I.active_src->advance_next(blk, src_eos); !rc) return rc;
                if (blk.frames > 0) {
                    AudioBlock tblk;  // continuous streaming: keep stretch session
                    I.stretch_into(I.active_ci, blk, tblk);
                    const bool ended = I.stamp_active(I.active_ci, tblk, out, src_eos);
                    if (!ended) return ok();
                    // Emitted the clip's tail. If the source ended before the
                    // frame budget was met (cursor short of timeline_end), the
                    // shortfall is the stretch latency tail — drain it next call
                    // (M1-05). A budget met by streaming snaps the cursor to
                    // timeline_end, so the buffered tail is beyond this clip and
                    // is discarded.
                    const int ended_ci = I.active_ci;
                    I.active_ci = -1;
                    const int64_t end_ns =
                        I.clips[ended_ci].placed.timeline_end().nanoseconds();
                    const bool short_budget = I.cursor_ns < end_ns;
                    if (short_budget) I.pending_flush_ci = ended_ci;
                    if (out.frames > 0) return ok();
                    continue;
                }
                // No frames + EOS: clip produced nothing more. Its budget is
                // unmet, so the latency tail is still buffered — drain it next
                // call (M1-05) rather than snapping the cursor (a boundary gap).
                I.pending_flush_ci = I.active_ci;
                I.active_ci = -1;
            }
        }

        // Not streaming: decide what is at the cursor — a clip, a gap, or end.
        const int ci = I.find_clip_at(I.cursor_ns);
        if (ci >= 0 && I.clips[ci].is_silent()) {
            // Freeze (ADR-0032) or visual-only Image clip (empty audio URI):
            // silent span. Emit silence up to its end without decoding; the
            // cursor walks the span block by block until the next clip.
            const int64_t end = I.clips[ci].placed.timeline_end().nanoseconds();
            int64_t frames = std::min<int64_t>(kAudioBlockFrames,
                                               ns_to_frames(end - I.cursor_ns));
            if (frames <= 0) frames = 1;  // guard; never stall the cursor
            I.active_ci = -1;
            I.emit_silence(out, frames);
            return ok();
        }
        if (ci >= 0) {
            if (auto rc = I.activate(ci); !rc) return rc;
            I.active_ci = ci;
            // Entered a new clip: prime the stretch with pre-roll (moves
            // active_src back to [P-L, P)), THEN reposition to P and stream.
            I.prime_stretch(ci);
            AudioBlock blk;
            if (auto rc = I.active_src->get_block_at(I.source_time_for(ci, I.cursor_ns),
                                                     blk); !rc)
                return rc;
            AudioBlock tblk;
            I.stretch_into(ci, blk, tblk);
            (void)I.stamp_active(ci, tblk, out, /*src_eos=*/false);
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
        if (c.placed.timeline_end() > d) d = c.placed.timeline_end();
    }
    return impl_->clips.empty() ? kClockTimeNone : d;
}

size_t AudioTrack::clip_count() const noexcept { return impl_->clips.size(); }

PlacedClipMap AudioTrack::clip_placement(size_t i) const {
    if (impl_->clips.empty()) return PlacedClipMap{};
    if (i >= impl_->clips.size()) i = impl_->clips.size() - 1;
    return impl_->clips[i].placed;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
