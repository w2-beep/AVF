// Editor — minimal timeline + compositor facade. Not a full NLE; scope is
// limited to "multiple clips per track + simple transitions + export".
//
// Current scope: MULTIPLE video tracks composited in z-order (issue 0013/0016),
// each sequencing multiple clips (issue 0012), previewed through the
// AndroidGLVideoSink (MediaCodec → SurfaceTexture → effects → display) with the
// Compositor pull-tree root (ADR-0003/0008). Clips are placed on the timeline by
// timeline_start, trimmed by [source_in, source_out); gaps render black; per-clip
// audio is mixed. Effect Track spans re-process the composite or one track
// (issue 0017/0018, ADR-0010). Modal export (issue 0015, ADR-0009) reuses the
// same Compositor + effects via start_export. The whole Editor surface is
// Android-only; the host build returns NotSupported.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/property_curve.h"
#include "avf/core/text_anim.h"
#include "avf/core/result.h"

namespace avf {

// A track's role in the timeline (issue 0016 / ADR-0010). Declaration order via
// add_track() is the z-order (bottom→top); kind selects how the track
// participates: a Video track's clips are composited (and their audio mixed),
// an Audio track is audio-only, an Effect track carries time-ranged effects
// instead of clips (Effect Track behaviour itself lands in issue 0017). Video
// is the default so the existing demo flow (no explicit declaration) keeps
// auto-appending media tracks.
enum class TrackKind { Video, Audio, Effect };

// One typed value bound to a single Effect Definition parameter (ADR-0012,
// issue 0019). The variant is intentionally OPEN: today only scalar / vec /
// color shapes are populated; sampler2D textures are a planned future kind for
// generative Effect Track effects (issue 0022) but deliberately not in the
// 0019 surface so the texture lifecycle problem stays out of this slice.
struct ParamValue {
    enum class Kind : std::uint8_t {
        Float = 1,  // v[0]
        Vec2  = 2,  // v[0..2)
        Vec3  = 3,  // v[0..3)
        Vec4  = 4,  // v[0..4)  — also used for RGBA color
    };

    Kind                  kind = Kind::Float;
    std::array<float, 4>  v{0.0f, 0.0f, 0.0f, 0.0f};

    ParamValue() = default;
    /*implicit*/ ParamValue(float x) noexcept : kind(Kind::Float), v{x, 0, 0, 0} {}

    static ParamValue make_float(float x) noexcept { return ParamValue{x}; }
    static ParamValue make_vec2(float x, float y) noexcept {
        ParamValue p; p.kind = Kind::Vec2; p.v = {x, y, 0, 0}; return p;
    }
    static ParamValue make_vec3(float x, float y, float z) noexcept {
        ParamValue p; p.kind = Kind::Vec3; p.v = {x, y, z, 0}; return p;
    }
    static ParamValue make_vec4(float x, float y, float z, float w) noexcept {
        ParamValue p; p.kind = Kind::Vec4; p.v = {x, y, z, w}; return p;
    }
    static ParamValue make_color(float r, float g, float b, float a = 1.0f) noexcept {
        return make_vec4(r, g, b, a);
    }

    [[nodiscard]] int component_count() const noexcept {
        return static_cast<int>(kind);
    }

    // Value equality (kind + the 4 components). Lets callers detect a param-only
    // edit — e.g. the reconcile gate spotting a transition whose shader params
    // changed while its name/duration stayed the same. Exact float compare is
    // intentional: params come from the authoring setters verbatim.
    friend bool operator==(const ParamValue& a, const ParamValue& b) noexcept {
        return a.kind == b.kind && a.v == b.v;
    }
    friend bool operator!=(const ParamValue& a, const ParamValue& b) noexcept {
        return !(a == b);
    }
};

// One use of an Effect Definition on the timeline (ADR-0012, issue 0019). A
// Clip Effect is an EffectInstance attached to a clip; an Effect Track span is
// an EffectInstance attached to a time range. `name` is one of
// available_effects(); `params` carries values for any of the definition's
// declared parameters and falls back to defaults for the rest, so an instance
// constructed from just a name (`"grayscale"`) always renders correctly.
//
// The implicit constructors from `string` / `const char*` are deliberate
// back-compat for callers that wrote `clip.effects = {"grayscale"}` before
// 0019; existing code keeps compiling with no behaviour change.
struct EffectInstance {
    std::string                       name;
    std::map<std::string, ParamValue> params;

    EffectInstance() = default;
    /*implicit*/ EffectInstance(const char* n) : name(n ? n : "") {}
    /*implicit*/ EffectInstance(std::string n) : name(std::move(n)) {}
    EffectInstance(std::string n, std::map<std::string, ParamValue> p)
        : name(std::move(n)), params(std::move(p)) {}
};

// One use of a Transition Definition at a clip boundary (ADR-0030). A Transition
// is a two-input effect, so this mirrors EffectInstance exactly: `name` selects
// the built-in Transition Definition (e.g. "dissolve", "wipe-right") and `params`
// overrides any of its declared parameters, falling back to the definition's
// defaults for the rest. The closed TransitionKind enum it replaces is retired —
// adding a transition is now a name + a GLSL definition, not an ordinal.
struct TransitionInstance {
    std::string                       name;
    std::map<std::string, ParamValue> params;

