#include "avf/api/editor.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#include "avf/core/clip_time_map.h"
#include "avf/core/glyph_atlas.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/reconcile_plan.h"
#include "avf/core/reverse_trim_mirror.h"
#include "avf/core/ring_write_session.h"
#include "avf/core/text_layout.h"
#include "avf/core/text_shape.h"
#include "avf/core/timeline_grid.h"
#include "avf/core/timeline_validate.h"
#include "avf/core/logger.h"
#include "avf/core/message.h"
#include "avf/core/pipeline.h"
#include "avf/core/playback_clock.h"
#include "avf/core/project_resolution.h"
#include "avf/system/bus.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)
#include "avf/platforms/android/android_audio_sink.h"
#include "avf/platforms/android/android_gl_video_sink.h"
#include "avf/platforms/android/compositor.h"
#include "avf/platforms/android/export_session.h"
#include "avf/platforms/android/mixer.h"
#include "avf/platforms/android/reverse_materialize.h"
#include "avf/platforms/ffmpeg/ffmpeg_demux.h"
#endif

namespace avf {

namespace {
const char* const TAG = "avf::Editor";
// Defined further down (anon namespace); forward-declared so the timeline
// worker can read the monotonic clock too.
int64_t monotonic_now_ns();
}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct Editor::Impl {
    // Timeline state. `tracks` is the explicit track stack (issue 0016):
    // declaration order is the z-order (bottom→top), kind selects the role.
    // It is the source of truth for compositing order; clips reference a track
    // by id (an undeclared id auto-appends a Video track on top at prepare()).
    struct DeclaredTrack {
        std::string id;
        TrackKind   kind = TrackKind::Video;
    };
    std::vector<DeclaredTrack>   tracks;
    std::vector<ClipDescriptor>  clips;

    // Effect Track spans (issue 0017 / 0018). `track_id` records which Effect
    // Track owns the span (vestigial today, load-bearing once Effect Tracks
    // gain their own ordering). `target_track_id` carries the explicit Scope
    // (ADR-0010): empty = global (run on the final composite); non-empty =
    // track:<id> (run on that one declared track's frame before compositing).
    // `effect` is an EffectInstance carrying the definition name + per-
    // instance param overrides (issue 0019).
    struct EffectSpanDesc {
        std::string    track_id;
        std::string    target_track_id;
        EffectInstance effect;
        ClockTime      start{0};
        ClockTime      end{0};
        std::string    id;   // stable Effect Segment id (ADR-0046), "" = anon
    };
    std::vector<EffectSpanDesc>  effect_spans;

    // Boundary Transitions (ADR-0029). Each sits on the boundary between clip
    // `after_clip_index` and the next clip on `track_id` (per-track order by
    // timeline_start). Validated against the clips at prepare()/start_export()
    // (the clips may not all be added yet when add_transition() is called).
    struct TransitionDesc {
        std::string        track_id;
        std::size_t        after_clip_index = 0;
        TransitionInstance transition;
        ClockTime          duration{0};
    };
    std::vector<TransitionDesc>  transitions;

    // Normalise a clip/track id (see core normalize_track_id): an empty id is
    // the implicit "track-0" so single-track callers share one stable track.
    static std::string norm_track_id(const std::string& id) {
        return normalize_track_id(id);
    }

    // Preview state.
    void* preview_surface = nullptr;

    // Callbacks (mirrors Player).
    Editor::ErrorCallback              error_cb;
    Editor::EosCallback                eos_cb;
    Editor::FirstFrameRenderedCallback first_frame_cb;
    // ADR-0044 (double-buffer anchor): Anchor Presented sink → host listener. Kept
    // unguarded (the installer is platform-agnostic); only wired on Android.
    Editor::FilmstripAnchorPresentedCallback film_anchor_presented_cb;

    std::unique_ptr<Pipeline> pipeline;

#if defined(__ANDROID__) || defined(AVF_ANDROID)
    // Audio is fed exclusively by the pull Mixer + audio_loop (ADR-0007 /
    // issue 0014). No element here owns the audio decoder: the AudioTrackSource
    // inside each clip's AudioTrack does. Only the sinks live on Editor::Impl.
    android::AndroidGLVideoSink*   vsink  = nullptr;
    android::AndroidAudioSink*     asink  = nullptr;
#endif

    // Notify-thread plumbing (same shape as Player; dispatch callbacks on
    // a dedicated thread so user handlers can call back into the Editor
    // without re-entering bus watcher / state machine threads).
    std::thread                       notify_thread;
    std::mutex                        notify_mu;
    std::condition_variable           notify_cv;
    std::deque<std::function<void()>> notify_queue;
    bool                              notify_stop = false;

    void notify_loop();
    void post_to_notify(std::function<void()> fn);

    std::atomic<int64_t>                 project_frame_dur_ns{33'333'333};

    [[nodiscard]] TimelineGrid timeline_grid() const noexcept {
      return TimelineGrid(project_frame_dur_ns.load(std::memory_order_relaxed));
    }
    [[nodiscard]] ClockTime quantize_timeline_duration(ClockTime d) const noexcept {
      if (!d.is_valid() || d.nanoseconds() <= 0) return d;
      const TimelineGrid grid = timeline_grid();
      return grid.valid() ? grid.quantize_duration(d) : d;
    }

#if defined(__ANDROID__) || defined(AVF_ANDROID)
    // Root of the by-time video pull tree (ADR-0003). Single-track pass-through
    // over one VideoTrackSource today (issue 0011); multi-clip / multi-track later.
    std::unique_ptr<android::Compositor> tl_comp;

    // Root of the by-time AUDIO pull tree (ADR-0007), the audio mirror of
    // tl_comp. Present only for the multi-clip slice (single-clip preview still
    // uses the legacy push audio branch; ADR-0007's full retirement is 0014).
    // A dedicated audio mix worker pulls it block-by-block, converts the
    // canonical f32 mix to S16 and fills the asink ring (paced by ring free
    // space); the Oboe callback stays drain-only as the master clock.
    std::unique_ptr<android::Mixer>       tl_mixer;

    // Modal export driver (ADR-0009). Built on start_export after the preview
    // timeline is torn down; owns the export-side encoder/muxer/Compositor and
    // a worker thread. Kept here so it outlives start_export and is joined at
    // teardown.
    std::unique_ptr<android::ExportSession> export_session;

    // Build the flattened, validated timeline inputs (track_clips + z-order)
    // shared by preview prepare() and modal export. Mirrors prepare()'s
    // placement validation so export refuses the same malformed timelines.
    Result<void> build_timeline_inputs(std::vector<android::TrackClip>& out_clips,
                                       std::vector<std::string>& out_z) const;

    // Flatten the authored Effect Track spans into the Compositor's EffectSpan
    // descriptor. Shared by preview prepare() and modal export so both apply
    // the SAME timeline effects (otherwise export silently drops them).
    std::vector<android::EffectSpan> build_effect_spans() const;

    // Flatten the authored Transitions into the Compositor's input descriptor
    // (ADR-0029). Shared by preview prepare() and modal export so both blend
    // the SAME transitions. Validation (against the clips) lives in
    // build_timeline_inputs so a malformed transition is rejected before any
    // graph is built.
    std::vector<android::Transition> build_transitions() const;

    std::thread                           audio_thread;
    std::mutex                            audio_mu;
    std::condition_variable               audio_cv;
    bool                                  audio_stop    = false;
    bool                                  audio_running = false;  // produce vs idle
    bool                                  audio_dirty   = false;  // (re)seek pending
    ClockTime                             audio_start{0};         // (re)start cursor
    // Prime (pre-stage) the audio ring at audio_start WITHOUT playing, so a
    // seek-while-paused has fresh PCM buffered by the time the user taps play —
    // the resume then fades in instantly instead of waiting on a post-tap demux
    // seek + decode. One-shot: the audio_loop seeks + fills the ring, then parks.
    bool                                  audio_prime   = false;
    // Prime matching by seek "generation" rather than by position: cursor
    // (tl_last_applied) is the presented *video* frame pts, which lives on a
    // different grid than the audio seek target, so exact position equality is
    // unreliable. Instead every paused seek bumps audio_seek_gen; the prime
    // stamps audio_primed_gen with the gen it finished staging; play() treats a
    // match as "ring already holds audio for the latest seek" → plain-resume.
    uint64_t                              audio_seek_gen   = 0;  // bumped per paused seek
    uint64_t                              audio_primed_gen = 0;  // gen the ring is staged for
    void                                  audio_loop();

    std::thread                           tl_thread;
    std::mutex                            tl_mu;
    std::condition_variable               tl_cv;
    std::condition_variable               tl_open_cv;
    bool                                  tl_active     = false;
    // When true, the timeline worker must NOT close tl_comp on exit — the
    // in-place reconcile (decoder reuse) keeps the Compositor + its pumps alive
    // across the worker restart. False for every cold/warm teardown (keep_graph),
    // where the worker closes the Compositor on its own thread (GL-context-safe)
    // before the orchestrator drops it. Guarded by tl_mu.
    bool                                  tl_keep_comp  = false;
    bool                                  tl_stop       = false;
    bool                                  tl_has_target = false;
        // Seek request/apply bookkeeping (guarded by tl_mu). seek() bumps
        // tl_seek_seq; the timeline worker publishes tl_seek_applied_seq only after
        // the target has actually been PRESENTED. play() compares the two: while
        // they differ a seek is still in flight, and reading tl_last_applied would
        // anchor the clock/audio at the PREVIOUS frame while the pumps head to the
        // new position (black preview, or an immediate EOS if the old position was
        // the end). tl_has_target alone is not enough - the worker clears it before
        // the (slow) seek+wait_pumps_ready+present sequence.
        uint64_t                tl_seek_seq             = 0;
        uint64_t                tl_seek_applied_seq     = 0;
    // ADR-0013: the latest target's present policy — true = proxy-immediate
    // (dragging), false = wait-for-exact (committed/discrete landing). Coalesced
    // with tl_target under tl_mu; the most recent seek's flag wins.
    bool                                  tl_target_interactive = true;
    // R2 of ADR-0013: a pump published a new ring frame, so the timeline
    // worker should re-sample at the current target and present (paused-seek
    // proxy → exact convergence). Guarded by tl_mu, set by the frame-ready
    // callback installed on the Compositor in build_preview_graph.
    bool                                  tl_repaint_request = false;
    // ADR-0003 demo: pending live Layout-transform writes (canvas direct
    // manipulation). set_clip_transform() enqueues here under tl_mu; the
    // timeline worker drains them at loop top and applies each to the LIVE
    // Compositor clip set (Compositor::set_clip_transform), then re-composites
    // — so a transform tracks the finger with no reconcile/rebuild. Guarded by
    // tl_mu.
    struct PendingClipXf {
        std::string id;
        float scale = 1.0f, translate_x = 0.0f, translate_y = 0.0f,
              rotation_deg = 0.0f;
    };
    std::vector<PendingClipXf>            tl_pending_xf;
    // 剪映 实时调样式 热路径: pending live Text Clip STYLE writes (sibling of
    // tl_pending_xf). set_clip_text_style() enqueues here under tl_mu; the worker
    // drains at loop top and applies each to the LIVE Compositor clip set
    // (Compositor::set_clip_text_style), then re-composites — so a slider tracks
    // the finger with no reconcile/rebuild. Guarded by tl_mu.
    struct PendingClipTextStyle {
        std::string id;
        TextSpec    style;
        float       dst_x = 0.0f, dst_y = 0.0f, dst_w = 1.0f, dst_h = 1.0f;
    };
    std::vector<PendingClipTextStyle>     tl_pending_text_style;
    // 剪映 转场时长 热路径: pending live Boundary Transition duration writes (sibling
    // of tl_pending_xf). set_transition_duration() enqueues here under tl_mu; the
    // worker drains at loop top and applies each to the LIVE Compositor transition
    // set (Compositor::set_transition_duration), then re-composites — so the
    // duration slider tracks the finger with no reconcile/rebuild. Guarded by tl_mu.
    struct PendingTransitionDur {
        std::string track_id;
        std::size_t after_clip_index = 0;
        ClockTime   duration{0};
    };
    std::vector<PendingTransitionDur>     tl_pending_tx_dur;
    // 剪映 特效强度 热路径 (ADR-0046): pending live Effect Segment param writes
    // (sibling of tl_pending_tx_dur). set_effect_span_param() enqueues here under
    // tl_mu; the worker drains at loop top and applies each to the LIVE
    // Compositor span set (Compositor::set_effect_span_param), then re-composites
    // — so a 强度 slider tracks the finger with no reconcile/rebuild.
    struct PendingEffectParam {
        std::string id;
        std::string key;
        ParamValue  value;
    };
    std::vector<PendingEffectParam>       tl_pending_fx_param;
    bool                                  tl_open_done  = false;
    bool                                  tl_open_ok    = false;
    bool                                  tl_first_presented = false;
    ClockTime                             tl_target{kClockTimeNone};
    ClockTime                             tl_last_applied{kClockTimeNone};
    std::string                           tl_uri;
    bool                                  prepared_tl = false;  // new-path prepared

    // Clock-paced play (issue 0005): when true the worker advances the cursor
    // sequentially (advance_next) paced off the audio master clock instead of
    // sitting idle waiting for a seek target. Guarded by tl_mu.
    bool                                  tl_playing = false;

    // One-shot transition flag for the playing→paused edge, paired with
    // tl_playing (which only wakes the worker when set to true). Set by
    // Editor::pause(); the worker consumes it, falls through with playing=false
    // and commits tl_comp->pause() on the same iteration. Without this the
    // worker would re-park on the wait predicate after pause flipped tl_playing
    // false, so Compositor::pause() (and the Scrub-Window fill_active=true edge)
    // would never fire — see ADR-0015. Guarded by tl_mu.
    bool                                  tl_pause_pending = false;

    // Frame-step accumulator (issue 0007). Signed net displacement requested by
    // step(±n) while paused: +ve forward, -ve backward. The worker consumes one
    // frame per loop (decrementing toward 0) so rapid taps coalesce to the net
    // count and forward/backward cancel. A seek clears it (the absolute target
    // supersedes any queued relative step). Guarded by tl_mu.
    int                                   tl_step_pending = 0;
    // Wall-clock fallback pacing anchor (CLOCK_MONOTONIC ns / source-pts ns),
    // used before the audio device produces its first timestamp anchor. Reset
    // whenever play starts or the cursor jumps (seek) so pacing re-bases.
    int64_t                               pace_wall_base_ns = -1;
    int64_t                               pace_pts_base_ns  = -1;

    // Master-clock media anchor (issue 0006). The audio device's frame counter
    // is monotonic and does NOT reset on seek, so master_now_ns() maps it to
    // *media* time via a base captured once the post-(re)seek audio has had time
    // to reach the device (grace window). Until then master_now_ns() reports -1
    // and the timeline worker holds the current frame instead of advancing — so
    // a backward seek never dumps frames against the stale pre-seek clock.
    mutable std::atomic<bool>             clk_anchored{false};
    mutable std::atomic<int64_t>          clk_frame_base{0};
    mutable std::atomic<int64_t>          clk_media_base_ns{0};
    std::atomic<int64_t>                  clk_pending_media_ns{0};
    std::atomic<int64_t>                  clk_grace_deadline_ns{0};

    // Throttle (monotonic ns) for the [avsync] log line in timeline_loop, which
    // prints the just-presented VIDEO frame pts vs the AUDIO master clock so A/V
    // drift is observable from logcat. Touched only by the timeline worker.
    int64_t                               avsync_log_last_mono_ns = 0;

    bool                                  tl_audio_dirty = false;

    // Count of frames decoded but skipped (not presented) because they fell too
    // far behind the audio master clock — the catch-up release valve.
    std::atomic<uint64_t>                 tl_frames_dropped{0};

    // Project Resolution (ADR-0016): the composition canvas size. 0 = unset, so
    // the fixed default (720x1280) applies. Pushed to the Compositor at prepare
    // and to the ExportSession at start_export so Preview and Export agree.
    int                                   proj_w_ = 0;
    int                                   proj_h_ = 0;

    // Filmstrip view (ADR-0044): the host-reported VISIBLE timeline range + zoom
    // driving Filmstrip Cache fill. Stored so a call before prepare() is replayed
    // to the Compositor in setup_compositor(). film_px_per_sec_ <= 0 or an empty
    // range means "no view yet" (Filmstrip fill idle).
    int64_t                               film_view_lo_ns_ = 0;
    int64_t                               film_view_hi_ns_ = 0;
    double                                film_px_per_sec_ = 0.0;

    // Filmstrip Surfaces (ADR-0044 double-buffer): the host's second output
    // windows, stashed like preview_surface so a call before prepare() is replayed
    // in setup_compositor. nullptr = detached. Index {0,1} = Main band A/B, {2,3} =
    // Overlay band A/B (ADR-0044 addendum). FOUR total, per-region not per-lane.
    void*                                 film_surface_[4] = {nullptr, nullptr,
                                                              nullptr, nullptr};

    // Overlay Filmstrip Band lane layout (ADR-0044 addendum), stashed for replay in
    // setup_compositor so a pre-prepare push survives the timeline rebuild.
    std::vector<android::Compositor::OverlayLane> film_overlay_lanes_;

    // Default font bytes for Text Clip rasterization (ADR-0036). Set via
    // set_default_font(); handed to the Compositor's Text Pass at prepare.
    std::vector<unsigned char>            default_font_bytes_;

    // Reverse (倒放, ADR-0031). Host-owned work dir where reversed renditions
    // are written/cached; the materialize worker reverses each pending source
    // into <work_dir_>/reversed/<hash(source_uri)>.mp4 and prepare() maps a
    // reversed clip to that file (failing fast if it is missing).
    std::string                           work_dir_;
    std::thread                           reverse_thread_;
    std::atomic<bool>                     reverse_running_{false};
    std::atomic<bool>                     reverse_cancel_{false};

    // Cache path for a source's reversed rendition (keyed by source_uri). Empty
    // when no work dir is set.
    [[nodiscard]] std::string rendition_path(const std::string& source_uri) const {
        if (work_dir_.empty()) return {};
        const auto h = std::hash<std::string>{}(source_uri);
        char hex[17];
        std::snprintf(hex, sizeof(hex), "%016zx", h);
        return work_dir_ + "/reversed/" + hex + ".mp4";
    }

    // Build the lean preview graph: GL sink brought to PAUSED for EGL/present
    // only (no push video branch) + audio sink brought to PAUSED for the master
    // clock (the asink ring is fed by the audio_loop pulling tl_mixer; ADR-0007
    // / issue 0014). The legacy push audio branch (demux→adec→asink) is retired.
    Result<void> build_preview_graph();
    void         timeline_loop();
    void         teardown_timeline();
    // Bring up the timeline workers — Compositor (pull-tree root) + Mixer + the
    // video and audio worker threads — over an ALREADY-built preview graph
    // (pipeline / sinks / EGL / surface). Blocks until the Compositor's open
    // resolves so callers see open errors synchronously. Shared by prepare()
    // (cold start) and reconcile()'s warm swap (ADR-0002 demo), so both paths
    // wire the Compositor identically. Leaves the editor PAUSED.
    Result<void> start_timeline(std::vector<android::TrackClip> track_clips,
                                std::vector<std::string>        z_order);
    // Stop + join both worker threads and drop the Compositor + Mixer while
    // KEEPING the preview graph (pipeline / sinks / EGL / surface) alive. The
    // teardown core shared by teardown_timeline() (which then also drops the
    // graph) and reconcile()'s warm swap (which rebuilds on top of it).
    void         stop_workers_keep_graph();

    // --- in-place Timeline Reconcile (decoder reuse, ADR-0002 Option B) ------
    // Configure tl_comp over the preview graph (Compositor creation + wiring),
    // WITHOUT starting the worker threads. Split out of start_timeline so the
    // in-place reconcile path can keep an already-built Compositor and only
    // restart the workers over it.
    void         setup_compositor(const std::vector<android::TrackClip>& track_clips,
                                  const std::vector<std::string>&        z_order);
    // Bring up the Mixer + audio worker + timeline worker over the ALREADY-built
    // tl_comp (created by setup_compositor or kept across an in-place reconcile)
    // and the preview graph. Blocks until the Compositor's open resolves.
    Result<void> start_workers(std::vector<android::TrackClip> track_clips);
    // Stop + join both worker threads and drop the Mixer, but KEEP tl_comp and
    // its decode pumps ALIVE (decoders stay open). The quiescing half of the
    // in-place reconcile: the consumer (timeline worker) and audio worker are
    // stopped so the per-pump re-parameterisation has no reader racing it.
    void         stop_workers_keep_compositor();
    // True iff `desired` keeps the in-place reconcile eligible: the track set is
    // unchanged and every existing clip per track keeps its decoder (trim / move /
    // speed / reorder), while a NEW clip may be appended (duplicate / split). The
    // gate for the in-place reconcile. Pure (delegates the per-track decision to
    // core::reconcile_plan_keeps_all_current).
    static bool  inplace_eligible(const std::vector<android::TrackClip>& current,
                                  const std::vector<android::TrackClip>& desired);
    // The clip set currently LIVE in tl_comp/tl_mixer (what reconcile() diffs the
    // desired set against). Set on every successful prepare()/reconcile().
    // Touched only by host-thread edit methods (never the timeline worker), but a
    // live-drag mutator (set_clip_transform / set_clip_text_style) can race a
    // commit's reconcile() if the host runs gestures and commits on different
    // threads. `live_clips_mu_` guards the concurrent touch points (the drag
    // mutation loops + reconcile's read-in / assign) — NOT held across
    // stop/start_workers, so it never nests with tl_mu.
    std::vector<android::TrackClip> live_clips_;
    std::mutex                      live_clips_mu_;

    // The Boundary Transitions currently LIVE in tl_comp (ADR-0029). Set by
    // setup_compositor (the only place set_transitions runs), so it reflects
    // exactly what the compositor is blending. reconcile() diffs the desired set
    // against this: the decoder-reuse in-place path re-parameterises clips but
    // NEVER touches the compositor's transition list, so a pure transition edit
    // (add / remove / retime — the clip set is unchanged, so it would otherwise
    // qualify for in-place) MUST fall to the warm rebuild to actually apply.
    std::vector<TransitionDesc>     live_transitions_;

    // The Effect Segments currently LIVE in tl_comp (ADR-0046). Set by
    // setup_compositor (the only place set_effect_spans runs). reconcile() diffs
    // the desired set STRUCTURALLY against this (id / name / range / scope — NOT
    // params, which only ever change through the hot set_effect_span_param path):
    // any structural delta (add / remove / move / trim / swap-effect) forces the
    // warm rebuild, since the in-place clip fast path never re-runs
    // set_effect_spans and would otherwise keep blending the stale span set.
    std::vector<EffectSpanDesc>     live_effect_spans_;

    // Current audio master playback position in source-ns, or -1 if the audio
    // device has not produced a timestamp anchor yet. Lock-free / any thread.
    int64_t      master_now_ns() const;
    // Re-arm the master-clock anchor so master_now_ns() re-establishes it,
    // mapping the device frame counter to `media_ns`. `grace_ns` delays trusting
    // the device clock until post-seek audio is audible (0 for a fresh start at
    // the cursor, where the device counter already starts near the media base).
    void         invalidate_clock_anchor(int64_t media_ns, int64_t grace_ns);
    // Block until frame `pts` is due per the master clock (or wall fallback),
    // returning early if stop/pause/seek interrupts. Returns false if the wait
    // was interrupted and the frame should NOT be presented (re-loop instead).
    bool         pace_until(ClockTime pts);
#endif
};

void Editor::Impl::notify_loop() {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(notify_mu);
            notify_cv.wait(lk, [this] {
                return notify_stop || !notify_queue.empty();
            });
            if (notify_queue.empty()) {
                if (notify_stop) return;
                continue;
            }
            fn = std::move(notify_queue.front());
            notify_queue.pop_front();
        }
        try { fn(); } catch (...) {
            AVF_ERROR(TAG, "notify_loop caught exception");
        }
    }
}

