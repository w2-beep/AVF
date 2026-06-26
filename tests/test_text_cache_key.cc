#include "avf/api/text_cache_key.h"

#include <gtest/gtest.h>

#include "avf/api/editor.h"
#include "avf/core/text_fill.h"

namespace {

avf::GradientFill resolve(const avf::TextSpec& spec) {
    std::vector<avf::GradientStopU32> stops;
    for (const auto& s : spec.gradient.stops) stops.push_back({s.position, s.rgba});
    return avf::resolve_gradient_fill(stops);
}

std::string key_of(const avf::TextSpec& spec, int cw = 1920, int ch = 1080,
                   bool glow_active = false) {
    return avf::text_cache_key(spec, cw, ch, resolve(spec), glow_active);
}

}  // namespace

TEST(TextCacheKey, IdenticalSpecsKeyIdentically) {
    avf::TextSpec a;
    a.content = "Hi";
    a.size    = 0.1f;
    avf::TextSpec b = a;
    EXPECT_EQ(key_of(a), key_of(b));
}

TEST(TextCacheKey, ContentSizeAndFillChangeTheKey) {
    avf::TextSpec base;
    base.content = "Hi";
    base.size    = 0.1f;

    avf::TextSpec other_text = base;
    other_text.content = "Yo";
    EXPECT_NE(key_of(base), key_of(other_text));

    avf::TextSpec other_size = base;
    other_size.size = 0.2f;
    EXPECT_NE(key_of(base), key_of(other_size));

    avf::TextSpec other_fill = base;
    other_fill.fill_rgba = 0x00FF00FFu;
    EXPECT_NE(key_of(base), key_of(other_fill));
}

TEST(TextCacheKey, GradientStopOrderDoesNotChangeTheKey) {
    // The bug this deepening fixes: reordered stops render identically, so they
    // must key identically (no duplicate cached textures). The key is built from
    // the normalised GradientFill, so order is irrelevant.
    avf::TextSpec asc;
    asc.content = "Hi";
    asc.gradient.angle_deg = 90.0f;
    asc.gradient.stops = {{0.0f, 0xFF0000FFu}, {1.0f, 0x0000FFFFu}};

    avf::TextSpec desc = asc;
    desc.gradient.stops = {{1.0f, 0x0000FFFFu}, {0.0f, 0xFF0000FFu}};

    EXPECT_EQ(key_of(asc), key_of(desc));
}

TEST(TextCacheKey, OutOfRangeStopPositionsKeyAsClamped) {
    // position 1.5 clamps to 1.0 and renders identically, so it keys identically.
    avf::TextSpec wide;
    wide.content = "Hi";
    wide.gradient.stops = {{0.0f, 0xFF0000FFu}, {1.5f, 0x0000FFFFu}};

    avf::TextSpec clamped = wide;
    clamped.gradient.stops = {{0.0f, 0xFF0000FFu}, {1.0f, 0x0000FFFFu}};

    EXPECT_EQ(key_of(wide), key_of(clamped));
}

TEST(TextCacheKey, SolidNonGlowTextAppendsNoGradientOrGlowSuffix) {
    // Solid, non-glow text must key exactly as content + the fixed-size buf, so
    // legacy cache entries don't churn when these features were added.
    avf::TextSpec solid;
    solid.content = "Hi";
    solid.size    = 0.1f;
    const std::string k = key_of(solid);
    EXPECT_EQ(k.find("|g"), std::string::npos);   // no gradient or glow marker
}

TEST(TextCacheKey, GlowActiveChangesTheKey) {
    avf::TextSpec base;
    base.content = "Hi";
    const std::string off = avf::text_cache_key(base, 1920, 1080, resolve(base),
                                                /*glow_active=*/false);
    base.glow.rgba   = 0x00E5FFFFu;
    base.glow.radius = 0.2f;
    const std::string on = avf::text_cache_key(base, 1920, 1080, resolve(base),
                                               /*glow_active=*/true);
    EXPECT_NE(off, on);
}
