# AVF Editing

The editing module arranges source media on a timeline and renders it, either
live to the screen (preview) or to an encoded file (export). It is built on the
push-based GStreamer-style element/pad/queue framework that also powers AVF
playback.

## Language

**Timeline**:
The editable arrangement of clips across tracks, measured in timeline-time
(the output's own clock, independent of any source's timestamps).

**Track**:
A layer in the timeline, of one kind — video, audio, or effect. Tracks are
declared in an explicit order which is the z-order: later-declared tracks sit on
top and are composited over earlier ones. A video/audio track holds
non-overlapping clips; an Effect Track holds time-ranged effects instead.

**Clip**:
A positioned reference to a segment of a source: a source URI plus an in/out
trim (source-time), a position on a track (timeline-time), and a Speed. Its
timeline duration is _derived_, not stored: it is the trimmed source span
remapped through the clip's Speed (at Speed 1.0 they are equal). The exception
is a still clip (a Freeze frame, a Text Clip, later an imported image): it shows
one fixed picture and has no intrinsic source span, so it stores its timeline
duration.
_Avoid_: segment (means a GStreamer playback range elsewhere in the codebase).

**PlacedClipMap**:
A Clip's `ClipTimeMap` together with its `timeline_start` — the single source of
truth for everything timeline-absolute about one placed clip: its derived
`timeline_end`, and both directions of the absolute timeline-time ↔ source-time
remap (`source_at_timeline`, `timeline_of_source`, `speed_at_timeline`). Where
`ClipTimeMap` is placement-agnostic and works in clip-relative time, PlacedClipMap
adds the `± timeline_start` offset once, so VideoTrack, AudioTrack, the Compositor
and `editor::prepare` no longer each re-derive `timeline_end` or the offset. A
pure core value type, host-testable. See ADR-0017.
_Avoid_: clip runtime, ClipRt (impl name), placement.

**Speed**:
A Clip property: how fast the clip consumes its source per unit timeline-time.
1.0 = unchanged, 2.0 = source runs twice as fast so the clip occupies half its
untrimmed length, 0.5 = half speed. Always a Speed Curve under the hood; a single
constant value is the degenerate (uniform) case.
_Avoid_: rate (reserve for Composition Rate / source fps), tempo, velocity.

**Speed Curve**:
A Clip's Speed expressed as a function of _source-time_ (normalised source
position), not timeline-time — so curve anchor points stick to source content,
and the clip's timeline duration is the integral of 1/Speed over the trimmed
source. Both the Compositor (video frame selection) and the Mixer (audio
time-stretch) consume it through one per-clip monotonic cumulative table that
maps source-time ↔ timeline-time in both directions. Uniform Speed is a constant
Speed Curve, so the same engine path serves both. See ADR-0017.
_Avoid_: velocity (剪映/CapCut UI term — say Speed Curve), speed ramp, time remap.

**Property Curve**:
A Clip property expressed as a function of _source-time_: a list of Keyframes
(source-time → value) plus an interpolation rule between them, evaluated to a
single value at any source-time. Zero or one Keyframe is the degenerate constant
case — identical to the old scalar field, so a clip with no Keyframes behaves
exactly as before. The same shape animates Opacity, Layout transform, Gain, and
Effect parameters. Shares the pure source-time evaluation machinery with Speed
Curve but is _distinct in role_: a Property Curve is **driven by** the time map
(its value is read at the mapped source-time), whereas a Speed Curve **defines**
the time map (it sets the source↔timeline mapping). Because Keyframes live on the
source axis, trim / Speed / Reverse move them with the content for free.
_Avoid_: keyframe track (the curve is a Property Curve; one anchor is a Keyframe),
automation, animation curve.

**Keyframe (关键帧)**:
One anchor of a Property Curve: a `(source-time, value)` pair the user pins at the
playhead. Between consecutive Keyframes the property is interpolated; before the
first and after the last it is held constant (clamped to the boundary Keyframe's
value). Anchored to _source-time_ like Speed Curve, so Keyframes stick to source
content under trim, Speed, and Reverse rather than to a timeline position — the
same axis on which `mirror_reversed_trim` flips a Reverse clip.
_Avoid_: 关键帧 alone in code (English: Keyframe), diamond (the UI glyph), automation
point.

**Reverse (倒放)**:
A per-Clip boolean property: the clip plays its trimmed source span backwards.
Modelled as a mirror on the *source axis* of the clip's time remap — at a given
timeline-time the source-time runs from `source_out` down to `source_in` — NOT
as a negative Speed (the Speed Curve stays positive so video frame selection and
audio stretch never diverge). Trim and Speed Curve apply as usual; only the
direction of source consumption flips. Orthogonal to Speed magnitude and to
Pitch Follow. Realised by playing a pre-rendered reversed rendition of the source
(ADR-0031), so a reversed clip is an ordinary forward clip downstream.
_Avoid_: negative speed, rewind, backward (reserve "backward" for Step/scrub
direction).

**Reversed rendition**:
The derived media file a Reverse clip actually reads — the *whole* source
re-encoded so its frames and audio run backwards, keyed by `source_uri` and
cached at `<work_dir>/reversed/<hash>.mp4`. Produced once, offline, by
`Editor::materialize_reversals()` (host-triggered, async, mirrors
`start_export`); `prepare()` swaps a reversed clip's source to it and mirrors the
trim (`mirror_reversed_trim`, core), then it is an ordinary forward clip. The
engine never deletes it — the **work dir** is host-owned (`set_work_dir`). The
first derived media the engine writes (ADR-0031). _Avoid_: cache (overloaded —
say reversed rendition or work dir).