void Editor::Impl::post_to_notify(std::function<void()> fn) {
    if (!fn) return;
    {
        std::lock_guard<std::mutex> lk(notify_mu);
        if (notify_stop) return;
        notify_queue.push_back(std::move(fn));
    }
    notify_cv.notify_one();
}

// ---------------------------------------------------------------------------
// Ctor / dtor
// ---------------------------------------------------------------------------
Editor::Editor() : impl_(std::make_unique<Impl>()) {
    impl_->notify_thread = std::thread([impl = impl_.get()] { impl->notify_loop(); });
    AVF_INFO(TAG, "Editor constructed");
}

Editor::~Editor() {
    if (!impl_) return;
    AVF_INFO(TAG, "Editor destructor start");
#if defined(__ANDROID__) || defined(AVF_ANDROID)
    // Tear down a prepared timeline (worker owns the VideoTrackSource + references
    // the sink; teardown_timeline joins the worker then drops the pipeline).
    if (impl_->prepared_tl || impl_->tl_active) impl_->teardown_timeline();
    // Stop a running reverse materialization and join its worker (ADR-0031).
    impl_->reverse_cancel_.store(true, std::memory_order_release);
    if (impl_->reverse_thread_.joinable()) impl_->reverse_thread_.join();
#endif
    if (impl_->pipeline) {
        (void)impl_->pipeline->change_state(State::Null);
        impl_->pipeline->bus_object()->disable_watcher();
        impl_->pipeline.reset();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->notify_mu);
        impl_->notify_stop = true;
    }
    impl_->notify_cv.notify_all();
    if (impl_->notify_thread.joinable()) impl_->notify_thread.join();
    AVF_INFO(TAG, "Editor destructor done");
}

// ---------------------------------------------------------------------------
// Timeline state
// ---------------------------------------------------------------------------
Result<void> Editor::add_track(const std::string& id, TrackKind kind) {
    const std::string nid = Impl::norm_track_id(id);
    // Re-declaring an existing track is a no-op (keeps its z-position). The
    // declaration order of FIRST appearance is the z-order (issue 0016).
    for (const auto& t : impl_->tracks) {
        if (t.id == nid) return ok();
    }
    impl_->tracks.push_back({nid, kind});
    return ok();
}

Result<void> Editor::remove_track(const std::string& id) {
    const std::string nid = Impl::norm_track_id(id);
    for (auto it = impl_->tracks.begin(); it != impl_->tracks.end(); ++it) {
        if (it->id == nid) { impl_->tracks.erase(it); return ok(); }
    }
    return fail(ErrorCode::NotFound, "track not found");
}

Result<void> Editor::add_clip(ClipDescriptor c) {
    // Auto-declare the clip's track as Video on first sight so it appears in
    // impl_->tracks immediately — this is what lets add_effect_span() validate
    // a `target_track_id` against the declared track list at add-time without
    // forcing the demo to call add_track() first (issue 0018). Re-declaring
    // an existing id is a no-op; an existing non-Video track of the same id
    // is rejected.
    const std::string nid = Impl::norm_track_id(c.track_id);
    bool found = false;
    for (const auto& t : impl_->tracks) {
        if (t.id == nid) {
            if (t.kind != TrackKind::Video) {
                return fail(ErrorCode::InvalidArgument,
                            "track '" + nid + "' already exists as a non-Video track");
            }
            found = true;
            break;
        }
    }
    if (!found) impl_->tracks.push_back({nid, TrackKind::Video});

    // Clips accumulate on a single video track; prepare() sorts them by
    // timeline_start, validates non-overlap, and builds the Track (issue 0012).
    impl_->clips.push_back(std::move(c));
    return ok();
}

Result<void> Editor::clear_clips() {
    // Drop the whole authored timeline so the host can re-specify the desired
    // state for a Timeline Reconcile (ADR-0002 demo). Touches only authored
    // descriptors — a prepared preview graph keeps running until reconcile().
    impl_->clips.clear();
    impl_->tracks.clear();
    impl_->effect_spans.clear();
    impl_->transitions.clear();
    return ok();
}

Result<void> Editor::add_effect_span(const std::string& effect_track_id,
                                     EffectInstance effect,
                                     ClockTime start, ClockTime end,
                                     const std::string& target_track_id,
                                     const std::string& span_id) {
    if (effect.name.empty()) {
        return fail(ErrorCode::InvalidArgument, "effect name is empty");
    }
    if (!start.is_valid() || !end.is_valid() || !(start < end)) {
        return fail(ErrorCode::InvalidArgument,
                    "effect span requires a valid start < end range");
    }
    // Validate the effect against the built-in vocabulary when it is known
    // (empty on non-Android host builds, where we can't validate — accept).
    const auto names = available_effects();
    if (!names.empty() &&
        std::find(names.begin(), names.end(), effect.name) == names.end()) {
        return fail(ErrorCode::InvalidArgument, "unknown effect: " + effect.name);
    }

    const std::string nid = Impl::norm_track_id(effect_track_id);
    // The owning track must be an Effect track. Auto-declare it on top if it
    // does not exist yet; reject a clash with an existing non-Effect track.
    bool found = false;
    for (const auto& t : impl_->tracks) {
        if (t.id == nid) {
            if (t.kind != TrackKind::Effect) {
                return fail(ErrorCode::InvalidArgument,
                            "track '" + nid + "' is not an Effect track");
            }
            found = true;
            break;
        }
    }
    if (!found) impl_->tracks.push_back({nid, TrackKind::Effect});

    // Validate Scope (issue 0018 / ADR-0010). Empty target = global. A
    // non-empty target must reference a DIFFERENT, already-declared,
    // non-Effect track — auto-declaring a target track here would silently
    // create an empty media track, which is almost always a typo.
    std::string target_nid;
    if (!target_track_id.empty()) {
        target_nid = Impl::norm_track_id(target_track_id);
        if (target_nid == nid) {
            return fail(ErrorCode::InvalidArgument,
                        "target_track_id '" + target_nid +
                        "' refers to the owning Effect Track");
        }
        bool target_found = false;
        for (const auto& t : impl_->tracks) {
            if (t.id == target_nid) {
                if (t.kind == TrackKind::Effect) {
                    return fail(ErrorCode::InvalidArgument,
                                "target_track_id '" + target_nid +
                                "' must be a media track, not an Effect Track");
                }
                target_found = true;
                break;
            }
        }
        if (!target_found) {
            return fail(ErrorCode::InvalidArgument,
                        "target_track_id '" + target_nid +
                        "' is not a declared track");
        }
    }

    impl_->effect_spans.push_back(
        {nid, target_nid, std::move(effect), start, end, span_id});
    return ok();
}

Result<void> Editor::add_transition(const std::string& track_id,
                                    std::size_t after_clip_index,
                                    TransitionInstance transition,
                                    ClockTime duration) {
    if (transition.name.empty()) {
        return fail(ErrorCode::InvalidArgument,
                    "transition name must not be empty");
    }
    if (!duration.is_valid() || duration.nanoseconds() <= 0) {
        return fail(ErrorCode::InvalidArgument,
                    "transition duration must be positive");
    }
    // Boundary/abut/overrun checks need the full clip set and run at
    // prepare()/start_export() (validate_timeline_transitions); here we only
    // reject obviously-bad arguments and stash the descriptor. The Definition
    // name is validated against the catalogue by the Compositor at composite
    // time (an unknown name degrades to a hard cut, never a crash).
    impl_->transitions.push_back(
        {Impl::norm_track_id(track_id), after_clip_index,
         std::move(transition), duration});
    return ok();
}

// ---------------------------------------------------------------------------
// Built-in effects
// ---------------------------------------------------------------------------
std::vector<std::string> Editor::available_effects() const {
#if defined(__ANDROID__) || defined(AVF_ANDROID)
    std::vector<std::string> out;
    for (const auto& e : android::builtin_effects()) {
        out.emplace_back(e.name);
    }
    return out;
#else
    return {};
#endif
}

std::vector<std::string> Editor::available_transitions() const {
#if defined(__ANDROID__) || defined(AVF_ANDROID)
    std::vector<std::string> out;
    for (const auto& t : android::builtin_transitions()) {
        out.emplace_back(t.name);
    }
    return out;
#else
    return {};
#endif
}

// ---------------------------------------------------------------------------
// Preview
// ---------------------------------------------------------------------------
#if defined(__ANDROID__) || defined(AVF_ANDROID)

Result<void> Editor::set_preview_surface(void* native_surface) {
    if (impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState,
                    "set_preview_surface after prepare; call Stop/teardown first");
    }
    impl_->preview_surface = native_surface;
    AVF_INFO(TAG, "set_preview_surface: %p", native_surface);
    return ok();
}

Result<void> Editor::rebind_preview_surface(void* native_surface) {
    // Always keep the recorded window in sync so a later cold rebuild (e.g.
    // teardown + prepare) uses the current surface.
    impl_->preview_surface = native_surface;

    // Before prepare (or after teardown) the GL sink doesn't exist yet — there
    // is nothing to rebind, so recording the window is all set_preview_surface
    // would do anyway. The eventual prepare()/build_preview_graph() picks it up.
    if (!impl_->prepared_tl || !impl_->vsink) {
        AVF_INFO(TAG, "rebind_preview_surface (no live sink): %p", native_surface);
        return ok();
    }

    // Live path: hand the new window to the GL sink, which swaps its EGL window
    // surface on its own render thread (keeping the Compositor / decoders /
    // timeline intact). A null handle detaches until the next rebind.
    impl_->vsink->rebind_display_surface(
        static_cast<android::NativeWindowHandle>(native_surface));
    AVF_INFO(TAG, "rebind_preview_surface (live): %p", native_surface);
    return ok();
}

