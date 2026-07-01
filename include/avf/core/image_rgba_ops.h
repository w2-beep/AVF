// RGBA8 still-image pixel ops — the pure CPU pixel math the Image Pass runs on a
// decoded still before upload (ADR-0040). Kept out of the Android GL half so the
// arithmetic (alpha premultiply, box downscale) is host-testable and the Image
// Pass stays a thin decode→upload adapter. Pixels are tightly packed RGBA8
// (4 bytes/texel, row-major, no padding); coordinates are texels.
#pragma once

#include <cstddef>
#include <vector>

namespace avf {

// Premultiply straight (non-premultiplied) RGBA8 in place — alpha-weight RGB so
// the Compositor's "over" blend composes the still correctly against lower
// tracks, matching the Text Pass output contract. Opaque texels (a == 255) are
// left untouched; the round is +127 (round-to-nearest) to avoid a systematic
// darkening. No-op for w <= 0 || h <= 0 || px == nullptr.
void premultiply_rgba8_inplace(unsigned char* px, int w, int h) noexcept;

// Halve an RGBA8 image with a 2x2 box average — used to bring an oversized photo
// (e.g. a 4032x3024 capture) under GL_MAX_TEXTURE_SIZE before upload; a couple of
// halvings is cheap and the Layout fit hides the minor resolution loss.
//
// The average is taken in whatever alpha space the caller supplies. The still
// pipeline premultiplies FIRST (premultiplied alpha is the linear space where a
// box filter is correct — averaging straight RGBA would let fully-transparent
// texels bleed their stale RGB into the result). Edge texels clamp (the last
// row/column repeats when a dimension is odd). Output dims are max(1, dim/2) and
// are returned via out_w/out_h. Returns an empty vector for invalid input.
[[nodiscard]] std::vector<unsigned char> halve_rgba8_box(
    const unsigned char* src, int w, int h, int& out_w, int& out_h);

}  // namespace avf
