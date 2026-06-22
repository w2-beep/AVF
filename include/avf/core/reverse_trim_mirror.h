// Reverse trim mirror — the pure prepare()-time transform behind Reverse (倒放,
// ADR-0031). A reversed clip is realised by materialising a reversed rendition R
// of the WHOLE source (same duration D) and playing it FORWARD like any other
// clip. The only clip-level math that needs is mirroring the trim: source-time t
// in the original lives at (D - t) in R, so the half-open trim
// [source_in, source_out) maps to [D - source_out, D - source_in).
//
// Kept here — free of demux / encoder / GL — so prepare() stays a thin adapter
// (the ClipTimeMap / track_source pattern) and the mirror math is host-testable.
#pragma once

#include "avf/core/clock_time.h"

namespace avf {

// The trim to apply to the reversed rendition R so it plays the same visible
// span as the original clip, but backwards.
struct ReversedTrim {
    ClockTime source_in;
    ClockTime source_out;
};

// Mirror [source_in, source_out) on a source of duration `source_duration` onto
// the reversed rendition (which has the same duration). An invalid `source_out`
// means "to the end of the source" (= D). Inputs are clamped to [0, D]. When
// `source_duration` is invalid/non-positive the mirror is undefined, so this
// falls back to the whole reversed file: {0, kClockTimeNone}.
[[nodiscard]] ReversedTrim mirror_reversed_trim(
    ClockTime source_in, ClockTime source_out,
    ClockTime source_duration) noexcept;

}  // namespace avf