    TransitionInstance() = default;
    /*implicit*/ TransitionInstance(const char* n) : name(n ? n : "") {}
    /*implicit*/ TransitionInstance(std::string n) : name(std::move(n)) {}
    TransitionInstance(std::string n, std::map<std::string, ParamValue> p)
        : name(std::move(n)), params(std::move(p)) {}
};

// Which per-clip property a Property Curve animates (ADR-0033). Covers the pure
// scalars (Opacity, Gain) plus the Layout transform channels (Scale, TranslateX,
// TranslateY, Rotation, ADR-0034). Per-Effect-parameter channels can be added
// later without changing this list's shape.
enum class AnimChannel : std::uint8_t {
    Opacity,     // video, [0,1]
    Gain,        // audio, linear gain
    Scale,       // video, multiplier about the fitted box centre (1 = fit)
    TranslateX,  // video, canvas fraction; 1 = full width, right +
    TranslateY,  // video, canvas fraction; 1 = full height, down +
    Rotation,    // video, degrees, clockwise +
};

// One animated property on a clip (ADR-0033): a channel-tagged Property Curve.
// A clip carries zero or more; a channel with no AnimatedProperty uses the
// matching scalar field on ClipDescriptor as a constant (full back-compat).
struct AnimatedProperty {
    AnimChannel   channel = AnimChannel::Opacity;
    PropertyCurve curve;
};

// TextSpec — the content + style value that defines a Text Clip's picture
// (ADR-0036, issue 0034; CONTEXT "TextSpec"). A ClipDescriptor whose `text` has
// non-empty `content` is a Text Clip: it has no media source, is silent, and
// gets its picture from a Text Pass instead of a decoded source. Beyond content
// + fill it carries the 剪映-basic styling set (issue 0036): outline / shadow /
// background / alignment / spacing / wrap. All style MAGNITUDES are em-relative
// (a fraction of the type size's em) so they scale with the text and stay
// resolution-independent (ADR-0037); the lone exception is `wrap_width`, a
// fraction of the canvas WIDTH like a Layout coordinate.
struct TextSpec {
    // The string to render (multi-line UTF-8). Non-empty marks the owning clip a
    // Text Clip; empty (the default) leaves it an ordinary media clip. '\n'
    // forces a line break; lines also wrap at `wrap_width` when it is set.
    std::string content;

    // Registered font id (a future font-registration API); empty selects the
    // default bundled font. No fallback cascade in v1.
    std::string font_id;

    // Type size as a fraction of the Project Resolution canvas HEIGHT, so it is
    // resolution-independent (preview == export). Default ≈ a caption size.
    float size = 0.08f;

    // Fill colour, 0xRRGGBBAA. Default opaque white.
    std::uint32_t fill_rgba = 0xFFFFFFFFu;

    // Optional Gradient Fill (CONTEXT "Gradient Fill"). With fewer than 2 stops
    // the glyph interior is the solid `fill_rgba` above (the default); with >= 2
    // stops it is a whole-block linear gradient at `angle_deg` (visual degrees,
    // clockwise from +x), the colour at each fragment being its position along
    // the axis within the text block, anchored to the STATIC layout so per-glyph
    // animation moves letters without shifting their colour. Outline/shadow/
    // background stay solid (剪映 has no user-facing gradient stroke). Up to 8
    // stops are honoured; `position` is [0,1] along the axis.
    struct GradientStop {
        float         position = 0.0f;
        std::uint32_t rgba     = 0xFFFFFFFFu;
    };
    struct Gradient {
        float                     angle_deg = 90.0f;
        std::vector<GradientStop> stops;
    } gradient;

    // 描边: a coloured band straddling the glyph edge, drawn from the same MSDF
    // atlas (no re-raster, ADR-0037). `width` is an em fraction; 0 = no outline.
    struct Outline {
        float         width = 0.0f;
        std::uint32_t rgba  = 0x000000FFu;  // opaque black
    } outline;

    // 阴影: an offset, optionally soft-edged copy of the text drawn behind it.
    // `dx`/`dy`/`softness` are em fractions (dy>0 = down). v1 is a bounded
    // distance-band soft shadow, NOT a true gaussian blur (ADR-0037).
    struct Shadow {
        bool          enabled  = false;
        float         dx       = 0.0f;
        float         dy       = 0.0f;
        float         softness = 0.0f;
        std::uint32_t rgba     = 0x00000080u;  // 50% black
    } shadow;

    // 背景: a rounded rectangle drawn behind the whole text block. `radius` and
    // `padding` are em fractions of the block's tight box.
    struct Background {
        bool          enabled = false;
        std::uint32_t rgba    = 0x000000FFu;  // opaque black
        float         radius  = 0.0f;
        float         padding = 0.0f;
    } background;

    // 外发光 (CONTEXT "Glow", ADR-0039): a soft coloured bloom around the text,
    // a large-radius gaussian offscreen pre-pass (unlike the in-shader outline/
    // shadow bands) composited UNDER the text. `radius` is an em fraction (the
    // bloom reach beyond the outline); `intensity` scales the bloom's opacity.
    struct Glow {
        bool          enabled   = false;
        std::uint32_t rgba      = 0xFFFFFFFFu;  // opaque white
        float         radius    = 0.0f;          // em
        float         intensity = 1.0f;          // [0,1+] opacity multiplier
    } glow;

    // Horizontal alignment of lines within the block.
    enum class Align { Left, Center, Right };
    Align align = Align::Left;

    // 字间距: extra space between glyphs, em fraction (0 = natural).
    float letter_spacing = 0.0f;

    // 行距: multiplier of the natural line height (1.0 = single-spaced).
    float line_spacing = 1.0f;

