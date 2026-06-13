#include "avf/platforms/android/video_track.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <atomic>
#include <thread>
#include <utility>

#include "avf/core/logger.h"
#include "avf/platforms/android/scrub_cache.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::VideoTrack";
const ClockTime    kOneTick{1};  // 1 ns, to land "just inside" a clip's end

// Scrub Cache GPU fill knobs (ADR-0014). One proxy roughly every 100ms of
// source time, downscaled to a 960px long edge.
constexpr int64_t kFillSampleIntervalNs = 100'000'000LL;
constexpr int32_t kFillProxyMaxDim      = 960;
}  // namespace

struct VideoTrack::Impl {
    explicit Impl(std::string n) : name(std::move(n)) {}

    struct ClipRt {
        std::string source_uri;
        ClockTime   source_in{0};
        ClockTime   source_out{kClockTimeNone};
        ClockTime   timeline_start{0};
        ClockTime   timeline_end{0};  // timeline_start + (source_out - source_in)
    };

    std::string          name;
    void*                egl_display = nullptr;
    void*                egl_share   = nullptr;
    void*                egl_config  = nullptr;
    std::vector<ClipRt>  clips;
    bool                 opened = false;

    // Persistent Scrub Cache (ADR-0013): owned here, NOT by the churning
    // sources, so background-filled proxies for far clips survive until the
    // playhead reaches them. Started in open() when EGL handles are present.
    std::unique_ptr<ScrubCache> scrub;

    // Background GPU fill (ADR-0014): a dedicated decode source per clip sweeps
    // forward and registers downscaled proxies into `scrub`. Replaces the Kotlin
    // MediaMetadataRetriever filler. Started in open(), stopped in close().
    std::thread       fill_thread;
    std::atomic<bool> fill_stop{false};

    void start_fill() {
        if (!scrub || clips.empty()) return;
        if (fill_thread.joinable()) return;   // already sweeping (defensive)
        fill_stop = false;
        fill_thread = std::thread([this] { fill_loop(); });
    }

    void stop_fill() {
        fill_stop = true;
        if (fill_thread.joinable()) fill_thread.join();
    }

    // Sweep every clip forward with its own decode source, downscaling each
    // sampled frame into a proxy on the GPU. No per-frame seek, no CPU readback.
    void fill_loop() {
        for (int ci = 0; ci < (int)clips.size() && !fill_stop; ++ci) {
            if (!scrub) break;
            const ClipRt& c = clips[ci];
            const int64_t in_ns  = c.source_in.nanoseconds();
            const int64_t out_ns = c.source_out.is_valid()
                                       ? c.source_out.nanoseconds()
                                       : INT64_MAX;

            auto src = std::make_unique<VideoTrackSource>(
                name + ".fill" + std::to_string(ci));
            src->set_source_url(c.source_uri);
            src->set_shared_egl_context(egl_display, egl_share, egl_config);
            if (auto rc = src->open(); !rc) {
                AVF_WARN(TAG, "[%s] fill: clip %d open failed: %s", name.c_str(),
                         ci, rc.error().message().c_str());
                continue;   // best-effort: scrub still works for visited regions
            }

            int64_t next_sample = in_ns;

            // Trimmed clip (source_in > 0): jump near the in-point so we don't
            // decode the discarded head; the following advance_next resumes
            // streaming from there without a re-seek.
            if (in_ns > 0) {
                CachedFrame jf;
                if (auto rc = src->get_frame_at(c.source_in, jf);
                    rc && jf.texture_lease) {
                    const int64_t pts = jf.pts.nanoseconds();
                    if (pts < out_ns) {
                        scrub->enqueue_proxy_texture(ci, pts, jf.texture_lease,
                                                     jf.width, jf.height,
                                                     kFillProxyMaxDim);
                        next_sample = pts + kFillSampleIntervalNs;
                    }
                }
            }

            while (!fill_stop) {
                CachedFrame f;
                bool eos = false;
                auto rc = src->advance_next(f, eos);
                if (!rc || eos) break;
                const int64_t pts = f.pts.nanoseconds();
                if (pts >= out_ns) break;          // past this clip's trim
                if (pts < in_ns) continue;         // before the in-point
                if (pts + 1 < next_sample) continue;  // not yet a sample point
                if (!f.texture_lease) continue;
                scrub->enqueue_proxy_texture(ci, pts, f.texture_lease, f.width,
                                             f.height, kFillProxyMaxDim);
                next_sample = pts + kFillSampleIntervalNs;
            }

            // Drain pending downscales BEFORE closing this source: GlFrameCache
            // teardown deletes its textures unconditionally, so a still-pending
            // downscale must finish sampling them first (ADR-0014).
            if (scrub) scrub->flush();
            src->close();
            src.reset();
        }
        AVF_INFO(TAG, "[%s] fill: sweep done (%zu proxies resident)",
                 name.c_str(), scrub ? scrub->count() : 0);
    }

