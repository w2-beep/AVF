// Text Pass render cache key (ADR-0036 §8 caching). A static Text Clip
// rasterises once and every later frame is a map lookup keyed by this string;
// the invariant is "identical key <=> identical output texture". Pulling the key
// out of the Text Pass GL code makes that invariant a host-testable interface
// (the GL path stays a thin binder): adding a style field that changes the
// picture means extending this one function, with a test that distinct styles
// produce distinct keys.
//
// Lives in the api layer (not core) because it keys on the public `TextSpec`:
// core stays api-free (see text_layout.h), so this depends DOWN on core's
// `GradientFill` rather than core depending up on the api.
//
// The gradient portion is fed the already-normalised `GradientFill` (sorted /
// clamped / capped), so reordering or out-of-range stops that render identically
// also key identically — no cache churn or duplicate textures.
#pragma once

#include <string>

#include "avf/api/editor.h"        // TextSpec
#include "avf/core/text_fill.h"    // GradientFill

namespace avf {

// Build the cache key for `spec` at the given canvas (Project Resolution).
// `gfill` is the resolved gradient (use `resolve_gradient_fill`); `glow_active`
// is the Text Pass's own glow predicate (so the key matches whether the glow
// pre-pass actually ran). Solid, non-glow text keys exactly as it did before the
// gradient/glow features existed (no churn).
//
// `render_scale` supersamples the raster (the on-screen Layout transform scale,
// ADR-0034): the texture is keyed by the ENLARGED display em so an enlarged clip
// re-rasterises crisp instead of magnifying a fixed-em texture. The default 1.0
// keeps untransformed text byte-identical to the legacy key (no churn).
std::string text_cache_key(const TextSpec& spec, int canvas_w, int canvas_h,
                           const GradientFill& gfill, bool glow_active,
                           float render_scale = 1.0f);

}  // namespace avf
