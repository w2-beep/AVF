// Text Fill — how a Text Clip's glyph interior is coloured (CONTEXT "Gradient
// Fill"). v1 fills are a solid colour (handled trivially as a constant) or a
// linear Gradient Fill: a visual angle plus ordered colour stops, evaluated
// whole-block (a fragment's colour is its position along the axis within the
// text block, anchored to the static layout). The per-fragment stop lerp lives
// in the Text Pass GLSL; the geometric subtlety — turning a visual angle into a
// t∈[0,1] projection that reads true regardless of the block's aspect — is this
// host-tested core piece, matching the ADR-0037 split (core resolves the
// magnitudes, the shader binds them).
#pragma once

#include <cstdint>
#include <vector>

namespace avf {

// The resolved linear-gradient projection the Text Pass shader binds. A fragment
// at block position p (px, relative to the static text block's top-left, y-down)
// maps to gradient parameter `t = (dot(p, {dir_x,dir_y}) - origin) / length`,
// clamped to [0,1], then looked up in the colour stops. `length` is always
// positive so the shader can divide unconditionally.
struct GradientAxis {
    float dir_x  = 1.0f;
    float dir_y  = 0.0f;
    float origin = 0.0f;
    float length = 1.0f;
};

// Resolve a linear gradient's projection axis for a `block_w` × `block_h` px text
// block at `angle_deg` (degrees, clockwise from +x in y-down pixel space — the
// same rotation convention as the rest of the engine). The returned axis maps
// any block position to t∈[0,1] across the block along the visual angle
// direction, with aspect handled so a set angle looks true. A degenerate block
// (w or h ≤ 0) returns `length = 1` to keep the shader division safe.
GradientAxis resolve_gradient_axis(float angle_deg, float block_w, float block_h);

// The most colour stops a Gradient Fill honours; matches the shader's fixed
// uniform arrays (u_gradPos[8] / u_gradCol[8]).
inline constexpr int kMaxGradientStops = 8;

// A colour stop as authored on a TextSpec: a position along the gradient axis
// and a packed 0xRRGGBBAA colour. Mirrors `TextSpec::GradientStop` so core can
// normalise it without depending on the api layer's exact type.
struct GradientStopU32 {
    float         position = 0.0f;
    std::uint32_t rgba     = 0xFFFFFFFFu;
};

// The normalised, shader-ready stops the Text Pass binds. `resolve_gradient_fill`
// is the single home for stop normalisation (the sibling of `resolve_gradient_axis`
// for the geometry — core resolves the magnitudes, the shader binds them,
// ADR-0037): stops are sorted ascending by position, positions clamped to [0,1],
// colours unpacked to straight RGBA in [0,1], and the list capped to
// `kMaxGradientStops`. `active` is true only with >= 2 input stops (a single stop
// or none is a solid fill, left to the caller's solid colour). The float layouts
// feed glUniform1fv(`position`) / glUniform4fv(`color`) directly.
struct GradientFill {
    bool  active = false;
    int   count  = 0;
    float position[kMaxGradientStops]     = {0};
    float color[kMaxGradientStops * 4]    = {0};
};

// Normalise authored gradient stops into the shader-ready `GradientFill` (see
// above). Order-independent: the same stops in any order yield the same result,
// so a cache key built from this is canonical.
GradientFill resolve_gradient_fill(const std::vector<GradientStopU32>& stops);

}  // namespace avf
