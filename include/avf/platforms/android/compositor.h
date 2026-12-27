// Compositor — root of the editing core's by-time video pull tree (ADR-0003).
//
// Consumers (the timeline worker for preview, the lockstep loop for export)
// pull the Compositor by time and own the pacing; the Compositor maps
// timeline-time -> source-time per active track, fans out to the per-clip
// VideoTrackSources, and blends them in z-order into one output frame.
//
// Rollout (ADR-0008, all landed):
//   - issue 0011: the Compositor is the pull-tree root.
//   - issue 0012: each VideoTrack sequences multiple clips (clip activation
//     budget, gaps render black).
//   - issue 0013/0016: fan out to N Tracks blended in explicit z-order ("over"
//     + per-clip opacity), each clip placed via its dst_rect Layout (ADR-0024).
//   - issue 0017/0018: Effect Track spans re-process the composite or a single
//     track. Every frame is synthesised into a FramePlan and executed through
//     the Project Resolution FBO (ADR-0016) — single-track included — so Preview
//     and Export composite identically.
//
// Like VideoTrackSource, the pull methods BLOCK (they drive the codec) and must be
// called on a timeline worker thread, never the UI thread.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <vector>

#include "avf/api/editor.h"          // EffectInstance (issue 0019 / ADR-0012)
#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/video_track.h"
#include "avf/platforms/android/video_track_source.h"

namespace avf {
namespace android {

// A time-ranged effect on an Effect Track (issue 0017 / 0018 / ADR-0010).
// `effect` carries the definition name + per-instance param overrides
// (issue 0019 / ADR-0012). The span covers timeline-time [start, end);
// outside the range the effect is a pass-through.
//
// `target_track_id` is the explicit Scope (ADR-0010, the 作用对象 axis):
//   - empty       → global: re-process the whole composited frame.
//   - non-empty   → track:<id>: re-process that one track's picture before
//                   it is composited with the others (issue 0018).
// The Editor validates the id at add_effect_span time; the Compositor
// matches it against Compositor::Impl::PerTrack::id at composite time.
struct EffectSpan {
    EffectInstance effect;
    ClockTime      start{0};
    ClockTime      end{0};
    std::string    target_track_id;
    // Stable, host-assigned Effect Segment id (ADR-0046): names one span across
    // edits so the hot param setter can target it. Empty = not hot-settable.
    std::string    id;
};

// A boundary Transition between two adjacent clips on one track (ADR-0029).
// `track_id` selects the track (normalised like clips); `after_clip_index` is
// the OUTGOING clip's index within that track's clips ordered by
// timeline_start; the incoming clip is the next one. `duration` (D) is the full
// window width centred on the boundary; `transition` is the resolved Transition
// Instance (Definition name + params, ADR-0030). The Editor validates these
// against the clips before set_transitions(); the Compositor resolves track_id
// to a track index and feeds the host-tested synthesis core.
struct Transition {
    std::string        track_id;
    std::size_t        after_clip_index = 0;
    TransitionInstance transition;
    ClockTime          duration{0};
};

class Compositor {
public:
    explicit Compositor(std::string name);
    ~Compositor();

    Compositor(const Compositor&)            = delete;
    Compositor& operator=(const Compositor&) = delete;

    // --- configuration (single-track slice; call before open()) ------------
    // The track's clips and the shared EGL context (the display sink's), so
    // cached/blitted textures present without a copy. Multi-track (a set of
    // Tracks blended in z-order) arrives in issue 0013.
    void set_clips(std::vector<TrackClip> clips);

    // Explicit z-order of tracks, bottom→top (issue 0016). When set, open()
    // creates and composites Tracks in this order instead of the clips'
    // first-seen track_id order. ids are normalised the same way as clips (an
    // empty track_id is "track-0"); ids with no clips are skipped, and any clip
    // track_id not named here is appended on top (defensive). Empty = legacy
    // first-seen behaviour.
    void set_track_order(std::vector<std::string> order);

    // Project Resolution: the composition canvas size (ADR-0016). Pass 0 for
    // either dim to use the fixed default (resolve_project_resolution). Layouts
    // are normalised against this canvas; both Preview and Export composite at
    // it. Safe to call before open(); changing it rebuilds the FBO.
    void set_project_resolution(int width, int height) noexcept;