/**
 * 构建时间线预览图。
 * 视频sink（EGL + present only; pull tree feeds it）。
 * 音频sink（pull-fed by audio_loop; master clock provider）。
 */
Result<void> Editor::Impl::build_preview_graph() {
    if (!preview_surface) {
        return fail(ErrorCode::InvalidArgument, "preview surface not set");
    }

    pipeline = std::make_unique<Pipeline>("editor-preview");

    auto vsink_ptr = std::make_shared<android::AndroidGLVideoSink>("vsink");
    vsink_ptr->set_display_surface(
        static_cast<android::NativeWindowHandle>(preview_surface));
    // Per-clip effects are now applied by the Compositor per active clip (so
    // they switch correctly across clips, and preview == export). The sink is
    // a pure presenter for the timeline path — no sink-level effect chain, or
    // it would double-apply the first clip's effects onto every clip.
    vsink_ptr->set_effects({});
    vsink = vsink_ptr.get();
    if (auto rc = pipeline->add(vsink_ptr); !rc) return rc;

    if (vsink_ptr->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "vsink -> PAUSED");
    }

    auto asink_ptr = std::make_shared<android::AndroidAudioSink>("asink");
    asink_ptr->set_format(android::kAudioRate, android::kAudioChannels);
    asink = asink_ptr.get();
    if (auto rc = pipeline->add(asink_ptr); !rc) return rc;

    if (pipeline->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "pipeline -> PAUSED");
    }
    if (asink && asink->audio_clock()) {
        pipeline->set_clock(asink->audio_clock());
    }

    // 总线布线：错误/EOS。第一帧信号来自时间线工作线程（第一次成功呈现），而不是来自push预roll AsyncDone。
    pipeline->bus_object()->enable_watcher([this](MessagePtr msg) {
        if (!msg) return;
        switch (msg->type()) {
            case MessageType::Eos: {
                auto cb = eos_cb;
                if (cb) post_to_notify([cb]() { cb(); });
                break;
            }
            case MessageType::Error: {
                auto cb = error_cb;
                if (!cb) break;
                const int code = static_cast<int>(msg->error_payload().code());
                std::string text = msg->error_payload().message();
                post_to_notify([cb, code, text = std::move(text)]() {
                    cb(code, text);
                });
                break;
            }
            default:
                break;
        }
    });

    AVF_INFO(TAG, "build_preview_graph: lean graph at PAUSED (vsink+asink)");
    return ok();
}

void Editor::Impl::timeline_loop() {
    // Relaunched over a kept Compositor after an in-place reconcile: the decoders
    // (pumps) are already open + re-parameterised, so skip open()/start_pumps()
    // (re-opening live tracks would fail / double-open) and just publish the open
    // handshake so start_workers() unblocks. The EGL context is made current
    // lazily inside sample_composite(), so this new worker thread needs no GL
    // setup here.
    const bool reuse_comp = tl_comp->pumps_active();
    if (reuse_comp) {
        {
            std::lock_guard<std::mutex> lk(tl_mu);
            tl_open_ok   = true;
            tl_open_done = true;
        }
        tl_open_cv.notify_all();
    } else {
        auto open_rc = tl_comp->open();
        {
            std::lock_guard<std::mutex> lk(tl_mu);
            tl_open_ok   = static_cast<bool>(open_rc);
            tl_open_done = true;
        }
        tl_open_cv.notify_all();

        if (!open_rc) {
            AVF_ERROR(TAG, "timeline: Compositor open failed: %s",
                      open_rc.error().message().c_str());
            tl_comp->close();
            return;
        }

        // 将打开的Tracks转换为每个track的解码提前泵。
        // 从此以后，工作线程永远不会在这个线程上解码——它按固定合成率按timeline-time采样每个泵的ready-ring，并复合。
        if (auto rc = tl_comp->start_pumps(); !rc) {
            AVF_ERROR(TAG, "timeline: start_pumps failed: %s",
                      rc.error().message().c_str());
            tl_comp->close();
            return;
        }
    }

    // 呈现一个复合的CachedFrame（texture或黑色），精确地触发一次第一帧回调。
    auto present_frame = [this](const android::CachedFrame& f) {
        if (f.black && vsink) {
            vsink->present_black();
        } else if (f.texture && vsink) {
            vsink->present_external_2d(f.texture, f.width, f.height);
        } else {
            return;
        }
        tl_last_applied = f.pts;
        if (!tl_first_presented) {
            tl_first_presented = true;
            auto cb = first_frame_cb;
            if (cb) post_to_notify([cb]() { cb(); });
        }
    };

    // 按timeline-time t采样复合，并呈现它（一个单帧——泵已经重新定位并等待）。用于seek/step。
    // allow_proxy=false for stepping: a committed single-frame step must land
    // on the exact frame, not a sparse proxy at a nearby position (which
    // produces an advance-then-retreat jitter when the exact frame arrives a
    // moment later). Holding the previous exact frame until the target decodes
    // gives one clean transition.
    auto present_at = [&](ClockTime t, bool allow_proxy = true) -> bool {
        android::CachedFrame f;
        bool all_eos = false;
        if (auto rc = tl_comp->sample_composite(t, f, all_eos, allow_proxy);
            !rc) {
            AVF_WARN(TAG, "timeline: sample_composite failed: %s",
                     rc.error().message().c_str());
            return false;
        }
        present_frame(f);
        return true;
    };

    // 将timeline-time量化到绝对合成网格（k·frame_dur）
    auto snap_grid = [this](int64_t ns) -> int64_t {
        return snap_to_grid(
            ns, project_frame_dur_ns.load(std::memory_order_relaxed));
    };

    /**
     * 事件循环:等"停止/跳转/步进/播放"。跳转/步进重定位 pump 并定格一帧;
     * 播放时按固定合成帧率(project fps)推进 tick,每个 tick 用音频主时钟节拍
     * 等待,然后只读采样各 pump 的 ready-ring 合成呈现——本线程不解码。
     */
    constexpr int64_t kMasterClockWarmupCapNs = 200'000'000LL;
    constexpr int64_t kScrubFillRestoreQuietNs = 300'000'000LL; // 300ms quiet window
    int64_t gate_deadline_ns        = -1; // -1 = re-arm on next stall
    int64_t tick_pts_ns             = -1; // current composition tick (timeline ns)
    int64_t last_dispatched_seek_ns = INT64_MIN; // same-grid dedup for interactive scrub
    int64_t scrub_restore_at_ns     = -1; // >0 while background fills are yielded
    bool    pumps_playing           = false;
    int64_t dur_ns                  = -1; // timeline length (lazy)

    for (;;) {
        bool      do_seek = false;
        bool      seek_interactive = true;  // false = committed: wait for exact
        bool      playing = false;
        bool      repaint_only = false;  // R2: re-present at tick_pts_ns
        bool     restore_fills_only = false;
        int       step_dir = 0;   // -1 / 0 / +1 — consume one step per loop
        ClockTime target;
        uint64_t target_seek_seq = 0;   // seq of the dequeued seek target
        std::vector<PendingClipXf> apply_xf;  // ADR-0003: live transform writes
        std::vector<PendingClipTextStyle> apply_ts;  // live text-style writes
        std::vector<PendingTransitionDur> apply_txd;  // live transition-duration writes
        std::vector<PendingEffectParam> apply_fxp;  // ADR-0046: live effect-param writes
        {
            std::unique_lock<std::mutex> lk(tl_mu);
            auto wake_pred = [this] {
                return tl_stop || tl_has_target || tl_playing
                    || tl_step_pending != 0 || tl_repaint_request
                    || tl_pause_pending || !tl_pending_xf.empty()
                    || !tl_pending_text_style.empty()
                    || !tl_pending_tx_dur.empty()
                    || !tl_pending_fx_param.empty();
            };
            if (!wake_pred() && scrub_restore_at_ns > 0) {
                const int64_t now_ns  = monotonic_now_ns();
                const int64_t wait_ns = scrub_restore_at_ns - now_ns;
                if (wait_ns > 0) {
                    tl_cv.wait_for(lk, std::chrono::nanoseconds(wait_ns), wake_pred);
                }
            } else {
                tl_cv.wait(lk, wake_pred);
            }
            if (tl_stop) break;
            if (!wake_pred() && scrub_restore_at_ns > 0 &&
                monotonic_now_ns() >= scrub_restore_at_ns) {
                restore_fills_only = true;
                scrub_restore_at_ns = -1;
            }
            // Drain pending live transform writes (ADR-0003): applied below on
            // THIS worker thread, so there is no race with sample_composite
            // reading the same clip set.
            if (!tl_pending_xf.empty()) apply_xf.swap(tl_pending_xf);
            if (!tl_pending_text_style.empty())
                apply_ts.swap(tl_pending_text_style);
            if (!tl_pending_tx_dur.empty()) apply_txd.swap(tl_pending_tx_dur);
            if (!tl_pending_fx_param.empty()) apply_fxp.swap(tl_pending_fx_param);
            if (!restore_fills_only) {
                if (tl_has_target) {
                    target           = tl_target; // 合并最新的目标时间
                    target_seek_seq  = tl_seek_seq; // remember which request this is
                    seek_interactive = tl_target_interactive;
                    tl_has_target    = false;
                    do_seek          = true;
                    tl_step_pending  = 0; // 绝对 seek 作废排队的相对 step
                    tl_repaint_request = false; // 新 seek 取代待处理 repaint
                } else if (tl_step_pending != 0) {
                    step_dir       = (tl_step_pending > 0) ? +1 : -1;
                    tl_step_pending -= step_dir;
                    tl_repaint_request = false; // step 自身就会 present
                } else if (tl_repaint_request && !tl_playing) {
                    // 请求重新呈现，但不是播放中，所以是交互式seek。
                    tl_repaint_request = false;
                    repaint_only       = true;
                } else {
                    tl_repaint_request = false; // 播放中，清掉无关的 repaint
                    playing            = tl_playing; // false here is the pause edge
                    tl_pause_pending   = false; // consumed: worker commits below
                }
            }
        }

        // Apply any live Layout-transform writes to the running clip set before
        // we (re)composite (ADR-0003 demo). Same thread as sample_composite, so
        // no lock needed around the Compositor mutation. A repaint was already
        // requested by set_clip_transform when paused; when playing the next
        // tick simply reads the new scalars.
        if (!apply_xf.empty() && tl_comp) {
            for (const auto& x : apply_xf) {
                tl_comp->set_clip_transform(x.id, x.scale, x.translate_x,
                                            x.translate_y, x.rotation_deg);
            }
        }
        // Same for live Text Clip STYLE writes (剪映 实时调样式 热路径): mutate the
        // running clip's `text` style + let the next composite re-rasterise it
        // (Text Pass cache miss on content+style). Same thread as sample_composite.
        if (!apply_ts.empty() && tl_comp) {
            for (const auto& x : apply_ts) {
                tl_comp->set_clip_text_style(x.id, x.style,
                                             x.dst_x, x.dst_y, x.dst_w, x.dst_h);
            }
        }
        // Same for live Boundary Transition duration writes (剪映 转场时长 热路径):
        // mutate the running transition's window width; the next composite reads
        // the new half-widths in synthesise_plan. Same thread as sample_composite.
        if (!apply_txd.empty() && tl_comp) {
            for (const auto& x : apply_txd) {
                tl_comp->set_transition_duration(x.track_id, x.after_clip_index,
                                                 x.duration);
            }
        }
        // Same for live Effect Segment param writes (剪映 特效强度 热路径, ADR-0046):
        // mutate the running span's param; the next synthesise_plan reads it.
        // Same thread as sample_composite, so no lock around the mutation.
        if (!apply_fxp.empty() && tl_comp) {
            for (const auto& x : apply_fxp) {
                tl_comp->set_effect_span_param(x.id, x.key, x.value);
            }
        }

        if (restore_fills_only) {
            if (tl_comp) tl_comp->restore_fills_after_scrub();
            continue;
        }

        const int64_t frame_dur_ns =
            project_frame_dur_ns.load(std::memory_order_relaxed);

        if (dur_ns <= 0 && tl_comp) {
            const ClockTime d = tl_comp->duration();
            if (d.is_valid() && d.nanoseconds() > 0) dur_ns = d.nanoseconds();
        }

        if (do_seek) {
            // 将目标时间量化到绝对合成网格。
            const int64_t g = clamp_to_timeline_grid(
                target.is_valid() ? target.nanoseconds() : 0, dur_ns,
                frame_dur_ns);
            if (seek_interactive) {
                scrub_restore_at_ns = monotonic_now_ns() + kScrubFillRestoreQuietNs;
                if (g == last_dispatched_seek_ns) {
                    std::lock_guard<std::mutex> lk(tl_mu);
                    if (target_seek_seq > tl_seek_applied_seq) {
                        tl_seek_applied_seq = target_seek_seq;
                    }
                    continue;
                }
            } else {
                scrub_restore_at_ns = -1;
            }
            last_dispatched_seek_ns = g;
            // Filmstrip anchors are driven DIRECTLY by the host (Editor::
            // set_filmstrip_anchor per double-buffer target) so the strip pixel-locks
            // to the ruler with zero latency. Driving it from HERE would hop
            // backwards: the worker coalesces rapid seeks and lands on an OLDER
            // target than the ruler already shows, producing the start-of-slide
            // "shake". See ADR-0044.
            tl_comp->seek(ClockTime(g), seek_interactive);
            if (!seek_interactive) {
                // 等待足够长的时间，以便一个向后精确解码（关键帧seek + 向前解码，通常300-500ms）能够到达，
                // 以便在呈现之前显示精确帧，所以一个提交的landing直接显示精确帧而不是一个粗略的代理，这个代理随后会明显收敛。
                // wait_pumps_ready 返回早于目标帧准备好，所以向前/缓存的landing保持快速。
                tl_comp->wait_pumps_ready(/*timeout_ms=*/600);
            } else {
                tl_comp->wait_pumps_ready(/*timeout_ms=*/3);
            }
            tick_pts_ns = g;
            const bool presented = present_at(ClockTime(g));
            std::lock_guard<std::mutex> lk(tl_mu);
            // Publish the seek as APPLIED only once a frame has actually been
            // presented. present_at can fail (sample_composite error); in that
            // case keep the request "in flight" so play() still prefers the
            // requested target over the stale last-applied frame.
            if (presented && target_seek_seq > tl_seek_applied_seq) {
                tl_seek_applied_seq = target_seek_seq;
            }
            pace_wall_base_ns = -1;
            pace_pts_base_ns  = -1;
            gate_deadline_ns  = -1;  // a fresh seek re-arms the warmup hold
            continue;
        }

        if (repaint_only) {
            if (tick_pts_ns >= 0) present_at(ClockTime(tick_pts_ns));
            continue;
        }

        if (step_dir != 0) {
            last_dispatched_seek_ns = INT64_MIN;
            // 步进踩工程合成网格（ADR-0016，预览==导出）：网格挪一个 frame_dur，
            // 每条轨各自用廉价原语推进到覆盖 grid_t——前进 = pump 顺序解码
            // (advance_to，不重 seek，连续前进保持流式)，后退 = pump seek
            // (get_frame_at 命中缓存)——再像播放一样按 grid_t hold-last 取样合成。
            // 不再"顶轨驱动 + 其它对齐顶轨"，混合源帧率与播放/导出一致重采样。
            const int64_t base = snap_grid((tick_pts_ns >= 0)
                ? tick_pts_ns
                : (tl_last_applied.is_valid() ? tl_last_applied.nanoseconds() : 0));
            int64_t gt = clamp_to_timeline_grid(
                base + step_dir * frame_dur_ns, dur_ns, frame_dur_ns);
            android::CachedFrame f;
            bool all_eos = false;
            if (auto rc = tl_comp->step_grid(ClockTime(gt), step_dir, f, all_eos);
                !rc) {
                AVF_WARN(TAG, "timeline: step_grid failed: %s",
                         rc.error().message().c_str());
                continue;
            }
            tick_pts_ns = gt;
            present_frame(f);
            continue;
        }

        if (!playing) {
            if (pumps_playing) { tl_comp->pause(); pumps_playing = false; }
            scrub_restore_at_ns = -1;
            gate_deadline_ns = -1;
            continue;
        }

        if (!pumps_playing) {
            scrub_restore_at_ns = -1;
            last_dispatched_seek_ns = INT64_MIN;
            tl_comp->play();
            pumps_playing = true;
            if (tick_pts_ns < 0) {
                tick_pts_ns = snap_grid(
                    tl_last_applied.is_valid() ? tl_last_applied.nanoseconds() : 0);
            }
        }

        const bool audio_master = (asink && asink->audio_clock());
        {
            const WarmupGate g = warmup_gate(audio_master, master_now_ns(),
                                             monotonic_now_ns(), gate_deadline_ns,
                                             kMasterClockWarmupCapNs);
            gate_deadline_ns = g.deadline_ns;
            if (g.hold) {
                std::unique_lock<std::mutex> lk(tl_mu);
                tl_cv.wait_for(lk, std::chrono::milliseconds(10), [this] {
                    return tl_stop || tl_has_target || !tl_playing;
                });
                continue;
            }
        }

        // 推进一个合成帧;落后主时钟太多则按网格追赶,保持实时而非爬 backlog。
        constexpr int64_t kLateDropThresholdNs = 300'000'000LL;  // 300ms
        const TickAdvance adv = advance_tick(tick_pts_ns, frame_dur_ns,
                                             master_now_ns(), kLateDropThresholdNs);
        tick_pts_ns = adv.tick_ns;
        if (adv.dropped) tl_frames_dropped.fetch_add(1, std::memory_order_relaxed);

        // 告诉泵我们在哪里（解码提前边界）并等待合成帧。
        tl_comp->set_playhead(ClockTime(tick_pts_ns));
        if (!pace_until(ClockTime(tick_pts_ns))) continue;

        android::CachedFrame f;
        bool all_eos = false;
        if (auto rc = tl_comp->sample_composite(ClockTime(tick_pts_ns), f, all_eos);
            !rc) {
            AVF_WARN(TAG, "timeline: sample_composite failed: %s",
                     rc.error().message().c_str());
            continue;
        }

        if (dur_ns < 0) {
            const ClockTime d = tl_comp->duration();
            dur_ns = d.is_valid() ? d.nanoseconds() : 0;
        }
        if (playback_at_eos(all_eos, tick_pts_ns, dur_ns)) {
            AVF_INFO(TAG, "timeline: playback reached EOS");
            tl_comp->pause();
            pumps_playing = false;
            { std::lock_guard<std::mutex> lk(tl_mu); tl_playing = false; }
            // Pause audio too, mirroring Editor::pause(). EOS sets tl_playing=false
            // here, so the host's onEos→pause() early-returns and would otherwise
            // leave the asink in PLAYING with audio_running=true. A subsequent
            // paused-seek then primes PCM into a live sink and it audibly plays
            // ("scrub back after end still has sound"). Bring the sink to PAUSED so
            // its callback emits silence and prime only pre-stages for the next play.
            if (pipeline) (void)pipeline->change_state(State::Paused);
            if (asink && asink->audio_clock()) asink->audio_clock()->reset_anchor();
            {
                std::lock_guard<std::mutex> lk(audio_mu);
                audio_running = false;
                audio_prime   = false;
                audio_cv.notify_all();
            }
            auto cb = eos_cb;
            if (cb) post_to_notify([cb]() { cb(); });
            continue;
        }

        if (dur_ns > 0 && tick_pts_ns >= dur_ns && f.black) {
            continue;
        }

        present_frame(f);

        // A/V-sync probe (logcat only): the just-presented VIDEO frame pts vs the
        // AUDIO master clock, throttled to ~250ms. Video paces to audio so the
        // delta stays small in steady state; a growing delta flags drift. Read
        // the last line before a pause to see where each side stopped.
        {
            const int64_t mono = monotonic_now_ns();
            if (mono - avsync_log_last_mono_ns >= 250'000'000LL) {
                avsync_log_last_mono_ns = mono;
                const int64_t v_ms = f.pts.is_valid() ? f.pts.nanoseconds() / 1'000'000 : -1;
                const int64_t a_ns = master_now_ns();
                if (a_ns >= 0) {
                    const int64_t a_ms = a_ns / 1'000'000;
                    AVF_INFO(TAG, "[avsync] V=%lldms A=%lldms d=%+lldms",
                             (long long)v_ms, (long long)a_ms,
                             (long long)(v_ms - a_ms));
                } else {
                    AVF_INFO(TAG, "[avsync] V=%lldms A=-- (audio not anchored)",
                             (long long)v_ms);
                }
            }
        }
    }
    // Close the Compositor on the worker thread (its EGL context owns the
    // textures) UNLESS an in-place reconcile asked to keep it alive across the
    // worker restart. For keep_graph/teardown the flag is false, so the worker
    // still closes GL-safely here before the orchestrator drops tl_comp.
    bool keep_comp;
    {
        std::lock_guard<std::mutex> lk(tl_mu);
        keep_comp = tl_keep_comp;
    }
    if (!keep_comp) tl_comp->close();
}

