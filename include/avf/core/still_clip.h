// Still-clip predicates — the tiny, load-bearing classification of a placed clip
// that both the audio and video tracks key off, kept in one host-testable place
// so the rule can't drift between them.
//
// A "still span" is a clip whose timeline duration is STORED, not derived from a
// source (ADR-0032 Freeze, ADR-0036 Text Clip, ADR-0040 Image Clip): it carries
// a positive still_duration. On the AUDIO side a clip is silent when it is a
// still OR when it simply has no audio source to open (a visual-only Image Clip).
#pragma once

#include "avf/core/clock_time.h"

namespace avf {

// True iff `still_duration` marks a stored-duration still clip (valid and > 0).
[[nodiscard]] inline bool still_span_is_valid(ClockTime still_duration) noexcept {
    return still_duration.is_valid() && still_duration.nanoseconds() > 0;
}

// True iff a clip emits silence on the audio track: a still (Freeze / Text —
// stored duration, no audio) OR a clip with no audio source to open (empty
// source_uri, e.g. an Image Clip). Such clips keep a normal placement for gap
// timing but never open an AudioTrackSource — the track emits silence across
// their span instead of failing to open a non-existent audio source.
[[nodiscard]] inline bool audio_clip_is_silent(ClockTime still_duration,
                                               bool has_audio_source) noexcept {
    return still_span_is_valid(still_duration) || !has_audio_source;
}

}  // namespace avf