    // Optional wrap width as a fraction of the canvas WIDTH (0 = no wrapping,
    // break only on explicit '\n').
    float wrap_width = 0.0f;
};

// Copy the STYLE fields of `src` onto `dst` — everything a live restyle changes
// (fill / gradient / outline / shadow / background / glow / align / spacing /
// wrap) but NOT the identity of the text (content / font_id / size). Shared by
// the host restyle path (Editor::set_clip_text_style, which mirrors it into the
// reconcile set) and the live hot path (Compositor::set_clip_text_style) so the
// two can never drift to copying a different field set.
void apply_text_style_fields(TextSpec& dst, const TextSpec& src) noexcept;

// Image Clip source (CONTEXT "Image Clip"). The other kind of still clip whose
// picture comes from outside the timeline's decoded media: a non-empty `uri`
// makes the owning clip an Image Clip — no `source_uri` (so the demux never
// touches it), silent, picture decoded ONCE by the Image Pass (stb_image) into
// one RGBA texture that flows through the ordinary Compositor Layout/opacity/
// composite path exactly like a video frame or a Text Pass picture. Empty (the
// default) leaves it an ordinary media clip. Mirrors TextSpec's role. See
// is_image_clip().
struct ImageSpec {
    // Absolute path to the image file to decode (jpg/png/etc, per stb_image).
    std::string uri;
};

struct ClipDescriptor {
    // Clip Identity (CONTEXT "Clip Identity", ADR-0002 demo): the host-assigned
    // stable id that names this Clip across edits, so a Timeline Reconcile can
    // tell "the same Clip was trimmed/moved" from "a different Clip replaced it".
    // Empty on the legacy add-only path (no reconcile); set by the reconcile
    // entrypoint. Not part of the rendered result — purely a reuse key.
    std::string id;

    std::string track_id;
    std::string source_uri;

    // Source-time trim: the half-open interval [source_in, source_out) within
    // the clip's OWN media that this clip plays. source_out == kClockTimeNone
    // means "to the end of the source" (resolved at prepare from the source
    // duration). The clip's on-screen length is (source_out - source_in).
    ClockTime   source_in{0};
    ClockTime   source_out{kClockTimeNone};

    // Position on the global timeline where source_in is placed. Clips on one
    // track must NOT overlap (prepare() rejects overlaps); gaps between clips
    // are allowed and render black.
    ClockTime   timeline_start{0};

    // Effect chain applied to this clip's picture in declaration order (issue
    // 0019 / ADR-0012). Each entry is an EffectInstance — name + per-param
    // values; missing values fall back to the Effect Definition's defaults.
    // Implicit string conversion means historical `effects = {"grayscale"}`
    // still compiles unchanged. Unknown names cause prepare() to fail.
    std::vector<EffectInstance> effects;

    // Linear audio gain applied to this clip's samples in the canonical domain
    // before the Mixer sums tracks (ADR-0007). 1.0 = unity; 0.0 = mute. Values
    // > 1.0 are allowed but the multi-track sum is soft-limited downstream so
    // amplifying past clipping costs headroom rather than producing wraparound.
    float gain = 1.0f;

    // Per-clip playback Speed (ADR-0017). 1.0 = unchanged; 2.0 plays the source
    // twice as fast so the clip occupies HALF its untrimmed timeline length;
    // 0.5 = half speed. The clip's timeline duration is DERIVED from this (and
    // the trim), not the raw (source_out - source_in). Clamped to [0.1, 10] at
    // prepare. Whether pitch tracks Speed is governed by `pitch_follow` below.
    // M1 supports a single uniform Speed per clip.
    double speed = 1.0;

    // Stored duration of a STILL clip (ADR-0032 / ADR-0036). When valid (> 0)
    // this clip shows a fixed picture for exactly this timeline duration, which
    // is STORED not derived, so `source_out` / `speed` are ignored. Two kinds of
    // still clip share this field:
    //   - Freeze (剪映's 定格): with a media source, holds the single frame at
    //     `source_in` (its time map is a constant remap; VideoTrack holds that
    //     frame instead of streaming forward).
    //   - Text Clip (文字/字幕): with a non-empty `text` and no source, shows the
    //     Text Pass picture.
    // Either way the clip is silent across the span. Default kClockTimeNone = an
    // ordinary streaming clip.
    ClockTime still_duration{kClockTimeNone};

    // Text Clip content + style (ADR-0036, issue 0034). A non-empty
    // `text.content` makes this a Text Clip: no `source_uri`, silent, picture
    // from a Text Pass, occupying its `still_duration` on a video track. Empty
    // (the default) leaves it an ordinary media clip. See is_text_clip().
    TextSpec text;

    // Per-glyph animation (ADR-0036 §9 / ADR-0038 / issue 0038; CONTEXT
    // TextAnim). Parallel to TextSpec, orthogonal to the whole-block Property
    // Curves below — five channels (opacity / scale / translate_x|y /
    // rotation) plus a single stagger_step that phase-shifts each glyph's
    // local time. Empty (default) ⇒ ADR-0036 §8 static cache fast path; non-
    // empty ⇒ the Text Pass evaluates it per frame in clip-relative time and
    // re-renders without caching.
    TextAnim text_anim;

    // Image Clip source (CONTEXT "Image Clip"). A non-empty `image.uri` makes
    // this an Image Clip: no `source_uri`, silent, picture from the Image Pass,
    // occupying its `still_duration` on a video track. Empty (the default)
    // leaves it an ordinary media clip / Freeze / Text Clip. See
    // is_image_clip(); mutually exclusive with `text`.
    ImageSpec image;

    // Reverse (剪映's 倒放, ADR-0031). When true, this clip plays its trimmed
    // source span BACKWARDS. Realised by materialising a reversed rendition of
    // the WHOLE source (same duration), then playing that file forward with the
    // trim mirrored ([in,out) -> [D-out, D-in)) — so a reversed clip is an
    // ordinary forward clip downstream and composes with Speed / trim / effects
    // / transitions. The rendition is produced by Editor::materialize_reversals()
    // (host-triggered, async) into the work dir; prepare() FAILS if a reversed
    // clip's rendition is missing. Default false = forward. Ignored for Freeze.
    bool reversed = false;