    // Bounded activation: the streaming clip (active) + a prefetched neighbour.
    std::unique_ptr<VideoTrackSource> active_src;
    std::unique_ptr<VideoTrackSource> next_src;
    int       active_ci = -1;   // clip index of active_src (-1: none / in a gap)
    int       next_ci   = -1;   // clip index of next_src   (-1: none)
    int       gap_next_ci = -1; // deferred: after a gap, the clip to resume at
    ClockTime cursor_tl{0};     // timeline pts of the last returned frame

    // --- helpers -----------------------------------------------------------
    ClockTime remap_to_timeline(ClockTime src_pts, int ci) const {
        const auto& c = clips[ci];
        return c.timeline_start + (src_pts - c.source_in);
    }
    ClockTime source_time_for(int ci, ClockTime tl) const {
        const auto& c = clips[ci];
        return c.source_in + (tl - c.timeline_start);
    }
    int find_clip_at(ClockTime tl) const {
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (tl >= clips[i].timeline_start && tl < clips[i].timeline_end) return i;
        }
        return -1;
    }
    int next_clip_after(ClockTime tl) const {  // first clip starting strictly after tl
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (clips[i].timeline_start > tl) return i;
        }
        return -1;
    }

    std::unique_ptr<VideoTrackSource> make_source(int ci) {
        auto s = std::make_unique<VideoTrackSource>(name + ".clip" + std::to_string(ci));
        s->set_source_url(clips[ci].source_uri);
        s->set_shared_egl_context(egl_display, egl_share, egl_config);
        if (auto rc = s->open(); !rc) {
            AVF_ERROR(TAG, "[%s] open clip %d (%s) failed: %s", name.c_str(), ci,
                      clips[ci].source_uri.c_str(), rc.error().message().c_str());
            return nullptr;
        }
        return s;
    }

    // Make active_src serve clip `ci`, reusing the prefetched next_src if it
    // matches, then prefetch ci+1. Keeps at most two VideoTrackSources open.
    Result<void> activate(int ci) {
        if (active_ci == ci && active_src) { prefetch(ci + 1); return ok(); }
        if (next_ci == ci && next_src) {
            active_src = std::move(next_src);
            next_ci = -1;
        } else {
            auto s = make_source(ci);
            if (!s) return fail(ErrorCode::IoFailed, "VideoTrack: clip open failed");
            active_src = std::move(s);
        }
        active_ci = ci;
        prefetch(ci + 1);
        return ok();
    }

    void prefetch(int ci) {
        if (ci < 0 || ci >= (int)clips.size()) { next_src.reset(); next_ci = -1; return; }
        if (next_ci == ci && next_src) return;
        auto s = make_source(ci);  // best-effort; a failed prefetch retries on activate
        next_src = std::move(s);
        next_ci  = next_src ? ci : -1;
    }

    void fill_from(CachedFrame& out, const CachedFrame& f, int ci) {
        out.texture       = f.texture;
        out.width         = f.width;
        out.height        = f.height;
        out.pts           = remap_to_timeline(f.pts, ci);
        out.black         = false;
        out.texture_lease = f.texture_lease;
    }
    static void fill_black(CachedFrame& out, ClockTime pts) {
        out.texture = 0; out.width = 0; out.height = 0; out.pts = pts; out.black = true;
        out.texture_lease.reset();
    }

    // Activate clip `ci` and return its first frame (at source_in), stamped at
    // the clip's timeline_start.
    Result<void> first_frame(int ci, CachedFrame& out) {
        if (auto rc = activate(ci); !rc) return rc;
        CachedFrame f;
        if (auto rc = active_src->get_frame_at(clips[ci].source_in, f); !rc) return rc;
        fill_from(out, f, ci);
        cursor_tl   = out.pts;
        gap_next_ci = -1;
        return ok();
    }
};

