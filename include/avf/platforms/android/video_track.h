// VideoTrack — sequences multiple non-overlapping clips on ONE video track and
// serves the by-time pull tree in TIMELINE time (ADR-0003/0008, issue 0012).
//
// Given a timeline-time T it selects the clip covering T, maps T to that clip's
// source-time (source_in + (T - timeline_start)), pulls that clip's VideoTrackSource
// and returns the frame stamped back in TIMELINE time. Positions that fall
// between clips (gaps) return a black marker (CachedFrame::black). To cross clip
// boundaries without a stall it keeps the next clip's VideoTrackSource prefetched,
// so at most TWO VideoTrackSources (hence ~2 hardware decoders) are open at once.
//
// Same threading contract as VideoTrackSource: the pull methods BLOCK and must
// run on a timeline worker thread, never the UI thread.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/track_clip.h"
#include "avf/platforms/android/video_track_source.h"

namespace avf {
namespace android {

class VideoTrack {
public:
    explicit VideoTrack(std::string name);
    ~VideoTrack();

    VideoTrack(const VideoTrack&)            = delete;
    VideoTrack& operator=(const VideoTrack&) = delete;

    // Configuration (call before open()). Clips may be passed in any order;
    // open() sorts them by timeline_start. Caller is responsible for validating
    // non-overlap / source_out presence (Editor::prepare does this).
    void set_clips(std::vector<TrackClip> clips);
    void set_shared_egl_context(void* display, void* share_context,
                                void* config) noexcept;

    Result<void> open();
    void         close();

    // By-time pull tree, all in TIMELINE time (ADR-0003). See VideoTrackSource for
    // the per-clip semantics; here a gap yields out.black = true at `pts`.
    Result<void> get_frame_at(ClockTime timeline_time, CachedFrame& out);
    Result<void> advance_next(CachedFrame& out, bool& reached_eos);
    Result<void> step_forward(CachedFrame& out, bool& reached_eos);
    Result<void> step_backward(CachedFrame& out);

    // Total timeline length: the largest clip timeline-end.
    [[nodiscard]] ClockTime duration() const noexcept;

    // --- Scrub Cache (ADR-0013, issue 0025) --------------------------------
    // The track owns a persistent Scrub Cache (one GL context + upload thread in
    // the shared EGL group) that survives the active/next VideoTrackSource churn,
    // so the background worker can pre-fill clips the playhead hasn't reached.
    //
    // enqueue_scrub_proxy copies one RGBA8888 proxy for (clip_index, source_time)
    // — called by the platform fill worker via JNI. `clip_index` indexes the
    // track's timeline-sorted clip list (the same order set_clips resolves).
    //
    // scrub_sample maps a TIMELINE time to its clip + source-time and returns the
    // nearest resident proxy at/before it, stamped back into timeline-time (the
    // same convention as get_frame_at). Returns false in a gap or on a miss. NOT
    // yet wired into the render path (Slice 1).
    //
    // scrub_proxy_count reports total resident proxies (fill progress / tests).
    void enqueue_scrub_proxy(int clip_index, ClockTime source_time,
                             const uint8_t* rgba, int32_t width, int32_t height);
    bool scrub_sample(ClockTime timeline_time, bool prefer_after,
                      CachedFrame& out) const;
    [[nodiscard]] std::size_t scrub_proxy_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
