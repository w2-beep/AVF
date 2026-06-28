#include "avf/core/text_layout.h"

#include "avf/core/glyph_atlas.h"
#include "avf/core/text_shape.h"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <vector>

#include <gtest/gtest.h>

namespace {

avf::FontFace load_test_face() {
    std::ifstream in(AVF_TEST_FONT_PATH, std::ios::binary);
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
    auto face = avf::FontFace::from_bytes(std::move(bytes));
    EXPECT_TRUE(face.has_value());
    return std::move(*face);
}

}  // namespace

TEST(GlyphAtlas, PacksGuttersBetweenCellsToPreventBleed) {
    // The Text Pass samples the atlas bilinearly; if two glyph cells abut, an
    // edge sample of one glyph reads into the next and leaks coverage as a faint
    // vertical seam between glyphs (ADR-0036). Adjacent cells must be separated by
    // a transparent gutter: the first two glyphs land on the same shelf (y=0),
    // packed left to right, so the second's left edge must clear the first's right
    // edge, and the separating column must be fully transparent.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/6);

    const avf::ShapedLine line = avf::shape_run(face, "AV", /*px=*/48.0f);
    ASSERT_GE(line.glyphs.size(), 2u);
    const avf::GlyphAtlasEntry* a = atlas.ensure(line.glyphs[0].glyph_id);
    const avf::GlyphAtlasEntry* b = atlas.ensure(line.glyphs[1].glyph_id);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(a->y, b->y);  // same shelf

    // A clear gap separates the two cells horizontally.
    EXPECT_GT(b->x, a->x + a->w);

    // Every separating column (a's right edge .. b's left edge) is all-zero across
    // a's row span — a transparent gutter, so a bilinear edge sample blends with
    // transparency rather than the neighbouring glyph.
    const std::vector<float>& rgb = atlas.rgb();
    const int W = atlas.width();
    for (int gx = a->x + a->w; gx < b->x; ++gx) {
        for (int gy = a->y; gy < a->y + a->h; ++gy) {
            const std::size_t o = (static_cast<std::size_t>(gy) * W + gx) * 3;
            EXPECT_EQ(rgb[o + 0], 0.0f);
            EXPECT_EQ(rgb[o + 1], 0.0f);
            EXPECT_EQ(rgb[o + 2], 0.0f);
        }
    }
}

TEST(TextLayout, LaysGlyphsLeftToRightInsideTheOutputBox) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, "AV", /*display_px=*/96.0f);

    ASSERT_EQ(layout.quads.size(), 2u);
    EXPECT_GT(layout.out_width, 0);
    EXPECT_GT(layout.out_height, 0);
    EXPECT_GT(layout.px_range, 0.0f);

    for (const auto& q : layout.quads) {
        // Every quad sits inside the output texture box.
        EXPECT_GE(q.dst_x, 0.0f);
        EXPECT_GE(q.dst_y, 0.0f);
        EXPECT_LE(q.dst_x + q.dst_w, static_cast<float>(layout.out_width) + 0.5f);
        EXPECT_LE(q.dst_y + q.dst_h, static_cast<float>(layout.out_height) + 0.5f);
        // It references a real atlas cell.
        EXPECT_GT(q.atlas_w, 0);
        EXPECT_GT(q.atlas_h, 0);
    }

    // Left-to-right: the second glyph draws to the right of the first.
    EXPECT_LT(layout.quads[0].dst_x, layout.quads[1].dst_x);
}

TEST(TextLayout, DisplaySizeScalesQuadsRelativeToAtlasCells) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    // display_px is double the atlas px_em, so each quad is ~2x its atlas cell.
    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, "A", /*display_px=*/96.0f);
    ASSERT_EQ(layout.quads.size(), 1u);

    const auto& q = layout.quads[0];
    EXPECT_NEAR(q.dst_w, q.atlas_w * 2.0f, q.atlas_w * 0.02f);
    EXPECT_NEAR(q.dst_h, q.atlas_h * 2.0f, q.atlas_h * 0.02f);
}