/**
 * 音频混合工作线程。
 * 拉取Mixer块，将规范的f32混合转换为设备S16，并填充asink环，按环空闲空间（背压）。
 * 与视频时间线工作线程镜像，但由环而不是时钟驱动——因为音频是主时钟，必须领先于设备。
 */
void Editor::Impl::audio_loop() {
    auto* mixer = tl_mixer.get();
    auto* sink  = asink;
    if (!mixer || !sink) return;

    std::vector<int16_t> s16;

    // Convert one canonical block to interleaved S16 in `s16`. Returns the byte
    // count of the converted block (0 for an empty block).
    auto to_s16 = [&](android::AudioBlock& b) -> size_t {
        const int64_t frames = b.frames;
        if (frames <= 0) { s16.clear(); return 0; }
        s16.resize(static_cast<size_t>(frames) * android::kAudioChannels);
        if (b.silent || b.samples.empty()) {
            std::fill(s16.begin(), s16.end(), static_cast<int16_t>(0));
        } else {
            for (size_t i = 0; i < s16.size() && i < b.samples.size(); ++i) {
                float v = std::max(-1.0f, std::min(1.0f, b.samples[i]));
                s16[i] = static_cast<int16_t>(std::lrintf(v * 32767.0f));
            }
        }
        return s16.size() * sizeof(int16_t);
    };

    // Resume bookkeeping for the current `blk`'s ring write. Persists across a
    // pause/seek interruption so the RE-attempt resumes from the unwritten tail
    // instead of re-sending the whole block (a duplicated prefix was the "呲" pop
    // + L/R desync right after resume). Pure/host-tested (core RingWriteCursor).
    RingWriteCursor blk_cursor;

    // Convert one canonical block to S16 and write it to the ring, blocking on a
    // full ring. Resumes from blk_cursor so a pause/seek-interrupted block is
    // completed (not duplicated) on the next attempt. Returns false if
    // pause/seek/stop interrupted the write (blk_cursor keeps the progress).
    auto write_block = [&](android::AudioBlock& b) -> bool {
        const size_t total = to_s16(b);
        if (total == 0) { blk_cursor.reset(); return true; }
        blk_cursor.begin(total);  // applies the shrink guard
        const auto* base = reinterpret_cast<const uint8_t*>(s16.data());
        while (!blk_cursor.done(total)) {
            {
                std::lock_guard<std::mutex> lk(audio_mu);
                if (audio_stop || !audio_running || audio_dirty) return false;
            }
            const size_t n = sink->write_external(base + blk_cursor.written(),
                                                  total - blk_cursor.written());
            if (n == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            blk_cursor.advance(n);
        }
        blk_cursor.reset();  // whole block flushed; the next block starts fresh
        return true;
    };

    // `blk`, `primed`, and `pending` persist across pause/resume. A plain
    // resume (no intervening seek) keeps the Mixer's position and the buffered
    // ring, so we continue streaming instead of flushing + re-seeking — which
    // re-decodes from scratch and stalls audio for hundreds of ms on resume.
    android::AudioBlock blk;
    bool primed  = false;  // Mixer positioned + a block fetched at least once
    bool pending = false;  // `blk` fetched but not yet fully written to the ring

    for (;;) {
        bool prime = false;
        {
            std::unique_lock<std::mutex> lk(audio_mu);
            audio_cv.wait(lk, [this] {
                return audio_stop || audio_running || audio_prime;
            });
            if (audio_stop) return;
            // Prime is a paused-only pre-stage; once play() flips audio_running
            // we are a normal resume, not a prime.
            prime       = audio_prime && !audio_running;
            audio_prime = false;
        }

        ClockTime start;
        bool      dirty;
        uint64_t  gen;
        {
            std::lock_guard<std::mutex> lk(audio_mu);
            start       = audio_start;
            dirty       = audio_dirty;
            audio_dirty = false;
            gen         = audio_seek_gen;  // the seek this pass is staging for
        }

        // (Re)anchor only on a real seek (or the very first start): flush stale
        // audio and seek the Mixer to `start`. Otherwise this is a plain resume
        // — fall straight through and keep streaming from where we paused.
        if (dirty || !primed) {
            sink->flush_external();
            if (auto rc = mixer->get_block_at(start, blk); !rc) {
                std::unique_lock<std::mutex> lk(audio_mu);
                audio_cv.wait_for(lk, std::chrono::milliseconds(20), [this] {
                    return audio_stop || audio_dirty || audio_running || audio_prime;
                });
                if (audio_stop) return;
                continue;  // primed stays false → retry the seek next wake
            }
            primed      = true;
            pending     = true;  // the freshly-seeked block still needs writing
            blk_cursor.reset();  // fresh block + flushed ring: write from the start
        }

        if (prime) {
            // Pre-stage PCM at the freshly-sought position WITHOUT playing. The
            // sink is Paused, so its callback emits silence and does NOT drain
            // the ring — the audio we stage here survives until the next play(),
            // which then fades in instantly. We only stage ~kPrimeTargetBytes
            // (≈1s), not a full ring: decode runs many× realtime, so that's
            // plenty to bridge the resume until normal streaming tops the ring
            // back up — no point spending the decode burst to fill all ~5.5s.
            constexpr size_t kPrimeTargetBytes =
                static_cast<size_t>(android::kAudioRate) *
                android::kAudioChannels * sizeof(int16_t);  // ~1.0s S16 stereo
            size_t staged = 0;
            for (;;) {
                {
                    std::lock_guard<std::mutex> lk(audio_mu);
                    if (audio_stop) return;
                    // A new seek or an actual play() supersedes this prime pass.
                    if (audio_running || audio_dirty) break;
                }
                if (staged >= kPrimeTargetBytes) break;  // staged enough
                if (pending) {
                    const size_t bytes = to_s16(blk);
                    if (bytes > 0) {
                        if (sink->writable_external() < bytes) break;  // ring full
                        sink->write_external(s16.data(), bytes);       // room ensured
                        staged += bytes;
                    }
                    pending = false;
                }
                bool reos = false;
                if (auto rc = mixer->advance_next(blk, reos); !rc) break;
                if (reos) { pending = false; break; }  // timeline end; ring staged
                pending = true;
            }
            // Publish that the ring is staged for this seek gen so play() can
            // plain-resume — unless a newer seek already superseded us.
            {
                std::lock_guard<std::mutex> lk(audio_mu);
                if (!audio_dirty && gen == audio_seek_gen) {
                    audio_primed_gen = gen;
                } else if (!audio_dirty && !audio_running) {
                    audio_dirty = true;
                    audio_prime = true;
                }
            }
            continue;  // re-wait; play() resumes streaming from the staged ring
        }

        // Stream forward until paused / sought / stopped / end-of-timeline.
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(audio_mu);
                if (audio_stop) return;
                if (!audio_running || audio_dirty) break;
            }
            // Re-attempt the last (pause-interrupted) block first. write_block
            // resumes from blk_cursor, so any bytes already in the ring are NOT
            // re-sent — a clean continuation, never a duplicate.
            if (pending) {
                if (!write_block(blk)) break;  // interrupted again → stay pending
                pending = false;
            }
            bool reos = false;
            if (auto rc = mixer->advance_next(blk, reos); !rc) break;
            if (reos) {
                // Timeline audio ended: stop feeding; the ring drains to silence
                // while the device clock keeps advancing. Wait for a new command.
                pending = false;
                std::unique_lock<std::mutex> lk(audio_mu);
                audio_cv.wait(lk, [this] {
                    return audio_stop || audio_dirty || !audio_running;
                });
                if (audio_stop) return;
                break;
            }
            pending = true;
            if (!write_block(blk)) break;  // pause/seek interrupted → retry later
            pending = false;
        }
    }
}

namespace {
int64_t monotonic_now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}
}  // namespace

int64_t Editor::Impl::master_now_ns() const {
    if (!asink) return -1;
    auto* clk = asink->audio_clock();
    if (!clk) return -1;
    int64_t sys_ns = 0, frame_pos = 0;
    int32_t rate = 0;
    if (!clk->sync_anchor(&sys_ns, &frame_pos, &rate) || rate <= 0) return -1;

    // Device-timestamp freshness guard. sync_anchor returns the LAST sample
    // getTimestamp produced; right after a (cold) stream start it can be a
    // sys_ns far in the past (or getTimestamp briefly fails and the stale
    // sample lingers). The interpolation term (now - sys_ns) would then explode
    // and fling the master clock by ~that amount (observed: +965s → playhead to
    // EOS, video stalls while audio plays). Reject an implausibly old/negative
    // sample: until a fresh one lands, report "not ready" so pacing uses the
    // wall clock (the device runs continuously now, so this self-heals fast).
    const int64_t now    = monotonic_now_ns();
    constexpr int64_t kMaxTimestampAgeNs = 500'000'000LL;  // 500ms
    int64_t interp = now - sys_ns;
    if (!clk_anchored.load(std::memory_order_acquire)) {
        if (interp < 0 || interp > kMaxTimestampAgeNs) return -1;
        if (now < clk_grace_deadline_ns.load(std::memory_order_acquire)) {
            return -1;
        }
        clk_frame_base.store(frame_pos, std::memory_order_release);
        clk_media_base_ns.store(clk_pending_media_ns.load(std::memory_order_acquire),
                                std::memory_order_release);
        clk_anchored.store(true, std::memory_order_release);
    }
    const int64_t frame_base = clk_frame_base.load(std::memory_order_acquire);
    const int64_t media_base = clk_media_base_ns.load(std::memory_order_acquire);
    const int64_t played_ns  = (frame_pos - frame_base) * 1'000'000'000LL / rate;
    // Clamp the interpolation so a frozen device timestamp can never run the
    // clock away after anchoring (steady state keeps interp at a few ms).
    if (interp < 0) interp = 0;
    if (interp > kMaxTimestampAgeNs) interp = kMaxTimestampAgeNs;
    return media_base + played_ns + interp;
}

void Editor::Impl::invalidate_clock_anchor(int64_t media_ns, int64_t grace_ns) {
    clk_pending_media_ns.store(media_ns, std::memory_order_release);
    clk_grace_deadline_ns.store(monotonic_now_ns() + grace_ns,
                                std::memory_order_release);
    clk_anchored.store(false, std::memory_order_release);
}

bool Editor::Impl::pace_until(ClockTime pts) {
    const int64_t P = pts.nanoseconds();
    for (;;) {
        int64_t cur = master_now_ns();
        if (cur < 0) {
            // 音频设备没有锚点，即音频流还在预热，因此需要使用墙钟作为基线
            const int64_t mono = monotonic_now_ns();
            std::lock_guard<std::mutex> lk(tl_mu);
            if (pace_wall_base_ns < 0) {
                pace_wall_base_ns = mono;
                pace_pts_base_ns  = P;
            }
            cur = pace_pts_base_ns + (mono - pace_wall_base_ns);
        }
        const int64_t wait_ns = P - cur;
        if (wait_ns <= 0) return true;  // frame is due (or late) → present now

        // 睡眠在有限的时间片中，以便重新检查主时钟（音频可能刚刚产生了它的第一个锚点），并保持对暂停/跳转/停止的响应
        const int64_t slice = std::min<int64_t>(wait_ns, 15'000'000LL);
        std::unique_lock<std::mutex> lk(tl_mu);
        if (tl_stop || tl_has_target || !tl_playing) return false;
        tl_cv.wait_for(lk, std::chrono::nanoseconds(slice), [this] {
            return tl_stop || tl_has_target || !tl_playing;
        });
        if (tl_stop || tl_has_target || !tl_playing) return false;
    }
}