    // Composition Rate frame duration. Frame-aligns each clip's START in the
    // render plan + Text Pass so a clip placed at a raw sub-frame playhead is
    // active from the grid frame its start falls in, matching the floor-snapped
    // paused landing (ADR-0016). 0/invalid = no quantisation.
    void set_frame_duration(ClockTime frame_dur) noexcept;

    // Live re-parameterise one clip's static Layout transform by Clip Identity
    // (ADR-0003 demo: canvas direct manipulation). Finds the clip in the LIVE
    // set and overwrites its static scale/translate/rotation, dropping any
    // transform curve so the scalars are authoritative (render_plan_synth's
    // eval_channel). No decoder touch, no rebuild — the next composite (a
    // repaint when paused, every tick when playing) picks it up. Returns false
    // if no live clip carries `id`. MUST run on the timeline worker thread (the
    // same thread as sample_composite), never the UI thread.
    bool set_clip_transform(const std::string& id, float scale,
                            float translate_x, float translate_y,
                            float rotation_deg) noexcept;

    // Live re-parameterise one Text Clip's STYLE + dst rect by Clip Identity
    // (剪映 实时调样式 热路径, sibling of set_clip_transform). Finds the clip in the
    // LIVE set and overwrites its `text` style fields (fill / gradient / outline /
    // shadow / background / glow / align / spacing) from `style`, KEEPING content /
    // size / font, plus its dst rect (dst_{x,y,w,h}, read per-composite). The Text
    // Pass cache is keyed by content+style (text_cache_key), so the next composite
    // sees a miss and re-rasterises that one texture; the new dst lands on the same
    // composite so the 字号 holds when a band inset grew the texture — no decoder
    // touch, no reconcile/rebuild. Returns false if no live clip carries `id`.
    // MUST run on the timeline worker thread (same as sample_composite), never UI.
    bool set_clip_text_style(const std::string& id, const TextSpec& style,
                             float dst_x, float dst_y,
                             float dst_w, float dst_h) noexcept;

    // Live re-parameterise ONE Boundary Transition's window width by identity
    // (剪映 转场时长 热路径, sibling of set_clip_transform). Finds the transition on
    // `track_id` at `after_clip_index` in the LIVE set and overwrites its
    // `duration` — the window half-widths are read per-composite by
    // synthesise_plan, so the next composite (a repaint when paused, every tick
    // when playing) picks it up with NO reconcile / rebuild / re-prewarm (the
    // boundary frozen frames don't move with duration). Returns false if no live
    // transition matches. MUST run on the timeline worker thread (same as
    // sample_composite), never the UI thread.
    bool set_transition_duration(const std::string& track_id,
                                 std::size_t after_clip_index,
                                 ClockTime duration) noexcept;

    // Global Effect Track spans (issue 0017). Applied after compositing all
    // tracks: while timeline-time is inside a span, the composited frame is
    // re-processed by that span's effect shader. Empty = no timeline effects.
    void set_effect_spans(std::vector<EffectSpan> spans);

    // Hot param setter for one Effect Segment (ADR-0046): find the live span by
    // its stable id and overwrite `key`'s value in place, so the next
    // synthesised frame reflects it — NO teardown/rebuild (the setClipTransform
    // hot-path, ADR-0003). Lock-free scalar mutation on the timeline worker,
    // mirroring set_clip_transform. Returns true iff a span with that id exists.
    bool set_effect_span_param(const std::string& id, const std::string& key,
                               const ParamValue& value) noexcept;

    // Boundary Transitions (ADR-0029). Blended into the per-track contribution
    // at composite time: inside a transition window the track renders its live
    // clip plus the frozen boundary frame of its neighbour, cross-faded by the
    // kind + a scalar progress. Empty = no transitions. Call before open();
    // safe to mirror onto the export Compositor for Preview/Export parity.
    void set_transitions(std::vector<Transition> transitions);

    void set_shared_egl_context(void* display, void* share_context,
                                void* config) noexcept;

    // Default font bytes (in-memory TTF/OTF) for the Text Pass (ADR-0036). The
    // Compositor lazily builds a FontFace + Glyph Atlas from these the first time
    // a Text Clip needs rasterizing, then injects the rendered picture as that
    // track's per-frame texture. Without it, Text Clips contribute nothing. Safe
    // before open(); a Text Clip with no registered font renders empty.
    void set_default_font_bytes(std::vector<unsigned char> bytes);