TEST(TextLayout, WhitespaceOnlyYieldsEmptyLayout) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, " ", /*display_px=*/96.0f);
    EXPECT_TRUE(layout.quads.empty());
    EXPECT_EQ(layout.out_width, 0);
    EXPECT_EQ(layout.out_height, 0);
}

TEST(TextLayout, BlockStacksExplicitNewlinesVertically) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout one =
        avf::layout_text_block(face, atlas, "AV", /*display_px=*/96.0f, {});
    const avf::TextLayout two =
        avf::layout_text_block(face, atlas, "AV\nAV", /*display_px=*/96.0f, {});

    ASSERT_EQ(one.quads.size(), 2u);
    ASSERT_EQ(two.quads.size(), 4u);
    EXPECT_GT(two.out_height, one.out_height);  // second line stacked below
    // Quads are reading-order: line 2 (index 2) sits below line 1 (index 0).
    EXPECT_GT(two.quads[2].dst_y, two.quads[0].dst_y);
}

TEST(TextLayout, BlockLineSpacingIncreasesHeight) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextBlockOpts tight;  // line_spacing = 1.0
    avf::TextBlockOpts loose;
    loose.line_spacing = 2.0f;

    const avf::TextLayout a =
        avf::layout_text_block(face, atlas, "A\nA", /*display_px=*/96.0f, tight);
    const avf::TextLayout b =
        avf::layout_text_block(face, atlas, "A\nA", /*display_px=*/96.0f, loose);

    EXPECT_GT(b.out_height, a.out_height);
}

TEST(TextLayout, BlockCenterAlignIndentsShorterLine) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextBlockOpts center;
    center.align = avf::TextAlign::Center;
    const avf::TextLayout lay =
        avf::layout_text_block(face, atlas, "AVAV\nA", /*display_px=*/96.0f, center);

    ASSERT_EQ(lay.quads.size(), 5u);  // 4 + 1 glyphs
    float line1_min = lay.quads[0].dst_x;
    for (std::size_t i = 1; i < 4; ++i)
        line1_min = std::min(line1_min, lay.quads[i].dst_x);
    const float line2_x = lay.quads[4].dst_x;
    EXPECT_GT(line2_x, line1_min);  // short line is indented (centered)
}

TEST(TextLayout, BlockWrapWidthBreaksLongLine) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout nowrap =
        avf::layout_text_block(face, atlas, "A A A A", /*display_px=*/96.0f, {});

    avf::TextBlockOpts wrap;
    wrap.wrap_width_px = static_cast<float>(nowrap.out_width) * 0.5f;
    const avf::TextLayout wrapped =
        avf::layout_text_block(face, atlas, "A A A A", /*display_px=*/96.0f, wrap);

    EXPECT_GT(wrapped.out_height, nowrap.out_height);  // wrapped into more lines
    EXPECT_LE(wrapped.out_width, nowrap.out_width);    // and narrower
}

TEST(TextLayout, BlockLetterSpacingWidensLine) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout tight =
        avf::layout_text_block(face, atlas, "AV", /*display_px=*/96.0f, {});

    avf::TextBlockOpts spaced;
    spaced.letter_spacing_em = 0.5f;
    const avf::TextLayout wide =
        avf::layout_text_block(face, atlas, "AV", /*display_px=*/96.0f, spaced);

    EXPECT_GT(wide.out_width, tight.out_width);
}

TEST(TextLayout, BlockStaggerIndexContinuesAcrossExplicitNewlines) {
    // '\n' does NOT advance the stagger counter (issue 0038 / CONTEXT
    // TextAnim): the per-character index is continuous across lines, so the
    // per-glyph animation cascades left-to-right top-to-bottom without a
    // discontinuity at line breaks.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout lay =
        avf::layout_text_block(face, atlas, "AB\nCD", /*display_px=*/96.0f, {});

    ASSERT_EQ(lay.quads.size(), 4u);
    EXPECT_EQ(lay.quads[0].stagger_index, 0);
    EXPECT_EQ(lay.quads[1].stagger_index, 1);
    EXPECT_EQ(lay.quads[2].stagger_index, 2);
    EXPECT_EQ(lay.quads[3].stagger_index, 3);
}