void Editor::Impl::stop_workers_keep_graph() {
    // This is a teardown: the worker MUST close tl_comp on its own thread (GL
    // context-safe) before we drop it below, so clear any in-place keep flag.
    {
        std::lock_guard<std::mutex> lk(tl_mu);
        tl_keep_comp = false;
    }
    // Quiesce both workers (the decode pumps stay alive)...
    stop_workers_keep_compositor();
    // ...then drop the Mixer (its audio decoders) AND the Compositor (its pumps):
    // the cold half, used by teardown_timeline and reconcile()'s warm rebuild.
    // Worker is already gone so no present can race the destruction (its context
    // owns the texture).
    tl_mixer.reset();
    tl_comp.reset();
}

void Editor::Impl::teardown_timeline() {
    stop_workers_keep_graph();
    if (pipeline) {
        (void)pipeline->change_state(State::Null);
        pipeline->bus_object()->disable_watcher();
        pipeline.reset();
    }
    vsink = nullptr;
    asink = nullptr;
    prepared_tl = false;
    live_clips_.clear();
    live_transitions_.clear();
    live_effect_spans_.clear();
    tl_first_presented = false;
    tl_last_applied = ClockTime{kClockTimeNone};
    pace_wall_base_ns = -1;
    pace_pts_base_ns  = -1;
}

std::vector<android::EffectSpan> Editor::Impl::build_effect_spans() const {
    const TimelineGrid grid = timeline_grid();
    std::vector<android::EffectSpan> spans;
    spans.reserve(effect_spans.size());
    for (const auto& s : effect_spans) {
        android::EffectSpan span;
        span.effect          = s.effect;
        if (grid.valid()) {
            const TimelineSpan norm = grid.normalize_span(s.start, s.end);
            span.start = grid.time(norm.begin);
            span.end   = grid.time(norm.end);
        } else {
            span.start = s.start;
            span.end   = s.end;
        }
        span.target_track_id = s.target_track_id;
        span.id              = s.id;
        spans.push_back(std::move(span));
    }
    return spans;
}

std::vector<android::Transition> Editor::Impl::build_transitions() const {
    std::vector<android::Transition> out;
    out.reserve(transitions.size());
    for (const auto& t : transitions) {
        android::Transition tr;
        tr.track_id         = t.track_id;
        tr.after_clip_index = t.after_clip_index;
        tr.transition       = t.transition;
        tr.duration         = quantize_timeline_duration(t.duration);
        out.push_back(std::move(tr));
    }
    return out;
}

Result<void> Editor::Impl::build_timeline_inputs(
    std::vector<android::TrackClip>& out_clips,
    std::vector<std::string>&        out_z) const {
    if (clips.empty()) {
        return fail(ErrorCode::InvalidState, "no clip added; call add_clip first");
    }

    out_clips.clear();
    out_clips.reserve(clips.size());
    for (const auto& c : clips) {
        android::TrackClip tc;
        tc.id             = c.id;            // Clip Identity (ADR-0002 demo)
        tc.track_id       = c.track_id;
        tc.source_uri     = c.source_uri;
        tc.source_in      = c.source_in.is_valid()      ? c.source_in      : ClockTime(0);
        tc.source_out     = c.source_out;
        tc.timeline_start = c.timeline_start.is_valid() ? c.timeline_start : ClockTime(0);

        // Reverse (倒放, ADR-0031): a reversed clip plays the reversed rendition
        // FORWARD. Swap source_uri -> the cached rendition and mirror the trim
        // ([in,out) -> [D-out, D-in)). Fail fast if the rendition is missing —
        // materialize_reversals() must have produced it first. Ignored for a
        // Freeze (still clip). The rest of the pipeline sees an ordinary clip.
        // Valid only for a reversed clip: the rendition duration D used to mirror
        // both the trim and the Keyframes onto the reversed rendition (ADR-0033).
        ClockTime reverse_d = kClockTimeNone;
        if (c.reversed && !c.still_duration.is_valid()) {
            if (work_dir_.empty()) {
                return fail(ErrorCode::InvalidState,
                            "reverse: no work dir; call set_work_dir() first");
            }
            const std::string rpath = rendition_path(c.source_uri);
            if (rpath.empty() || !std::filesystem::exists(rpath)) {
                return fail(ErrorCode::InvalidState,
                            "reverse: rendition missing for '" + c.source_uri +
                                "'; call materialize_reversals() first");
            }
            ffmpeg::FfmpegDemux probe("reverse-probe");
            probe.set_source_url(rpath);
            int64_t d_ns = 0;
            // open_input() (which reads the container duration) runs on the
            // READY -> PAUSED transition, not NULL -> READY — so the probe must
            // reach PAUSED before duration() is valid.
            if (probe.change_state(State::Paused) != StateChangeReturn::Failure) {
                const ClockTime pd = probe.duration();
                d_ns = pd.is_valid() ? pd.nanoseconds() : 0;
            }
            probe.change_state(State::Null);
            if (d_ns <= 0) {
                return fail(ErrorCode::InvalidState,
                            "reverse: rendition has no duration: " + rpath);
            }
            const ReversedTrim m =
                mirror_reversed_trim(c.source_in, c.source_out, ClockTime(d_ns));
            tc.source_uri = rpath;
            tc.source_in  = m.source_in;
            tc.source_out = m.source_out;
            reverse_d     = ClockTime(d_ns);
        }
        tc.gain           = c.gain;
        // Authoring-layer Speed clamp (ADR-0017): the ONLY place Speed is
        // clamped. Downstream (ClipTimeMap, AudioStretch) apply it faithfully so
        // video frame selection and audio stretch never diverge.
        tc.speed          = std::clamp(c.speed > 0.0 ? c.speed : 1.0,
                                       ClipTimeMap::kMinSpeed, ClipTimeMap::kMaxSpeed);
        tc.pitch_follow   = c.pitch_follow;
        tc.still_duration = c.still_duration;   // still clip: Freeze/Text (ADR-0032/0036)
        tc.text           = c.text;             // Text Clip content + style (ADR-0036)
        tc.text_anim      = c.text_anim;        // Per-glyph stagger animation (issue 0038)
        tc.image          = c.image;            // Image Clip source (CONTEXT "Image Clip")
        tc.opacity        = c.opacity;
        tc.dst_x          = c.dst_rect.x;
        tc.dst_y          = c.dst_rect.y;
        tc.dst_w          = c.dst_rect.w;
        tc.dst_h          = c.dst_rect.h;
        tc.scale          = c.scale;          // Layout transform (ADR-0034)
        tc.translate_x    = c.translate_x;
        tc.translate_y    = c.translate_y;
        tc.rotation_deg   = c.rotation_deg;
        tc.effects        = c.effects;   // Clip Effect chain (applied by Compositor)

        // Demux the channel-tagged Property Curves into the typed fields the
        // consuming layers read (ADR-0033): Opacity → Compositor, Gain →
        // AudioTrack. A channel with no curve keeps the scalar field as constant.
        // For a reversed clip the Keyframes are mirrored onto the rendition's
        // source axis with the SAME D as the trim, so the animation runs with the
        // content (a fade-in becomes a timeline fade-out).
        for (const auto& ap : c.animated_properties) {
            const PropertyCurve curve =
                reverse_d.is_valid() ? mirror_property_curve(ap.curve, reverse_d)
                                     : ap.curve;
            switch (ap.channel) {
                case AnimChannel::Opacity:    tc.opacity_curve     = curve; break;
                case AnimChannel::Gain:       tc.gain_curve        = curve; break;
                case AnimChannel::Scale:      tc.scale_curve       = curve; break;
                case AnimChannel::TranslateX: tc.translate_x_curve = curve; break;
                case AnimChannel::TranslateY: tc.translate_y_curve = curve; break;
                case AnimChannel::Rotation:   tc.rotation_curve    = curve; break;
            }
        }
        out_clips.push_back(std::move(tc));
    }

    std::sort(out_clips.begin(), out_clips.end(),
              [](const android::TrackClip& a, const android::TrackClip& b) {
                  if (a.track_id != b.track_id) return a.track_id < b.track_id;
                  return a.timeline_start < b.timeline_start;
              });

    {
        const TimelineGrid grid = timeline_grid();
        if (grid.valid()) {
            std::vector<int64_t> natural_ns(out_clips.size(), 0);
            for (size_t i = 0; i < out_clips.size(); ++i) {
                const auto& c = out_clips[i];
                if (c.still_duration.is_valid() &&
                    c.still_duration.nanoseconds() > 0) {
                    natural_ns[i] = c.still_duration.nanoseconds();
                } else if (c.source_out.is_valid()) {
                    natural_ns[i] =
                        PlacedClipMap(c.source_in, c.source_out, c.speed,
                                        c.timeline_start)
                            .duration()
                            .nanoseconds();
                }
            }

            for (size_t begin = 0; begin < out_clips.size();) {
                size_t end = begin + 1;
                while (end < out_clips.size() &&
                        out_clips[end].track_id == out_clips[begin].track_id) {
                    ++end;
                }
                std::vector<TimelineLayoutInput> req;
                req.reserve(end - begin);
                for (size_t i = begin; i < end; ++i) {
                    req.push_back(TimelineLayoutInput{
                        out_clips[i].timeline_start.nanoseconds(), natural_ns[i]});
                }
                const std::vector<TimelineLayout> laid =
                    normalize_track_layout(req, grid);
                for (size_t i = begin; i < end; ++i) {
                    const TimelineLayout& l = laid[i - begin];
                    out_clips[i].timeline_start = ClockTime(l.start_ns);
                    out_clips[i].timeline_duration =
                        l.duration_ns > 0 ? ClockTime(l.duration_ns)
                                            : kClockTimeNone;
                }
                begin = end;
            }
        }
    }
    // Timeline-integrity rules (multi-clip source_out + Speed-aware overlap) are
    // pure; run them in core so they are host-testable (ADR-0003).
    {
        std::vector<TimelineClipSpec> specs;
        specs.reserve(out_clips.size());
        for (const auto& tc : out_clips) {
            TimelineClipSpec s{tc.track_id,      tc.source_in, tc.source_out,
                               tc.speed,         tc.timeline_start,
                               tc.timeline_duration, tc.still_duration};
            // No decodable source: Text (ADR-0036) or Image (ADR-0040). A Freeze
            // re-decodes a real source, so it is NOT injected.
            s.injected_still =
                !tc.text.content.empty() || !tc.image.uri.empty();
            specs.push_back(std::move(s));
        }
        if (auto v = validate_timeline_clips(specs); !v.ok) {
            return fail(ErrorCode::InvalidArgument, v.error.c_str());
        }
        if (auto v = validate_timeline_grid(
            specs, project_frame_dur_ns.load(std::memory_order_relaxed));
            !v.ok) {
            return fail(ErrorCode::Internal, v.error.c_str());
        }
        // Text/Image clips (no source) must carry a positive still_duration, or
        // the VideoTrack would deref a decoder it never opened (ADR-0036/0040).
        if (auto v = validate_still_clip_invariants(specs); !v.ok) {
            return fail(ErrorCode::InvalidArgument, v.error.c_str());
        }
        // Transitions (ADR-0029): adjacency / abut / fits-each-half / no
        // shared-clip overrun — Speed-aware, host-tested in core.
        if (!transitions.empty()) {
            std::vector<TimelineTransitionSpec> tspecs;
            tspecs.reserve(transitions.size());
            for (const auto& t : transitions) {
                tspecs.push_back({Impl::norm_track_id(t.track_id),
                                  t.after_clip_index,
                                  quantize_timeline_duration(t.duration)});
            }
            if (auto v = validate_timeline_transitions(std::move(specs),
                                                       std::move(tspecs));
                !v.ok) {
                return fail(ErrorCode::InvalidArgument, v.error.c_str());
            }
        }
    }

    out_z.clear();
    auto push_unique = [&](const std::string& id) {
        if (std::find(out_z.begin(), out_z.end(), id) == out_z.end()) {
            out_z.push_back(id);
        }
    };
    for (const auto& t : tracks) {
        if (t.kind == TrackKind::Effect) continue;
        push_unique(t.id);
    }
    for (const auto& c : clips) {
        push_unique(Impl::norm_track_id(c.track_id));
    }
    return ok();
}

void Editor::Impl::setup_compositor(
    const std::vector<android::TrackClip>& track_clips,
    const std::vector<std::string>&        z_order) {
    // Compositor (pull-tree root) over the tracks, sharing the sink's GL context.
    tl_comp = std::make_unique<android::Compositor>("timeline-comp");
    tl_comp->set_clips(track_clips);          // copy; the Mixer needs them too
    tl_comp->set_track_order(z_order);        // explicit z-order (issue 0016)
    tl_comp->set_project_resolution(proj_w_, proj_h_);  // ADR-0016
    tl_comp->set_frame_duration(ClockTime(                // ADR-0016: frame-align
        project_frame_dur_ns.load(std::memory_order_relaxed)));  // clip activation
    // Replay any Filmstrip view set before prepare() (ADR-0044).
    if (film_px_per_sec_ > 0.0 && film_view_hi_ns_ > film_view_lo_ns_) {
        tl_comp->set_filmstrip_view(ClockTime{film_view_lo_ns_},
                                    ClockTime{film_view_hi_ns_}, film_px_per_sec_);
    }
    // Replay any Filmstrip Surfaces set before prepare() (ADR-0044 double-buffer).
    // The renderers start once EGL is shared (start_pumps) and adopt these windows.
    // {0,1} Main band, {2,3} Overlay band (ADR-0044 addendum).
    for (int k = 0; k < 4; ++k) {
        if (film_surface_[k]) tl_comp->set_filmstrip_surface(k, film_surface_[k]);
    }
    // Replay any Overlay Filmstrip Band lane layout set before prepare().
    if (!film_overlay_lanes_.empty()) {
        tl_comp->set_filmstrip_overlay_layout(film_overlay_lanes_);
    }
    // Route Anchor Presented up to the host listener (double-buffer swap).
    tl_comp->set_filmstrip_present_callback([this](int64_t anchor_ns) {
        auto cb = film_anchor_presented_cb;
        if (cb) cb(ClockTime{anchor_ns});
    });
    if (!default_font_bytes_.empty()) {                 // ADR-0036
        tl_comp->set_default_font_bytes(default_font_bytes_);
    }
    if (!effect_spans.empty()) {                        // issue 0017
        tl_comp->set_effect_spans(build_effect_spans());
    }
    if (!transitions.empty()) {                         // ADR-0029
        tl_comp->set_transitions(build_transitions());
    }
    // Snapshot what this fresh Compositor is now blending (empty when none) so
    // reconcile() can detect a later transition-only edit and route it through
    // the warm rebuild instead of the transition-blind in-place fast path.
    live_transitions_ = transitions;
    live_effect_spans_ = effect_spans;   // ADR-0046: mirror what tl_comp blends
    tl_comp->set_shared_egl_context(vsink->egl_display(), vsink->egl_context(),
                                    vsink->egl_config());
    Impl* impl = this;
    tl_comp->set_frame_ready_callback([impl] {
        std::lock_guard<std::mutex> lk(impl->tl_mu);
        impl->tl_repaint_request = true;
        impl->tl_cv.notify_all();
    });
    // Let the compositor's ring reuse skip the output texture the preview sink
    // is actively blitting, so it never clears a texture mid-present (the
    // transition-scrub black flash). Cheap atomic load on the timeline worker.
    android::AndroidGLVideoSink* sink = vsink;
    tl_comp->set_held_texture_query(
        [sink]() -> uint32_t { return sink ? sink->presenting_texture() : 0; });
}

Result<void> Editor::Impl::start_workers(
    std::vector<android::TrackClip> track_clips) {
    // The synchronous cost here is Mixer::open (audio avformat) plus the blocking
    // wait on tl_comp->open() (every VIDEO track's avformat + codec + first
    // decode); the latter dominates a warm rebuild, which is why the additive
    // reconcile (ADR-0041) avoids reopening kept tracks.
    // Reuse a kept Mixer across an in-place reconcile (its audio decoders stay
    // open — Mixer::reconcile already re-parameterised it). Otherwise build one.
    if (!tl_mixer) {
        tl_mixer = std::make_unique<android::Mixer>("timeline-mixer");
        // Audio decode backend (ADR-0047). Software (libavcodec) is the default;
        // flip to Hardware here (or wire a setter) to A/B against MediaCodec.
        tl_mixer->set_decode_mode(android::AudioDecodeMode::Software);
        tl_mixer->set_clips(std::move(track_clips));
        if (auto rc = tl_mixer->open(); !rc) return rc;
    }

    {
        std::lock_guard<std::mutex> lk(audio_mu);
        audio_stop       = false;
        audio_running    = false;
        audio_dirty      = false;
        audio_prime      = false;
        audio_seek_gen   = 0;
        audio_primed_gen = 0;
    }
    audio_thread = std::thread([impl = this] { impl->audio_loop(); });
    {
        std::lock_guard<std::mutex> lk(tl_mu);
        tl_stop            = false;
        tl_has_target      = false;
        // A worker restart drops any queued seek; keep the request/applied
        // counters in sync so play() does not treat a stale target as pending.
        tl_seek_seq         = 0;
        tl_seek_applied_seq = 0;
        tl_repaint_request = false;
        tl_open_done       = false;
        tl_open_ok         = false;
        tl_first_presented = false;
        tl_playing         = false;
        pace_wall_base_ns  = -1;
        pace_pts_base_ns   = -1;
        tl_active          = true;
        tl_keep_comp       = false;  // this worker closes tl_comp on exit by default
    }
    tl_thread = std::thread([impl = this] { impl->timeline_loop(); });

    // Block until open() resolves so callers see open errors synchronously.
    std::unique_lock<std::mutex> lk(tl_mu);
    tl_open_cv.wait(lk, [&] { return tl_open_done; });
    const bool ok_open = tl_open_ok;
    lk.unlock();
    if (!ok_open) return fail(ErrorCode::IoFailed, "timeline source open failed");
    return ok();
}