VideoTrack::VideoTrack(std::string name) : impl_(std::make_unique<Impl>(std::move(name))) {}
VideoTrack::~VideoTrack() { close(); }

void VideoTrack::set_clips(std::vector<TrackClip> clips) {
    impl_->clips.clear();
    impl_->clips.reserve(clips.size());
    for (auto& c : clips) {
        Impl::ClipRt rt;
        rt.source_uri     = std::move(c.source_uri);
        rt.source_in      = c.source_in;
        rt.source_out     = c.source_out;
        rt.timeline_start = c.timeline_start;
        impl_->clips.push_back(std::move(rt));
    }
    std::sort(impl_->clips.begin(), impl_->clips.end(),
              [](const Impl::ClipRt& a, const Impl::ClipRt& b) {
                  return a.timeline_start < b.timeline_start;
              });
}

void VideoTrack::set_shared_egl_context(void* display, void* share_context,
                                   void* config) noexcept {
    impl_->egl_display = display;
    impl_->egl_share   = share_context;
    impl_->egl_config  = config;
}

Result<void> VideoTrack::open() {
    // Idempotent: the track is opened once by Compositor::open() (to validate
    // and resolve timeline extents) and again by the pump's loop after the same
    // track object is moved into the pump. The second call must NOT re-run setup
    // — re-creating the Scrub Cache would churn its context/thread, and (since
    // ADR-0014) re-entering start_fill() would move-assign over an already
    // running fill thread, which std::terminate()s.
    if (impl_->opened) return ok();
    if (impl_->clips.empty()) return fail(ErrorCode::InvalidState, "VideoTrack: no clips");

    // Open the first clip as the active source (also resolves a missing
    // source_out for the single-clip case from the source duration).
    if (auto rc = impl_->activate(0); !rc) return rc;
    if (!impl_->clips[0].source_out.is_valid()) {
        impl_->clips[0].source_out = impl_->active_src->duration();
    }
    // Resolve timeline extents. Every multi-clip clip must carry a source_out
    // (Editor::prepare validates this); a single clip got it resolved above.
    for (auto& c : impl_->clips) {
        if (!c.source_out.is_valid()) {
            return fail(ErrorCode::InvalidArgument,
                        "VideoTrack: clip missing source_out (required for multi-clip)");
        }
        c.timeline_end = c.timeline_start + (c.source_out - c.source_in);
    }
    impl_->cursor_tl   = impl_->clips[0].timeline_start;
    impl_->active_ci   = 0;
    impl_->gap_next_ci = -1;

    // Bring up the persistent Scrub Cache. An enhancement, not a prerequisite:
    // if its context fails (or no EGL handles), preview still works without
    // proxies, so log and continue.
    if (impl_->egl_display && impl_->egl_share) {
        impl_->scrub = std::make_unique<ScrubCache>();
        if (!impl_->scrub->start(impl_->egl_display, impl_->egl_share,
                                 impl_->egl_config)) {
            AVF_WARN(TAG, "[%s] scrub cache unavailable (context init failed)",
                     impl_->name.c_str());
            impl_->scrub.reset();
        } else {
            // Kick off the background GPU fill sweep (ADR-0014).
            impl_->start_fill();
        }
    }
    impl_->opened = true;
    return ok();
}

