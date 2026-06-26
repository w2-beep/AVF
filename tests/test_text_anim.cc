#include "avf/core/text_anim.h"

#include "avf/core/clock_time.h"
#include "avf/core/property_curve.h"
#include "avf/core/text_layout.h"

#include <gtest/gtest.h>

#include <cmath>

namespace {

avf::TextQuad make_quad(int stagger_index, float cx = 0.0f, float cy = 0.0f,
                       float w = 10.0f, float h = 10.0f) {
    avf::TextQuad q;
    q.dst_x = cx - w * 0.5f;
    q.dst_y = cy - h * 0.5f;
    q.dst_w = w;
    q.dst_h = h;
    q.stagger_index = stagger_index;
    return q;
}

}  // namespace

TEST(TextAnim, EmptyIsTrueForDefaultAndStaggerOnly) {
    // Default-constructed ⇒ empty (static cache fast path).
    EXPECT_TRUE(avf::TextAnim{}.empty());
    // stagger alone animates nothing (all curves identity regardless of phase),
    // so it stays empty — the gate must not re-render for a pointless stagger.
    avf::TextAnim stagger_only;
    stagger_only.stagger_step = avf::ClockTime::from_milliseconds(80);
    EXPECT_TRUE(stagger_only.empty());
}

TEST(TextAnim, EmptyIsFalseWhenAnyChannelHasKeys) {
    avf::TextAnim a;
    a.opacity = avf::PropertyCurve({{avf::ClockTime{0}, 0.0f, avf::Interp::Linear},
                                    {avf::ClockTime::from_milliseconds(200), 1.0f,
                                     avf::Interp::Linear}});
    EXPECT_FALSE(a.empty());
}

TEST(TextAnim, StaggerKeepsKeyframeClampingForGlyphsOutsideTheCurveRange) {
    // 0038 acceptance: Keyframe before/after clamping is preserved for glyphs
    // whose local time falls outside the curve's anchored range. With a ramp
    // 0→1 over [0, 100ms] and stagger 50ms:
    //   at t=20ms: glyph 0 mid-ramp (0.2), glyph 1 clamps to 0 (local t = -30),
    //              glyph 2 clamps to 0 (local t = -80).
    //   at t=180ms: glyph 0 clamps to 1 (local t = 180), glyph 1 clamps to 1.
    avf::TextAnim anim;
    anim.opacity = avf::PropertyCurve({
        {avf::ClockTime{0},             0.0f, avf::Interp::Linear},
        {avf::ClockTime{100'000'000ll}, 1.0f, avf::Interp::Linear},
    });
    anim.stagger_step = avf::ClockTime{50'000'000ll};

    const std::vector<avf::TextQuad> quads = {
        make_quad(0), make_quad(1), make_quad(2),
    };
    const avf::TextAnimFrame early =
        avf::compute_anim_frame(anim, avf::ClockTime{20'000'000ll},
                                /*em_px=*/48.0f, quads);
    EXPECT_NEAR(early.per_glyph[0].opacity, 0.2f, 1e-5f);
    EXPECT_FLOAT_EQ(early.per_glyph[1].opacity, 0.0f);
    EXPECT_FLOAT_EQ(early.per_glyph[2].opacity, 0.0f);

    const avf::TextAnimFrame late =
        avf::compute_anim_frame(anim, avf::ClockTime{180'000'000ll},
                                /*em_px=*/48.0f, quads);
    EXPECT_FLOAT_EQ(late.per_glyph[0].opacity, 1.0f);
    EXPECT_FLOAT_EQ(late.per_glyph[1].opacity, 1.0f);
}