Result<void> Editor::Impl::start_timeline(
    std::vector<android::TrackClip> track_clips,
    std::vector<std::string>        z_order) {
    setup_compositor(track_clips, z_order);
    return start_workers(std::move(track_clips));
}

void Editor::Impl::stop_workers_keep_compositor() {
    // Stop the audio mix worker, but KEEP tl_mixer (and its open audio decoders)
    // alive — the in-place reconcile re-parameterises it via Mixer::reconcile,
    // mirroring how tl_comp is kept. stop_workers_keep_graph drops it for the
    // cold/warm teardown. With the worker joined no reader races the reparam.
    {
        std::lock_guard<std::mutex> lk(audio_mu);
        audio_stop    = true;
        audio_running = false;
    }
    audio_cv.notify_all();
    if (audio_thread.joinable()) audio_thread.join();

    // Stop + join the timeline (consumer) worker, but KEEP tl_comp and its decode
    // pumps running — the pumps own their own threads and survive a worker
    // restart. With the consumer quiesced, an in-place reconcile can mutate each
    // pump's clip set with no sample_composite() reader racing it.
    if (tl_active) {
        {
            std::lock_guard<std::mutex> lk(tl_mu);
            tl_stop    = true;
            tl_playing = false;
            // Drop any un-drained live-drag writes (Layout transform / text
            // style). The imminent reconcile re-parameterises live_clips_ + the
            // Compositor from the fresh project and already carries the latest
            // synced style/dst; a stale PendingClip* left in the queue would
            // otherwise drain on the NEXT worker start and clobber the
            // reconciled state (or target a clip the edit just removed).
            tl_pending_xf.clear();
            tl_pending_text_style.clear();
            tl_pending_tx_dur.clear();
            tl_pending_fx_param.clear();
        }
        tl_cv.notify_all();
        if (tl_thread.joinable()) tl_thread.join();
        if (vsink) vsink->clear_scrub();
        tl_active = false;
    }
}

bool Editor::Impl::inplace_eligible(
    const std::vector<android::TrackClip>& current,
    const std::vector<android::TrackClip>& desired) {
    if (current.empty() || desired.empty()) return false;

    auto bucket = [](const std::vector<android::TrackClip>& clips) {
        std::unordered_map<std::string, std::vector<const android::TrackClip*>> b;
        for (const auto& c : clips) {
            b[normalize_track_id(c.track_id)].push_back(&c);
        }
        return b;
    };
    auto cur = bucket(current);
    auto des = bucket(desired);
    // ADR-0041: the track SET may now differ. An ADDED track (in `des`, not in
    // `cur`) is all-opens and a REMOVED track (in `cur`, not in `des`) is
    // all-closes — both are absorbed in place by Compositor/Mixer::reconcile
    // (build/start a new pump, or stop/drop an emptied one). Only a KEPT track
    // (present in both) must still be purely additive OR purely reparam/delete;
    // a kept track that both opens and closes a source degrades to rebuild.
    for (auto& kv : cur) {
        auto it = des.find(kv.first);
        if (it == des.end()) continue;            // removed track — dropped in place
        std::vector<ReconcileClipId> c, d;
        c.reserve(kv.second.size());
        for (const auto* p : kv.second) c.push_back({p->id, p->source_uri, false});
        d.reserve(it->second.size());
        for (const auto* p : it->second) d.push_back({p->id, p->source_uri, false});
        const ReconcilePlan plan = compute_reconcile_plan(c, d);
        // In-place covers two shapes: ADDITIVE (keep every existing clip, a NEW
        // clip may open — duplicate / split) and DELETE/reparam (open nothing,
        // a clip may close — trim / move / delete). An edit that both opens and
        // closes (source-replace, or delete+add at once) degrades to rebuild.
        if (!reconcile_lane_reconciles_in_place(plan, c.size())) {
            return false;
        }
    }
    return true;
}

Result<void> Editor::prepare() {
    if (impl_->prepared_tl) return ok();  // idempotent
    if (impl_->clips.empty()) {
        return fail(ErrorCode::InvalidState, "no clip added; call add_clip first");
    }

    // Flatten + validate the timeline (shared with modal export).
    std::vector<android::TrackClip> track_clips;
    std::vector<std::string>        z_order;
    if (auto rc = impl_->build_timeline_inputs(track_clips, z_order); !rc) {
        return rc;
    }

    const ClipDescriptor* first = &impl_->clips.front();
    for (const auto& c : impl_->clips) {
        if (c.timeline_start < first->timeline_start) first = &c;
    }

    ClockTime timeline_in = kClockTimeNone;
    for (const auto& tc : track_clips) {
        if (!timeline_in.is_valid() || tc.timeline_start < timeline_in) {
            timeline_in = tc.timeline_start;
        }
    }
    if (!timeline_in.is_valid()) timeline_in = ClockTime(0);

    if (auto rc = impl_->build_preview_graph(); !rc) {
        impl_->teardown_timeline();
        return rc;
    }

    if (!impl_->vsink || !impl_->vsink->egl_display() || !impl_->vsink->egl_context()) {
        impl_->teardown_timeline();
        return fail(ErrorCode::InvalidState, "prepare: sink EGL not ready");
    }

    // Bring up the Compositor + Mixer + workers over the lean graph (shared with
    // reconcile()'s warm swap so both wire the timeline identically).
    impl_->tl_uri = first->source_uri;
    impl_->live_clips_ = track_clips;   // the live set reconcile() diffs against
    if (auto rc = impl_->start_timeline(std::move(track_clips), std::move(z_order));
        !rc) {
        impl_->teardown_timeline();
        impl_->live_clips_.clear();
        return rc;
    }

    impl_->prepared_tl = true;
    AVF_INFO(TAG, "prepared timeline over %s (%zu clip(s))", impl_->tl_uri.c_str(),
             impl_->clips.size());

    (void)seek(timeline_in, /*interactive=*/false);
    return ok();
}

Result<void> Editor::seek(ClockTime position, bool interactive) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "seek before prepare");
    }

    // 等待音频主时钟重新锚定的时间
    constexpr int64_t kSeekReanchorGraceNs = 150'000'000LL;
    const int64_t     raw_ns = position.is_valid() ? position.nanoseconds() : 0;
    const ClockTime   tl_dur = impl_->tl_comp ? impl_->tl_comp->duration()
                                              : ClockTime{kClockTimeNone};
    const int64_t     dur_ns = tl_dur.is_valid() ? tl_dur.nanoseconds() : 0;
    const int64_t     target_ns = clamp_to_timeline_grid(
        raw_ns, dur_ns,
        impl_->project_frame_dur_ns.load(std::memory_order_relaxed));
    const ClockTime   grid_pos{target_ns};

    bool playing = false;
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_target             = grid_pos;   // latest target wins (coalesced)
        impl_->tl_target_interactive = interactive;
        impl_->tl_has_target         = true;
        ++impl_->tl_seek_seq;           // a new request; not applied until presented
        impl_->tl_step_pending       = 0;    // Q3: 绝对 seek 作废排队的相对 step
        playing                = impl_->tl_playing;
    }

    if (playing) {
        // 1. 重置设备时钟锚点并启动主时钟宽容窗口，以便时间线工作线程在新的音频可听时hold住post-seek视频帧；
        // 2. 告诉混合工作线程新的目标以重新锚定。
        if (impl_->asink && impl_->asink->audio_clock()) {
            impl_->asink->audio_clock()->reset_anchor();
        }
        impl_->invalidate_clock_anchor(target_ns, kSeekReanchorGraceNs);
        {
            std::lock_guard<std::mutex> lk(impl_->audio_mu);
            impl_->audio_start = grid_pos;
            impl_->audio_dirty = true;
            impl_->audio_cv.notify_all();
        }
    } else {
        // 暂停态 seek。每次都 bump audio_seek_gen 让旧的预填失效。
        //
        // 只有 committed（interactive=false，即点按/拖动松手/静止后的落点）才真正
        // "预填"(prime)：让 mix 工作线程现在 flush + seek + 解码填充约 1s 到 ring
        // （sink 仍 Paused，回调静音且不抽干 ring，预填 PCM 得以保留），随后的
        // play() 就能像普通 resume 一样从缓冲 ring 立即淡入。
        //
        // 拖动中的 interactive seek 不 prime——否则每个中间帧都 flush+seek 音频
        // demux（实测拖一次产生十几次音频 seq seek），既浪费又把音频解码器打到
        // 饥饿，最终落点反而填不上。它们只 bump gen 使预填失效 + 置 tl_audio_dirty
        // 兜底；真正的预填留给紧随其后的 committed 落点。
        {
            std::lock_guard<std::mutex> lk(impl_->audio_mu);
            ++impl_->audio_seek_gen;          // invalidate any prior prime
            if (!interactive) {
                impl_->audio_start = grid_pos;
                impl_->audio_dirty = true;     // prime pass reseeks the mixer
                impl_->audio_prime = true;
                impl_->audio_cv.notify_all();
            }
        }
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_audio_dirty = true;
    }
    impl_->tl_cv.notify_one();
    return ok();
}

Result<void> Editor::play() {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "play before prepare");
    }
    ClockTime cursor;
    bool      audio_dirty = false;
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        if (impl_->tl_playing) return ok();  // idempotent
        const bool seek_in_flight =
            impl_->tl_seek_applied_seq != impl_->tl_seek_seq;
        if (seek_in_flight) {
            // An invalid target is treated as 0 by the worker (seek() snaps a
            // missing position to 0), so use the same fallback here.
            const int64_t pending_ns = impl_->tl_target.is_valid()
                ? impl_->tl_target.nanoseconds()
                : 0;
            cursor = ClockTime(snap_to_grid(
                pending_ns,
                impl_->project_frame_dur_ns.load(std::memory_order_relaxed)));
        } else {
            cursor = impl_->tl_last_applied;
        }
        audio_dirty           = impl_->tl_audio_dirty;
        impl_->tl_audio_dirty = false;
    }

    const int64_t cursor_ns = cursor.is_valid() ? cursor.nanoseconds() : 0;

    // seek→play 丝滑:在启动音频时钟之前,先把视频解码器同步暖到播放头(连续前进
    // 就位)。否则若落点是稀疏的缓存命中,resume 安全网会在音频时钟已起跑之后才在
    // pump worker 上做阻塞 force_decode——这段时间时间线 hold-last 取到旧的 settle
    // 帧(冻),warm 落地后再跳到当前时钟位置(跳),正是 seek 后"先冻一下再往前跳"
    // 的来源。注意:不能用 audio_dirty 当门——恰恰是音频已预暖好(audio_dirty=false)
    // 而视频未 primed 的不对称才最需要 prewarm。已 primed 时 prewarm 是一次廉价的
    // forward_ready 判定(no-op);仅当 play 早于空闲预暖时才阻塞(约一次关键帧解码)。
    if (impl_->tl_comp && impl_->tl_comp->pumps_active()) {
        impl_->tl_comp->prewarm(cursor);
    }

    // 重置设备时钟锚点。
    if (impl_->asink && impl_->asink->audio_clock()) {
        impl_->asink->audio_clock()->reset_anchor();
    }

    if (impl_->pipeline &&
        impl_->pipeline->change_state(State::Playing) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "play: pipeline -> PLAYING");
    }

    {
        std::lock_guard<std::mutex> lk(impl_->audio_mu);
        impl_->audio_start = cursor;
        // Only force an audio (re)seek when a seek/step actually moved the
        // cursor while paused. A plain pause→resume leaves audio_dirty false so
        // the mix worker continues from its current position and the buffered
        // ring keeps the device fed — no flush + re-decode stall on resume.
        //
        // If a paused-seek already finished priming (pre-staging) the ring for
        // the latest seek, the buffered PCM is correct: clear audio_dirty so this
        // resume takes the SAME path as a plain pause→resume — the sink fades in
        // instantly (no post-tap demux seek + decode) AND the clock anchors with
        // zero grace below. If prime hasn't finished (gen mismatch), fall back to
        // reseeking. gen != 0 guards the fresh-start case (no seek yet).
        const bool primed_hit = impl_->audio_seek_gen != 0 &&
                                impl_->audio_primed_gen == impl_->audio_seek_gen;
        if (audio_dirty && primed_hit) {
            audio_dirty = false;
        }
        impl_->audio_dirty   = audio_dirty;
        impl_->audio_running = true;
        impl_->audio_cv.notify_all();
    }

    // 重新锚定主时钟到光标。只有音频确需重新寻址（prime 未完成）时才启用宽容窗口，
    // 让时间线工作线程 hold 住 post-seek 视频帧直到新音频可听。prime 命中的 resume
    // 与普通 pause→resume 同构（sink 已 flush + 重铺 PCM，ring 头对齐 cursor），grace=0
    // 立即锚定——否则起播头会被 warmup gate 多按住约一帧（master_now_ns 在 grace 内强制
    // 返回 -1），正是 seek→play 比暂停→恢复"不够顺"的根因。
    constexpr int64_t kSeekReanchorGraceNs = 150'000'000LL;
    const int64_t reanchor_grace_ns =
        (audio_dirty && cursor_ns > 0) ? kSeekReanchorGraceNs : 0;
    impl_->invalidate_clock_anchor(cursor_ns, reanchor_grace_ns);

    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->pace_wall_base_ns = -1;
        impl_->pace_pts_base_ns  = -1;
        impl_->tl_playing        = true;
    }
    impl_->tl_cv.notify_one();

    AVF_INFO(TAG,
        "play: clock-paced advance started (audio_reseek=%d start=%lldms "
        "reanchor_grace_ms=%lld)",
        static_cast<int>(audio_dirty),
        (long long)(cursor_ns / 1'000'000),
        (long long)(reanchor_grace_ns / 1'000'000));
    return ok();
}

Result<void> Editor::pause() {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "pause before prepare");
    }
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        if (!impl_->tl_playing) return ok();  // idempotent
        impl_->tl_playing       = false;
        impl_->tl_pause_pending = true;       // worker commits tl_comp->pause()
    }
    impl_->tl_cv.notify_all();  // wake a pace_until() wait promptly

    // 停止音频混合工作线程并忘记时钟锚点，以便随后的恢复以新的时间戳重新pace（而不是陈旧的时间戳）。
    if (impl_->pipeline) {
        (void)impl_->pipeline->change_state(State::Paused);
    }
    // Capture the audio master clock BEFORE reset_anchor() drops it, so the line
    // below shows where audio actually stopped relative to the held video frame.
    const int64_t pause_a_ns = impl_->master_now_ns();
    if (impl_->asink && impl_->asink->audio_clock()) {
        impl_->asink->audio_clock()->reset_anchor();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->audio_mu);
        impl_->audio_running = false;
        impl_->audio_prime   = false;  // no stale prime across this pause
        impl_->audio_cv.notify_all();
    }
    const int64_t pause_v_ms =
        impl_->tl_last_applied.is_valid()
            ? impl_->tl_last_applied.nanoseconds() / 1'000'000
            : -1;
    if (pause_a_ns >= 0) {
        AVF_INFO(TAG, "[avsync] paused V=%lldms A=%lldms d=%+lldms (holding frame)",
                 (long long)pause_v_ms, (long long)(pause_a_ns / 1'000'000),
                 (long long)(pause_v_ms - pause_a_ns / 1'000'000));
    } else {
        AVF_INFO(TAG, "[avsync] paused V=%lldms A=-- (holding frame)",
                 (long long)pause_v_ms);
    }
    return ok();
}