TEST(TextLayout, BlockStaggerIndexCountsSpacesAsOneSlot) {
    // 剪映 parity (issue 0038, CONTEXT TextAnim): a space takes one stagger
    // slot, so "A B" produces stagger_index [0, 2] — the gap between the two
    // visible glyphs causes a one-beat pause in the per-glyph entrance.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout lay =
        avf::layout_text_block(face, atlas, "A B", /*display_px=*/96.0f, {});

    ASSERT_EQ(lay.quads.size(), 2u);
    EXPECT_EQ(lay.quads[0].stagger_index, 0);
    EXPECT_EQ(lay.quads[1].stagger_index, 2);
}

TEST(TextLayout, BlockStaggerIndexCountsEachGlyphInReadingOrder) {
    // TextAnim's stagger phase (issue 0038) needs each quad to know its slot in
    // the per-character counter. The tracer-bullet behaviour: a plain two-glyph
    // line emits stagger_index 0, 1 in reading order, so a downstream Text Pass
    // can phase-shift the curve by `stagger_index * stagger_step`.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout lay =
        avf::layout_text_block(face, atlas, "AV", /*display_px=*/96.0f, {});

    ASSERT_EQ(lay.quads.size(), 2u);
    EXPECT_EQ(lay.quads[0].stagger_index, 0);
    EXPECT_EQ(lay.quads[1].stagger_index, 1);
}

TEST(TextLayout, BlockWrapAccountsForLetterSpacing) {
    // Letter spacing must enter the wrap decision: a line that fits the wrap
    // width at natural spacing can overrun it once per-glyph spacing is added, so
    // it must break into more lines rather than silently overflow.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::TextLayout natural =
        avf::layout_text_block(face, atlas, "A A", /*display_px=*/96.0f, {});

    avf::TextBlockOpts fit;
    fit.wrap_width_px = static_cast<float>(natural.out_width) + 1.0f;  // just fits
    const avf::TextLayout one =
        avf::layout_text_block(face, atlas, "A A", /*display_px=*/96.0f, fit);

    avf::TextBlockOpts spaced = fit;
    spaced.letter_spacing_em = 0.5f;  // pushes the line past the wrap width
    const avf::TextLayout two =
        avf::layout_text_block(face, atlas, "A A", /*display_px=*/96.0f, spaced);

    EXPECT_GT(two.out_height, one.out_height);  // forced onto a second line
}

TEST(TextLayout, InkInsetsTakeMaxOfOutlineShadowBackground) {
    avf::TextStyleExtents s;
    s.outline_px        = 2.0f;
    s.shadow_on         = true;
    s.shadow_dx_px      = 10.0f;  // shadow falls to the right
    s.shadow_dy_px      = -4.0f;  // and upward
    s.shadow_soft_px    = 1.0f;
    s.background_on     = true;
    s.background_pad_px = 5.0f;

    const avf::InkInsets ins = avf::compute_ink_insets(s);

    // Right: shadow reach (10 + 1 + 2 outline) dominates the 5px bg pad.
    EXPECT_FLOAT_EQ(ins.right, 13.0f);
    // Top: shadow up (4 + 1 + 2) dominates bg pad 5.
    EXPECT_FLOAT_EQ(ins.top, 7.0f);
    // Left: no shadow that way → bg pad 5 dominates outline 2.
    EXPECT_FLOAT_EQ(ins.left, 5.0f);
    // Bottom: no shadow that way → bg pad 5 dominates outline 2.
    EXPECT_FLOAT_EQ(ins.bottom, 5.0f);
}

TEST(TextLayout, InkInsetsAddGlowReachOnEverySide) {
    // 外发光 blooms symmetrically around the outlined silhouette: its reach is
    // outline + blur radius on EVERY side (ADR-0039), even where no shadow falls.
    avf::TextStyleExtents s;
    s.outline_px = 2.0f;
    s.glow_on    = true;
    s.glow_px    = 12.0f;  // blur radius beyond the outline
    const avf::InkInsets ins = avf::compute_ink_insets(s);
    EXPECT_FLOAT_EQ(ins.left,   14.0f);  // outline 2 + glow 12
    EXPECT_FLOAT_EQ(ins.top,    14.0f);
    EXPECT_FLOAT_EQ(ins.right,  14.0f);
    EXPECT_FLOAT_EQ(ins.bottom, 14.0f);
}

