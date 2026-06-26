#include "avf/core/text_anim.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace avf {

namespace {
constexpr float kPi = 3.14159265358979323846f;
}  // namespace

TextAnimFrame compute_anim_frame(const TextAnim& anim,
                                 ClockTime clip_relative_t,
                                 float em_px,
                                 const std::vector<TextQuad>& quads) {
    TextAnimFrame out;
    out.per_glyph.reserve(quads.size());

    // A negative stagger_step would run the cascade backwards (last glyph
    // first) — out of scope for v1 (see issue 0038 deferred), clamp to 0 so a
    // sentinel value collapses to the lockstep path.
    const std::int64_t step_ns =
        std::max(anim.stagger_step.nanoseconds(), std::int64_t{0});

    for (const TextQuad& q : quads) {
        const ClockTime local_t{
            clip_relative_t.nanoseconds() -
            static_cast<std::int64_t>(q.stagger_index) * step_ns};

        const float s = anim.scale.empty() ? 1.0f
                                           : anim.scale.value_at(local_t);
        const float tx_em = anim.translate_x.empty()
                              ? 0.0f
                              : anim.translate_x.value_at(local_t);
        const float ty_em = anim.translate_y.empty()
                              ? 0.0f
                              : anim.translate_y.value_at(local_t);
        const float rot_deg = anim.rotation.empty()
                                ? 0.0f
                                : anim.rotation.value_at(local_t);

        // y-down texture coords: a clockwise rotation matrix is the standard
        // [cos −sin; sin cos] (CCW in math y-up = CW on a y-down screen).
        const float th = rot_deg * kPi / 180.0f;
        const float ct = std::cos(th);
        const float st = std::sin(th);

        GlyphAnim g;
        if (!anim.opacity.empty()) {
            // opacity is a [0,1] multiplier (text_anim.h); clamp so an
            // overshooting curve can't emit alpha outside the unit range.
            g.opacity = std::clamp(anim.opacity.value_at(local_t), 0.0f, 1.0f);
        }
        // Pivot → scale → rotate → translate (ADR-0034 order, per glyph).
        // M = R · S; t = pivot − M·pivot + anim_translate_px.
        g.m00 = s * ct;
        g.m01 = -s * st;
        g.m10 = s * st;
        g.m11 = s * ct;
        const float px = q.dst_x + q.dst_w * 0.5f;
        const float py = q.dst_y + q.dst_h * 0.5f;
        g.tx = px - (g.m00 * px + g.m01 * py) + tx_em * em_px;
        g.ty = py - (g.m10 * px + g.m11 * py) + ty_em * em_px;

        out.per_glyph.push_back(g);
    }
    return out;
}

namespace {

// Min/max keyframe value of a PropertyCurve (with linear interp the extrema
// are at keys, so a scan suffices). Empty curve falls back to `identity` —
// the caller passes 1.0 for scale, 0.0 for translate / rotation.
struct CurveRange { float lo, hi; };

CurveRange curve_range_or(const PropertyCurve& c, float identity) {
    if (c.empty()) return {identity, identity};
    float lo = c.keys().front().value;
    float hi = lo;
    for (const Keyframe& k : c.keys()) {
        lo = std::min(lo, k.value);
        hi = std::max(hi, k.value);
    }
    return {lo, hi};
}

// Does the closed interval [lo, hi] contain a point `phase + k·period`?
bool interval_hits(float lo, float hi, float phase, float period) {
    const float k = std::ceil((lo - phase) / period);
    return phase + k * period <= hi + 1e-6f;
}

// Max of |cos θ| / |sin θ| over a closed angle interval [lo, hi] (radians). cos
// peaks (±1) at θ = kπ, sin at θ = π/2 + kπ; if the interval straddles a peak
// the max is 1, otherwise it sits at an endpoint. This bounds a rotated glyph's
// axis-aligned half-extent from the rotation curve's ACTUAL value range — so a
// small wobble reserves a small margin instead of the blanket 45° half-diagonal
// (issue 0038 review A1). max(reach) ≤ hx·max|cos| + hy·max|sin| always holds
// (max of a sum ≤ sum of maxes), so the margin never under-reserves.
float max_abs_cos(float lo, float hi) {
    if (interval_hits(lo, hi, 0.0f, kPi)) return 1.0f;
    return std::max(std::abs(std::cos(lo)), std::abs(std::cos(hi)));
}
float max_abs_sin(float lo, float hi) {
    if (interval_hits(lo, hi, kPi * 0.5f, kPi)) return 1.0f;
    return std::max(std::abs(std::sin(lo)), std::abs(std::sin(hi)));
}

}  // namespace