Result<void> Editor::step(int frames) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "step before prepare");
    }
    if (frames == 0) return ok();  // no-op
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        // Q1: 逐帧仅暂停态。播放中由 seek 移动游标（自动续播）。
        if (impl_->tl_playing) {
            return fail(ErrorCode::InvalidState,
                        "step while playing; pause first (seek moves the cursor when playing)");
        }
        // Q2: 带符号累加；Q5: 暂停态移动游标 -> 标记音频待重定位，play() 复用。
        impl_->tl_step_pending += frames;
        impl_->tl_audio_dirty   = true;
    }
    impl_->tl_cv.notify_one();
    return ok();
}

Result<void> Editor::reconcile(ClockTime host_playhead) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "reconcile before prepare");
    }
    // Empty timeline (G1) — keeping the editor alive on a black screen is a
    // later slice; for v1 a reconcile to nothing is rejected so the host falls
    // back to a full rebuild (which already tolerates an empty project).
    if (impl_->clips.empty()) {
        return fail(ErrorCode::InvalidState, "reconcile with empty timeline");
    }

    // Flatten + validate the NEW desired timeline BEFORE disturbing the running
    // one, so a malformed edit leaves the live preview untouched and the host
    // can fall back to a rebuild.
    std::vector<android::TrackClip> track_clips;
    std::vector<std::string>        z_order;
    if (auto rc = impl_->build_timeline_inputs(track_clips, z_order); !rc) {
        return rc;
    }

    // Structural edits apply paused (E1): land the running editor paused first so
    // the swap never races a playing pump / audio stream.
    bool was_playing = false;
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        was_playing = impl_->tl_playing;
    }
    if (was_playing) (void)pause();

    // Preserve the playhead across the swap (F1): the absolute timeline-time,
    // clamped to the new duration below. The host's cursor is authoritative —
    // an interactive scrub advances it past the last presented frame, so trust
    // it over the engine's stale tl_last_applied (landing on the latter jumps
    // the preview backwards onto whatever clip last decoded). Fall back to the
    // last-applied position only when the host did not supply one.
    const ClockTime raw_playhead =
        host_playhead.is_valid() ? host_playhead : impl_->tl_last_applied;
    const ClockTime playhead =
        raw_playhead.is_valid()
            ? ClockTime(snap_to_grid(
                raw_playhead.nanoseconds(),
                impl_->project_frame_dur_ns.load(std::memory_order_relaxed)))
            : raw_playhead;

    // ---- Decoder-reuse fast path (ADR-0002 Option B) -----------------------
    // When the desired timeline is a pure re-parameterisation of the live set
    // (trim / move / Speed / params only — no clip added, removed, or
    // source-replaced), re-parameterise the LIVE pumps in place: video reuses
    // its open decoders (seamless), audio re-stages (re-anchored; seamless audio
    // is a later slice, ADR-0002 v1). Any failure degrades to the warm rebuild.
    bool did_inplace = false;
    std::vector<android::TrackClip> live_snapshot;
    {
        std::lock_guard<std::mutex> lk(impl_->live_clips_mu_);
        live_snapshot = impl_->live_clips_;  // stable read vs a concurrent drag
    }
    // A Boundary Transition edit (ADR-0029) leaves the clip set untouched, so it
    // would sail through inplace_eligible — but the in-place path re-parameterises
    // clips WITHOUT re-running set_transitions, so the compositor would keep
    // blending the stale set (a newly-added transition never appears; a removed
    // one never clears). Detect any delta against the live snapshot and force the
    // warm rebuild, which rebuilds the Compositor via setup_compositor and applies
    // the new transitions while keeping the preview graph / EGL / surface alive.
    auto transitions_unchanged = [&]() {
        if (impl_->live_transitions_.size() != impl_->transitions.size()) return false;
        for (std::size_t i = 0; i < impl_->transitions.size(); ++i) {
            const auto& a = impl_->live_transitions_[i];
            const auto& b = impl_->transitions[i];
            if (a.track_id != b.track_id) return false;
            if (a.after_clip_index != b.after_clip_index) return false;
            if (a.duration.nanoseconds() != b.duration.nanoseconds()) return false;
            if (a.transition.name != b.transition.name) return false;
            // Param-only edit (same name + duration, different shader params, e.g.
            // a dissolve softness slider): the in-place path never re-runs
            // set_transitions, so without this the live Compositor would keep
            // blending stale params while preview/export diverge (Bugbot).
            if (a.transition.params != b.transition.params) return false;
        }
        return true;
    };
    // Effect Segment edits (ADR-0046) do NOT gate the in-place path: an Effect
    // Segment add/remove/move/trim/swap leaves the clip set intact, so it rides
    // the decoder-reuse path and re-applies the spans onto the KEPT Compositor
    // below (set_effect_spans) — no fresh Compositor, so the Filmstrip is never
    // reset and the main-track thumbnails do NOT flash on commit
    // (latency-and-hot-update: 就地热更新，不闪). Param-only 强度 drags never reach
    // reconcile at all — they take the hot set_effect_span_param path. This
    // differs from transitions_unchanged (which still forces a warm rebuild)
    // because effect spans have a plain in-place setter; transitions do not.
    if (impl_->tl_comp && impl_->tl_active && impl_->tl_comp->pumps_active() &&
        transitions_unchanged() &&
        Impl::inplace_eligible(live_snapshot, track_clips)) {
        // Quiesce the consumer + audio worker but KEEP the Compositor + its
        // decode pumps alive, then re-parameterise each pump in place. The keep
        // flag tells the timeline worker NOT to close tl_comp when it exits.
        {
            std::lock_guard<std::mutex> lk(impl_->tl_mu);
            impl_->tl_keep_comp = true;
        }
        impl_->stop_workers_keep_compositor();
        auto rc = impl_->tl_comp->reconcile(track_clips, z_order, playhead);
        if (rc) {
            // Re-push the desired Effect Segments onto the KEPT Compositor
            // (ADR-0046). The clip set was unchanged, so reconcile() above did not
            // touch spans; without this the compositor would keep blending the
            // pre-edit spans (a moved/trimmed/added/removed segment wouldn't land).
            // Workers are quiesced here, so this plain move-assign is race-free.
            impl_->tl_comp->set_effect_spans(impl_->build_effect_spans());
            impl_->live_effect_spans_ = impl_->effect_spans;
        }
        if (rc && impl_->tl_mixer) {
            // Audio mirror: re-parameterise the kept Mixer in place too — audio
            // decoders stay open (no avformat re-open → no audible gap). Failure
            // degrades to the warm rebuild like the video side.
            rc = impl_->tl_mixer->reconcile(track_clips, playhead);
        }
        if (rc) {
            // Restart the consumer + audio workers OVER the same (now
            // re-parameterised) Compositor + Mixer — no decoder reopen.
            rc = impl_->start_workers(track_clips);
        }
        if (rc) {
            did_inplace = true;
        } else {
            // In-place commit failed (mixer open / pump reposition): drop the
            // Compositor so the warm rebuild below starts from a clean slate.
            AVF_WARN(TAG, "reconcile: in-place path failed (%s); falling back to "
                          "warm rebuild", rc.error().message().c_str());
            {
                std::lock_guard<std::mutex> lk(impl_->tl_mu);
                impl_->tl_keep_comp = false;
            }
            impl_->tl_mixer.reset();
            impl_->tl_comp.reset();
            impl_->tl_active = false;
        }
    }

    if (!did_inplace) {
        // ---- Warm rebuild (ADR-0002 Option A) ------------------------------
        // Drop the Compositor + Mixer + workers but KEEP the preview graph
        // (sinks / EGL / surface / pipeline), then rebuild over it. No surface
        // re-handshake, no GL context churn — unlike a cold teardown + prepare.
        impl_->stop_workers_keep_graph();
        if (auto rc = impl_->start_timeline(track_clips, z_order); !rc) {
            // The warm rebuild failed mid-flight: tear the whole timeline down so
            // the host's rebuild fallback starts from a clean slate.
            impl_->teardown_timeline();
            return rc;
        }
    }
    impl_->tl_uri      = impl_->clips.front().source_uri;
    {
        std::lock_guard<std::mutex> lk(impl_->live_clips_mu_);
        impl_->live_clips_ = track_clips;   // the new live set (both paths)
    }

    // Land paused on the clamped prior playhead (F1). Committed seek so it primes
    // the audio ring at the playhead, matching prepare()'s first-frame landing.
    const ClockTime dur = impl_->tl_comp ? impl_->tl_comp->duration()
                                         : ClockTime{kClockTimeNone};
    const int64_t p = clamp_to_timeline_grid(
    playhead.is_valid() ? playhead.nanoseconds() : 0,
    dur.is_valid() ? dur.nanoseconds() : 0,
    impl_->project_frame_dur_ns.load(std::memory_order_relaxed));
    (void)seek(ClockTime(p), /*interactive=*/false);

    AVF_INFO(TAG, "reconcile: %s %zu clip(s), landed paused at %lldms",
             did_inplace ? "in-place reused decoders for"
                         : "warm-rebuilt",
             impl_->clips.size(), (long long)(p / 1'000'000));
    return ok();
}

Result<void> Editor::set_clip_transform(const std::string& id, float scale,
                                        float translate_x, float translate_y,
                                        float rotation_deg) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "set_clip_transform before prepare");
    }
    if (id.empty()) {
        return fail(ErrorCode::InvalidArgument, "set_clip_transform: empty id");
    }
    // Keep the live set (used by the rebuild/reconcile path) in sync so a later
    // structural edit doesn't snap the transform back to its pre-drag value.
    bool known = false;
    for (auto& d : impl_->clips) {
        if (d.id != id) continue;
        d.scale       = scale;
        d.translate_x = translate_x;
        d.translate_y = translate_y;
        d.rotation_deg = rotation_deg;
        auto& aps = d.animated_properties;
        aps.erase(std::remove_if(aps.begin(), aps.end(),
            [](const AnimatedProperty& ap) {
                return ap.channel == AnimChannel::Scale ||
                       ap.channel == AnimChannel::TranslateX ||
                       ap.channel == AnimChannel::TranslateY ||
                       ap.channel == AnimChannel::Rotation;
            }),
            aps.end());
        known = true;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->live_clips_mu_);
        for (auto& c : impl_->live_clips_) {
            if (c.id != id) continue;
            c.scale = scale; c.translate_x = translate_x;
            c.translate_y = translate_y; c.rotation_deg = rotation_deg;
            c.scale_curve = PropertyCurve{}; c.translate_x_curve = PropertyCurve{};
            c.translate_y_curve = PropertyCurve{}; c.rotation_curve = PropertyCurve{};
        }
    }
    if (!known) {
        return fail(ErrorCode::NotFound, "set_clip_transform: no live clip id");
    }
    // Enqueue for the worker to apply to the running Compositor + re-composite.
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_pending_xf.push_back(
            Impl::PendingClipXf{id, scale, translate_x, translate_y, rotation_deg});
        impl_->tl_repaint_request = true;  // wake + redraw when paused
    }
    impl_->tl_cv.notify_one();
    return ok();
}

Result<void> Editor::set_transition_duration(const std::string& track_id,
                                             std::size_t after_clip_index,
                                             ClockTime duration) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "set_transition_duration before prepare");
    }
    if (!duration.is_valid() || duration.nanoseconds() <= 0) {
        return fail(ErrorCode::InvalidArgument,
                    "set_transition_duration: duration must be positive");
    }
    duration = impl_->quantize_timeline_duration(duration);
    // Keep the authored descriptor + the live snapshot in sync so a later
    // reconcile re-adds this transition at the new width AND keeps the in-place
    // fast path eligible (transitions_unchanged sees live == desired — no
    // needless warm rebuild; the compositor already carries the new width).
    const std::string tid = Impl::norm_track_id(track_id);
    bool known = false;
    for (auto& t : impl_->transitions) {
        if (Impl::norm_track_id(t.track_id) == tid && t.after_clip_index == after_clip_index) {
            t.duration = duration;
            known = true;
        }
    }
    for (auto& t : impl_->live_transitions_) {
        if (Impl::norm_track_id(t.track_id) == tid && t.after_clip_index == after_clip_index) {
            t.duration = duration;
        }
    }
    if (!known) {
        return fail(ErrorCode::NotFound,
                    "set_transition_duration: no transition at that boundary");
    }
    // Enqueue for the worker to apply to the running Compositor + re-composite
    // (mirrors set_clip_transform's hot path — no reconcile, no re-prewarm).
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_pending_tx_dur.push_back(
            Impl::PendingTransitionDur{track_id, after_clip_index, duration});
        impl_->tl_repaint_request = true;  // wake + redraw when paused
    }
    impl_->tl_cv.notify_one();
    return ok();
}

Result<void> Editor::set_effect_span_param(const std::string& span_id,
                                           const std::string& key,
                                           ParamValue value) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "set_effect_span_param before prepare");
    }
    if (span_id.empty()) {
        return fail(ErrorCode::InvalidArgument, "set_effect_span_param: empty id");
    }
    // Keep the descriptor (Rebuild source of truth, ADR-0046) + the live snapshot
    // in sync so a later Rebuild / reconcile reproduces the dragged value.
    bool known = false;
    for (auto& s : impl_->effect_spans) {
        if (s.id != span_id) continue;
        s.effect.params[key] = value;
        known = true;
    }
    for (auto& s : impl_->live_effect_spans_) {
        if (s.id == span_id) s.effect.params[key] = value;
    }
    if (!known) {
        return fail(ErrorCode::NotFound, "set_effect_span_param: no span id");
    }
    // Enqueue for the worker to apply to the running Compositor + re-composite.
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_pending_fx_param.push_back(
            Impl::PendingEffectParam{span_id, key, value});
        impl_->tl_repaint_request = true;  // wake + redraw when paused
    }
    impl_->tl_cv.notify_one();
    return ok();
}

void apply_text_style_fields(TextSpec& dst, const TextSpec& src) noexcept {
    dst.fill_rgba      = src.fill_rgba;
    dst.gradient       = src.gradient;
    dst.outline        = src.outline;
    dst.shadow         = src.shadow;
    dst.background     = src.background;
    dst.glow           = src.glow;
    dst.align          = src.align;
    dst.letter_spacing = src.letter_spacing;
    dst.line_spacing   = src.line_spacing;
    dst.wrap_width     = src.wrap_width;
}

Result<void> Editor::set_clip_text_style(const std::string& id,
                                         const TextSpec& style,
                                         float dst_x, float dst_y,
                                         float dst_w, float dst_h) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "set_clip_text_style before prepare");
    }
    if (id.empty()) {
        return fail(ErrorCode::InvalidArgument, "set_clip_text_style: empty id");
    }
    // Keep the live set (the reconcile path diffs against it) in sync so a later
    // structural edit doesn't snap the style/dst back to its pre-drag value. Copy
    // STYLE only; keep content / size / font.
    bool known = false;
    for (auto& d : impl_->clips) {
        if (d.id != id) continue;
        if (d.text.content.empty()) continue;  // only Text Clips carry style
        apply_text_style_fields(d.text, style);  // STYLE only; keep content/size/font
        d.dst_rect.x = dst_x; d.dst_rect.y = dst_y;
        d.dst_rect.w = dst_w; d.dst_rect.h = dst_h;
        known = true;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->live_clips_mu_);
        for (auto& c : impl_->live_clips_) {
            if (c.id != id) continue;
            if (c.text.content.empty()) continue;  // only Text Clips carry style
            apply_text_style_fields(c.text, style);  // STYLE only; keep content/size/font
            c.dst_x = dst_x; c.dst_y = dst_y; c.dst_w = dst_w; c.dst_h = dst_h;
        }
    }
    if (!known) {
        return fail(ErrorCode::NotFound, "set_clip_text_style: no live text clip id");
    }
    // Enqueue for the worker to apply to the running Compositor + re-composite.
    // Coalesce by id: a fast slider drag fires many times between composites, but
    // each carries a FULL style snapshot (last wins), so collapse to one pending
    // entry per clip instead of letting the queue — and redundant Text Pass
    // re-rasters — grow unbounded during the drag.
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        Impl::PendingClipTextStyle pend{id, style, dst_x, dst_y, dst_w, dst_h};
        auto& q  = impl_->tl_pending_text_style;
        auto  it = std::find_if(q.begin(), q.end(),
                                [&id](const Impl::PendingClipTextStyle& p) {
                                    return p.id == id;
                                });
        if (it != q.end()) {
            *it = std::move(pend);  // supersede the un-drained entry for this clip
        } else {
            q.push_back(std::move(pend));
        }
        impl_->tl_repaint_request = true;  // wake + redraw when paused
    }
    impl_->tl_cv.notify_one();
    return ok();
}