TEST(TextLayout, ResolveGlowRadiusFollowsEmAndGrowsBox) {
    avf::TextStyleEm style;
    style.glow_on     = true;
    style.glow_radius = 0.1f;  // 10 px reach at em=100
    const avf::ResolvedTextStyle r =
        avf::resolve_text_style(style, /*em=*/100.0f, /*px_range=*/25.0f, 200, 80);
    EXPECT_TRUE(r.glow_on);
    EXPECT_FLOAT_EQ(r.glow_px, 10.0f);
    // The box grows to hold the bloom on every side (~10 px each side).
    EXPECT_GE(r.out_width, 220);
    EXPECT_GE(r.out_height, 100);
}

TEST(TextLayout, ResolveClampsOutlineToSpreadEdge) {
    avf::TextStyleEm style;
    style.outline_width = 1.0f;  // absurdly thick: would flood the cell
    // px_range = em * 0.25 => outline_t would be 1.0/0.25 = 4.0 before clamping.
    const avf::ResolvedTextStyle r =
        avf::resolve_text_style(style, /*em=*/100.0f, /*px_range=*/25.0f,
                                /*tight_w=*/200, /*tight_h=*/80);
    EXPECT_FLOAT_EQ(r.outline_t, avf::kMaxOutlineT);  // clamped, never boxes
}

TEST(TextLayout, ResolveOutlineThresholdIsResolutionIndependent) {
    avf::TextStyleEm style;
    style.outline_width = 0.05f;
    // px_range scales with em (it is 2*pad*em/px_em), so a fixed em-fraction
    // outline resolves to the SAME median threshold at any size.
    const avf::ResolvedTextStyle small =
        avf::resolve_text_style(style, /*em=*/100.0f, /*px_range=*/25.0f, 200, 80);
    const avf::ResolvedTextStyle big =
        avf::resolve_text_style(style, /*em=*/200.0f, /*px_range=*/50.0f, 400, 160);
    EXPECT_FLOAT_EQ(small.outline_t, big.outline_t);
    EXPECT_FLOAT_EQ(small.outline_t, 0.2f);  // 0.05 * 100 / 25
}

TEST(TextLayout, ResolveShadowOffsetAndSizeFollowEm) {
    avf::TextStyleEm style;
    style.shadow_on = true;
    style.shadow_dx = 0.1f;
    style.shadow_dy = 0.2f;
    style.shadow_softness = 0.05f;
    const avf::ResolvedTextStyle r =
        avf::resolve_text_style(style, /*em=*/100.0f, /*px_range=*/25.0f, 200, 80);
    EXPECT_FLOAT_EQ(r.shadow_dx_px, 10.0f);
    EXPECT_FLOAT_EQ(r.shadow_dy_px, 20.0f);
    EXPECT_FLOAT_EQ(r.soft_norm, 5.0f / 25.0f);  // soft_px / px_range
    // The box grows to hold the shadow reach (dy 20 + soft 5 down).
    EXPECT_GT(r.out_height, 80);
    EXPECT_GT(r.out_width, 200);
}

TEST(TextLayout, ResolveBackgroundRectPadsAndClampsRadius) {
    avf::TextStyleEm style;
    style.background_on = true;
    style.background_pad = 0.1f;       // 10 px each side at em=100
    style.background_radius = 5.0f;    // 500 px requested, must clamp to half-min
    const avf::ResolvedTextStyle r =
        avf::resolve_text_style(style, /*em=*/100.0f, /*px_range=*/25.0f,
                                /*tight_w=*/200, /*tight_h=*/80);
    ASSERT_TRUE(r.background_on);
    EXPECT_FLOAT_EQ(r.background.w, 220.0f);  // 200 + 2*10
    EXPECT_FLOAT_EQ(r.background.h, 100.0f);  // 80 + 2*10
    // Radius clamped to half the smaller side (100/2 = 50).
    EXPECT_FLOAT_EQ(r.background.radius, 50.0f);
    // Rect's top-left clears 0 (insets >= pad).
    EXPECT_GE(r.background.x, 0.0f);
    EXPECT_GE(r.background.y, 0.0f);
}