**EncodeSink (编码写出端)**:
The shared offline write-out端 that turns a stream of source frames + audio into
an encoded mp4 — it owns the master GL context (EGL_RECORDABLE, wrapping the
video encoder's input Surface), the video + audio encoders, the muxer, and the
finalize wait. Both Export (timeline composite) and Reverse materialization drive
the same EncodeSink; what each *caller* keeps is only what differs — where frames
come from (Compositor lockstep vs backward sampling), where audio comes from
(Mixer vs in-memory reversed decode), the fit policy (AspectFit vs Stretch), and
its own threading. _Avoid_: transcoder (Export is not a transcode — it composites
a timeline), encoder (it's the whole encode+mux write-out, not one codec).

**Still clip**:
The shared *shape* of a clip that shows one fixed picture for an explicit,
*stored* timeline duration, silent — a Freeze frame, a Text Clip, or an imported
Image Clip. A shape, not a runtime mechanism: still clips differ in where the
picture comes from (a Freeze re-decodes one frame of its source video; a Text
Clip rasterizes glyphs; an Image Clip decodes an image file). The common
property is stored duration (the *Clip* exception) and held serving. See
ADR-0032.
_Avoid_: Still Source (retired — there is no separate decoder-less source kind;
a Freeze uses an ordinary VideoTrackSource), photo.

**Freeze (定格)**:
A still clip born from the playhead: the user parks the cursor on a frame and
taps 定格, inserting a clip that holds that one frame — `(source_uri,
source_in)` — for an explicit stored `still_duration` (the still-clip stored
duration field shared with Text Clip, ADR-0036). It is an *ordinary video
clip* whose time map is a constant remap (`source_at ≡ source_in`); it mounts a
normal VideoTrackSource under the bounded decoder budget (ADR-0008), and the
only special behaviour is that VideoTrack *holds* the `source_in` frame across
the span (emit once, don't stream forward) — the decoder is open but idle. The
before|Freeze|after split is the host's job (it places three clips). Audio is
silent across a Freeze. See ADR-0032.
_Avoid_: pause, hold (overloaded with playback pause), 静帧 alone, Still Source
(retired mechanism name).

**Text Clip (文字/字幕)**:
A still clip whose picture is rasterized styled text rather than decoded media:
it shows text for an explicit *stored* timeline duration, silent, and otherwise
behaves as an ordinary clip — composing with Layout transform, opacity, Clip
Effects, transitions and z-order exactly like a Freeze. Its picture comes from a
Text Pass (not a VideoTrackSource); multiple simultaneous on-screen texts are
multiple Text Clips on multiple (stacked, non-overlapping-per-track) video
tracks, 剪映's 文本轨道 modelled without a new overlapping-track kind.
_Avoid_: caption / subtitle (name a *use*; the clip is a Text Clip), text layer,
sticker (a future image overlay, not text), 文本框 (UI term).

**Image Clip (图片)**:
A still clip whose picture is a decoded image *file* rather than a video frame
(Freeze) or rasterized text (Text Clip): it shows the image for an explicit
*stored* timeline duration, silent, and otherwise behaves as an ordinary clip —
composing with Layout transform, opacity, Clip Effects, transitions and z-order
exactly like a Freeze. It carries an `image.uri` and **no `source_uri`**; its
picture comes from an **Image Pass** (stb_image decode → one premultiplied GL
texture, keyed/cached by uri), injected into the compositor's per-track frame
before synthesis — the still-clip twin of the Text Pass. VideoTrack serves a
BLACK placeholder for it (no decoder), exactly as for a Text Clip. See ADR-0040.
_Avoid_: photo, picture, sticker (a future overlay concept), Still Source
(retired mechanism name), image source / image decoder (there is no
VideoTrackSource-like element — just the Image Pass).

**Image Pass**:
The GL half of an Image Clip (the still-clip twin of the Text Pass): decodes an
image file via stb_image into one premultiplied-alpha RGBA texture (cached by
uri, so each image decodes once), which the Compositor injects as the clip's
per-track frame so it flows through the ordinary Layout/opacity/composite path.
See ADR-0040.
_Avoid_: image decoder (it's a render pass that owns decode+upload, not a codec
element), thumbnailer.

**Pitch Follow (声音变调)**:
A per-Clip audio flag governing how pitch responds to Speed. Off (the default):
time-stretch preserves the source's original pitch as Speed changes (the Mixer
drives AudioStretch with no transpose). On: pitch tracks Speed — faster is
higher-pitched (the "chipmunk" effect) — realised as a transpose of
12·log2(Speed) semitones. Orthogonal to Speed magnitude; only the pitch response.
_Avoid_: pitch shift (reserve for an explicit semitone effect), 变调 alone.

**Compositor**:
The Pull-side renderer that, given a timeline-time, synthesises a Render Plan
from the current Tracks and executes it on its own GL context, yielding a single
composited frame at the Project Resolution. Both Preview and Export consume the
Compositor's output — they differ in cadence (real-time vs lockstep), not in
pixels. The audio equivalent is the Mixer.
_Avoid_: mixer (reserve for audio), blender.

**Render Plan**:
The Compositor's per-frame intermediate representation of how to draw one frame
at a given timeline-time: the contributing tracks, their active Clip render
items, Layouts, opacities, Clip Effects, track-scoped and global Effect Track
spans, and the Project Resolution. Synthesised from the current timeline state
each frame and then executed; never crosses into the push-based Pipeline.
_Avoid_: render graph (overloaded with Pipeline-style element graphs), frame
description.

**Render Node**:
A typed unit of work inside a Render Plan: a Source, an Effect pass, a
Layout-blit, a Composite, etc. Each Node consumes texture inputs and produces
one output texture; the Compositor's executor dispatches them. Distinct from a
Pipeline Element — Render Nodes are Compositor-internal data, never wired into
the push-based Pipeline.
_Avoid_: pipeline element, render pass (overloaded with Vulkan render pass).

**Text Pass**:
The Render Node that turns a Text Clip into one output texture: it shapes and
positions glyphs (HarfBuzz), rasterizes them from a glyph atlas (FreeType), and
applies per-glyph styling and per-glyph animation *internally*. Its single
texture output then flows through the ordinary clip render path (Layout
transform, opacity, Clip Effects, composite) like any picture — so every
per-glyph concern stays encapsulated inside the Text Pass and the "one clip =
one source texture" RenderPlan invariant holds (the two-level seam). Per-glyph
quads are Text-Pass-internal, NOT Render Nodes in the FramePlan.
_Avoid_: glyph node (per-glyph quads are not Render Nodes), text layer.

**TextSpec**:
The content + style value that defines a Text Clip's picture: the text string
(multi-line UTF-8), the font reference, size (Project-Resolution-relative, so it
is resolution-independent), Fill (描边-adjacent: solid colour OR a Gradient Fill,
see below), outline (描边), shadow (阴影), glow (外发光, see Glow), background,
alignment, letter spacing (字间距), line spacing (行距) and optional
wrap width. It is the single source of truth for what a Text Clip renders;
changing it tears down and rebuilds the clip's shaped layout + Glyph Atlas (the
Effect Instance "args live on the descriptor" rule, ADR-0012). Crosses JNI as a
Kotlin data class with cached FieldIDs, like Effect Instance. Per-glyph
animation is NOT a TextSpec field — see TextAnim, below.
_Avoid_: TextConfig / TextStyle alone (the value is a TextSpec; style is one part
of it), font (the font is one field of a TextSpec).

**Gradient Fill (渐变填充)**:
A TextSpec Fill mode that colours the glyph interior with a linear gradient
instead of one solid colour (the default mode). Defined by an angle (degrees, in
visual/pixel space so a set angle reads true regardless of the text block's
aspect) and an ordered list of colour stops (`position ∈ [0,1]` + RGBA, up to a
small fixed max). The gradient is whole-block, not per-glyph: a fragment's colour
is its position along the axis within the text block's bounding box, anchored to
the static (un-animated) layout, so per-glyph animation moves letters without
shifting their colour. Fill only — outline/shadow/background stay solid (剪映 has
no user-facing gradient stroke). Carried as a TextSpec field. Following the
ADR-0037 split (core resolves the magnitudes, the shader binds them), the
geometry is resolved in host-tested core — the angle→projection axis
(`resolve_gradient_axis`) and the stop normalisation (`resolve_gradient_fill`:
sort, clamp, cap) — while only the per-fragment stop lerp lives in the Text Pass
GLSL.
_Avoid_: gradient (name the Fill mode — Gradient Fill), colour ramp, per-glyph
gradient (the gradient is whole-block).

**Glow (外发光)**:
A TextSpec style band that surrounds the text with a soft coloured aura. Unlike
outline/shadow (in-shader MSDF threshold bands capped at the atlas spread, ADR-
0037), Glow is a large-radius bloom realised as an additive offscreen pre-pass
(ADR-0039): the outline silhouette's coverage is rendered to an offscreen,
separable-gaussian blurred, colourised, and composited UNDER the text (layer
order background → shadow → glow → outline → fill). Parameters are per-TextSpec
and em-relative: `color`, `radius` (em fraction), `intensity`. Glow radius joins
both the ink insets and the per-glyph anim margin (ADD, not max — ADR-0038). Off
by default ⇒ the pre-pass is skipped and rendering collapses to ADR-0037.
_Avoid_: outer shadow / 阴影 (shadow is the offset in-shader band; glow is the
centred offscreen bloom), neon (a use, not the feature), blur (glow uses blur but
is not itself a generic blur).

**TextAnim (文字动画)**:
The per-glyph animation parameter pack on a Clip, parallel to TextSpec and
orthogonal to the clip's whole-block Property Curves (ADR-0033/0034). Holds a
Property Curve per channel — `opacity`, `scale`, `translate_x` / `translate_y`
(em-relative, right/down positive), `rotation` (degrees clockwise) — plus a
single `stagger_step` (seconds per character) that phase-shifts each glyph's
local time: `glyph_local_t_i = clip_relative_t − stagger_index_i × stagger_step`,
where `stagger_index_i` counts every visible character including spaces
(cross-line and continuous; `\n` does not advance). Reuses Property Curve /
Keyframe values and the ADR-0033 clip-relative-time evaluator unchanged; differs
only in WHERE applied (Text-Pass-internal, per-glyph) and that time is shifted
by glyph index. Pivot for per-glyph scale/rotate is the glyph visual centre.
Empty TextAnim ⇒ ADR-0036 §8 static cache fast path; non-empty ⇒ Text Pass
re-renders every frame. Crosses JNI as a Kotlin data class with cached FieldIDs
(TextSpec / Effect Instance precedent).
_Avoid_: 文字关键帧 (overloaded with the clip's whole-block Keyframes — say
TextAnim or per-glyph animation), text effect (vague — TextAnim for the
animation, TextSpec for styling), stagger alone (one TextAnim field, not its
name).

**Glyph Atlas**:
The cached texture of rasterized glyphs a Text Pass draws from, filled on demand
(CJK cannot be pre-baked) and LRU-evicted. Two kinds of glyph coexist: outline
glyphs stored as a multi-channel signed distance field (MSDF) — resolution-
independent, so one entry serves every size and outline/glow/shadow are cheap
GPU threshold bands — and colour glyphs (emoji) stored as plain colour bitmaps on
a separate path that takes positioning/opacity but NOT the SDF style effects.
Keyed by (font, glyph id); independent of font size for the MSDF kind.
_Avoid_: font cache (it caches rasterized glyphs, not font files), texture atlas
(say Glyph Atlas), bitmap (the MSDF kind is a distance field, not a bitmap).

**base_rect (字形紧框 / tight box)**:
The decoration-free glyph box inside a Text Pass output texture — the ink of the
glyphs (`tight.out_width × tight.out_height` at render resolution) with NO
outline/shadow/background/glow ink insets and no per-glyph anim margin. Carried on
the frame as `base_rect_{x,y,w,h}` (px, top-down within the texture); `base_w == 0
|| base_h == 0` is the sentinel "the whole texture IS the base rect" (decoded
video / undecorated frames). The Compositor fits ONLY this box — uniformly,
aspect-preserving — into the clip's Layout via `text_base_model_matrix`, then lays
the full texture around it at the same px-per-texel scale, so decorations spill
OUTSIDE Layout and clip only at the canvas (ADR-0038). Consequence: a glyph's
on-screen size/aspect is an **INVARIANT** — growing an outline/shadow/glow
inflates the texture around the base_rect and never resizes or jitters the letter;
deliberate squash/stretch (压缩字体) or manual scale/rotate is a SEPARATE explicit
channel (Layout transform), never smuggled in through decoration insets. Animated
text overrides base_rect to the full static box so per-glyph motion spills into
the anim margin instead.
_Avoid_: ink box (that INCLUDES the decoration insets — base_rect excludes them),
bounding box (overloaded), dst / Layout (base_rect is the SOURCE sub-rect fit INTO
Layout), tight — say base_rect or 字形紧框.

**Layout**:
A clip's BASE destination rectangle on the Project Resolution canvas: position +
size in normalised coordinates [0..1], top-left origin (UI convention, y-down).
The source is aspect-fitted into this rect. On top of it sits the **Layout
transform** — keyframable Scale (multiplier about the fitted box centre),
TranslateX/Y (canvas-normalised fraction; right/down positive) and Rotation
(degrees, clockwise) — composed as fit → scale → rotate → translate into a single
per-clip model matrix (ADR-0034). The whole placement is applied at composite
time alongside Opacity, BEFORE track-scoped and global Effect Track spans. The
transformed picture is clipped only by the canvas, not by the base rect — so
translate/scale/rotate move content freely across the canvas (剪映 behaviour).
_Avoid_: dst_rect (implementation name), position (overloaded — timeline-time
is also a "position"), frame, bounding box.

**Transition**:
A blend between two ADJACENT clips on the SAME track, animated over a window of
duration D that STRADDLES their shared boundary (D/2 on each side). Adding a
Transition does NOT move, trim, or ripple any clip — the boundary stays put and
the track's total length is unchanged. Within the window the track has two
contributing pictures, but only ONE is live at a time: in the lead-in half the
outgoing clip plays its real frames while the incoming clip is pinned to its
FIRST frame (frozen); in the lag half the incoming clip plays its real frames
while the outgoing clip is pinned to its LAST frame (frozen). A Transition Instance
names the Transition Definition (the rule, e.g. a dissolve or wipe) whose progress
animates from 0 to 1 across the whole window.
Because each clip's real content only ever plays on its own side of the boundary,
audio simply hard-cuts at the boundary — a Transition is a picture concept and
does not itself crossfade audio. Distinct from an Effect Track span (re-processes
already-composited pixels, doesn't blend two source clips) and from Opacity
(weights one clip against LOWER tracks, not its own track neighbour).
_Avoid_: crossfade / dissolve / wipe (those name one Transition Definition, not the
concept), overlap (the clips do NOT overlap in placement — the window borrows a
frozen boundary frame instead), cut (a Transition of duration 0 is just an
ordinary clip boundary, not a Transition).

**Transition Definition**:
The template that names and parameterises a kind of Transition: `{name, shader,
param schema}` — the same shape as an Effect Definition, because a Transition is a
two-input effect (it samples the outgoing picture `from` and the incoming picture
`to` and combines them by a scalar progress). Definitions are referenced by name;
instances supply argument values. Built-ins (`dissolve`, `fade`, `wipe-right`,
`slide-left`, …) follow the gl-transitions contract so new rules are pure data — a
GLSL snippet, no executor change (ADR-0030).
_Avoid_: TransitionKind / kind enum (retired — a Transition is named, not an
ordinal), bare "transition" (say Transition Definition or Transition Instance).

**Transition Instance**:
A particular *use* of a Transition Definition at one clip boundary: the
definition's name plus argument values for its parameters and the window duration D.
Mirrors Effect Instance; the boundary is identified by the track and the outgoing
clip it follows.
_Avoid_: bare "transition" when the placement vs the rule matters (say Transition
Instance for the placed use, Transition Definition for the rule).

**Project Resolution**:
The fixed pixel dimensions of the timeline's output canvas, independent of any
source's dimensions. Both Preview and Export render to this size; Export's
encoder may then resample to a different file resolution, but Layouts and Effect
geometry are always evaluated at Project Resolution — so Preview and Export are
frame-identical regardless of encoder resolution. A project-level property set
via `Editor::set_project_resolution`; when unset it defaults to a fixed 720×1280
(portrait, mobile-first), NOT any source's dimensions (ADR-0016).
_Avoid_: project size, output size (ambiguous — say Project Resolution for the
canvas, encoder resolution for the export file size), canvas size.

**Aspect-Fit**:
The one rule for drawing a frame into a differently-shaped surface: scale to the
largest centered rectangle that keeps the source aspect ratio, filling the rest
with black bars (letterbox top/bottom or pillarbox left/right) — never stretch,
never crop. Implemented once as the pure `aspect_fit()` (`core/aspect_fit.h`) and
used identically by Preview (window surface) and Export (encoder surface) so a
clip never distorts regardless of view or export resolution. See ADR-0020.
_Avoid_: letterbox/pillarbox (those name only one orientation; "Aspect-Fit" is
the policy), stretch, fit-to-screen.

**VideoTrack**:
A video track's clip sequencer: it serves the timeline-time video pull tree for
one track, selecting the active clip, emitting black across gaps, and feeding the
Compositor.

**VideoTrackSource**:
A single clip's random-access video provider: given a source-time, it yields the
decoded frame presented at that time. Backs scrubbing and feeds the Compositor.
_Avoid_: decoder (a VideoTrackSource owns one but is not one), reader.

**Mixer**:
The element that combines one block of audio from each active audio track into a
single output block at a given timeline-time. The audio equivalent of the
Compositor; gaps contribute silence.
_Avoid_: compositor (reserve for video).

**AudioTrack**:
An audio track's clip sequencer: it serves the timeline-time audio pull tree for
one track, selecting the active clip and emitting silence across gaps. The audio
equivalent of a VideoTrack as realised in the pull tree, feeding the Mixer.

**AudioTrackSource**:
A single clip's random-access audio provider: given a source-time it yields the
decoded, canonical-format audio block at that time. The audio equivalent of
VideoTrackSource; feeds an AudioTrack.
_Avoid_: decoder (it owns one but is not one), reader.

**Canonical audio format**:
The single interleaved sample layout — S16LE — that the whole AVF audio path
(resampler, Mixer, encoder) speaks. Containers carry PCM in many layouts (bit
depth, endianness, signedness, float); conversion to the canonical format
happens once, at the source edge (`core/pcm_convert`).
_Avoid_: "raw" (reserve for the un-converted source layout).

**Audio decode backend** (`AudioDecodeMode`):
The selectable decoder behind each `AudioTrackSource` (ADR-0047): `Software`
(`FfmpegAudioDecoder`, libavcodec — the default) or `Hardware`
(`AndroidAudioDecoder`, MediaCodec). `Auto` resolves to `Software`. Software has
no hardware create/flush warmup silence and is deterministic across devices
(issue 0027); the choice threads `Editor → Mixer → AudioTrack → AudioTrackSource`
and both backends honour the same S16LE raw-caps contract, so nothing downstream
changes. _Avoid_: "codec" for the mode (reserve for the concrete element).

**Effect Definition**:
The template that names and parameterises a kind of effect: `{name, shader,
param schema}`. The built-in list is fixed at compile time; instances reference
a definition by name and supply argument values for its parameters. Same
definition shape backs both Clip Effect and Effect Track — there is one effect
catalogue, not two. A definition is either **static** (its output depends only
on the input pixels + its params — `grayscale`, `vignette`, `blur`) or
**time-driven** (it also samples `u_time`, the engine-injected span-relative
seconds, to animate — `strobe`, `shake`, `pulse`). `u_time` is NOT a user param;
it is injected by the executor per frame, the exact analogue of a Transition's
`u_progress`, so time-driven effects need no keyframes to animate. See ADR-0046.
_Avoid_: bare "effect" (ambiguous — say Effect Definition or Effect Instance).

**Effect Instance**:
A particular *use* of an Effect Definition on the timeline: the definition's
name plus argument values for its parameters. A Clip Effect is an instance
attached to a clip; an Effect Track span is an instance attached to a time
range with a Scope. Two instances of the same definition with different
arguments coexist freely (e.g. two blurs at different radii).
_Avoid_: bare "effect" (say Clip Effect or Effect Track when placement matters;
Effect Instance when it doesn't).

**Clip Effect**:
An Effect Instance attached to a single clip, moving and trimming with it,
affecting only that clip before it is composited/mixed with other tracks.
Video: a visual filter (grayscale, blur). Audio: voice-change, reverb, EQ,
fade — the audio analogue, since audio has no Effect Track.
_Avoid_: bare "effect" (ambiguous — say Clip Effect or Effect Track), filter.

**Effect Track**:
A **video** track that carries time-ranged effects rather than a source. Each
effect span has an explicit Scope — `global` (the whole composited frame) or one
specific track — independent of where the effect track sits. Video-only: audio
has no z-order, so audio effects are per-clip (a Clip Effect), not an Effect Track.
_Avoid_: bare "effect" (say Effect Track), adjustment layer, overlay track.

**Scope**:
An Effect Track span's declared target: `global` (re-process the whole composited
frame) or a single track (re-process only that track's picture). Explicit, not
inferred from stack position.
_Avoid_: 作用对象 region (English: Scope).

**Effect Segment (画面特效 / 特效段)**:
One time-ranged Effect Instance on an Effect Track — the 剪映 特效 modelled as a
first-class timeline object rather than a clip property. It carries a **stable
id** (host-assigned, like Clip Identity), a `[start, end)` timeline range, a
Scope (`global` this round), and its Effect Instance's args. Distinct from a Clip
Effect (which rides one clip) and from a 滤镜/colour adjustment: an Effect Segment
is placed, moved, trimmed and deleted independently, and MULTIPLE Segments active
at the same time **stack** (composited in declaration z-order, each a chained
full-frame pass) rather than one-wins. Its args are still descriptor-owned
(ADR-0012), but its stable id enables a **hot param setter** — a slider-driven
`set_effect_span_param(id, key, value)` that mutates the live Instance in place so
the next synthesised frame reflects it, no teardown/rebuild (the ADR-0003
`setClipTransform` hot-path pattern, amending ADR-0012's "no live setter"). See
ADR-0046.
_Avoid_: effect clip (it is source-less, not a Clip — say Effect Segment), 滤镜
(a colour-only Clip Effect, a different concept), bare "effect span" when the
stable identity matters (say Effect Segment).

**Seek**:
Jumping the timeline cursor to an absolute time, snapped to the Composition Rate
grid (the cursor always rests on a whole composition frame). State-dependent:
while paused it lands on the grid frame covering that time and holds; while
playing it lands and auto-resumes from there, audio converging.

**Step**:
Moving the timeline cursor by whole composition frames while paused: `step(±n)`
moves n frames of 1/Composition-Rate each along the absolute frame grid,
independent of any source's frame rate. Each step lands on an adjacent frame the
Export would produce, so Preview and Export agree.

**Scrubbing**:
Interactively inspecting individual frames, including backwards, without
real-time playback. Not a separate mechanism or API: scrubbing is Seek and Step
while paused.

**Proxy Frame**:
A reduced-resolution preview frame of a clip, sampled sparsely across its
duration, shown during interactive Seek when the exact decoded frame is not yet
ready. An approximation that tracks the drag cheaply; the exact frame replaces it
once decoded. _Avoid_: thumbnail (reserve for the timeline strip's tiny images),
缩略图.

**GOP Cache**:
The per-`VideoTrackSource` pool of **exact** decoded frames, each held as an owned
`GL_TEXTURE_2D` (blitted off the codec so the codec output slot is released at once)
and keyed by source-PTS. It backs random-access `get_frame_at`: on a miss it seeks
to the keyframe `K ≤ T` and decodes forward to `T`, caching `K..T`, so intra-GOP
scrub in either direction is then a hit. Holds **multiple** keyframe-groups (GOP
prefixes), byte-budgeted, evicted whole-group by LRU — the multi-GOP revision
(ADR-0045) of ADR-0002's original single-GOP window, which made back-and-forth A/B
comparison re-decode a just-resident GOP. Because each cached frame is an
independent texture with **no inter-frame decode dependency**, a sparse / multi-GOP
residency is safe; the `has_after` + floor-exact gates guard hits across holes. It
is the *exact*-frame path, so it never downscales (that is the Scrub Cache's job).
_Avoid_: frame cache (ambiguous), GOP window (retired — it now holds many GOPs, not
one), decode-ahead ring (that is the pump's forward-playback ring), Scrub Cache
(those are downscalable Proxy Frames, not exact frames).

**Scrub Cache**:
The per-clip collection of Proxy Frames a Seek can draw from immediately. Distinct
from the exact decoded-frame path: the Scrub Cache trades resolution and temporal
density for instant, finger-tracking feedback. _Avoid_: frame cache (ambiguous —
say Scrub Cache for proxies, decode-ahead ring for the exact playback frames, GOP
Cache for the random-access exact frames).

**Scrub Window**:
The timeline-time region the Scrub Cache is currently asked to keep dense, plus
the sampling interval inside it: `[center - span/2, center + span/2]` at one
Proxy Frame every `interval`. The Scrub Window is the policy that drives both
fill (where new Proxy Frames are decoded) and eviction (Proxy Frames outside the
window are dropped first). It moves with the user's seek/playhead; its span and
interval are budget knobs (e.g. tighter span + denser interval when the timeline
is zoomed in). _Avoid_: fill range, ROI, viewport (overloaded with rendering).

**Filmstrip Cache**:
The GPU thumbnail-texture store behind a clip's timeline Filmstrip: whole-clip
coverage at a Thumbnail Ladder rung, denser than the Scrub Cache's sparse layer
and kept resident for the visible time range rather than centred on the playhead.
Shares its downscale + upload + texture-LRU machinery with the Scrub Cache (the
Texture Cache Core) but carries its own fill/eviction policy. _Avoid_: Scrub Cache
(different policy), thumbnail cache on the host side (that is a CPU-bitmap fallback).

**Texture Cache Core**:
The policy-free GPU machinery both the Scrub Cache and the Filmstrip Cache are
built on: FBO downscale on a shared-EGL upload thread (no GPU→CPU readback),
`TextureLease`-tracked lifetimes, and byte-budget LRU eviction. The caller
supplies the fill and eviction policy; the core owns only the pixels and the GL.

**Filmstrip Surface**:
The second Android window (besides the Preview Surface) the engine presents a
Timeline's Filmstrip layer into. The host owns the window and hands the engine
the visible time range, zoom, and per-clip destination rects; the engine tiles
Filmstrip Cache textures into it. GL stays a single owner in native, mirroring the
Preview Surface's rebind model. _Avoid_: thumbnail view (host draws no GL here).

**Filmstrip Anchor**:
The single timeline-time a Filmstrip Band is tiled *around*. The engine renders the
band once per anchor (a wide span centred on it); the host then slides that
pre-rendered band under the playhead by a pure translation, so scroll/playback need
no re-tile. An anchor is re-chosen (a re-anchor) only when the playhead nears the
band's edge or the zoom changes. _Avoid_: playhead (the anchor is a low-cadence
render origin, not the live playhead), center (overloaded with the Scrub Window).

**Filmstrip Band**:
The one pre-rendered strip of tiled Thumbnails the engine draws for a given Filmstrip
Anchor — several viewports wide so the host can translate it a long way before a
re-anchor is needed. _Avoid_: filmstrip (the whole feature; a Band is one rendering).
There are two kinds: the **Main Filmstrip Band** (the main video track, one row) and
the **Overlay Filmstrip Band** below.

**Overlay Filmstrip Band**:
A Filmstrip Band that covers the whole overlay region (all 画中画 / PiP lanes) at once,
tiling each overlay clip at its own lane row (a per-lane `dst_y`) rather than the single
row a Main Filmstrip Band uses. There is exactly one Overlay Band regardless of how many
lanes exist, so the Filmstrip surface count stays constant. It shares the Main Band's
horizontal (time) transform — zoom/scroll stay lockstep — but scrolls vertically on its
own, because the main track is pinned while overlay lanes scroll. _Avoid_: one band per
lane (the rejected design; see ADR-0044 and AVF-Demo ADR-0007).

**Anchor Presented**:
The engine's signal that a Filmstrip Band for a specific Filmstrip Anchor has been
drawn and swapped onto its surface. It lets the host know a background-prepared band
is on-screen, so a re-anchor can switch to it without a flash (see AVF-Demo ADR-0007
double-buffer anchor). _Avoid_: frame rendered (that is the Preview's first-frame
signal, a different surface).

**Composition Rate**:
The timeline's own fixed output frame rate (project fps), independent of any
source's frame rate. Preview produces exactly one composite per composition tick
at this rate; sources faster than it are sub-sampled, slower ones are repeated.
_Avoid_: source fps, frame rate (ambiguous — say Composition Rate or source fps).

**Preview**:
Real-time rendering of the timeline to the screen at the Composition Rate. Audio
is the master clock; each composite samples every track for the frame covering
the current timeline-time. Drops/repeats per-track frames to hold the rate;
never stalls the master clock.

**Preview Surface (预览窗口 / rebind)**:
The Android window the video sink presents into. It is NOT set once for the
session: a `SurfaceView`'s Surface is destroyed and recreated on rotate,
background, media-picker return, or a UI relayout. `rebind_display_surface` swaps
the EGL window surface **live** on the render thread while keeping the shared GL
context and every texture (Compositor output, scrub texture, atlases) — so
reattach re-presents the last frame with no redecode and no black flash, and no
editor teardown. A null window detaches to **surfaceless** (swap sites skip); the
picture freezes on the last frame until the next rebind. The host must
`ANativeWindow_acquire` before handoff and detach (null) before destroying the
Surface. See ADR-0042. _Avoid_: "recreate EGL" (that loses textures), rebuild
(the Reconcile keeps decoders; a Surface swap keeps GL state).

**Timeline Reconcile (时间线热更新)**:
Applying an edit to an already-prepared Editor by updating its live clip set
**in place** — diffing the host's desired Timeline against the running graph and
reusing every unchanged clip's open source — instead of tearing the Editor down
and building a new one (a **Rebuild**, the cold fallback). A clip is reused (its
VideoTrackSource/AudioTrackSource and decoder kept) iff its **Clip Identity** —
the host-assigned stable clip id, plus an unchanged `source_uri` and Reverse
rendition — is unchanged; every other field change (trim, move, Speed, gain,
opacity, Clip Effects, Layout, Keyframes) is a cheap re-parameterisation of the
kept source. A Reconcile also **adds** clips in place (duplicate / split): every
existing clip keeps its decoder — notably the one on screen — and only the new
clip opens a decoder, lazily, when first played, so an append never reopens the
visible clip and never flashes. It likewise **removes** a clip in place (delete):
the dropped clip's source closes and the rest keep their decoders. Both video
(Compositor + VideoTrack) and audio (Mixer + AudioTrack) reconcile by Clip
Identity in lock-step, so audio decoders are kept too — no avformat re-open, no
audible gap. A Reconcile also **adds and removes whole tracks (lanes) in place**
(ADR-0041): an added lane is all-opens and a removed/emptied lane is all-closes,
each absorbed by Compositor/Mixer::reconcile (build+start a new pump, or stop+drop
an emptied one) — only a KEPT lane must stay purely additive OR purely
reparam/delete. The reconcile is applied on the one timeline worker that owns the
pumps (never concurrently with sampling), at a single committed point per edit
(discrete action or gesture release), so the picture never flashes black. A
Rebuild stays the fallback for changes a Reconcile can't yet absorb: deleting the
on-screen clip (the active source vanishes), a source replace (Reverse toggle),
or an edit that both adds and removes a source on the SAME kept lane at once. See
ADR-0002 (demo) and ADR-0041 (additive/subtractive track-add).
_Avoid_: 热创建 alone (the口语 term — say Timeline Reconcile), rebuild (reserve
for the cold teardown path), refresh, hot reload.

**Clip Identity**:
The stable, host-assigned id that names one Clip across edits, so a Timeline
Reconcile can tell "the same Clip was trimmed/moved" from "a different Clip
replaced it". Survives trim / move / Speed / split (the left half keeps the
original id; the right half is a new id). Distinct from `source_uri`: two Clips
can share a source (e.g. after a split) yet have different identities and their
own sources. _Avoid_: clip key, content key (a `source_uri`+trim hash is NOT the
identity — trim changes it every drag, which would defeat reuse).

**Export**:
Non-real-time rendering of the timeline to an encoded file. The VIDEO side is
deterministic and lockstep: no real-time clock, no dropped frames, walking the
same Composition Rate grid and sampling each track by the same rule as Preview
(the frame covering each grid time), so Preview and Export are frame-identical.
The AUDIO side is _perceptually equivalent_ to Preview — equal per-clip timing,
equal total length, matching energy envelope — but is NOT guaranteed
sample-identical (even two runs of the same path differ below the audible floor).
See ADR-0019.
_Avoid_: render, transcode.

**Capture (采集)**:
Real-time rendering of a **live camera source** through effects to two
destinations at once - the screen (preview) and an encoder (record and/or
stream). The live-input sibling of Preview and Export: where Preview and Export
render the **timeline** by *pulling* frames at each Composition Rate tick,
Capture renders a **live camera** in *push* mode, drawing each camera frame as
it arrives (the camera, not an audio-master clock, sets the cadence). It runs on
the push-based Pipeline (Element/Pad), not the editing pull tree, and is driven
by the `Publisher` facade - deliberately decoupled from `Editor` (a recording is
an ordinary mp4 that `Editor` can later open, with no engine coupling).
_Avoid_: recording / streaming (each names ONE of Capture's output destinations,
not the act), camera preview (only Capture's screen branch), live edit (Capture
does not touch the timeline).

**Landmark Set (人脸关键点集)**:
The engine-injected, **already-smoothed** set of face keypoints (468, or 478
with the iris refinement) that a Face Effect consumes each frame. The geometry
analogue of `u_time` (ADR-0046): the executor injects it into the pass every
frame and it is NOT a user parameter - so a Face Effect deforms with the face
without any keyframes. Distinct from the Landmark Detector's *raw* per-frame
output: a Landmark Set is that output after temporal smoothing (and, later,
prediction), which is the value the render path actually reads. Its point indices
carry fixed semantics from the model's face-mesh topology (which index is a jaw
point, an eye corner, ...).
_Avoid_: face mesh (that is the fixed triangulated *topology*, not this
per-frame value), raw landmarks (the un-smoothed detector output), keypoints
alone.

**Face Effect (人脸特效)**:
An Effect Definition that declares it **consumes the Landmark Set** - the
landmark-driven sibling of an ordinary full-frame Effect Definition. On top of
its usual `ParamValue` knobs (e.g. slimming strength, eye-enlarge amount) it
receives the injected face geometry, and uses it to warp / beautify / anchor
overlays to the face. Full-frame effects (grayscale, blur, ...) simply don't
declare the Landmark Set input and are unchanged. First built-ins are warp-class
(瘦脸 slim, 大眼 eye-enlarge); mesh reshape and stickers are later Face Effects on
the same mechanism.
_Avoid_: 美颜 / beauty (one use, not the concept), sticker / filter (specific
kinds), landmark overlay (a debug visualization, not an effect).

**Landmark Detector (关键点检测级)**:
The stage that turns a camera frame into a raw landmark set by running the
TFLite face-landmark model on the GPU, on its **own thread via a merge-loop**
(run immediately -> mark dirty on a newer frame -> rerun if dirty), so it never
blocks the render path and the render always reads the latest available Landmark
Set. Internally a face-detector model (first frame / on loss) plus the landmark
model, kept on-face across frames by a Face ROI rather than re-scanning the whole
frame. Feeds the smoother that produces the Landmark Set.
_Avoid_: face detector alone (that is only its internal first-stage bbox model),
tracker (the ROI tracking is one part of it).

**Face ROI (人脸框)**:
The tracked region of the frame the Landmark Detector crops and aligns as the
model's input, derived from the **previous** Landmark Set - so once a face is
found the detector follows it without a full-frame scan each frame (ROI
tracking). A pure geometric derivation (host-testable), the crop that the GPU
preprocessing pass samples into the model's normalized input.
_Avoid_: bounding box (overloaded), crop (the implementation step; the ROI is
the tracked region it derives).

**GpuTfliteModel (GPU 推理运行器)**:
The platform-edge deep module both the Landmark Detector's landmark model and its
face-detector model sit on (ADR-0049 "bare tflite gpu", extracted in the ADR-0051
deepening pass). It owns everything model-agnostic: the offscreen EGL context,
the LiteRT env/model/compiled-model, GL-buffer vs host-memory tensor allocation,
and the GLES compute preprocess pass (sample a Face ROI of a source texture into
the model-input SSBO, applying a per-model `c*scale + bias` normalization). It
runs inference and hands back the output tensors as read-only, RAII-locked spans;
it never knows what those floats *mean*. The two detectors are thin **adapters**
over it: each supplies its normalization range (landmark [0,1] -> scale 1/bias 0;
BlazeFace [-1,1] -> scale 2/bias -1) and its own decode of the returned spans
(`decode_face_landmarks` vs `decode_face_detections`).
_Avoid_: "inference engine"/"backend" (that is LiteRT itself, which this wraps);
calling either detector a "runner" (they are adapters - the runner is shared).