    // Per-clip Pitch Follow (剪映's 声音变调, ADR-0017 / M1-03). Default OFF =
    // pitch preserved as Speed changes (the common path). ON = pitch tracks
    // Speed (faster is higher-pitched, the "chipmunk" effect), realised through
    // the same AudioStretch path as a 12·log2(Speed)-semitone transpose, so the
    // output frame count — and therefore clip timeline duration and A/V sync —
    // is identical to the off case. Orthogonal to Speed magnitude.
    bool pitch_follow = false;

    // Per-clip video opacity for the Compositor's "over" blend (ADR-0008,
    // issue 0013). Range [0.0, 1.0] (clamped on use); 1.0 = fully opaque,
    // 0.0 = fully transparent (lower tracks show through). Track order is the
    // z-order — later tracks composite on top — and `opacity` weights the
    // top-track contribution at each pixel. No-op for audio Mixer.
    float opacity = 1.0f;

    // Per-clip destination rectangle in NORMALISED output space [0..1]
    // (issue 0024) — the sub-rect of the final composite this clip's picture
    // is drawn to. Coordinates use a top-left origin (UI / CapCut convention,
    // NOT GL's bottom-left): x grows right, y grows DOWN; w/h are the rect's
    // size. {0,0,1,1} (default) = full screen, identical to pre-0024
    // behaviour, so existing callers see no change.
    //
    // Examples:
    //   - top-right 30% PIP with 5% margins: {0.65f, 0.05f, 0.30f, 0.30f}
    //   - lower third caption strip:        {0.00f, 0.80f, 1.00f, 0.20f}
    //
    // The clip's source picture is aspect-FITTED into the rect: it is scaled to
    // fit while preserving the source's own aspect ratio, then centered with
    // letterbox/pillarbox inside the rect (core fit_clip_viewport, ADR-0016/
    // 0024). This is why a full-screen clip whose aspect differs from the
    // Project Resolution canvas is not distorted. Cover mode and rotation are
    // out of scope and tracked separately.
    //
    // Honoured uniformly by Preview and Export, single- and multi-track alike —
    // every path composites through the Compositor FBO (ADR-0016), so Preview
    // and Export agree pixel-for-pixel. No-op for audio.
    struct DstRect {
        float x = 0.0f;  // top-left X in [0..1]
        float y = 0.0f;  // top-left Y in [0..1]   (top-down)
        float w = 1.0f;  // width  in [0..1]
        float h = 1.0f;  // height in [0..1]

        [[nodiscard]] bool is_full_screen() const noexcept {
            return x == 0.0f && y == 0.0f && w == 1.0f && h == 1.0f;
        }
    };
    DstRect dst_rect;

    // Per-clip Layout transform (剪映 基础变换, ADR-0033/0034): a SIMILARITY
    // transform layered on top of the aspect-fitted dst_rect. `scale` is a
    // uniform multiplier about the fitted box centre (1 = fit, 2 = double, content
    // outside the canvas is clipped); `translate_x/y` shift in canvas-normalised
    // units (1 = a full canvas dimension; +x right, +y DOWN, matching the Layout
    // top-left convention); `rotation_deg` rotates clockwise about the centre.
    // Defaults are identity, so existing clips are unchanged. Shape is preserved
    // (no shear / non-uniform stretch). No-op for audio. Each is also an
    // AnimChannel, so it can be keyframed via `animated_properties`.
    float scale        = 1.0f;
    float translate_x  = 0.0f;
    float translate_y  = 0.0f;
    float rotation_deg = 0.0f;

    // Keyframe animation (ADR-0033). Each entry animates one channel as a Property
    // Curve of source-time; channels with no entry use the scalar fields above as
    // constants. Keyframes are source-time anchored, so they stick to content
    // under trim / Speed / Reverse (mirrored at prepare). Honoured channels:
    // Opacity + Gain (audio) + the Layout transform (Scale / TranslateX /
    // TranslateY / Rotation).
    std::vector<AnimatedProperty> animated_properties;

    // A Text Clip is marked by non-empty text content (ADR-0036): no media
    // source, picture from a Text Pass.
    [[nodiscard]] bool is_text_clip() const noexcept {
        return !text.content.empty();
    }

    // An Image Clip is marked by a non-empty image uri (CONTEXT "Image Clip"):
    // no media source, picture from an Image Pass. Mutually exclusive with a
    // Text Clip.
    [[nodiscard]] bool is_image_clip() const noexcept {
        return !image.uri.empty();
    }

    // A still clip holds a fixed picture for a stored timeline duration — a
    // Freeze, a Text Clip, or an Image Clip (ADR-0032 / ADR-0036) — rather than
    // streaming.
    [[nodiscard]] bool is_still() const noexcept {
        return still_duration.is_valid() && still_duration.nanoseconds() > 0;
    }
};

struct ExportConfig {
    std::string output_url;
    std::string video_encoder = "h264";
    std::string audio_encoder = "aac";
    int         video_bitrate = 8'000'000;
    int         audio_bitrate = 192'000;
    int         width         = 1920;
    int         height        = 1080;
    int         framerate     = 30;
};

class Editor {
 public:
    Editor();
    ~Editor();

    Editor(const Editor&)            = delete;
    Editor& operator=(const Editor&) = delete;

    // Declare a track and its place in the z-order: declaration order is the
    // compositing order (bottom→top), later-declared tracks composite on top
    // (issue 0016). `kind` selects the track's role (default Video). Re-adding
    // an already-declared id is a no-op that does not change its position.
    // Clips reference an already-declared track; an add_clip() to an
    // undeclared track_id auto-appends a Video track at the top of the stack
    // (back-compat), so callers that never declare tracks keep working.
    Result<void> add_track(const std::string& track_id,
                           TrackKind kind = TrackKind::Video);
    Result<void> remove_track(const std::string& track_id);

