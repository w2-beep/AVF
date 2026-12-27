// Shared timeline clip description used by both video and audio track layers.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <string>
#include <vector>

#include "avf/api/editor.h"  // EffectInstance
#include "avf/core/clock_time.h"
#include "avf/core/property_curve.h"  // animated Opacity / Gain (ADR-0033)
#include "avf/core/text_anim.h"       // TextAnim (issue 0038)

namespace avf {
namespace android {

// One clip placed on the timeline. source_out == kClockTimeNone means "to the
// end of the source"; it is only allowed when the (sole) track holds a single
// clip (with multiple clips every clip needs an explicit source_out so timeline
// extents - and therefore gaps - are known without opening every decoder).
//
// `track_id` groups clips into tracks for the Mixer / Compositor fan-out
// (issue 0013 / 0014): clips with the same `track_id` belong to the same track
// and must not overlap; clips on DIFFERENT tracks are allowed to overlap and are
// summed (audio) / composited z-order (video). An empty `track_id` is treated as
// the implicit "track-0" - single-track callers that don't care can leave it unset.
//
// `gain` is consulted by AudioTrack only; 1.0 = unity, 0.0 = mute. Mixer-level
// summing is responsible for soft-limiting after gain is applied (ADR-0007).
//
// `opacity` is consulted by the video Compositor only; range [0.0, 1.0] clamped
// on use, 1.0 = fully opaque, 0.0 = fully transparent. The Compositor composites
// tracks bottom-up in track order ("over" blend) and weights each top-track
// contribution by this clip's opacity (ADR-0008, issue 0013).
struct TrackClip {
    // Clip Identity (CONTEXT "Clip Identity", ADR-0002 demo): the host-assigned
    // stable id carried from ClipDescriptor so a Timeline Reconcile can match a
    // desired clip to its already-open source. Empty on the legacy add path.
    std::string id;

    std::string track_id;
    std::string source_uri;
    ClockTime   source_in{0};
    ClockTime   source_out{kClockTimeNone};
    ClockTime   timeline_start{0};
    ClockTime   timeline_duration{kClockTimeNone};
    float       gain    = 1.0f;
    float       opacity = 1.0f;

    // Per-clip playback Speed (ADR-0017). 1.0 = unchanged. The clip's timeline
    // duration is DERIVED via ClipTimeMap from this Speed and the trim, not the
    // raw (source_out - source_in). Already clamped to [0.1, 10] by the
    // authoring layer (Editor::prepare); the tracks apply it faithfully.
    double      speed   = 1.0;

    // Still clip stored duration (ADR-0032 Freeze / ADR-0036 Text Clip). When
    // valid (> 0), this clip shows a fixed picture for this timeline duration
    // (stored, not derived); `source_out` / `speed` are ignored. A Freeze serves
    // it from an ordinary VideoTrackSource but holds the `source_in` frame across
    // the span (emit once, don't stream); AudioTrack contributes silence for the
    // duration. (Text Clip picture from a Text Pass arrives in a later slice.)
    ClockTime   still_duration{kClockTimeNone};

    // Text Clip content + style (ADR-0036). Non-empty `text.content` marks this a
    // Text Clip: it has no decodable `source_uri`; the Compositor's Text Pass
    // rasterizes `text` into a picture held across `still_duration` (a Text Clip
    // is always also a still). VideoTrack decodes nothing for it; AudioTrack
    // treats it as a silent still. Empty (default) leaves an ordinary media clip.
    TextSpec    text;

    // Per-glyph stagger animation for this Text Clip (issue 0038). Demuxed
    // from ClipDescriptor::text_anim. Empty (default) ⇒ Text Pass walks its
    // ADR-0036 §8 static cache fast path; non-empty ⇒ re-rasterised every
    // grid_t at `(grid_t - placed.timeline_start())` clip-relative time.
    TextAnim    text_anim;

    // Image Clip source (CONTEXT "Image Clip"). A non-empty `image.uri` makes
    // this the other kind of still clip: no media source, picture decoded by the
    // Compositor's Image Pass. VideoTrack decodes nothing for it (black
    // placeholder); AudioTrack treats it as a silent still. Empty (default)
    // leaves an ordinary media clip / Freeze / Text Clip.
    ImageSpec   image;

    // Per-clip Pitch Follow (声音变调, ADR-0017 / M1-03). Consulted by AudioTrack
    // only. false (default) = pitch preserved across Speed; true = pitch tracks
    // Speed via a 12·log2(Speed)-semitone transpose on the same AudioStretch
    // path, so output frame count and A/V timing are unchanged either way.
    bool        pitch_follow = false;

    // Normalised destination rectangle in output space [0..1], top-left
    // origin (UI convention, y-down) — see ClipDescriptor::DstRect for
    // semantics. {0,0,1,1} (default) means "fill the whole composite",
    // identical to pre-0024 behaviour. The Compositor reads this per-clip
    // at composite time via dst_rect_at(track_idx, t).
    float dst_x = 0.0f;
    float dst_y = 0.0f;
    float dst_w = 1.0f;
    float dst_h = 1.0f;

    // Per-clip Layout transform on top of the fitted dst_rect (ADR-0034). Uniform
    // scale about the fitted box centre, canvas-normalised translate (+y down),
    // clockwise rotation in degrees. Identity by default. The Compositor composes
    // these (or the curves below) into a model matrix via clip_model_matrix.
    float scale        = 1.0f;
    float translate_x  = 0.0f;
    float translate_y  = 0.0f;
    float rotation_deg = 0.0f;

    // Animated Property Curves (ADR-0033). Empty = use the matching scalar above
    // (degenerate constant). When non-empty the consuming layer evaluates the
    // curve at the clip's source-time: the Compositor reads `opacity_curve` and
    // the transform curves per frame, AudioTrack reads `gain_curve` per block.
    // Demuxed from ClipDescriptor::animated_properties at the editor boundary.
    PropertyCurve opacity_curve;
    PropertyCurve gain_curve;
    PropertyCurve scale_curve;
    PropertyCurve translate_x_curve;
    PropertyCurve translate_y_curve;
    PropertyCurve rotation_curve;

    // True iff this clip shows a fixed picture for a stored timeline duration
    // (Freeze, ADR-0032 / Text Clip, ADR-0036). Its source-time is constant
    // across the span, so the Compositor evaluates animated curves in
    // clip-relative timeline-time for it (render_plan_synth).
    [[nodiscard]] bool is_still() const noexcept {
        return still_duration.is_valid() && still_duration.nanoseconds() > 0;
    }

    // Per-clip effect chain (Clip Effect, ADR-0012). Applied by the Compositor
    // to THIS clip's picture while it is the active clip, in declaration order,
    // BEFORE any Effect Track span. Carrying it on the clip (alongside opacity /
    // dst_rect) is what lets effects switch per clip and stay identical between
    // preview and export — both pull the composited, effect-applied frame from
    // the Compositor rather than relying on a single sink-level chain.
    std::vector<EffectInstance> effects;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