    // --- lifecycle ---------------------------------------------------------
    Result<void> open();
    void         close();

    // Pre-decode every Transition's static boundary frames into Compositor-owned
    // textures (ADR-0029), so the realtime composite (play / seek / step / the
    // export loop) only ever READS them and never decodes — no stall, ever.
    // One-time, blocking, NON-realtime: call after open() and before the first
    // composite (preview: folded into start_pumps; export: before the loop).
    // Requires the shared EGL context to be set. Safe to call more than once
    // (idempotent per boundary frame).
    void prewarm_transitions();

    // --- by-time pull tree (ADR-0003) --------------------------------------
    // Synchronous pull (export / future lockstep, and the building block the
    // pumps drive). These forward to the Tracks directly. The returned
    // CachedFrame is the frame to present (its GL 2D texture), or a black marker
    // for a timeline gap. Semantics match VideoTrackSource/VideoTrack: get_frame_at jumps,
    // advance_next streams forward. NOT to be used after start_pumps() (the
    // pumps then own the VideoTracks). Paused frame-stepping over pumps goes
    // through step_grid() below.
    Result<void> get_frame_at(ClockTime timeline_time, CachedFrame& out);
    Result<void> advance_next(CachedFrame& out, bool& reached_eos);

    // Output-grid pull for modal export (ADR-0009). Streams every track to the
    // requested timeline time INDEPENDENTLY (each track keeps its own forward
    // cursor + EOS), holding the latest source frame whose PTS <= grid_t and
    // peeking one ahead, then composites the held frames. Unlike advance_next —
    // which slaves all tracks to the top track's clock and stops the instant
    // that track ends — a track that has ended simply contributes black while
    // longer tracks keep producing, so the export runs for the full timeline
    // duration (= longest track). `all_eos` is true once every track has ended.
    // Call grid_t monotonically non-decreasing. NOT to be used after start_pumps().
    Result<void> advance_to(ClockTime grid_t, CachedFrame& out, bool& all_eos);

    // --- preview playback: per-track decode-ahead pumps (ADR-0011) ----------
    // Move each opened VideoTrack into a background VideoTrackPump (own decode thread +
    // ready-ring). After this the synchronous methods above must not be used;
    // drive playback with play/pause/seek + sample_composite at a fixed
    // composition rate. Call once, after open().
    Result<void> start_pumps();

    // In-place Timeline Reconcile (decoder reuse, ADR-0002 Option B). Replaces
    // the live clip set with `clips` WITHOUT tearing the Compositor down or
    // reopening any decoder, then reposes the preview at `landing`. Only valid
    // after start_pumps(). Succeeds ONLY when `clips` is a pure
    // re-parameterisation of the running set: the SAME tracks, each holding the
    // SAME Clip Identities (id + source_uri), possibly reordered, with only
    // trim / timeline_start / Speed / opacity / Layout / effects / text changed.
    // Any structural change (a track added or removed, a clip added, deleted, or
    // source-replaced) returns NotSupported so the caller falls back to a full
    // rebuild — nothing is mutated in that case (validated before applying).
    //
    // THREADING: the caller MUST quiesce the consumer first (stop sampling /
    // join the timeline worker); each per-track re-parameterisation is posted to
    // its pump thread. The clip set must already be flattened + validated
    // (Editor::build_timeline_inputs). `z_order` mirrors set_track_order.
    Result<void> reconcile(std::vector<TrackClip> clips,
                           std::vector<std::string> z_order,
                           ClockTime landing);

    // Install a callback fired whenever ANY pump publishes a new frame
    // (issue 0026 R2). The Compositor stores it and forwards to every pump
    // it owns; if pumps already exist (post start_pumps) they are wired up
    // immediately, otherwise the callback is held and applied at start_pumps.
    // The callback runs on the pump thread; keep it cheap (a CV signal on
    // the editor side). Pass nullptr to clear.
    void set_frame_ready_callback(std::function<void()> cb);