    Result<void> add_clip(ClipDescriptor descriptor);

    // Drop the entire authored timeline state — every clip, the declared track
    // stack, Effect Track spans and Transitions — without touching a prepared
    // preview graph (sinks, worker, EGL, surface all stay alive). This is the
    // host's "start a fresh desired timeline" primitive for a Timeline Reconcile
    // (ADR-0002 demo): clear, re-add the whole desired clip set with stable
    // Clip Identities, then call reconcile() to apply it in place. A no-op on an
    // editor that has nothing added yet.
    Result<void> clear_clips();

    // Add a time-ranged effect to an Effect Track (issue 0017 / 0018 /
    // ADR-0010).
    //
    // `effect_track_id` names the owning Effect Track (auto-declared as a
    // TrackKind::Effect track if absent; an id already declared as a non-
    // Effect track is rejected).
    //
    // `effect.name` must be one of available_effects(); per-param values in
    // `effect.params` override the definition's defaults (issue 0019). The
    // span covers timeline-time [start, end).
    //
    // `target_track_id` selects the span's **scope** (ADR-0010, the explicit
    // 作用对象 axis):
    //   - empty (default) → `global`: while the playhead is inside the span,
    //     the WHOLE composited frame is re-processed by the effect.
    //   - non-empty       → `track:<id>`: the effect runs only on that one
    //     declared track's picture, BEFORE it is composited with the others.
    //     The id must reference a track declared via add_track() (or auto-
    //     declared by add_clip()); referencing the owning Effect Track or an
    //     unknown id is rejected.
    //
    // Outside the span the effect is a pass-through. Call before prepare().
    //
    // `span_id` is the Effect Segment's stable, host-assigned id (ADR-0046).
    // Empty = anonymous (not hot-settable); a non-empty id lets
    // set_effect_span_param target this span for a live 强度 drag.
    Result<void> add_effect_span(const std::string& effect_track_id,
                                 EffectInstance effect,
                                 ClockTime start, ClockTime end,
                                 const std::string& target_track_id = "",
                                 const std::string& span_id = "");

    // Hot param setter for one Effect Segment (ADR-0046): overwrite `key`'s value
    // on the span named by `span_id`, live, with NO teardown/rebuild — the next
    // synthesised frame reflects it (the setClipTransform hot-path, ADR-0003;
    // amends ADR-0012's deferred live setter). Updates the descriptor too so a
    // later Rebuild reproduces the value. Drives the 强度 slider under the
    // latency-and-hot-update rule (live = no undo; host folds one undo on
    // release). Fails if no prepared timeline or no span with that id.
    Result<void> set_effect_span_param(const std::string& span_id,
                                       const std::string& key, ParamValue value);

    // Add a boundary Transition between two adjacent clips on one track
    // (ADR-0029, 剪映-style). The window of width `duration` (D) straddles the
    // boundary symmetrically — [T0 - D/2, T0 + D/2] — and does NOT ripple: the
    // total timeline length is unchanged. In the lead-in half the outgoing clip
    // plays real frames while the incoming clip's FIRST frame is frozen; in the
    // lag half the incoming clip plays while the outgoing clip's LAST frame is
    // frozen. Audio is a hard cut at the boundary (no crossfade).
    //
    // `track_id` names the track (empty = the implicit "track-0"); identified
    // the same way as clips. `after_clip_index` is the OUTGOING clip's index
    // within that track's clips ordered by timeline_start — the transition sits
    // on the boundary between it and the next clip. `transition` selects the
    // Transition Definition by name (e.g. "dissolve") + optional params
    // (ADR-0030); `transition.name` must be one of available_transitions().
    // `duration` must be > 0 and is validated at prepare() / start_export()
    // against the two clips (it must fit each half, and adjacent transitions
    // must not overrun a shared clip). Call before prepare().
    Result<void> add_transition(const std::string& track_id,
                                std::size_t after_clip_index,
                                TransitionInstance transition,
                                ClockTime duration);

    Result<void> set_preview_surface(void* native_surface);

    // Live-rebind the preview surface on an ALREADY-PREPARED editor WITHOUT a
    // teardown/rebuild — the host calls this when Android destroys + recreates
    // the preview SurfaceView's Surface (app background→foreground, or a media-
    // picker Activity round-trip). Unlike set_preview_surface (rejected after
    // prepare), this keeps the Compositor, decoders, the timeline and the
    // playhead alive and only swaps the GL sink's window EGLSurface in place,
    // re-presenting the current frame — so the picture returns with no black gap
    // and no timeline reload. Pass nullptr when the Surface is DESTROYED (detaches
    // the sink so it stops drawing to a dead window) and the new handle when it is
    // recreated. Before prepare() it just records the window (== set_preview_
    // surface). Android-only; the host build returns NotSupported.
    Result<void> rebind_preview_surface(void* native_surface);

    // Set the timeline's composition rate (project fps) — the fixed rate at
    // which preview produces composited frames, independent of any source's
    // frame rate (ADR-0011). The playhead is sampled once per composition tick;
    // sources faster than this are sub-sampled, slower ones repeat. Default 30.
    // Clamped to [1, 240]. Takes effect on the next play(); safe any time.
    Result<void> set_project_fps(int fps);