Result<void> Editor::set_project_fps(int fps) {
    if (fps < 1)   fps = 1;
    if (fps > 240) fps = 240;
    impl_->project_frame_dur_ns.store(1'000'000'000LL / fps,
                                      std::memory_order_relaxed);
    // Keep a live Compositor's clip-activation grid in sync (ADR-0016).
    if (impl_->tl_comp) {
        impl_->tl_comp->set_frame_duration(ClockTime(1'000'000'000LL / fps));
    }
    AVF_INFO(TAG, "project fps set to %d (frame_dur=%lldns)", fps,
             (long long)(1'000'000'000LL / fps));
    return ok();
}

Result<void> Editor::set_project_resolution(int width, int height) {
    impl_->proj_w_ = width  > 0 ? width  : 0;
    impl_->proj_h_ = height > 0 ? height : 0;
    const CanvasSize cs =
        resolve_project_resolution(impl_->proj_w_, impl_->proj_h_);
    if (impl_->prepared_tl && impl_->tl_comp) {
        impl_->tl_comp->set_project_resolution(impl_->proj_w_, impl_->proj_h_);
    }
    AVF_INFO(TAG, "project resolution set to %dx%d (effective %dx%d)", width,
             height, cs.width, cs.height);
    return ok();
}

Result<void> Editor::set_filmstrip_view(ClockTime visible_lo, ClockTime visible_hi,
                                        double px_per_sec) {
    impl_->film_view_lo_ns_ = visible_lo.is_valid() ? visible_lo.nanoseconds() : 0;
    impl_->film_view_hi_ns_ = visible_hi.is_valid() ? visible_hi.nanoseconds() : 0;
    impl_->film_px_per_sec_ = px_per_sec;
    // Forward live; a pre-prepare call is replayed in setup_compositor().
    if (impl_->tl_comp) {
        impl_->tl_comp->set_filmstrip_view(visible_lo, visible_hi, px_per_sec);
    }
    return ok();
}

Result<void> Editor::set_filmstrip_trim(const std::string& clip_id, bool active,
                                        ClockTime timeline_start,
                                        ClockTime source_in, ClockTime source_out,
                                        ClockTime still_duration, double speed) {
    // Live trim PREVIEW (剪映 跟手, ADR-0044 addendum): forward straight to the
    // Compositor, which broadcasts to every track's pump (only the owner acts) and
    // re-tiles the Filmstrip band. No stash/replay: a trim preview is only ever
    // meaningful against a live (prepared) timeline, and the drag's commit
    // (reconcile) clears it. No-op before prepare.
    if (impl_->tl_comp)
        impl_->tl_comp->set_filmstrip_trim(clip_id, active, timeline_start,
                                           source_in, source_out, still_duration,
                                           speed);
    return ok();
}

Result<void> Editor::set_filmstrip_anchor(int k, ClockTime center) {
    // Direct, un-debounced anchor push from the host for double-buffer target `k`
    // (ADR-0044). Cheap: Compositor stores it under a mutex and invalidates that
    // renderer, which re-tiles its band and reports Anchor Presented after swap.
    // k∈{0,1} Main band A/B, {2,3} Overlay band A/B (ADR-0044 addendum).
    if (k < 0 || k >= 4) return fail(ErrorCode::InvalidArgument, "filmstrip target");
    if (impl_->tl_comp)
        impl_->tl_comp->set_filmstrip_anchor(
            k, center.is_valid() ? center.nanoseconds() : 0);
    return ok();
}

Result<void> Editor::set_filmstrip_overlay_layout(
    const std::vector<Editor::FilmstripOverlayLane>& lanes) {
    // Overlay Filmstrip Band lane rows (ADR-0044 addendum): translate the host's
    // {track_id, y, h} rows into the Compositor's lane list. Stashed for replay so
    // a pre-prepare push survives the timeline rebuild.
    std::vector<android::Compositor::OverlayLane> out;
    out.reserve(lanes.size());
    for (const auto& ln : lanes)
        out.push_back({ln.track_id, ln.y, ln.h});
    impl_->film_overlay_lanes_ = out;
    if (impl_->tl_comp) impl_->tl_comp->set_filmstrip_overlay_layout(out);
    return ok();
}

Result<void> Editor::set_filmstrip_surface(int k, void* native_surface) {
    if (k < 0 || k >= 4) return fail(ErrorCode::InvalidArgument, "filmstrip target");
    impl_->film_surface_[k] = native_surface;
    // Forward live; a pre-prepare call is replayed in setup_compositor(). The
    // Compositor stashes it until EGL is shared (start_pumps) and adopts it then.
    if (impl_->tl_comp) impl_->tl_comp->set_filmstrip_surface(k, native_surface);
    AVF_INFO(TAG, "set_filmstrip_surface[%d]: %p", k, native_surface);
    return ok();
}

Result<void> Editor::rebind_filmstrip_surface(int k, void* native_surface) {
    // Same live path — the FilmstripRenderer swaps/detaches its EGL window on its
    // own render thread; a null handle detaches until the next rebind.
    if (k < 0 || k >= 4) return fail(ErrorCode::InvalidArgument, "filmstrip target");
    impl_->film_surface_[k] = native_surface;
    if (impl_->tl_comp) impl_->tl_comp->set_filmstrip_surface(k, native_surface);
    AVF_INFO(TAG, "rebind_filmstrip_surface[%d]: %p", k, native_surface);
    return ok();
}

Result<void> Editor::set_default_font(std::vector<unsigned char> bytes) {
    if (bytes.empty()) {
        return fail(ErrorCode::InvalidArgument, "set_default_font: empty bytes");
    }
    impl_->default_font_bytes_ = std::move(bytes);
    if (impl_->prepared_tl && impl_->tl_comp) {
        impl_->tl_comp->set_default_font_bytes(impl_->default_font_bytes_);
    }
    AVF_INFO(TAG, "default font set (%zu bytes)", impl_->default_font_bytes_.size());
    return ok();
}

Result<Editor::TextMeasure> Editor::measure_text(const TextSpec& spec,
                                                 int canvas_w,
                                                 int canvas_h) const {
    if (impl_->default_font_bytes_.empty()) {
        return fail_as<TextMeasure>(ErrorCode::InvalidState,
                                    "measure_text: no default font");
    }
    if (spec.content.empty() || canvas_w <= 0 || canvas_h <= 0) {
        return fail_as<TextMeasure>(ErrorCode::InvalidArgument,
                                    "measure_text: empty/!canvas");
    }
    // Build a transient face + atlas (CPU/MSDF, no GL): measure_text is user-
    // driven (add/select/edit a Text Clip), not a hot path. A copy of the font
    // bytes is required because FontFace takes ownership.
    auto face = FontFace::from_bytes(impl_->default_font_bytes_);
    if (!face) {
        return fail_as<TextMeasure>(ErrorCode::InvalidState,
                                    "measure_text: bad font bytes");
    }
    // Same generation size / pad as the Text Pass atlas (kAtlasPxEm / kAtlasPad)
    // so px_range — and thus the resolved ink insets — match the rendered texture
    // exactly. Keep these two in lock-step with text_pass.cc.
    GlyphAtlas atlas(*face, 48, 3);

    TextBlockOpts opts;
    opts.align = spec.align == TextSpec::Align::Center ? TextAlign::Center
               : spec.align == TextSpec::Align::Right  ? TextAlign::Right
                                                       : TextAlign::Left;
    opts.letter_spacing_em = spec.letter_spacing;
    opts.line_spacing      = spec.line_spacing;
    opts.wrap_width_px = spec.wrap_width > 0.0f
                             ? spec.wrap_width * static_cast<float>(canvas_w)
                             : 0.0f;

    const bool glow_active = spec.glow.enabled && spec.glow.radius > 0.0f &&
                             spec.glow.intensity > 0.0f &&
                             (spec.glow.rgba & 0xFFu) > 0u;
    TextStyleEm em_style;
    em_style.outline_width     = spec.outline.width;
    em_style.shadow_on         = spec.shadow.enabled;
    em_style.shadow_dx         = spec.shadow.dx;
    em_style.shadow_dy         = spec.shadow.dy;
    em_style.shadow_softness   = spec.shadow.softness;
    em_style.background_on      = spec.background.enabled;
    em_style.background_pad     = spec.background.padding;
    em_style.background_radius  = spec.background.radius;
    em_style.glow_on           = glow_active;
    em_style.glow_radius       = spec.glow.radius;

    const float display_px = spec.size * static_cast<float>(canvas_h);
    const TextBoxPx box = measure_text_block(*face, atlas, spec.content,
                                             display_px, opts, em_style);
    if (box.width <= 0 || box.height <= 0) {
        return fail_as<TextMeasure>(ErrorCode::InvalidArgument,
                                    "measure_text: empty layout");
    }
    return TextMeasure{box.width, box.height};
}

ClockTime Editor::duration() const {
    if (!impl_->prepared_tl) return ClockTime{kClockTimeNone};
    return impl_->tl_comp ? impl_->tl_comp->duration() : ClockTime{kClockTimeNone};
}

ClockTime Editor::position() const {
    if (impl_->prepared_tl) return impl_->tl_last_applied;
    return ClockTime{kClockTimeNone};
}

Result<void> Editor::start_export(ExportConfig config,
                                  ProgressCallback progress_cb,
                                  DoneCallback     done_cb) {
    if (config.output_url.empty()) {
        return fail(ErrorCode::InvalidArgument, "export: empty output_url");
    }
    if (impl_->export_session && impl_->export_session->running()) {
        return fail(ErrorCode::InvalidState, "export already running");
    }

    // Flatten + validate the timeline before tearing anything down.
    std::vector<android::TrackClip> track_clips;
    std::vector<std::string>        z_order;
    if (auto rc = impl_->build_timeline_inputs(track_clips, z_order); !rc) {
        return rc;
    }

    // 销毁时间线，以便导出会话可以拥有它。
    if (impl_->prepared_tl || impl_->tl_active) impl_->teardown_timeline();

    auto session = std::make_unique<android::ExportSession>(
        std::move(config), std::move(track_clips), std::move(z_order),
        impl_->proj_w_, impl_->proj_h_);

    // Mirror preview's timeline effects onto the export Compositor, otherwise
    // the exported mp4 silently drops every Effect Track span (issue 0017).
    session->set_effect_spans(impl_->build_effect_spans());

    // Mirror preview's transitions onto the export Compositor (ADR-0029) so the
    // exported mp4 blends identically; without this export silently drops them.
    session->set_transitions(impl_->build_transitions());

    // Dispatch user callbacks on the notify thread so handlers can call back
    // into the Editor without re-entering the export worker.
    Impl* impl = impl_.get();
    if (progress_cb) {
        session->set_progress_callback([impl, progress_cb](double p) {
            impl->post_to_notify([progress_cb, p] { progress_cb(p); });
        });
    }
    session->set_done_callback([impl, done_cb](bool ok_done,
                                               const std::string& msg) {
        if (done_cb) impl->post_to_notify([done_cb, ok_done, msg] {
            done_cb(ok_done, msg);
        });
    });

    if (auto rc = session->start(); !rc) return rc;
    impl_->export_session = std::move(session);
    return ok();
}

std::size_t Editor::scrub_proxy_count() const {
    if (!impl_->prepared_tl || !impl_->tl_comp) return 0;
    return impl_->tl_comp->scrub_proxy_count();
}

Result<void> Editor::set_work_dir(std::string dir) {
    if (dir.empty()) {
        return fail(ErrorCode::InvalidArgument, "set_work_dir: empty dir");
    }
    impl_->work_dir_ = std::move(dir);
    return ok();
}

Result<void> Editor::materialize_reversals(ProgressCallback progress_cb,
                                           DoneCallback     done_cb) {
    if (impl_->work_dir_.empty()) {
        return fail(ErrorCode::InvalidState,
                    "materialize_reversals: no work dir; call set_work_dir()");
    }
    if (impl_->reverse_running_.load(std::memory_order_acquire)) {
        return fail(ErrorCode::InvalidState, "reverse materialization already running");
    }
    // A previous worker may have finished but not been joined yet.
    if (impl_->reverse_thread_.joinable()) impl_->reverse_thread_.join();

    // Collect the DISTINCT sources of reversed clips that still lack a rendition.
    std::vector<std::pair<std::string, std::string>> pending;  // {source_uri, out}
    for (const auto& c : impl_->clips) {
        if (!c.reversed || c.still_duration.is_valid()) continue;
        const std::string out = impl_->rendition_path(c.source_uri);
        if (out.empty() || std::filesystem::exists(out)) continue;
        const bool seen = std::any_of(
            pending.begin(), pending.end(),
            [&](const auto& p) { return p.first == c.source_uri; });
        if (!seen) pending.emplace_back(c.source_uri, out);
    }

    Impl* impl = impl_.get();
    auto report_done = [impl, done_cb](bool ok_done, std::string msg) {
        if (done_cb) {
            impl->post_to_notify(
                [done_cb, ok_done, msg = std::move(msg)] { done_cb(ok_done, msg); });
        }
    };

    if (pending.empty()) {
        // Nothing to do (all cached) — report success without spawning a worker.
        report_done(true, "no reversals pending");
        return ok();
    }

    impl->reverse_cancel_.store(false, std::memory_order_release);
    impl->reverse_running_.store(true, std::memory_order_release);
    impl->reverse_thread_ = std::thread([impl, pending = std::move(pending),
                                         progress_cb, report_done] {
        const double n = static_cast<double>(pending.size());
        bool all_ok = true;
        std::string err;
        for (size_t i = 0; i < pending.size(); ++i) {
            if (impl->reverse_cancel_.load(std::memory_order_acquire)) {
                all_ok = false;
                err = "cancelled";
                break;
            }
            // Ensure <work_dir>/reversed/ exists.
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::path(pending[i].second).parent_path(), ec);

            auto file_progress = [impl, progress_cb, i, n](double p) {
                if (progress_cb) {
                    const double overall = (static_cast<double>(i) + p) / n;
                    impl->post_to_notify(
                        [progress_cb, overall] { progress_cb(overall); });
                }
            };
            auto rc = android::materialize_reversed_rendition(
                pending[i].first, pending[i].second, file_progress,
                impl->reverse_cancel_);
            if (!rc) {
                all_ok = false;
                err = rc.error().message();
                break;
            }
        }
        impl->reverse_running_.store(false, std::memory_order_release);
        report_done(all_ok, all_ok ? std::string("reversals ready") : err);
    });
    return ok();
}

#else  // non-Android host build

Result<void> Editor::set_preview_surface(void*) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::rebind_preview_surface(void*) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::prepare() {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::seek(ClockTime, bool) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::play() {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::pause() {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::step(int) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::reconcile(ClockTime) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_clip_transform(const std::string&, float, float, float,
                                        float) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_clip_text_style(const std::string&, const TextSpec&,
                                         float, float, float, float) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_transition_duration(const std::string&, std::size_t,
                                             ClockTime) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_effect_span_param(const std::string&, const std::string&,
                                           ParamValue) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<Editor::TextMeasure> Editor::measure_text(const TextSpec&, int, int) const {
    return fail_as<Editor::TextMeasure>(
        ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_filmstrip_view(ClockTime, ClockTime, double) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_filmstrip_anchor(int, ClockTime) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_filmstrip_trim(const std::string&, bool, ClockTime,
                                        ClockTime, ClockTime, ClockTime, double) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_filmstrip_overlay_layout(
    const std::vector<Editor::FilmstripOverlayLane>&) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::set_filmstrip_surface(int, void*) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::rebind_filmstrip_surface(int, void*) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
ClockTime Editor::duration() const { return ClockTime{kClockTimeNone}; }
ClockTime Editor::position() const { return ClockTime{kClockTimeNone}; }
Result<void> Editor::start_export(ExportConfig, ProgressCallback, DoneCallback) {
    return fail(ErrorCode::NotSupported, "Editor export requires Android backend");
}
Result<void> Editor::set_work_dir(std::string) {
    return fail(ErrorCode::NotSupported, "Editor reverse requires Android backend");
}
Result<void> Editor::materialize_reversals(ProgressCallback, DoneCallback) {
    return fail(ErrorCode::NotSupported, "Editor reverse requires Android backend");
}
std::size_t Editor::scrub_proxy_count() const { return 0; }

#endif

// ---------------------------------------------------------------------------
// Callback installers (platform-agnostic)
// ---------------------------------------------------------------------------
void Editor::on_error(ErrorCallback cb)            { impl_->error_cb       = std::move(cb); }
void Editor::on_eos(EosCallback cb)                { impl_->eos_cb         = std::move(cb); }
void Editor::on_first_frame_rendered(FirstFrameRenderedCallback cb) {
    impl_->first_frame_cb = std::move(cb);
}
void Editor::on_filmstrip_anchor_presented(FilmstripAnchorPresentedCallback cb) {
    impl_->film_anchor_presented_cb = std::move(cb);
}

}  // namespace avf