    // Wire a query for the composite output texture the preview sink is
    // CURRENTLY presenting (0 when idle). execute_plan consults it before
    // reusing a ring output texture and skips the in-flight slot, so the
    // compositor never clears a texture the sink is mid-blitting (the
    // transition-scrub black flash). The query runs on the timeline worker
    // thread (same as sample_composite) and must be cheap + thread-safe
    // (an atomic load of the sink's presenting texture). Pass nullptr to clear.
    void set_held_texture_query(std::function<uint32_t()> q);

    void         play();
    void         pause();
    // SYNCHRONOUS: prime every pump's decoder for contiguous forward play at
    // timeline-time t, blocking until done (a no-op per pump already primed).
    // Call from the play path BEFORE starting the audio clock so the first
    // streamed frame is ready the instant the clock anchors — otherwise a
    // sparse cache-HIT seek landing makes video freeze on the settle frame
    // (clock advancing) then jump to catch up.
    void         prewarm(ClockTime t);
    // Reposition every pump to timeline-time t (also sets the playhead). Pair
    // with wait_pumps_ready() when a frame must be shown synchronously.
    // `interactive` = a drag/scrub tick: keep each track's hold-last frame so a
    // backward scrub that outruns the decode/scrub cache holds the previous
    // frame instead of flashing black. A committed (non-interactive) seek clears
    // hold-last for a clean landing — harmless there since it waits for the
    // exact frame before presenting.
    void         seek(ClockTime t, bool interactive = false);
    bool         wait_pumps_ready(int timeout_ms);
    // The consumer's current playhead — drives each pump's decode-ahead bound.
    void         set_playhead(ClockTime t);
    // Sample every track's pump at timeline-time t (hold-last per track), then
    // composite bottom-up. `out.pts` is stamped at t. all_eos is true only when
    // every pump has decoded through EOS. No decode here — a ring read + GL
    // composite only.
    //
    // allow_proxy (default true): when a pump's exact ring frame isn't ready,
    // fall back to the nearest Scrub Cache proxy. This is right for scrubbing
    // (show *something* immediately) but wrong for a committed single-frame
    // step, where a sparse proxy at a different timeline position produces a
    // visible "advance-then-retreat" jitter as the exact frame lands a moment
    // later. Pass false for stepping so the previous exact frame is held until
    // the exact target frame is ready — one clean transition instead of two.
    Result<void> sample_composite(ClockTime t, CachedFrame& out, bool& all_eos,
                                  bool allow_proxy = true);

    // Paused frame-stepping on the project composition grid (preview only;
    // requires start_pumps). `grid_t` is the snapped composition tick the editor
    // wants to land on (k·frame_dur); dir>0 brings each pump up to grid_t via a
    // cheap sequential advance (no keyframe re-seek), dir<0 via a get_frame_at
    // cache hit, then hold-last samples every track at grid_t — the same
    // composite path playback uses, so a stepped frame matches the exported
    // frame at that grid time. allow_proxy is forced false (a committed step
    // must land on the exact frame).
    Result<void> step_grid(ClockTime grid_t, int dir, CachedFrame& out,
                           bool& all_eos);

    [[nodiscard]] bool pumps_active() const noexcept;

    // --- Scrub Cache (ADR-0013/0014/0015) ----------------------------------
    // Total resident proxies summed over all tracks (debug / fill progress).
    // The fill itself is driven by each VideoTrack's GPU sweep (ADR-0014/0015);
    // the Compositor doesn't push proxies in.
    [[nodiscard]] std::size_t scrub_proxy_count() const noexcept;

    // --- Scrub Window controls (ADR-0015) ----------------------------------
    // The Compositor owns the timeline-time Scrub Window state and fans these
    // out to every VideoTrack (which converts to its own Scrub Cache state).
    // All cheap and thread-safe; safe before or after open() / start_pumps()
    // (cached and applied as tracks come online).

    // Move the Scrub Window center to a timeline-time. High-frequency: every
    // user seek and every paused-seek convergence step. Drives both fill
    // priority and eviction direction.
    void set_scrub_center(ClockTime timeline_time) noexcept;

    // Replace the Scrub Window geometry. Pass <= 0 for any field to keep its
    // current value. Low-frequency: UI zoom changes, default re-resolution.
    //   dense_span_ns      half-width of the dense region around center
    //   dense_interval_ns  proxy interval inside the dense region
    //   coarse_interval_ns proxy interval everywhere else
    void set_scrub_geometry(int64_t dense_span_ns, int64_t dense_interval_ns,
                            int64_t coarse_interval_ns) noexcept;