    // Set the Project Resolution — the composition canvas size both Preview and
    // Export render at (ADR-0016). Layouts (dst_rect) are normalised against it;
    // it is NOT derived from any source video. Export composites at this size
    // then resamples into the ExportConfig encoder resolution. Pass <= 0 for
    // either dim to fall back to the fixed default (720x1280). Call before
    // prepare() / start_export(); a change while prepared rebuilds the canvas.
    Result<void> set_project_resolution(int width, int height);

    // Register the default font used to rasterize Text Clips (ADR-0036). `bytes`
    // is an in-memory TTF/OTF; the engine keeps it for the Text Pass. v1 supports
    // a single default font (TextSpec::font_id is ignored). Call before prepare()
    // if the timeline contains Text Clips; without it Text Clips render nothing.
    Result<void> set_default_font(std::vector<unsigned char> bytes);

    // The ink-expanded pixel size of a Text Clip's rendered picture (ADR-0003
    // demo Phase 2): exactly the Text Pass OUTPUT texture a STATIC `spec` would
    // produce on a `canvas_w`×`canvas_h` canvas — i.e. the source rectangle the
    // Compositor aspect-fits into the clip's dst_rect. The host uses it to size
    // the canvas selection box so it hugs the rendered text (like source pixel
    // dimensions do for a video clip). Pure CPU (no GL); needs a font registered
    // via set_default_font(). Returns InvalidState without a font, InvalidArgument
    // for empty content / non-positive canvas.
    struct TextMeasure {
        int width  = 0;
        int height = 0;
    };
    [[nodiscard]] Result<TextMeasure> measure_text(const TextSpec& spec,
                                                   int canvas_w,
                                                   int canvas_h) const;

    // --- Timeline Filmstrip (ADR-0044) -------------------------------------
    // Report the timeline's currently VISIBLE time range and zoom so the engine
    // fills each track's Filmstrip Cache (a GPU thumbnail-texture store) across
    // that range at the matching Thumbnail Ladder rung. The fill reuses the same
    // background sweep as the Scrub Cache (no extra decoder) and runs only while
    // paused/idle, refining behind scroll/zoom; already-cached thumbnails are
    // reused so stretching only fills newly exposed gaps. This drives FILL only;
    // presenting the thumbnails into a Filmstrip Surface is a separate step.
    // `px_per_sec` is the host's timeline zoom (pixels per timeline-second) and
    // selects the Ladder rung. An empty range (visible_hi <= visible_lo) or
    // px_per_sec <= 0 disables Filmstrip fill. Safe before or after prepare()
    // (a pre-prepare call is applied when the timeline is built). High-frequency;
    // the host should debounce pan/zoom. Android-only; host build returns
    // NotSupported.
    Result<void> set_filmstrip_view(ClockTime visible_lo, ClockTime visible_hi,
                                    double px_per_sec);

    // ADR-0044 addendum (剪映 跟手): push a live, uncommitted trim PREVIEW for the
    // clip `clip_id` while the host drags a trim handle so the Filmstrip band
    // FOLLOWS the finger — shrinking hides trimmed thumbnails, extending reveals
    // the newly-exposed source (served from the source-keyed cache, refined by the
    // sweep). It overrides ONLY the filmstrip's view of the clip; the preview /
    // playback path is untouched. Pass the clip's live placement: `timeline_start`,
    // `source_in`, `source_out`, and (for a Freeze / Image) `still_duration` valid
    // (> 0) to select the constant-hold map, else a normal [in,out]×`speed` map.
    // `active=false` clears the preview; the commit that ends the drag reconciles
    // and clears it automatically, so there is no flash. High-frequency; the host
    // should throttle to ~display cadence. Android-only; host returns NotSupported.
    Result<void> set_filmstrip_trim(const std::string& clip_id, bool active,
                                    ClockTime timeline_start, ClockTime source_in,
                                    ClockTime source_out, ClockTime still_duration,
                                    double speed);

    // ADR-0044 (double-buffer anchor): set the Filmstrip Anchor for double-buffer
    // target `k` — the timeline-time renderer `k` tiles its band around. `k`∈{0,1}
    // is the Main band A/B, {2,3} the Overlay band A/B (ADR-0044 addendum). The host
    // renders the next anchor into the SPARE surface and swaps it in flash-free once
    // Anchor Presented fires (AVF-Demo ADR-0007). Un-debounced and cheap.
    // Android-only; host returns NotSupported.
    Result<void> set_filmstrip_anchor(int k, ClockTime center);

    // ADR-0044 addendum (Overlay Filmstrip Band): declare the overlay-lane rows the
    // single Overlay band (k=2,3) tiles into. Each lane binds an overlay track_id to
    // its row rect [y, y+h) in Overlay-Surface pixels; the engine tiles that track's
    // thumbnails there, sharing the Main band's horizontal (time) transform. ONE
    // band covers all lanes (per-region, not per-lane) so the surface count stays 4.
    // The host owns vertical scroll (surface translationY) and re-pushes the layout
    // when lane rows change. Android-only; host returns NotSupported.
    struct FilmstripOverlayLane {
        std::string track_id;
        float       y = 0.0f;   // row top, px, in the Overlay Surface
        float       h = 0.0f;   // row height, px
    };
    Result<void> set_filmstrip_overlay_layout(
        const std::vector<FilmstripOverlayLane>& lanes);

    // ADR-0044: attach host Filmstrip Surface `k` (0/1) — one of TWO output windows
    // (an ANativeWindow*, nullptr detaches) beside the Preview Surface, where the
    // engine's two FilmstripRenderers (double-buffer) present tiled Filmstrip Cache
    // thumbnails. set_filmstrip_surface stashes the window (safe before prepare;
    // adopted when the timeline is built); rebind_filmstrip_surface swaps/detaches a
    // live surface on the render thread (Compose surface destroyed/recreated), like
    // rebind_preview_surface. Android-only; host build returns NotSupported.
    Result<void> set_filmstrip_surface(int k, void* native_surface);
    Result<void> rebind_filmstrip_surface(int k, void* native_surface);

