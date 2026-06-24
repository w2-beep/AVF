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
#include "avf/core/property_curve.h"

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

// Mirror one Keyframe's source-time onto the reversed rendition (ADR-0033): a
// source instant `s` in the original lives at `D - s` in R. NOT clamped to
// [0, D] — clamping would snap a Keyframe authored outside the media onto a
// boundary and pull it into the reversed window as a phantom anchor. The exact
// affine `s → D - s` makes value_R(D - t) == value_forward(t) for all t, so
// out-of-range times mirror to out-of-range times and stay inert, matching
// forward (ADR-0033 #7: Reverse mirrors the curve, it does not alter it). An
// invalid/non-positive `source_duration` leaves `s` unchanged.
[[nodiscard]] ClockTime mirror_keyframe_source_time(
    ClockTime s, ClockTime source_duration) noexcept;

// Mirror a whole Opacity/Gain Property Curve onto the reversed rendition: every
// Keyframe's source-time is mirrored by mirror_keyframe_source_time while its
// value is unchanged, so a reversed clip's animation runs with the content
// (a fade-in becomes a timeline fade-out). Only Linear interpolation is mirrored
// faithfully today (the per-segment kind is carried through unchanged, which is
// exact for Linear, ADR-0033). An empty curve maps to an empty curve.
[[nodiscard]] PropertyCurve mirror_property_curve(
    const PropertyCurve& curve, ClockTime source_duration);

}  // namespace avf