    // Replace the Scrub Cache byte budget on every track. Default 512 MB.
    void set_scrub_byte_budget(std::size_t bytes) noexcept;

    // Toggle the per-track scrub fill source lifecycle (B-strict, ADR-0015).
    // True = paused (open the scrub fill source, run the sweep); false = playing /
    // closed (close the scrub fill source, park). Wired into Compositor::play /
    // pause; can be flipped manually for tests. Does NOT affect Filmstrip fill.
    void set_scrub_fill_active(bool active) noexcept;

    // Toggle the per-track Filmstrip fill loop independently of scrub fill.
    // Defaults true; Compositor::play() leaves this on.
    void set_filmstrip_fill_active(bool active) noexcept;
    void restore_fills_after_scrub() noexcept;

    // ADR-0044: report the currently VISIBLE timeline range + zoom (px/sec) so
    // each track fills its Filmstrip Cache at the matching Thumbnail Ladder rung
    // (derived here from px/sec). Owned + fanned out like the Scrub Window state.
    // A zero range (hi<=lo) disables Filmstrip fill.
    void set_filmstrip_view(ClockTime visible_lo, ClockTime visible_hi,
                            double px_per_sec) noexcept;

    // ADR-0044 addendum: push a live trim PREVIEW (剪映 跟手) for the dragged clip
    // so the Filmstrip band follows the handle (shrink hides, extend reveals). The
    // preview overrides ONLY the filmstrip's view of the clip; broadcast to every
    // track (only the owner acts). `active=false` clears; set_clips/reconcile also
    // clear it when the drag's commit lands. `still_duration` valid (> 0) selects
    // the Freeze/Image constant-hold placement, else a normal [in,out]×speed map.
    void set_filmstrip_trim(const std::string& clip_id, bool active,
                            ClockTime timeline_start, ClockTime source_in,
                            ClockTime source_out, ClockTime still_duration,
                            double speed) noexcept;

    // ADR-0044 (double-buffer anchor): the timeline-ns Filmstrip Surface `k`'s
    // centre maps to — the Filmstrip Anchor renderer `k` tiles its band around.
    // `k` selects the double-buffer target: {0,1} = Main band A/B, {2,3} = Overlay
    // band A/B (ADR-0044 addendum). The host renders the next anchor into the SPARE
    // surface while the DISPLAYED one stays on-screen, then swaps flash-free
    // (AVF-Demo ADR-0007). Cheap: updates the target's anchor + repaints it.
    void set_filmstrip_anchor(int k, int64_t timeline_ns) noexcept;

    // ADR-0044 addendum (Overlay Filmstrip Band): declare the overlay-lane rows the
    // Overlay band (k=2,3) tiles into. Each lane maps an overlay track_id to its
    // row rect [y, y+h) (px) inside the Overlay Surface; the engine tiles that
    // track's thumbnails there, sharing the Main band's horizontal (time)
    // transform. One band covers ALL lanes, so the surface count stays 4 total
    // regardless of lane count. Vertical scroll is host-owned (surface
    // translationY); the host re-pushes layout when lane rows change. Re-tiles both
    // overlay buffers.
    struct OverlayLane {
        std::string track_id;
        float       y = 0.0f;
        float       h = 0.0f;
    };
    void set_filmstrip_overlay_layout(const std::vector<OverlayLane>& lanes) noexcept;

    // ADR-0044: attach / swap / detach host Filmstrip Surface `k` (an
    // ANativeWindow*, nullptr detaches). The engine owns two FilmstripRenderers
    // (double-buffer) in the shared-EGL group, each presenting tiled Filmstrip
    // Cache thumbnails into its surface. Stashed until EGL handles are known
    // (start_pumps re-applies it). Thread-safe; the render thread services it.
    void set_filmstrip_surface(int k, void* window) noexcept;

    // ADR-0044 (double-buffer anchor): install the Anchor Presented sink. Invoked
    // (on a render thread) with the Filmstrip Anchor a renderer just presented,
    // whenever it changes — the host uses it to swap a background-prepared band in
    // without a flash. Fanned out to both renderers.
    void set_filmstrip_present_callback(
        std::function<void(int64_t anchor_ns)> cb) noexcept;

    [[nodiscard]] ClockTime duration() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