AnimInsets compute_anim_extents(const TextAnim& anim,
                                float em_px,
                                int tight_w, int tight_h,
                                const std::vector<TextQuad>& quads,
                                float glow_px) {
    AnimInsets m;
    // 外发光 bloom reach reserved on every side, on top of the motion reach
    // (ADR-0039), so an animated glyph that flies out carries its glow.
    const float glow = std::max(glow_px, 0.0f);

    // Worst-case per-glyph half-extent under scale: take the larger of |scale|
    // bounds (negative scale = mirror; same reach). Empty scale ⇒ s_abs = 1,
    // so the transformed bound equals the untransformed bound and overflow
    // collapses to 0 when the quad is inside the tight box.
    const CurveRange scale_r = curve_range_or(anim.scale, 1.0f);
    const float s_abs = std::max(std::abs(scale_r.lo), std::abs(scale_r.hi));

    // Translate ranges in px (em → tex px). Empty ⇒ {0, 0}.
    const CurveRange tx_r = curve_range_or(anim.translate_x, 0.0f);
    const CurveRange ty_r = curve_range_or(anim.translate_y, 0.0f);
    const float tx_lo_px = tx_r.lo * em_px, tx_hi_px = tx_r.hi * em_px;
    const float ty_lo_px = ty_r.lo * em_px, ty_hi_px = ty_r.hi * em_px;

    // Rotation range (degrees → radians). The worst-case |cos|/|sin| over the
    // range bounds the rotated half-extent (see max_abs_cos/sin). Empty rotation
    // ⇒ {0, 0} ⇒ mc=1, ms=0 ⇒ axis-aligned reach, so static text keeps margin 0.
    const CurveRange rot_r = curve_range_or(anim.rotation, 0.0f);
    const float rot_lo = rot_r.lo * kPi / 180.0f;
    const float rot_hi = rot_r.hi * kPi / 180.0f;
    const float mc = max_abs_cos(rot_lo, rot_hi);
    const float ms = max_abs_sin(rot_lo, rot_hi);

    for (const TextQuad& q : quads) {
        const float hx = q.dst_w * 0.5f;
        const float hy = q.dst_h * 0.5f;
        const float cx = q.dst_x + hx;
        const float cy = q.dst_y + hy;

        // Axis-aligned half-extent of the scaled, rotated glyph box, bounded
        // from the rotation curve's value range rather than a blanket diagonal.
        const float reach_x = s_abs * (hx * mc + hy * ms) + glow;
        const float reach_y = s_abs * (hx * ms + hy * mc) + glow;

        // Per-side animated extreme = static reach + worst translate in that
        // direction (use min(0, .) on the rightward extreme: rightward motion
        // would only retract from the left side, not grow it).
        const float right  = cx + reach_x + std::max(0.0f, tx_hi_px);
        const float left   = cx - reach_x + std::min(0.0f, tx_lo_px);
        const float bottom = cy + reach_y + std::max(0.0f, ty_hi_px);
        const float top    = cy - reach_y + std::min(0.0f, ty_lo_px);

        m.right  = std::max(m.right,  right  - static_cast<float>(tight_w));
        m.left   = std::max(m.left,   -left);
        m.bottom = std::max(m.bottom, bottom - static_cast<float>(tight_h));
        m.top    = std::max(m.top,    -top);
    }

    m.left   = std::max(m.left,   0.0f);
    m.top    = std::max(m.top,    0.0f);
    m.right  = std::max(m.right,  0.0f);
    m.bottom = std::max(m.bottom, 0.0f);
    return m;
}

}  // namespace avf