void VideoTrack::close() {
    // Stop the background fill sweep first: it drives its own decode sources and
    // feeds the scrub cache, so it must be quiesced before either is torn down.
    impl_->stop_fill();
    // Stop the cache (joins its upload thread + tears down its context),
    // independent of the decode sources.
    impl_->scrub.reset();
    if (impl_->active_src) impl_->active_src->close();
    if (impl_->next_src)   impl_->next_src->close();
    impl_->active_src.reset();
    impl_->next_src.reset();
    impl_->active_ci = impl_->next_ci = impl_->gap_next_ci = -1;
    impl_->opened = false;
}

Result<void> VideoTrack::get_frame_at(ClockTime timeline_time, CachedFrame& out) {
    auto& I = *impl_;
    const int ci = I.find_clip_at(timeline_time);
    if (ci < 0) {
        // Gap (or before the first / after the last clip): render black, and
        // arm the next clip so a following play() resumes there.
        Impl::fill_black(out, timeline_time);
        I.cursor_tl   = timeline_time;
        I.active_ci   = -1;
        I.gap_next_ci = I.next_clip_after(timeline_time);
        return ok();
    }
    if (auto rc = I.activate(ci); !rc) return rc;
    CachedFrame f;
    if (auto rc = I.active_src->get_frame_at(I.source_time_for(ci, timeline_time), f); !rc)
        return rc;
    I.fill_from(out, f, ci);
    I.cursor_tl   = out.pts;
    I.active_ci   = ci;
    I.gap_next_ci = -1;
    return ok();
}

Result<void> VideoTrack::advance_next(CachedFrame& out, bool& reached_eos) {
    auto& I = *impl_;
    reached_eos = false;

    // A deferred gap: the black was already shown; resume at the next clip
    // (the worker holds black until this frame's timeline pts is due).
    if (I.gap_next_ci >= 0) {
        const int n = I.gap_next_ci;
        I.gap_next_ci = -1;
        return I.first_frame(n, out);
    }

    // Streaming within the active clip.
    if (I.active_ci >= 0) {
        CachedFrame f;
        bool src_eos = false;
        if (auto rc = I.active_src->advance_next(f, src_eos); !rc) return rc;
        const auto& c = I.clips[I.active_ci];
        const bool past = c.source_out.is_valid() && f.pts >= c.source_out;
        if (!src_eos && !past) {
            I.fill_from(out, f, I.active_ci);
            I.cursor_tl = out.pts;
            return ok();
        }
        // Active clip ended: advance to the next clip or a gap.
        const ClockTime end_tl = c.timeline_end;
        const int n = I.active_ci + 1;
        I.active_ci = -1;
        I.cursor_tl = end_tl;
        if (n >= (int)I.clips.size()) { reached_eos = true; return ok(); }
        if (I.clips[n].timeline_start > end_tl) {
            // Gap: present black now, resume the next clip on the following call.
            I.gap_next_ci = n;
            Impl::fill_black(out, end_tl);
            return ok();
        }
        return I.first_frame(n, out);  // contiguous
    }

    // Not streaming and no deferred gap (fresh open, or after a seek that left
    // the cursor outside any clip): jump to the clip covering the cursor, else
    // the next clip after it.
    const int c = I.find_clip_at(I.cursor_tl);
    if (c >= 0) {
        if (auto rc = I.activate(c); !rc) return rc;
        CachedFrame f;
        if (auto rc = I.active_src->get_frame_at(I.source_time_for(c, I.cursor_tl), f); !rc)
            return rc;
        I.fill_from(out, f, c);
        I.cursor_tl = out.pts;
        I.active_ci = c;
        return ok();
    }
    const int n = I.next_clip_after(I.cursor_tl);
    if (n < 0) { reached_eos = true; return ok(); }
    return I.first_frame(n, out);
}