TEST(TextLayout, ResolveBackgroundClampsNegativePadAndRadius) {
    avf::TextStyleEm style;
    style.background_on = true;
    style.background_pad = -0.1f;
    style.background_radius = -0.5f;

    const avf::ResolvedTextStyle r =
        avf::resolve_text_style(style, /*em=*/100.0f, /*px_range=*/25.0f,
                                /*tight_w=*/200, /*tight_h=*/80);

    ASSERT_TRUE(r.background_on);
    EXPECT_FLOAT_EQ(r.background.w, 200.0f);
    EXPECT_FLOAT_EQ(r.background.h, 80.0f);
    EXPECT_FLOAT_EQ(r.background.radius, 0.0f);
    EXPECT_EQ(r.out_width, 200);
    EXPECT_EQ(r.out_height, 80);
}

TEST(TextLayout, ExpandToInkBoundsGrowsBoxAndShiftsQuads) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);
    const avf::TextLayout tight =
        avf::layout_text_block(face, atlas, "A", /*display_px=*/96.0f, {});
    ASSERT_EQ(tight.quads.size(), 1u);

    avf::InkInsets ins;
    ins.left = 3.0f; ins.top = 4.0f; ins.right = 5.0f; ins.bottom = 6.0f;
    const avf::TextLayout exp = avf::expand_to_ink_bounds(tight, ins);

    EXPECT_EQ(exp.out_width, tight.out_width + 8);    // 3 + 5
    EXPECT_EQ(exp.out_height, tight.out_height + 10);  // 4 + 6
    EXPECT_FLOAT_EQ(exp.quads[0].dst_x, tight.quads[0].dst_x + 3.0f);
    EXPECT_FLOAT_EQ(exp.quads[0].dst_y, tight.quads[0].dst_y + 4.0f);
    // Atlas refs untouched.
    EXPECT_EQ(exp.quads[0].atlas_x, tight.quads[0].atlas_x);
}

TEST(TextLayout, MeasureEmptyContentIsZero) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/6);
    const avf::TextBoxPx box =
        avf::measure_text_block(face, atlas, "", /*display_px=*/96.0f, {}, {});
    EXPECT_EQ(box.width, 0);
    EXPECT_EQ(box.height, 0);
}

TEST(TextLayout, MeasureMatchesTightLayoutWithoutStyle) {
    // The selection box (ADR-0003 demo Phase 2) is sized from measure_text_block.
    // With no style the ink insets are zero, so the measured box is exactly the
    // tight block — the same source rectangle the Compositor aspect-fits into the
    // Text Clip's dst_rect.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/6);
    const avf::TextLayout tight =
        avf::layout_text_block(face, atlas, "Hello", /*display_px=*/96.0f, {});
    ASSERT_GT(tight.out_width, 0);

    avf::GlyphAtlas atlas2(face, /*px_em=*/48, /*pad=*/6);
    const avf::TextBoxPx box = avf::measure_text_block(
        face, atlas2, "Hello", /*display_px=*/96.0f, {}, {});
    EXPECT_EQ(box.width, tight.out_width);
    EXPECT_EQ(box.height, tight.out_height);
}

TEST(TextLayout, MeasureGrowsWithOutline) {
    // An outline expands the rendered picture to its ink bounds, so the measured
    // box (and thus the canvas selection box) must grow with it.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/6);
    const avf::TextBoxPx plain =
        avf::measure_text_block(face, atlas, "Hello", /*display_px=*/96.0f, {}, {});

    avf::GlyphAtlas atlas2(face, /*px_em=*/48, /*pad=*/6);
    avf::TextStyleEm style;
    style.outline_width = 0.06f;  // a visible stroke
    const avf::TextBoxPx outlined = avf::measure_text_block(
        face, atlas2, "Hello", /*display_px=*/96.0f, {}, style);

    EXPECT_GT(outlined.width, plain.width);
    EXPECT_GT(outlined.height, plain.height);
}