TEST(TextAnim, RotationChannelSpinsClockwiseAroundGlyphVisualCentre) {
    // CONTEXT TextAnim: rotation is degrees clockwise on the y-down texture.
    // A 90° rotation around the centre keeps the centre invariant and sends a
    // top-left-of-glyph corner to the top-right slot.
    avf::TextAnim anim;
    anim.rotation = avf::PropertyCurve(
        {{avf::ClockTime{0}, 90.0f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {
        make_quad(/*stagger=*/0, /*cx=*/50.0f, /*cy=*/50.0f,
                  /*w=*/10.0f, /*h=*/10.0f),
    };
    const avf::TextAnimFrame f =
        avf::compute_anim_frame(anim, avf::ClockTime{0},
                                /*em_px=*/48.0f, quads);

    ASSERT_EQ(f.per_glyph.size(), 1u);
    const avf::GlyphAnim& g = f.per_glyph[0];
    EXPECT_NEAR(g.m00, 0.0f, 1e-5f);
    EXPECT_NEAR(g.m01, -1.0f, 1e-5f);
    EXPECT_NEAR(g.m10, 1.0f, 1e-5f);
    EXPECT_NEAR(g.m11, 0.0f, 1e-5f);
    // pivot invariant
    EXPECT_NEAR(g.m00 * 50.0f + g.m01 * 50.0f + g.tx, 50.0f, 1e-4f);
    EXPECT_NEAR(g.m10 * 50.0f + g.m11 * 50.0f + g.ty, 50.0f, 1e-4f);
    // top-left corner (45, 45) → (55, 45) under CW 90° on y-down.
    EXPECT_NEAR(g.m00 * 45.0f + g.m01 * 45.0f + g.tx, 55.0f, 1e-4f);
    EXPECT_NEAR(g.m10 * 45.0f + g.m11 * 45.0f + g.ty, 45.0f, 1e-4f);
}

TEST(TextAnim, TranslateChannelsConvertEmToTexturePxAndAddToOffset) {
    // CONTEXT TextAnim: translate_x / translate_y are em-relative (right +,
    // down +), converted to texture-px by `em_px` and added on top of the
    // pivot-based affine. With no scale and no rotation the M is identity,
    // so t collapses to (tx_em·em_px, ty_em·em_px).
    avf::TextAnim anim;
    anim.translate_x = avf::PropertyCurve(
        {{avf::ClockTime{0}, 0.5f, avf::Interp::Linear}});
    anim.translate_y = avf::PropertyCurve(
        {{avf::ClockTime{0}, -0.25f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {
        make_quad(/*stagger=*/0, /*cx=*/0.0f, /*cy=*/0.0f),
    };
    const avf::TextAnimFrame f =
        avf::compute_anim_frame(anim, avf::ClockTime{0},
                                /*em_px=*/48.0f, quads);

    ASSERT_EQ(f.per_glyph.size(), 1u);
    const avf::GlyphAnim& g = f.per_glyph[0];
    EXPECT_FLOAT_EQ(g.m00, 1.0f);
    EXPECT_FLOAT_EQ(g.m11, 1.0f);
    EXPECT_FLOAT_EQ(g.tx, 0.5f * 48.0f);   // +24 px right
    EXPECT_FLOAT_EQ(g.ty, -0.25f * 48.0f); // −12 px up
}

TEST(TextAnim, ScaleAffineUsesGlyphVisualCentreAsPivot) {
    // Per-glyph scale (issue 0038, CONTEXT TextAnim): the affine scales around
    // the glyph's visual centre, so the centre point is invariant and a corner
    // moves by (scale - 1) * half_extent toward / away from it.
    avf::TextAnim anim;
    anim.scale = avf::PropertyCurve(
        {{avf::ClockTime{0}, 2.0f, avf::Interp::Linear}});

    // Single 10×10 quad centred at (50, 50).
    const std::vector<avf::TextQuad> quads = {
        make_quad(/*stagger=*/0, /*cx=*/50.0f, /*cy=*/50.0f,
                  /*w=*/10.0f, /*h=*/10.0f),
    };
    const avf::TextAnimFrame f =
        avf::compute_anim_frame(anim, avf::ClockTime{0},
                                /*em_px=*/48.0f, quads);

    ASSERT_EQ(f.per_glyph.size(), 1u);
    const avf::GlyphAnim& g = f.per_glyph[0];
    EXPECT_FLOAT_EQ(g.m00, 2.0f);
    EXPECT_FLOAT_EQ(g.m11, 2.0f);
    EXPECT_FLOAT_EQ(g.m01, 0.0f);
    EXPECT_FLOAT_EQ(g.m10, 0.0f);
    // pivot invariant: M * centre + t = centre.
    const float cx = 50.0f, cy = 50.0f;
    EXPECT_FLOAT_EQ(g.m00 * cx + g.m01 * cy + g.tx, cx);
    EXPECT_FLOAT_EQ(g.m10 * cx + g.m11 * cy + g.ty, cy);
    // corner moved: (45,45) → (40,40) under scale 2 around (50,50).
    EXPECT_FLOAT_EQ(g.m00 * 45.0f + g.m01 * 45.0f + g.tx, 40.0f);
    EXPECT_FLOAT_EQ(g.m10 * 45.0f + g.m11 * 45.0f + g.ty, 40.0f);
}

TEST(TextAnim, ZeroStaggerMakesEveryGlyphShareTheSameLocalTime) {
    // 0038 acceptance #2: stagger_step = 0 ⇒ every glyph receives the same
    // local time, so all glyphs animate in lockstep inside the Text Pass.
    avf::TextAnim anim;
    anim.opacity = avf::PropertyCurve({
        {avf::ClockTime{0},             0.0f, avf::Interp::Linear},
        {avf::ClockTime{100'000'000ll}, 1.0f, avf::Interp::Linear},
    });
    anim.stagger_step = avf::ClockTime{0};

    const std::vector<avf::TextQuad> quads = {
        make_quad(0), make_quad(5), make_quad(42),
    };
    const avf::TextAnimFrame f =
        avf::compute_anim_frame(anim, avf::ClockTime{30'000'000ll},
                                /*em_px=*/48.0f, quads);

    ASSERT_EQ(f.per_glyph.size(), 3u);
    EXPECT_FLOAT_EQ(f.per_glyph[0].opacity, f.per_glyph[1].opacity);
    EXPECT_FLOAT_EQ(f.per_glyph[1].opacity, f.per_glyph[2].opacity);
    EXPECT_NEAR(f.per_glyph[0].opacity, 0.3f, 1e-5f);  // sanity: mid-ramp
}

TEST(TextAnim, StaggerPhaseShiftsEachGlyphLocalTimeByItsIndex) {
    // 0038 acceptance: glyph_local_t_i = clip_relative_t − stagger_index_i ×
    // stagger_step. With a linear opacity ramp 0→1 over [0,100ms] and
    // stagger_step=50ms, at clip_relative_t=50ms the first glyph is mid-ramp
    // (opacity 0.5) while the second is still at the ramp's start (0).
    avf::TextAnim anim;
    anim.opacity = avf::PropertyCurve({
        {avf::ClockTime{0},             0.0f, avf::Interp::Linear},
        {avf::ClockTime{100'000'000ll}, 1.0f, avf::Interp::Linear},
    });
    anim.stagger_step = avf::ClockTime{50'000'000ll};

    const std::vector<avf::TextQuad> quads = {make_quad(0), make_quad(1)};
    const avf::TextAnimFrame f =
        avf::compute_anim_frame(anim, avf::ClockTime{50'000'000ll},
                                /*em_px=*/48.0f, quads);

    ASSERT_EQ(f.per_glyph.size(), 2u);
    EXPECT_FLOAT_EQ(f.per_glyph[0].opacity, 0.5f);
    EXPECT_FLOAT_EQ(f.per_glyph[1].opacity, 0.0f);
}

TEST(TextAnim, ExtentsTakePerSideMaxAcrossAllGlyphs) {
    // The per-side margin must be the per-quad max, not just the worst quad —
    // because different glyphs overflow different sides. A two-quad row with a
    // translate_x range [−0.5, +0.5] em (em_px=10 → ±5 px) lets the right
    // glyph overflow right while the left glyph overflows left. The output
    // captures both: left=5 (from quad A) and right=5 (from quad B).
    avf::TextAnim anim;
    anim.translate_x = avf::PropertyCurve({
        {avf::ClockTime{0},             -0.5f, avf::Interp::Linear},
        {avf::ClockTime{100'000'000ll}, +0.5f, avf::Interp::Linear},
    });

    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/5,  /*cy=*/5, /*w=*/10, /*h=*/10),
        make_quad(1, /*cx=*/15, /*cy=*/5, /*w=*/10, /*h=*/10),
    };
    const avf::AnimInsets m = avf::compute_anim_extents(
        anim, /*em_px=*/10.0f, /*tight_w=*/20, /*tight_h=*/10, quads);

    EXPECT_FLOAT_EQ(m.left,  5.0f);
    EXPECT_FLOAT_EQ(m.right, 5.0f);
    EXPECT_FLOAT_EQ(m.top,   0.0f);
    EXPECT_FLOAT_EQ(m.bottom, 0.0f);
}

TEST(TextAnim, ExtentsRotationMarginFollowsTheAngleRange) {
    // issue 0038 review A1: the rotation margin is derived from the curve's
    // ACTUAL value range, not a blanket 45° half-diagonal. A single 30° key
    // gives the exact rotated half-extent hx·|cos30| + hy·|sin30| for a 10×10
    // quad filling a 10×10 tight box: reach = 5·(cos30 + sin30) ≈ 6.83, so the
    // per-side overflow ≈ 1.83 — tighter than the old √50−5 ≈ 2.071 worst case.
    constexpr float kPi = 3.14159265358979323846f;
    avf::TextAnim anim;
    anim.rotation = avf::PropertyCurve(
        {{avf::ClockTime{0}, 30.0f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/5, /*cy=*/5, /*w=*/10, /*h=*/10),
    };
    const avf::AnimInsets m = avf::compute_anim_extents(
        anim, /*em_px=*/48.0f, /*tight_w=*/10, /*tight_h=*/10, quads);

    const float reach = 5.0f * (std::cos(30.0f * kPi / 180.0f) +
                                std::sin(30.0f * kPi / 180.0f));
    const float expected = reach - 5.0f;  // ≈ 1.83
    EXPECT_NEAR(m.left,   expected, 1e-4f);
    EXPECT_NEAR(m.top,    expected, 1e-4f);
    EXPECT_NEAR(m.right,  expected, 1e-4f);
    EXPECT_NEAR(m.bottom, expected, 1e-4f);
}

TEST(TextAnim, ExtentsRotationMarginGrowsWithWiderAngleRange) {
    // A wider rotation swing reserves more margin than a narrow wobble — the
    // point of deriving from the value range. A 5° wobble must stay well under
    // the old blanket √50−5 ≈ 2.071, while an 80° swing exceeds it.
    auto make = [](float deg) {
        avf::TextAnim a;
        a.rotation = avf::PropertyCurve({
            {avf::ClockTime{0},             0.0f, avf::Interp::Linear},
            {avf::ClockTime{100'000'000ll}, deg,  avf::Interp::Linear},
        });
        return a;
    };
    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/5, /*cy=*/5, /*w=*/10, /*h=*/10),
    };
    const avf::AnimInsets narrow = avf::compute_anim_extents(
        make(5.0f), /*em_px=*/48.0f, /*tight_w=*/10, /*tight_h=*/10, quads);
    const avf::AnimInsets wide = avf::compute_anim_extents(
        make(80.0f), /*em_px=*/48.0f, /*tight_w=*/10, /*tight_h=*/10, quads);

    EXPECT_GT(wide.top, narrow.top);
    EXPECT_LT(narrow.top, 2.071f);
}

TEST(TextAnim, OpacityIsClampedToUnitRange) {
    // text_anim.h documents opacity as a [0,1] multiplier; an overshooting curve
    // must not emit alpha >1 or <0 (issue 0038 review A2).
    avf::TextAnim anim;
    anim.opacity = avf::PropertyCurve({
        {avf::ClockTime{0},             1.8f,  avf::Interp::Linear},
        {avf::ClockTime{100'000'000ll}, -0.5f, avf::Interp::Linear},
    });
    const std::vector<avf::TextQuad> quads = {make_quad(0)};

    const avf::TextAnimFrame hi =
        avf::compute_anim_frame(anim, avf::ClockTime{0}, 48.0f, quads);
    const avf::TextAnimFrame lo = avf::compute_anim_frame(
        anim, avf::ClockTime{100'000'000ll}, 48.0f, quads);

    EXPECT_FLOAT_EQ(hi.per_glyph[0].opacity, 1.0f);
    EXPECT_FLOAT_EQ(lo.per_glyph[0].opacity, 0.0f);
}

TEST(TextAnim, ExtentsExpandUnderScaleAroundGlyphCentre) {
    // A 10×10 quad centred at (5, 5) at the top-left of a 20×20 tight box,
    // scaled 3×, reaches half-extent 15. Centre stays at (5, 5) so the
    // transformed bounds are [-10, 20] × [-10, 20]: left/top overflow 10,
    // right/bottom sit on the tight edge with zero overflow.
    avf::TextAnim anim;
    anim.scale = avf::PropertyCurve(
        {{avf::ClockTime{0}, 3.0f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/5, /*cy=*/5, /*w=*/10, /*h=*/10),
    };
    const avf::AnimInsets m = avf::compute_anim_extents(
        anim, /*em_px=*/48.0f, /*tight_w=*/20, /*tight_h=*/20, quads);

    EXPECT_FLOAT_EQ(m.left,   10.0f);
    EXPECT_FLOAT_EQ(m.top,    10.0f);
    EXPECT_FLOAT_EQ(m.right,  0.0f);
    EXPECT_FLOAT_EQ(m.bottom, 0.0f);
}

TEST(TextAnim, ExtentsAccountForRightwardTranslateOverflow) {
    // A constant +0.5 em translate_x pushes every glyph 0.5·em_px to the right.
    // For a 10×10 quad centred at (5, 5) inside a 20×20 tight box and em_px=48,
    // the right-edge reach is 5 + 5 + 24 = 34, overflowing the tight box by 14.
    // Other sides see no overflow because there's no left/up/down motion.
    avf::TextAnim anim;
    anim.translate_x = avf::PropertyCurve(
        {{avf::ClockTime{0}, 0.5f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/5, /*cy=*/5, /*w=*/10, /*h=*/10),
    };
    const avf::AnimInsets m = avf::compute_anim_extents(
        anim, /*em_px=*/48.0f, /*tight_w=*/20, /*tight_h=*/20, quads);

    EXPECT_FLOAT_EQ(m.right,  14.0f);
    EXPECT_FLOAT_EQ(m.left,   0.0f);
    EXPECT_FLOAT_EQ(m.top,    0.0f);
    EXPECT_FLOAT_EQ(m.bottom, 0.0f);
}

TEST(TextAnim, GlowReachAddsToEverySideOnTopOfMotion) {
    // 外发光 (ADR-0039): the bloom radius is reserved on EVERY side in addition
    // to the motion reach, so a flown-out animated glyph carries its glow without
    // clipping. A quad filling the 20×20 tight box, a +0.5 em (24 px) rightward
    // translate, and a 12 px glow: the right side gets motion + glow, the other
    // three sides get the 12 px glow alone.
    avf::TextAnim anim;
    anim.translate_x = avf::PropertyCurve(
        {{avf::ClockTime{0}, 0.5f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/10, /*cy=*/10, /*w=*/20, /*h=*/20),
    };
    const avf::AnimInsets m = avf::compute_anim_extents(
        anim, /*em_px=*/48.0f, /*tight_w=*/20, /*tight_h=*/20, quads,
        /*glow_px=*/12.0f);

    EXPECT_FLOAT_EQ(m.right,  36.0f);  // 24 motion + 12 glow
    EXPECT_FLOAT_EQ(m.left,   12.0f);
    EXPECT_FLOAT_EQ(m.top,    12.0f);
    EXPECT_FLOAT_EQ(m.bottom, 12.0f);
}

TEST(TextAnim, ExtentsAreZeroWhenAllChannelsAreEmpty) {
    // Tracer: a fully-empty TextAnim yields zero margins on every side, so the
    // ADR-0036 §8 static-cache fast path is preserved (issue 0038 acceptance).
    const std::vector<avf::TextQuad> quads = {
        make_quad(0, /*cx=*/10, /*cy=*/10, /*w=*/10, /*h=*/10),
        make_quad(1, /*cx=*/30, /*cy=*/10, /*w=*/10, /*h=*/10),
    };
    const avf::AnimInsets m = avf::compute_anim_extents(
        avf::TextAnim{}, /*em_px=*/48.0f,
        /*tight_w=*/40, /*tight_h=*/20, quads);

    EXPECT_FLOAT_EQ(m.left,   0.0f);
    EXPECT_FLOAT_EQ(m.top,    0.0f);
    EXPECT_FLOAT_EQ(m.right,  0.0f);
    EXPECT_FLOAT_EQ(m.bottom, 0.0f);
}

TEST(TextAnim, ConstantOpacityCurveAppliesToTheGlyph) {
    // Tracer bullet: a single-keyframe opacity curve produces that constant on
    // the per-glyph opacity, every other channel collapses to identity. Proves
    // the path TextAnim → compute_anim_frame → GlyphAnim is wired.
    avf::TextAnim anim;
    anim.opacity = avf::PropertyCurve(
        {{avf::ClockTime{0}, 0.7f, avf::Interp::Linear}});

    const std::vector<avf::TextQuad> quads = {make_quad(/*stagger=*/0)};

    const avf::TextAnimFrame f =
        avf::compute_anim_frame(anim, avf::ClockTime{0}, /*em_px=*/48.0f, quads);

    ASSERT_EQ(f.per_glyph.size(), 1u);
    EXPECT_FLOAT_EQ(f.per_glyph[0].opacity, 0.7f);
    EXPECT_FLOAT_EQ(f.per_glyph[0].m00, 1.0f);
    EXPECT_FLOAT_EQ(f.per_glyph[0].m11, 1.0f);
    EXPECT_FLOAT_EQ(f.per_glyph[0].m01, 0.0f);
    EXPECT_FLOAT_EQ(f.per_glyph[0].m10, 0.0f);
    EXPECT_FLOAT_EQ(f.per_glyph[0].tx, 0.0f);
    EXPECT_FLOAT_EQ(f.per_glyph[0].ty, 0.0f);
}