Result<void> VideoTrack::step_forward(CachedFrame& out, bool& reached_eos) {
    // Forward neighbour == the next frame in presentation order (VideoTrackSource
    // contract); identical to advance_next, including clip crossing and gaps.
    return advance_next(out, reached_eos);
}

Result<void> VideoTrack::step_backward(CachedFrame& out) {
    auto& I = *impl_;

    // Within the active clip: step back one decoded frame, as long as it stays
    // inside the clip's source trim [source_in, source_out).
    if (I.active_ci >= 0) {
        CachedFrame f;
        if (auto rc = I.active_src->step_backward(f); !rc) return rc;
        if (f.pts >= I.clips[I.active_ci].source_in) {
            I.fill_from(out, f, I.active_ci);
            I.cursor_tl = out.pts;
            return ok();
        }
        // Fell before the clip's in-point → cross to the previous clip.
    }

    // Determine the previous clip to cross into.
    int prev = -1;
    if (I.active_ci > 0) {
        prev = I.active_ci - 1;
    } else if (I.active_ci < 0) {
        for (int i = 0; i < (int)I.clips.size(); ++i) {
            if (I.clips[i].timeline_start <= I.cursor_tl) prev = i;
        }
        // Don't pick a clip that actually covers the cursor (that would be active).
        if (prev >= 0 && I.cursor_tl < I.clips[prev].timeline_end) prev = prev - 1;
    }
    if (prev < 0) {
        // At the very start: clamp to the first clip's first frame.
        return I.first_frame(0, out);
    }
    // Land on the previous clip's LAST frame (steps directly across any gap).
    if (auto rc = I.activate(prev); !rc) return rc;
    const ClockTime last_src =
        I.clips[prev].source_out.is_valid() ? I.clips[prev].source_out - kOneTick
                                            : I.clips[prev].source_in;
    CachedFrame f;
    if (auto rc = I.active_src->get_frame_at(last_src, f); !rc) return rc;
    I.fill_from(out, f, prev);
    I.cursor_tl   = out.pts;
    I.active_ci   = prev;
    I.gap_next_ci = -1;
    return ok();
}

ClockTime VideoTrack::duration() const noexcept {
    ClockTime d{0};
    for (const auto& c : impl_->clips) {
        if (c.timeline_end > d) d = c.timeline_end;
    }
    return impl_->clips.empty() ? kClockTimeNone : d;
}

void VideoTrack::enqueue_scrub_proxy(int clip_index, ClockTime source_time,
                                     const uint8_t* rgba, int32_t width,
                                     int32_t height) {
    if (!impl_->scrub || !source_time.is_valid()) return;
    if (clip_index < 0 || clip_index >= (int)impl_->clips.size()) return;
    impl_->scrub->enqueue_proxy(clip_index, source_time.nanoseconds(), rgba,
                                width, height);
}

bool VideoTrack::scrub_sample(ClockTime timeline_time, bool prefer_after,
                              CachedFrame& out) const {
    auto& I = *impl_;
    if (!I.scrub) return false;
    const int ci = I.find_clip_at(timeline_time);
    if (ci < 0) return false;  // gap: no proxy
    const ClockTime src = I.source_time_for(ci, timeline_time);
    CachedFrame f;
    if (!I.scrub->lookup_directional(ci, src.nanoseconds(), prefer_after, f))
        return false;
    // Stamp back into timeline-time at the proxy's own source-pts (same
    // convention as get_frame_at / fill_from).
    I.fill_from(out, f, ci);
    return true;
}

std::size_t VideoTrack::scrub_proxy_count() const {
    return impl_->scrub ? impl_->scrub->count() : 0;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