    // --- Timeline preview (ADR-0004 go-forward API) ------------------------
    // prepare() opens the (first) clip for random access WITHOUT starting
    // playback. It builds the lean preview graph — a standalone audio push
    // branch that provides the master clock, plus the GL video sink brought up
    // for EGL/present only — and starts a single timeline worker that owns the
    // clip's VideoTrackSource (sharing the sink's GL context). Video is decoded by
    // the VideoTrackSource and presented as a 2D texture (with effects). After
    // prepare(), seek() lands the exact frame while paused: the
    // "import → seek without preview" flow. Idempotent. Android-only.
    Result<void> prepare();

    // Seek the prepared timeline to source-time T. State-dependent: while
    // paused it lands on the exact frame covering T (with effects) and holds;
    // while playing it lands on T and auto-resumes from there with audio
    // re-anchoring (issue 0006). Calls coalesce (latest target wins) and run
    // single-flight on the timeline worker, so the UI may call it as fast as
    // the user drags. Requires prepare() first.
    //
    // `interactive` (ADR-0013) selects the paused-seek present policy:
    //   - true  (default): present immediately, falling back to the nearest
    //     Scrub Cache Proxy Frame when the exact decode isn't ready, then
    //     converge to exact in place. Smooth for continuous dragging.
    //   - false: a committed/discrete landing (e.g. tap, drag release). Briefly
    //     wait for the exact decode and present THAT — no intermediate proxy at
    //     a coarse-grid time, so the picture doesn't visibly jump on settle.
    Result<void> seek(ClockTime position, bool interactive = true);

    // Clock-paced play/pause of the prepared timeline (issue 0005, ADR-0004).
    // play() starts the standalone audio branch (the master clock) and advances
    // the timeline cursor at frame rate paced off that clock, presenting
    // VideoTrackSource frames (with effects) through the 2D path — seamless from the
    // last seeked frame, no backward keyframe jump. pause() stops the advance
    // and HOLDS the current frame without flushing: the decoder parks under
    // back-pressure so resume is instant (no re-decode). Both require prepare().
    // play-from-arbitrary-T with audio re-anchor (seek-while-playing) is 0006;
    // 0005 plays forward from the current cursor (clean case: from 0).
    Result<void> play();
    Result<void> pause();

    // Frame-step the prepared timeline while paused (issue 0007, ADR-0004).
    // step(+n) advances n frames forward, step(-n) n frames backward, by exact
    // decoded neighbour frames (frame-rate independent — correct on VFR clips),
    // NOT a fixed ms offset. Requires prepare(). Paused-only: returns
    // InvalidState while playing (the UI pauses first; seek is the
    // play-time cursor move). Rapid repeated calls accumulate (signed) and
    // coalesce on the timeline worker, so the net displacement is applied;
    // step(0) is a no-op. Stepping forward past EOS holds the last frame;
    // stepping backward past the start clamps to the first frame. A step while
    // paused moves the cursor, so a following play() re-anchors audio to it
    // (same path as a paused seek).
    Result<void> step(int frames);

    // Timeline Reconcile (ADR-0002 demo): apply the CURRENT authored clip set to
    // an already-prepared editor IN PLACE, keeping the preview surface, worker
    // threads, EGL context and the playhead — instead of the cold teardown +
    // recreate a fresh Editor + prepare() costs (surface re-handshake, thread
    // respawn, a black gap). Usage is declarative: clear_clips(), re-add the
    // whole desired timeline with stable Clip Identities, then reconcile().
    //
    // v1 warm-rebuilds the Compositor + Mixer clip set on the timeline worker
    // (decoders re-open) and re-anchors audio; reusing unchanged clips' open
    // decoders (the compute_reconcile_plan diff) is a later optimisation behind
    // this same entrypoint. After a reconcile the editor is PAUSED, landed on
    // `playhead` (the host-owned authoritative cursor) clamped to the new
    // duration. The host's playhead — not the engine's last-presented frame — is
    // the source of truth: an interactive scrub moves the host cursor ahead of
    // the last committed frame, so landing on the stale internal cursor would
    // jump the preview backwards. Pass kClockTimeNone to fall back to the
    // engine's last-applied position (legacy callers). Returns InvalidState if
    // not prepared and InvalidArgument if the new timeline is malformed — the
    // host then falls back to a full rebuild. Requires prepare() first.
    // Android-only.
    Result<void> reconcile(ClockTime playhead = ClockTime{kClockTimeNone});

    // Live-set one clip's static Layout transform by Clip Identity, WITHOUT a
    // reconcile or rebuild (ADR-0003 demo: canvas direct manipulation). The
    // timeline worker re-parameterises the matching live clip's static
    // scale/translate/rotation (dropping any transform curve so the scalars are
    // authoritative) and re-composites: a repaint when paused, naturally every
    // tick when playing — so dragging the clip on the canvas tracks the finger
    // with no decoder touch. The host streams this per gesture-move and only
    // commits the final value into its own immutable timeline on gesture end
    // (no rebuild — the value is already live). `scale` is the multiplier about
    // the fitted-box centre, `translate_x/y` canvas-normalised fractions (right/
    // down +), `rotation_deg` clockwise. Returns InvalidState if not prepared,
    // NotFound if no live clip carries `id`. Requires prepare(). Android-only.
    Result<void> set_clip_transform(const std::string& id, float scale,
                                    float translate_x, float translate_y,
                                    float rotation_deg);

    // Live-set one Text Clip's STYLE + dst rect by Clip Identity, WITHOUT a
    // reconcile or rebuild (剪映 实时调样式 热路径; sibling of set_clip_transform).
    // The timeline worker overwrites the matching live clip's `text` style fields
    // (fill / gradient / outline / shadow / background / glow / align / spacing)
    // from `style` — keeping content / size / font — AND its dst rect, then
    // re-composites: a repaint when paused, naturally every tick when playing.
    //
    // The dst is carried because size-affecting style (描边/阴影/发光/背景 粗细) grows
    // the Text Pass output texture (expand_to_ink_bounds insets), which the
    // compositor aspect-fits into dst — so a FIXED dst would shrink the glyphs.
    // The host rescales dst by the picture-box growth (proportional, about its
    // centre) so the 字号 holds; both the texture re-raster (Text Pass cache miss
    // on content+style) and the new dst land on the SAME composite, no flicker.
    // For style that doesn't change the box (颜色/渐变角度/对齐/间距) the host passes
    // the unchanged dst (a no-op). No decoder touch, no timeline diff. The host
    // streams this per slider-move for instant feedback and reconciles only on
    // commit (to collapse one undo). Returns InvalidState if not prepared,
    // NotFound if no live clip carries `id`. Requires prepare(). Android-only.
    Result<void> set_clip_text_style(const std::string& id, const TextSpec& style,
                                     float dst_x, float dst_y,
                                     float dst_w, float dst_h);

    // Live-set ONE Boundary Transition's window width by identity, WITHOUT a
    // reconcile or rebuild (剪映 转场时长 热路径; sibling of set_clip_transform).
    // The timeline worker overwrites the matching live transition's `duration`
    // on the running Compositor and re-composites: a repaint when paused,
    // naturally every tick when playing. The blend window half-widths are read
    // per-composite, so dragging the duration slider tracks the finger with no
    // decoder touch, no timeline diff, no re-prewarm (the frozen boundary frames
    // are fixed at the cut). `track_id` + `after_clip_index` identify the
    // transition exactly as add_transition. The host streams this per slider-move
    // and reconciles only on commit (to collapse one undo). Returns InvalidState
    // if not prepared, NotFound if no live transition matches. Requires prepare().
    // Android-only.
    Result<void> set_transition_duration(const std::string& track_id,
                                         std::size_t after_clip_index,
                                         ClockTime duration);

    // Duration of the prepared clip (kClockTimeNone until prepared).
    [[nodiscard]] ClockTime duration() const;

    // Current timeline playhead — the last frame applied by the timeline
    // worker (seek / step / paced play). Returns kClockTimeNone until the
    // first frame has been presented. Returns ClockTime directly (never an
    // InvalidState error) so a UI poll loop can pull cheaply without branching
    // on Result. Safe to call from any thread.
    [[nodiscard]] ClockTime position() const;

    // Built-in effect names available to ClipDescriptor::effects. Stable
    // across the process. Platform-agnostic enumerator: on non-Android
    // builds the list is empty (preview is Android-only in P1).
    [[nodiscard]] std::vector<std::string> available_effects() const;

    // Built-in Transition Definition names available to add_transition
    // (ADR-0030). Stable across the process; empty on non-Android builds.
    [[nodiscard]] std::vector<std::string> available_transitions() const;

    // --- Scrub Cache (ADR-0013/0014/0015) ----------------------------------
    // Total resident proxies summed over all tracks (debug / fill progress).
    // The fill itself is driven entirely by the C++ core (ADR-0014 GPU
    // downscale + ADR-0015 sliding window), so the platform layer never has
    // to push proxies in. Returns 0 if not prepared.
    [[nodiscard]] std::size_t scrub_proxy_count() const;

    using ProgressCallback = std::function<void(double normalized_progress)>;
    using DoneCallback     = std::function<void(bool success, const std::string& message)>;

    Result<void> start_export(ExportConfig config,
                              ProgressCallback progress_cb,
                              DoneCallback     done_cb);

    // --- Reverse (倒放, ADR-0031) ------------------------------------------
    // Where the engine writes derived media (reversed renditions). Must be a
    // host-owned, writable directory (typically the app cache dir). Set before
    // materialize_reversals() / prepare(); the engine never deletes from it
    // (cleanup is the host's). Reversed renditions land under <dir>/reversed/.
    Result<void> set_work_dir(std::string dir);

    // Produce a reversed rendition for every `reversed` clip that lacks a cached
    // one, then report completion. Mirrors start_export: async (returns after
    // kicking off a worker), progress in [0,1] across all pending renditions,
    // done(success, message) at the end. An existing rendition (keyed by
    // source_uri) is reused, so repeated calls are cheap. Requires a work dir.
    // prepare() reads the cache this fills; call this (and await done) before
    // prepare() when any clip is reversed.
    Result<void> materialize_reversals(ProgressCallback progress_cb,
                                       DoneCallback     done_cb);

    // --- preview callbacks (mirror avf::Player so wiring is symmetric) -----
    using ErrorCallback              = std::function<void(int code, const std::string& message)>;
    using EosCallback                = std::function<void()>;
    using FirstFrameRenderedCallback = std::function<void()>;
    // ADR-0044 (double-buffer anchor): a Filmstrip Band for `anchor` has been
    // presented onto its surface. The host uses it to swap a background-prepared
    // band in flash-free (AVF-Demo ADR-0007). Fires on a render thread.
    using FilmstripAnchorPresentedCallback = std::function<void(ClockTime anchor)>;

    void on_error(ErrorCallback cb);
    void on_eos(EosCallback cb);
    void on_first_frame_rendered(FirstFrameRenderedCallback cb);
    void on_filmstrip_anchor_presented(FilmstripAnchorPresentedCallback cb);

 private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace avf
