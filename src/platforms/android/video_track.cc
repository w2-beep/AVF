#include "avf/platforms/android/video_track.h"
#include "avf/core/clock_time.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#include "avf/core/logger.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/playback_clock.h"
#include "avf/core/scrub_fill_plan.h"
#include "avf/platforms/android/gl_util.h"       // GlHeadlessContext (Image Clip fill)
#include "avf/platforms/android/image_pass.h"    // ImagePass (Image Clip filmstrip)
#include "avf/platforms/android/scrub_cache.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::VideoTrack";
const ClockTime    kOneTick{1};  // 1 ns, to land "just inside" a clip's end

// Scrub Cache GPU fill knobs (ADR-0014/0015). The downscale long edge is fixed
// (proxies are interaction-only so we don't need full res); the sampling
// intervals are defaults — the Compositor overrides per-track via
// set_scrub_geometry when the editor's UI zoom changes.
constexpr bool kEnableScrubProxyCache = false;

constexpr int32_t kFillProxyMaxDim       = 720;
constexpr int64_t kDefaultDenseSpanNs    = 10'000'000'000LL;   // ±10s near center
constexpr int64_t kDefaultDenseIntervalNs = 100'000'000LL;     // 100 ms
constexpr int64_t kDefaultCoarseIntervalNs = 1'000'000'000LL;  // 1 s
constexpr std::size_t kDefaultByteBudget = 1024ull * 1024 * 1024;  // 1 GiB

// Adaptive resident-grid knobs (run_coarse_prepass). The protected coarse grid is
// laid at kMinCoarseIntervalNs when the timeline is short enough to fit within
// kCoarseGridBudgetFracPct % of the scrub budget; for longer timelines the
// interval WIDENS (dur / max-frames) so the grid's resident bytes stay bounded and
// never OOM (the count grows with duration otherwise). The rest of the budget is
// left for the transient dense window, which self-limits via byte-budget eviction.
constexpr int64_t kMinCoarseIntervalNs      = 500'000'000LL;  // 0.5 s (densest)
constexpr int      kCoarseGridBudgetFracPct = 70;             // % of scrub budget
// Per-proxy estimate for sizing the grid up-front (before any decode). Covers the
// common phone aspects at the 720 long edge: 16:9/9:16 ≈ 1.11 MiB, 4:3/3:4 ≈ 1.55
// MiB — use the larger so the grid never overshoots its reservation on 4:3 source.
constexpr std::size_t kEstCoarseProxyBytes  = 720ull * 540 * 4;  // ~1.55 MiB

// Timeline Filmstrip knobs (ADR-0044). The Filmstrip Cache reuses ScrubCache as
// its Texture Cache Core, so these mirror the scrub knobs but with a much smaller
// proxy (thumbnails are tiny) and budget (its own, separate from the 512MB scrub
// budget so the two never compete). The Ladder rung interval is host-driven via
// set_filmstrip_view; this default is only the pre-open placeholder.
constexpr int32_t     kFilmstripProxyMaxDim    = 128;
constexpr std::size_t kDefaultFilmstripBudget  = 64ull * 1024 * 1024;
constexpr int64_t     kDefaultFilmRungNs       = 1'000'000'000LL;  // 1 s rung

// Warm-source retention (ADR-0008 amendment). Beyond the active clip and the
// prefetched next clip, keep this many most-recently-retired sources OPEN and
// revivable, surviving GC, so re-activating a just-crossed clip (the backward-
// stepping / scrub-across-a-boundary case) skips the cold reopen + keyframe
// re-decode.
//
// =1 is enough: near a Transition the active clip ping-pongs (seek side vs. the
// incoming side the idle forward decode-ahead streams into when its ~500ms fill
// crosses the boundary), but at any instant only ONE of the two is non-active,
// so a single warm slot always holds exactly the one the next step revives —
// PROVIDED retire/revival key off the source's true clip index (active_src_ci_),
// not active_ci which a gap / clip-end transiently forces to -1.
constexpr std::size_t kWarmRetainedSources = 1;
}  // namespace

struct VideoTrack::Impl {
    explicit Impl(std::string n) : name(std::move(n)) {}

    struct ClipRt {
        // Clip Identity (ADR-0002): the host-assigned stable id, carried so a
        // reconcile() can re-adopt the active source by identity after a reorder.
        std::string id;
        std::string source_uri;
        ClockTime   source_in{0};
        ClockTime   source_out{kClockTimeNone};
        ClockTime   timeline_start{0};
        ClockTime   timeline_duration{kClockTimeNone};
        double      speed = 1.0;      // per-clip Speed (ADR-0017)
        // Still clip stored duration (ADR-0032 Freeze / ADR-0036 Text Clip). When
        // valid (> 0) this clip shows a fixed picture for this stored timeline
        // duration; `source_out` / `speed` are ignored and `placed` is the
        // constant hold map. A Freeze mounts a normal source but holds the
        // `source_in` frame across the span (emit once at entry, advance_next
        // never streams forward). (Text Clip Text-Pass picture: later slice.)
        ClockTime   still_duration{kClockTimeNone};
        // Text Clip (ADR-0036): no decodable source. is_still() is also true
        // (Text Clips carry still_duration), so placement/crossing reuse the
        // Freeze path; this flag tells activate()/first_frame()/get_frame_at()
        // to emit a BLACK placeholder (no decode) — the Compositor's Text Pass
        // overwrites the per-track frame with the rasterized text picture.
        bool        is_text = false;
        // Image Clip (CONTEXT "Image Clip"): the still-clip twin of a Text Clip
        // — also no decodable source (the picture is a file decoded by the
        // Compositor's Image Pass), so it rides the exact same black-placeholder
        // path. injected_still() folds the two so every "no source to decode"
        // gate stays one predicate.
        bool        is_image = false;
        // Image Clip source (CONTEXT "Image Clip"): the file the fill sweep decodes
        // ONCE into the Filmstrip Cache via a fill-thread ImagePass (ADR-0044
        // addendum). Empty unless is_image. The main preview path never reads this
        // (the Compositor's own ImagePass draws the live picture); it exists purely
        // so the Filmstrip band shows every image, on-playhead or not.
        ImageSpec   image;
        // Placement + Speed remap for this clip; built in open() once source_out
        // is resolved. Single source of truth for the derived timeline_end and
        // for both directions of the absolute timeline<->source remap (ADR-0017).
        PlacedClipMap placed;

        // Filmstrip Cache key (ADR-0044 addendum, 剪映 texture reuse): a STABLE
        // per-SOURCE id, NOT the volatile clip index. Every clip sharing a
        // source_uri (or image uri) shares one thumbnail set keyed by source-time,
        // so a trim / split / Freeze (which shifts clip indices or mints a new clip
        // over the SAME source) reuses the already-decoded thumbnails instead of
        // re-decoding — and a Freeze frame is served straight from its neighbour's
        // cached frame at that source-time. Assigned once when the clip set is
        // (re)built (source_key_for), read lock-free by the sweep + filmstrip_sample.
        int film_key = 0;

        bool is_still() const noexcept {
            return still_duration.is_valid() && still_duration.nanoseconds() > 0;
        }
        // No decodable source: emit a BLACK placeholder; the Compositor's Text
        // Pass / Image Pass overwrites the per-track frame with the real picture.
        bool injected_still() const noexcept { return is_text || is_image; }
    };

    std::string          name;
    void*                egl_display = nullptr;
    void*                egl_share   = nullptr;
    void*                egl_config  = nullptr;
    std::vector<ClipRt>  clips;
    // Guards `clips` against the ONE cross-thread reader that isn't otherwise
    // serialised with reconcile: the Filmstrip render thread (filmstrip_sample,
    // ADR-0044). The pump-thread readers (get_frame_at/advance/reconcile) all run
    // on the pump thread, and scrub_sample's caller is quiesced during reconcile,
    // so only filmstrip_sample (read) and reconcile's clip-set commit (write) take
    // this lock — a torn read of a vector mid-`std::move` would be use-after-free.
    mutable std::mutex   clips_mu_;
    bool                 opened = false;

    // Persistent Scrub Cache (ADR-0013): owned here, NOT by the churning
    // sources, so background-filled proxies for far clips survive until the
    // playhead reaches them. Started in open() when EGL handles are present.
    std::unique_ptr<ScrubCache> scrub;

    // Persistent Filmstrip Cache (ADR-0044): a SECOND instance of the same
    // Texture Cache Core, holding tiny thumbnail textures for the timeline
    // Filmstrip. Filled by the SAME fill sweep (no second decoder), at the
    // Thumbnail Ladder rung across the host's visible range — see film view state
    // below and the sweep's idle point-fetch. Started alongside `scrub` in open().
    std::unique_ptr<FilmstripCache> filmstrip;

    // Filmstrip Cache source-key interning (ADR-0044 addendum, 剪映 texture reuse).
    // Maps a source_uri (or image uri) to a STABLE small int used as the Filmstrip
    // Cache key, so thumbnails are keyed by SOURCE CONTENT rather than the volatile
    // clip index — surviving trims/splits/Freeze. The map persists for the track's
    // life so the SAME uri keeps the SAME key across reconciles (a fresh key would
    // miss the cache). Mutated ONLY while (re)building the clip set (set_clips /
    // reconcile, with the fill thread stopped); the sweep + filmstrip_sample only
    // read the per-clip `film_key` snapshot, so no runtime map race.
    std::unordered_map<std::string, int> film_source_key_;
    int                                  film_next_source_key_ = 0;
    int source_key_for(const std::string& uri) {
        auto it = film_source_key_.find(uri);
        if (it != film_source_key_.end()) return it->second;
        const int k = film_next_source_key_++;
        film_source_key_.emplace(uri, k);
        return k;
    }

    // Filmstrip trim PREVIEW (剪映 跟手, ADR-0044 addendum). While the host drags a
    // trim handle it streams the live (uncommitted) placement for ONE clip so the
    // Filmstrip band re-tiles to FOLLOW the finger — shrinking hides trimmed
    // thumbnails, extending reveals the newly-exposed source (served from the
    // source-keyed cache, refined by the sweep). It deliberately overrides ONLY
    // the filmstrip's view of that clip: `filmstrip_sample` + `run_filmstrip_sweep`
    // consult it, and NOTHING else does — so the pump the preview plays from is
    // untouched (mutating the real ClipRt live would need a worker quiesce like
    // reconcile). Guarded by clips_mu_ (filmstrip_sample already holds it; the
    // sweep snapshots it once per pass). Cleared by set_clips/reconcile — the
    // commit that ends the drag makes the same geometry real, so no explicit clear
    // is needed and there is no flash.
    struct FilmTrim {
        bool          active = false;
        int           ci     = -1;             // clip index the override applies to
        PlacedClipMap placed;                  // overrides clips[ci].placed
        int64_t       in_ns  = 0;              // overrides source_in  (sweep guard)
        int64_t       out_ns = INT64_MAX;      // overrides source_out (sweep guard)
    };
    FilmTrim film_trim_;   // guarded by clips_mu_

    // Resolve the clip covering `tl` for the FILMSTRIP, honouring an active trim
    // preview: the override clip is "present" ONLY across its overridden span
    // (a shrink shows background outside it instead of the stale wider strip; an
    // extend reveals it in the new span). Must be called under clips_mu_. Returns
    // the clip index and the placement map to map through, or -1 in a gap.
    int film_resolve(ClockTime tl, const PlacedClipMap*& placed_out) const {
        if (film_trim_.active && film_trim_.ci >= 0 &&
            film_trim_.ci < (int)clips.size()) {
            if (film_trim_.placed.contains(tl)) {
                placed_out = &film_trim_.placed;
                return film_trim_.ci;
            }
            // Outside the overridden span the override clip is treated as absent
            // (skip its real, wider placed) so a shrink reads as background.
            for (int i = 0; i < (int)clips.size(); ++i) {
                if (i == film_trim_.ci) continue;
                if (clips[i].placed.contains(tl)) {
                    placed_out = &clips[i].placed;
                    return i;
                }
            }
            return -1;
        }
        const int i = find_clip_at(tl);
        if (i < 0) return -1;
        placed_out = &clips[i].placed;
        return i;
    }

    // Image Clip filmstrip decode (ADR-0044 addendum). The film_fill thread owns
    // its OWN GL context + ImagePass so it can decode an Image Clip's file once
    // (stb + GPU upload, reusing ImagePass) into a texture in the shared group,
    // then hand it to the Filmstrip Cache exactly like a decoded video frame. NOT
    // the Compositor's image_pass_ (that decodes only the on-playhead image and
    // lives on another thread/context). Created lazily on first image sample,
    // torn down when the film_fill thread exits. Touched ONLY from that thread.
    std::unique_ptr<GlHeadlessContext> film_img_ctx_;
    std::unique_ptr<ImagePass>         film_image_pass_;

    // Make the film_fill thread's own GL context current and ensure the ImagePass
    // exists. Returns false if the context could not be created. Call on the
    // film_fill thread only, right before ImagePass::render.
    bool ensure_film_image_pass() {
        if (!film_image_pass_) {
            film_img_ctx_ = std::make_unique<GlHeadlessContext>();
            if (!film_img_ctx_->init(egl_display, egl_share)) {
                film_img_ctx_.reset();
                return false;
            }
            film_image_pass_ = std::make_unique<ImagePass>();
        }
        return film_img_ctx_ && film_img_ctx_->make_current();
    }

    // Free the ImagePass textures + context with the context current. film_fill
    // thread only, at loop exit (the context is thread-owned; it must die before
    // the thread joins).
    void teardown_film_image_pass() {
        if (film_image_pass_) {
            if (film_img_ctx_) film_img_ctx_->make_current();
            film_image_pass_->teardown();
            film_image_pass_.reset();
        }
        if (film_img_ctx_) {
            film_img_ctx_->release();
            film_img_ctx_.reset();
        }
    }

    // Background GPU fill (ADR-0014/0015): a dedicated decode source streams
    // forward through the timeline-sorted clips and registers downscaled proxies
    // into `scrub`. Replaces the Kotlin MediaMetadataRetriever filler. Density
    // is per-frame adaptive: dense (kFillDenseInterval) inside ±dense_span_ns of
    // the live Scrub Window center, coarse (kFillCoarseInterval) elsewhere.
    //
    // Lifecycle (B-strict): the worker parks until fill_active is true, runs a
    // single forward sweep over all clips, then waits for the next stimulus
    // (window change or fill_active toggle). The thread itself lives for the
    // VideoTrack's lifetime; only the per-clip VideoTrackSource churns. See
    // start_fill() / stop_fill().
    std::thread       fill_thread;
    // Filmstrip fill runs on its OWN thread with its OWN decode source (ADR-0044),
    // concurrent with the scrub sweep — otherwise scrub, which re-sweeps on every
    // seek tick, monopolises the single fill thread and the strip only trickles in
    // (right edge never fills during a scrub). Both are quiesced together by
    // stop_fill() around reconcile. Separate caches, so no cross-contention.
    std::thread       film_fill_thread;
    // Coarse (1s) whole-timeline safety-grid fill runs on its OWN thread with its
    // OWN decode source, INDEPENDENT of play/pause (unlike the scrub sweep). It
    // starts the moment clips are set (media imported) and runs ONCE to completion
    // — it is not a per-pause pass and play() never aborts it (user requirement:
    // "导入即开始、缓存完才停、与任何操作无关"). Quiesced by stop_fill() and
    // resumed (resident-skip) after a clip-layout change.
    std::thread       coarse_fill_thread;
    std::atomic<bool> fill_stop{false};

    // --- Scrub Window state (ADR-0015), guarded by window_mu_ ---------------
    // Read by the fill thread on every advance_next iteration to choose dense
    // vs. coarse density and react to center moves. window_seq_ is bumped on
    // any change so the fill thread can park / wake on the CV.
    mutable std::mutex      window_mu_;
    std::condition_variable window_cv_;
    uint64_t   window_seq_              = 0;
    bool       fill_active_             = true;     // scrub fill; gated by Compositor pause/play (ADR-0015 B-strict)
    bool       film_fill_active_        = true;     // filmstrip fill; independent of play/pause
    bool       coarse_fill_paused_      = false;    // coarse fill; paused by Compositor::prewarm()

    // ADR-0015 amendment (A): latched true once the whole-timeline coarse (1s)
    // safety grid is fully resident. Driven by the dedicated coarse_fill_loop,
    // which builds the grid ONCE from import to completion (independent of
    // play/pause). Reset to false ONLY on a clip-layout change (reconcile), never
    // on play/pause — the persisted grid survives across playback.
    bool       coarse_prepass_done_     = false;
    int64_t    scrub_center_tl_ns_      = 0;
    int64_t    scrub_dense_span_ns_     = kDefaultDenseSpanNs;
    int64_t    scrub_dense_interval_ns_ = kDefaultDenseIntervalNs;
    int64_t    scrub_coarse_interval_ns_ = kDefaultCoarseIntervalNs;
    std::size_t scrub_byte_budget_      = kDefaultByteBudget;

    // --- Filmstrip view state (ADR-0044), guarded by window_mu_ -------------
    // The host pushes the currently VISIBLE timeline range + Ladder rung interval
    // via set_filmstrip_view; the fill sweep point-fetches this range into
    // `filmstrip` at `film_rung_ns_` cadence when it is idle and not preempted by
    // a fresh seek (scrub keeps priority). An empty range (hi<=lo) disables
    // Filmstrip fill. Budget is separate from the scrub budget.
    // film_seq_ is a SEPARATE stimulus counter from window_seq_: a Filmstrip
    // view change (host pan/zoom) bumps only this, so the fill thread re-targets
    // the strip WITHOUT re-running a full scrub sweep (which is gated on
    // window_seq_). film_fill_active_ gates the film_fill_loop independently.
    uint64_t    film_seq_          = 0;
    bool        film_view_valid_   = false;
    int64_t     film_view_lo_ns_   = 0;
    int64_t     film_view_hi_ns_   = 0;
    int64_t     film_rung_ns_      = kDefaultFilmRungNs;
    std::size_t film_byte_budget_  = kDefaultFilmstripBudget;

    void start_fill() {
        if (clips.empty()) return;
        fill_stop = false;
        if (kEnableScrubProxyCache && scrub && !fill_thread.joinable())                       // scrub proxy sweep
            fill_thread = std::thread([this] { fill_loop(); });
        if (filmstrip && !film_fill_thread.joinable())     // filmstrip sweep
            film_fill_thread = std::thread([this] { film_fill_loop(); });
        if (kEnableScrubProxyCache && scrub && !coarse_fill_thread.joinable())                // 1s safety-grid prepass
            coarse_fill_thread = std::thread([this] { coarse_fill_loop(); });
    }

    void stop_fill() {
        {
            std::lock_guard<std::mutex> lk(window_mu_);
            fill_stop = true;
        }
        window_cv_.notify_all();
        if (fill_thread.joinable()) fill_thread.join();
        if (film_fill_thread.joinable()) film_fill_thread.join();
        if (coarse_fill_thread.joinable()) coarse_fill_thread.join();
    }

    // Push the current clip layout to the Scrub Cache so it can map
    // (clip_index, src_pts) → timeline-pts for distance-from-center eviction
    // (ADR-0015).
    void push_clip_layout_to_cache() {
        if (!scrub) return;
        std::vector<int64_t> starts(clips.size());
        std::vector<int64_t> ins(clips.size());
        std::vector<double>  speeds(clips.size());
        for (size_t i = 0; i < clips.size(); ++i) {
            starts[i] = clips[i].timeline_start.nanoseconds();
            ins[i]    = clips[i].source_in.nanoseconds();
            speeds[i] = clips[i].speed;
        }
        scrub->set_clip_layout(starts.data(), ins.data(), speeds.data(),
                               static_cast<int32_t>(clips.size()));
        // The Filmstrip Cache is keyed by SOURCE (film_key), not clip index (剪映
        // texture reuse), so the clip-index→timeline eviction map no longer applies
        // (one source spans many clips/timeline positions). Disable it → the
        // Filmstrip Cache evicts by insert order. Its budget is sized for the
        // bounded visible range, so eviction rarely fires; correctness of reuse
        // across trims/splits matters more than distance-ranked eviction here.
        if (filmstrip)
            filmstrip->set_clip_layout(nullptr, nullptr, nullptr, 0);
    }

    // ADR-0015: snapshot of the live Scrub Window state, taken under
    // window_mu_ at well-defined points (sweep entry, every iteration). Cheap.
    struct WindowSnapshot {
        bool       active        = false;
        uint64_t   seq           = 0;
        int64_t    center_tl_ns  = 0;
        int64_t    dense_span_ns = 0;
        int64_t    dense_int_ns  = 0;
        int64_t    coarse_int_ns = 0;
    };

    WindowSnapshot snapshot_window() {
        std::lock_guard<std::mutex> lk(window_mu_);
        return WindowSnapshot{fill_active_, window_seq_, scrub_center_tl_ns_,
                              scrub_dense_span_ns_, scrub_dense_interval_ns_,
                              scrub_coarse_interval_ns_};
    }

    // The fill cadence/reseed geometry (core/scrub_fill_plan) carried by a
    // window snapshot. The PlacedClipMap source<->timeline mapping stays here;
    // the pure decisions on the mapped values live in core.
    static ScrubFillWindow fill_window(const WindowSnapshot& w) {
        return ScrubFillWindow{w.center_tl_ns, w.dense_span_ns, w.dense_int_ns,
                               w.coarse_int_ns};
    }

    // For a frame at clip `ci` source-pts `src_pts_ns`, choose dense_int when
    // its timeline-pts is within ±dense_span of the snapshot center, else
    // coarse_int. Both intervals must be > 0 (caller ensures defaults).
    // Maps source→timeline through the clip's PlacedClipMap (ADR-0017) so the
    // density window is correct at any Speed — a linear (src - in) shortcut
    // would scale the window by the speed factor.
    static int64_t pick_interval(const ClipRt& c, int64_t src_pts_ns,
                                 const WindowSnapshot& w) {
        const int64_t tl_pts =
            c.placed.timeline_of_source(ClockTime{src_pts_ns}).nanoseconds();
        return scrub_fill_interval(tl_pts, fill_window(w));
    }

    // Open a fresh fill-only VideoTrackSource for clip `ci`. Same configuration
    // as preview sources, but on its own thread it never touches the preview
    // GL context.
    std::unique_ptr<VideoTrackSource> open_fill_source(int ci) {
        if (ci < 0 || ci >= (int)clips.size()) return nullptr;
        const ClipRt& c = clips[ci];
        auto src = std::make_unique<VideoTrackSource>(
            name + ".fill" + std::to_string(ci));
        src->set_source_url(c.source_uri);
        src->set_shared_egl_context(egl_display, egl_share, egl_config);
        if (auto rc = src->open(); !rc) {
            AVF_WARN(TAG, "[%s] fill: clip %d open failed: %s", name.c_str(),
                     ci, rc.error().message().c_str());
            return nullptr;
        }
        return src;
    }

    // ADR-0015: outer fill loop. Parks until fill_active && something needs
    // doing, runs ONE adaptive-density sweep, then parks again.
    void fill_loop() {
        std::unique_lock<std::mutex> lk(window_mu_);
        // Scrub sweeps are gated on window_seq_ (ADR-0044): a completed sweep
        // records the seq it served, so a wake that only bumped film_seq_ (host
        // changed the Filmstrip visible range) runs the Filmstrip pass WITHOUT a
        // redundant full scrub re-decode. ~0 forces the first scrub sweep.
        uint64_t served_window_seq = ~0ull;
        while (!fill_stop) {
            // Park until something has changed AND we're actively filling.
            window_cv_.wait(lk, [this] {
                return fill_stop || (fill_active_ && !clips.empty());
            });
            if (fill_stop) break;
            const uint64_t entered_seq      = window_seq_;
            const uint64_t entered_film_seq = film_seq_;
            const int64_t  center_at_wake   = scrub_center_tl_ns_;
            const bool     scrub_dirty      = (entered_seq != served_window_seq);
            lk.unlock();
            AVF_INFO(TAG,
                     "[%s] fill: outer wake (seq=%llu film_seq=%llu center=%.3fs "
                     "scrub_dirty=%d)",
                     name.c_str(), (unsigned long long)entered_seq,
                     (unsigned long long)entered_film_seq, center_at_wake / 1e9,
                     scrub_dirty ? 1 : 0);

            // Scrub keeps priority: run its sweep first (it owns its own fill_src
            // and reacts to fresh seeks internally). Skip it when only the
            // Filmstrip view changed, so panning the strip never re-decodes scrub.
            if (scrub_dirty) {
                // The protected whole-timeline coarse (1s) safety grid is no longer
                // laid here — it runs on its own coarse_fill_loop thread, from
                // import to completion, independent of play/pause. This sweep only
                // grabs the dense 100ms frames near the live center.
                run_sweep();
                served_window_seq = entered_seq;
            }
            // Filmstrip fill now runs on its own thread (film_fill_loop), concurrent
            // with this scrub sweep, so the strip fills even while the user scrubs.
            (void)entered_film_seq;

            lk.lock();
            AVF_INFO(TAG,
                     "[%s] fill: post-sweep wait (entered_seq=%llu now_seq=%llu "
                     "active=%d center=%.3fs)",
                     name.c_str(), (unsigned long long)entered_seq,
                     (unsigned long long)window_seq_,
                     fill_active_ ? 1 : 0, scrub_center_tl_ns_ / 1e9);
            // After a sweep: wait for the next SCRUB stimulus (window change,
            // fill_active toggle, OR stop). Filmstrip-view changes (film_seq_) no
            // longer wake this loop — they drive the dedicated film_fill_loop.
            window_cv_.wait(lk, [this, entered_seq] {
                return fill_stop || !fill_active_ || window_seq_ != entered_seq;
            });
            AVF_INFO(TAG,
                     "[%s] fill: post-sweep wake (seq=%llu film_seq=%llu active=%d "
                     "center=%.3fs)",
                     name.c_str(), (unsigned long long)window_seq_,
                     (unsigned long long)film_seq_,
                     fill_active_ ? 1 : 0, scrub_center_tl_ns_ / 1e9);
        }
        AVF_INFO(TAG, "[%s] fill: loop exit", name.c_str());
    }

    // ADR-0044: dedicated Filmstrip fill loop, running concurrently with the scrub
    // fill_loop on its OWN decode source. Parks until a Filmstrip view exists +
    // film_fill_active_, runs one coarse→fine sweep over the host's visible range,
    // then waits for the next view change (film_seq_, host pan/zoom/scrub re-report)
    // or a film_fill_active_ toggle. Decoupled from window_seq_ and scrub
    // fill_active_ so playback never starves timeline thumbnails.
    void film_fill_loop() {
        std::unique_lock<std::mutex> lk(window_mu_);
        while (!fill_stop) {
            window_cv_.wait(lk, [this] {
                return fill_stop ||
                       (film_fill_active_ && film_view_valid_ && !clips.empty());
            });
            if (fill_stop) break;
            const uint64_t entered_film_seq = film_seq_;
            lk.unlock();
            run_filmstrip_sweep(/*entered_film_seq=*/entered_film_seq);
            lk.lock();
            window_cv_.wait(lk, [this, entered_film_seq] {
                return fill_stop || !film_fill_active_ ||
                       film_seq_ != entered_film_seq;
            });
        }
        // Image Clip GL objects live on THIS thread's context — free them here,
        // before the thread joins (ADR-0044 addendum). Drop the lock first: the
        // teardown does a make_current/glDelete, no shared state.
        lk.unlock();
        teardown_film_image_pass();
        AVF_INFO(TAG, "[%s] film fill: loop exit", name.c_str());
    }

    // Dedicated 1s safety-grid loop. Starts when clips are set (media imported),
    // runs run_coarse_prepass() ONCE to completion — independent of play/pause,
    // scrub, or filmstrip — then parks. Only a clip-layout change (reconcile
    // resets coarse_prepass_done_) or track close (fill_stop) wakes it again; the
    // resident-skip in run_coarse_prepass makes the rerun resume, not restart.
    void coarse_fill_loop() {
        std::unique_lock<std::mutex> lk(window_mu_);
        while (!fill_stop) {
            window_cv_.wait(lk, [this] {
                return fill_stop ||
                        (!coarse_fill_paused_ && !coarse_prepass_done_ &&
                        !clips.empty());
            });
            if (fill_stop) break;
            lk.unlock();
            const bool completed = run_coarse_prepass();
            lk.lock();
            if (completed) {
                coarse_prepass_done_ = true;
            } else if (!fill_stop) {
                // Not done and not stopped (e.g. a transient open failure): back off
                // briefly before retrying so we never spin. A clip change / stop
                // wakes us immediately.
                window_cv_.wait_for(lk, std::chrono::milliseconds(500), [this] {
                    return fill_stop || coarse_prepass_done_;
                });
            }
        }
        AVF_INFO(TAG, "[%s] coarse fill: loop exit", name.c_str());
    }

    // ADR-0015 amendment (A): lay a PROTECTED coarse (1s) proxy grid across the
    // WHOLE timeline (all clips, start→end) before the dense sweep, so a fast wide
    // scrub always finds a proxy within one coarse interval — the dense 100ms
    // frames near the center are still captured "along the way" by run_sweep's
    // streaming pass afterwards. Uses get_frame_at seeks at the coarse grid (skips
    // inter-frames) so wide coverage lands quickly; entries are protected so the
    // dense window's churn can't evict the safety net. Center-INDEPENDENT (coarse
    // coverage is global) and play/pause-INDEPENDENT — it runs from import to
    // completion regardless of playback (user requirement), so only fill_stop
    // (track close) aborts it. Returns true only if it swept the WHOLE timeline
    // without abort; an aborted pass returns false so coarse_fill_loop retries
    // (resident-skip makes the retry resume, not restart).
    bool run_coarse_prepass() {
        if (!scrub) return false;
        std::size_t budget;
        {
            std::lock_guard<std::mutex> lk(window_mu_);
            if (fill_stop || coarse_fill_paused_) return false;
            budget = scrub_byte_budget_;
        }
        // Total decodable timeline span across all clips (injected stills decode
        // nothing, so they don't consume grid frames).
        int64_t total_dur_ns = 0;
        for (const auto& c : clips) {
            if (c.injected_still()) continue;
            const int64_t span = c.placed.timeline_end().nanoseconds() -
                                 c.timeline_start.nanoseconds();
            if (span > 0) total_dur_ns += span;
        }
        // Adaptive interval: densest (0.5s) for short timelines, widening for long
        // ones so the protected grid's resident bytes stay within its reservation
        // (kCoarseGridBudgetFracPct % of the scrub budget) and never OOM.
        int64_t coarse_int = kMinCoarseIntervalNs;
        const std::size_t grid_budget =
            budget / 100 * static_cast<std::size_t>(kCoarseGridBudgetFracPct);
        const std::size_t max_frames =
            std::max<std::size_t>(1, grid_budget / kEstCoarseProxyBytes);
        if (total_dur_ns > 0) {
            const int64_t need =
                total_dur_ns / static_cast<int64_t>(max_frames);
            if (need > coarse_int) coarse_int = need;
        }
        AVF_INFO(TAG,
                 "[%s] fill: coarse grid interval=%.0fms (dur=%.1fs budget=%zuMB "
                 "cap=%zu frames)",
                 name.c_str(), coarse_int / 1e6, total_dur_ns / 1e9,
                 budget / (1024 * 1024), max_frames);
        size_t     enq      = 0;
        bool       aborted  = false;
        const auto t0       = std::chrono::steady_clock::now();
        for (int ci = 0; ci < (int)clips.size() && !aborted; ++ci) {
            {
                std::lock_guard<std::mutex> lk(window_mu_);
                if (fill_stop || coarse_fill_paused_) { aborted = true; break; }
            }
            const ClipRt& c = clips[ci];
            if (c.injected_still()) continue;   // Text Clip: no decodable source
            const int64_t in_ns  = c.source_in.nanoseconds();
            const int64_t out_ns = c.source_out.is_valid()
                                       ? c.source_out.nanoseconds() : INT64_MAX;
            const int64_t ts_ns  = c.timeline_start.nanoseconds();
            const int64_t te_ns  = c.placed.timeline_end().nanoseconds();
            // Open the decode source LAZILY: a clip whose grid is already fully
            // resident (a rerun after an edit that didn't touch it) opens no codec.
            std::unique_ptr<VideoTrackSource> src;
            for (int64_t tl = ts_ns; tl < te_ns; tl += coarse_int) {
                {
                    std::lock_guard<std::mutex> lk(window_mu_);
                    if (fill_stop || coarse_fill_paused_) { aborted = true; break; }
                }
                const int64_t src_pts =
                    c.placed.source_at_timeline(ClockTime{tl}).nanoseconds();
                // Idempotent: skip grid points already covered by a resident proxy
                // (compared in timeline space so a keyframe-snapped pts still maps
                // to its slot) — the persisted 1s grid is never re-decoded, and an
                // interrupted pass resumes here instead of restarting.
                CachedFrame existing;
                if (scrub->lookup_at_or_before(ci, src_pts, existing) &&
                    existing.pts.is_valid()) {
                    const int64_t etl =
                        c.placed.timeline_of_source(existing.pts).nanoseconds();
                    if (std::llabs(etl - tl) <= coarse_int / 2) continue;
                }
                if (!src) {
                    src = open_fill_source(ci);
                    if (!src) break;   // open failed: skip the clip
                }
                CachedFrame f;
                auto coarse_abort = [this] {
                    std::lock_guard<std::mutex> lk(window_mu_);
                    return fill_stop || coarse_fill_paused_;
                };
                auto rc = src->get_frame_at(ClockTime{src_pts}, f,
                                            /*force_decode=*/false, coarse_abort,
                                            true);
                if (!rc || !f.texture_lease) continue;
                const int64_t pts = f.pts.nanoseconds();
                if (pts < in_ns || pts >= out_ns) continue;
                scrub->enqueue_proxy_texture(ci, pts, f.texture_lease,
                                             f.width, f.height,
                                             kFillProxyMaxDim, /*protect=*/true);
                ++enq;
            }
            if (src) {
                scrub->flush();
                src->close();
                src.reset();
            }
        }
        const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        AVF_INFO(TAG,
                 "[%s] fill: coarse prepass %s in %lldms (enq=%zu, total=%zu "
                 "proxies, %zu MB resident)",
                 name.c_str(), aborted ? "ABORTED" : "done", (long long)dt, enq,
                 scrub ? scrub->count() : 0,
                 scrub ? scrub->resident_bytes() / (1024 * 1024) : 0);
        return !aborted;
    }

    // ADR-0015: run one forward sweep starting at the clip the user is
    // centered on (or clip 0 if center maps to a gap), streaming through all
    // subsequent clips with per-frame adaptive density (dense within
    // ±dense_span of the live center, coarse elsewhere).
    //
    // The sweep is forward-only between clips. User input that moves the
    // center to a DIFFERENT clip restarts the sweep at that clip; small
    // in-clip moves don't restart — the per-frame interval recompute absorbs
    // them. Returns when:
    //   - fill_stop is set (track close)
    //   - fill_active drops to false (Compositor played)
    //   - the sweep reached past the last clip (sweep done; outer parks)
    void run_sweep() {
        // Decide which clip to start from given the live center. Falls back to
        // clip 0 when the center maps outside any clip (gap, before t=0, past
        // EOT) so a sweep always has somewhere to begin.
        auto desired_start_ci = [&](const WindowSnapshot& w) -> int {
            for (size_t i = 0; i < clips.size(); ++i) {
                if (clips[i].placed.contains(ClockTime{w.center_tl_ns})) {
                    return static_cast<int>(i);
                }
            }
            return 0;
        };

        std::unique_ptr<VideoTrackSource> src;
        int     start_ci    = -1;       // sweep entry point; restarts on user move
        int     fill_ci     = -1;       // current clip; advances forward only
        // Sampling grid threshold in TIMELINE-time: enqueue a proxy once a
        // decoded frame's timeline-pts reaches it, then bump by the picked
        // interval. Timeline-time (not source-time) so the proxy grid is uniform
        // in timeline at any Speed (ADR-0017).
        int64_t next_sample_tl = INT64_MIN;
        // Source-time pts of the fill decoder's last decoded frame. Drives
        // the in-clip "large jump" reseed below (ADR-0015 follow-up): when
        // the live center has moved more than 2× dense_span away from where
        // we're decoding, advance_next will not reach the new dense region in
        // a reasonable time, so we get_frame_at the dense window front
        // directly. INT64_MIN means "not yet decoded a frame in this src".
        int64_t cur_src_pts = INT64_MIN;

        // Per-sweep diagnostics (printed at sweep done).
        size_t enq_dense  = 0;
        size_t enq_coarse = 0;
        size_t reseeds    = 0;
        const auto sweep_t0 = std::chrono::steady_clock::now();

        while (!fill_stop) {
            const WindowSnapshot w = snapshot_window();
            if (!w.active) break;

            const int desired_ci = desired_start_ci(w);
            if (desired_ci < 0) break;

            // User moved center to a different clip → restart sweep there.
            // (Small in-clip moves leave start_ci unchanged.)
            if (start_ci != desired_ci) {
                AVF_INFO(TAG,
                         "[%s] fill: clip change %d -> %d (center=%.3fs)",
                         name.c_str(), start_ci, desired_ci,
                         w.center_tl_ns / 1e9);
                if (src) {
                    if (scrub) scrub->flush();
                    src->close();
                    src.reset();
                }
                start_ci = desired_ci;
                fill_ci  = desired_ci;
            }

            if (!src) {
                if (fill_ci < 0 || fill_ci >= (int)clips.size()) break;
                // Text Clip (ADR-0036): no decodable source to proxy. Skip it in
                // the scrub-fill sweep (the Compositor's Text Pass rasterizes it
                // live) instead of trying to open a source and logging a WARN.
                if (clips[fill_ci].injected_still()) {
                    fill_ci += 1;
                    if (fill_ci >= (int)clips.size()) break;
                    continue;
                }
                src = open_fill_source(fill_ci);
                if (!src) {
                    AVF_WARN(TAG,
                             "[%s] fill: open clip %d failed; skipping",
                             name.c_str(), fill_ci);
                    // Best-effort: skip this clip and continue forward.
                    fill_ci += 1;
                    if (fill_ci >= (int)clips.size()) break;
                    continue;
                }
                AVF_INFO(TAG, "[%s] fill: opened clip %d (center=%.3fs)",
                         name.c_str(), fill_ci, w.center_tl_ns / 1e9);
                next_sample_tl = INT64_MIN; // first frame inside clip always passes
                cur_src_pts    = INT64_MIN; // unknown until first advance_next
            }

            const ClipRt& c      = clips[fill_ci];
            const int64_t in_ns  = c.source_in.nanoseconds();
            const int64_t out_ns = c.source_out.is_valid()
                                       ? c.source_out.nanoseconds()
                                       : INT64_MAX;
            const int64_t ts_ns  = c.timeline_start.nanoseconds();
            const int64_t te_ns  = c.placed.timeline_end().nanoseconds();

            // ADR-0015 in-clip reseed: a paused user who jumps the playhead
            // far inside the same clip (e.g. 0s → 150s in a 3 min video) must
            // not wait for advance_next to stream the gap. Seek directly to the
            // dense window's leading edge when our decode cursor is >2× dense_span
            // (timeline) away from the live center. The 2× hysteresis keeps small
            // drag motions inside the dense region from thrash-seeking.
            //
            // All geometry is in TIMELINE-time and maps to source via the clip's
            // PlacedClipMap (ADR-0017), so a per-clip Speed never distorts the
            // window: a linear (src − in) mix would scale dense_span by speed.
            // Reseed geometry lives in core/scrub_fill_plan (host-tested): the
            // dense-window/clip overlap guard (stops a 29k-reseed spin when the
            // center sits in another clip), the 2x-dense_span hysteresis, and the
            // front-past-in-point check. The PlacedClipMap mappings stay here.
            const ScrubFillWindow fw = fill_window(w);
            const int64_t dense_lo_tl = scrub_dense_bounds(fw).lo_ns;
            // Leading edge of the dense window in this clip's source-time,
            // clamped to the trim by source_at().
            const int64_t dense_front_src =
                c.placed.source_at_timeline(ClockTime{dense_lo_tl}).nanoseconds();
            // Decode cursor in timeline-time (a freshly-opened source will land
            // at source_in on its first advance_next).
            const int64_t cur_src_for_check =
                (cur_src_pts == INT64_MIN) ? in_ns : cur_src_pts;
            const int64_t cur_tl =
                c.placed.timeline_of_source(ClockTime{cur_src_for_check}).nanoseconds();
            const bool need_reseed =
                scrub_need_reseed(fw, cur_tl, ts_ns, te_ns, dense_front_src, in_ns);
            if (need_reseed) {
                ++reseeds;
                AVF_INFO(TAG,
                         "[%s] fill: reseed clip=%d front_src=%.3fs "
                         "(center_tl=%.3fs cur_tl=%.3fs thresh=%.3fs)",
                         name.c_str(), fill_ci, dense_front_src / 1e9,
                         w.center_tl_ns / 1e9, cur_tl / 1e9,
                         (2 * w.dense_span_ns) / 1e9);
                CachedFrame jf;
                auto scrub_abort = [this] {
                    std::lock_guard<std::mutex> lk(window_mu_);
                    return fill_stop || !fill_active_;
                };
                if (auto rcs = src->get_frame_at(ClockTime{dense_front_src}, jf,
                                                 /*force_decode=*/false,
                                                 scrub_abort);
                rcs && jf.texture_lease) {
                    const int64_t pts = jf.pts.nanoseconds();
                    if (pts >= in_ns && pts < out_ns) {
                        if (scrub) {
                            scrub->enqueue_proxy_texture(
                                fill_ci, pts, jf.texture_lease,
                                jf.width, jf.height, kFillProxyMaxDim);
                        }
                        ++enq_dense;   // reseed always lands at dense front
                        cur_src_pts = pts;
                        const int64_t tl_pts =
                            c.placed.timeline_of_source(ClockTime{pts}).nanoseconds();
                        const int64_t interval = pick_interval(c, pts, w);
                        next_sample_tl = scrub_next_sample_tl(
                            tl_pts, interval, kDefaultDenseIntervalNs);
                    } else {
                        AVF_WARN(TAG,
                                 "[%s] fill: reseed pts=%.3fs outside clip "
                                 "[%.3fs,%.3fs); falling back to stream",
                                 name.c_str(), pts / 1e9,
                                 in_ns / 1e9, out_ns / 1e9);
                        // Seek landed outside the clip trim → bail to the
                        // streaming path so we don't loop on a degenerate
                        // get_frame_at. cur_src_pts stays unchanged so the
                        // streaming branch sees the same state.
                    }
                } else {
                    AVF_WARN(TAG, "[%s] fill: reseed get_frame_at failed",
                             name.c_str());
                }
                continue;   // re-snapshot in case center moved during seek
            }

            CachedFrame f;
            bool eos = false;
            auto rc = src->advance_next(f, eos);
            if (!rc || eos || f.pts >= ClockTime{out_ns}) {
                // End of this clip — drain pending downscales before close so
                // no upload samples a just-deleted source texture (ADR-0014).
                // Drop our own reference to the overshoot frame first: when we
                // exit via f.pts >= out_ns, `f` still holds a texture_lease into
                // this source's GL pool that we never enqueued. Leaving it alive
                // across close() makes GlFrameCache::teardown() see use_count>1
                // and leak the texture (the "teardown leaked 1 pool" warnings).
                f.texture_lease.reset();
                if (scrub) scrub->flush();
                src->close();
                src.reset();
                fill_ci += 1;
                if (fill_ci >= (int)clips.size()) break;   // sweep done
                continue;   // loop top opens the next clip
            }

            const int64_t pts = f.pts.nanoseconds();
            cur_src_pts = pts;
            if (pts < in_ns) continue;
            const int64_t tl_pts =
                c.placed.timeline_of_source(ClockTime{pts}).nanoseconds();
            // Dense window fully covered → stop the sweep. The whole-timeline
            // coarse (1s) grid is now filled by the dedicated coarse_fill_loop, so
            // streaming past the dense high edge only wastes the decoder — and,
            // combined with the far-cursor reseed, used to LIVELOCK: the cursor
            // over-streamed to center+2·span, tripped a reseed back to the dense
            // front, re-decoded the same span, and repeated forever (pinning a
            // codec at ~100% after every scrub, starving the preview decode).
            // Breaking here parks the sweep until the center actually moves.
            if (tl_pts > scrub_dense_bounds(fw).hi_ns) break;
            if (tl_pts < next_sample_tl) continue;
            if (!f.texture_lease) continue;

            const int64_t interval = pick_interval(c, pts, w);
            const bool is_coarse = (interval != w.dense_int_ns);
            if (scrub) {
                // Coarse-grid frames join the protected whole-timeline safety net
                // (survive dense-window churn); dense frames stay unprotected.
                scrub->enqueue_proxy_texture(fill_ci, pts, f.texture_lease,
                                             f.width, f.height,
                                             kFillProxyMaxDim, /*protect=*/is_coarse);
            }
            if (is_coarse) ++enq_coarse;
            else           ++enq_dense;
            next_sample_tl =
                scrub_next_sample_tl(tl_pts, interval, kDefaultDenseIntervalNs);
        }

        // Tear down the fill source before the worker parks. Critical for
        // B-strict (ADR-0015): no codec instance lingers when fill_active is
        // false.
        if (src) {
            if (scrub) scrub->flush();
            src->close();
            src.reset();
        }
        const auto sweep_dt_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - sweep_t0).count();
        AVF_INFO(TAG,
                 "[%s] fill: sweep done in %lldms (enq dense=%zu coarse=%zu "
                 "reseeds=%zu) total=%zu proxies, %zu MB resident",
                 name.c_str(), (long long)sweep_dt_ms,
                 enq_dense, enq_coarse, reseeds,
                 scrub ? scrub->count() : 0,
                 scrub ? scrub->resident_bytes() / (1024 * 1024) : 0);
    }

    // ADR-0044: fill the Filmstrip Cache across the host's visible timeline range
    // at the Thumbnail Ladder rung. Runs on its OWN thread (film_fill_loop) with
    // its OWN decode source, concurrent with the scrub sweep, so scrubbing never
    // starves it. Reuses the exact scrub decode → GPU-downscale path
    // (open_fill_source + get_frame_at + enqueue_proxy_texture). Coarse→fine so a
    // few anchors appear immediately, then refine. Yields only when the VIEW
    // changes (film_seq_ — host pan/zoom/scrub re-report) or film_fill_active_
    // drops; scrub movement (window_seq_) no longer aborts it. Ladder reuse: samples
    // already resident within half a rung are skipped, so pan/zoom only fills the
    // newly exposed gaps.
    void run_filmstrip_sweep(uint64_t entered_film_seq) {
        if (!filmstrip) return;
        int64_t lo, hi, rung;
        bool valid, active;
        {
            std::lock_guard<std::mutex> lk(window_mu_);
            valid  = film_view_valid_;
            active = film_fill_active_;
            lo     = film_view_lo_ns_;
            hi     = film_view_hi_ns_;
            rung   = film_rung_ns_;
        }
        if (!valid || !active || rung <= 0 || hi <= lo) return;

        // Only a new view (film_seq_), film_fill_active_ drop, or track close
        // aborts the pass. Scrub movement runs on a separate decoder now.
        auto preempted = [&]() -> bool {
            std::lock_guard<std::mutex> lk(window_mu_);
            return fill_stop || !film_fill_active_ ||
                   film_seq_ != entered_film_seq;
        };

        std::unique_ptr<VideoTrackSource> src;
        int    src_ci = -1;
        size_t enq    = 0;
        const auto t0 = std::chrono::steady_clock::now();

        // An Image Clip AND a Freeze both resolve every cell to the SAME thumbnail
        // (freeze-mapped), so each needs exactly one decode+enqueue per sweep. The
        // async cache upload hasn't landed yet when the coarse/fine passes re-sample
        // the same span, so the resident-lookup skip below can't dedupe it in time —
        // track it locally to avoid flooding the (bounded) upload queue and evicting
        // video thumbs. Indexed by clip; set for is_image and is_still (Freeze).
        std::vector<char> img_enqueued(clips.size(), 0);

        // Snapshot the trim PREVIEW once per pass (剪映 跟手): the dragged clip is
        // filled through its live overridden placement so an EXTEND decodes the
        // newly-exposed source range into the (source-keyed) cache. A fresh push
        // bumps film_seq_ → this pass is preempted and re-entered with the new
        // snapshot. `resolve` mirrors film_resolve against the snapshot.
        FilmTrim ft;
        { std::lock_guard<std::mutex> lk(clips_mu_); ft = film_trim_; }
        auto resolve = [&](int64_t tl, const PlacedClipMap*& placed_out) -> int {
            if (ft.active && ft.ci >= 0 && ft.ci < (int)clips.size()) {
                if (ft.placed.contains(ClockTime{tl})) {
                    placed_out = &ft.placed;
                    return ft.ci;
                }
                for (int i = 0; i < (int)clips.size(); ++i) {
                    if (i == ft.ci) continue;
                    if (clips[i].placed.contains(ClockTime{tl})) {
                        placed_out = &clips[i].placed;
                        return i;
                    }
                }
                return -1;
            }
            for (int i = 0; i < (int)clips.size(); ++i) {
                if (clips[i].placed.contains(ClockTime{tl})) {
                    placed_out = &clips[i].placed;
                    return i;
                }
            }
            return -1;
        };

        // Coarse-to-fine passes (ADR-0044): lay a few anchors across the WHOLE
        // visible range first so thumbnails appear near-instantly (the render
        // repeats the nearest at/before thumbnail into still-empty cells), then
        // refine by halving the step down to the target rung. The per-position
        // reuse-skip below dedups, so each finer pass only fills the new gaps.
        const int64_t span = hi - lo;
        int64_t coarse = rung;
        while (coarse * 2 <= span / 4 && coarse < rung * 32) coarse *= 2;

        bool abort = false;
        for (int64_t step = coarse; !abort; step = std::max(rung, step / 2)) {
            for (int64_t tl = lo; tl <= hi; tl += step) {
                if (preempted()) { abort = true; break; }

                // Map this timeline sample to its covering clip, honouring the
                // trim preview (the dragged clip maps through its overridden placed).
                const PlacedClipMap* placed = nullptr;
                const int ci = resolve(tl, placed);
                if (ci < 0 || !placed) continue;            // gap: no thumbnail
                if (clips[ci].is_text) continue;            // Text Clip: no picture
                const bool overridden = ft.active && ci == ft.ci;

                // Image Clip (ADR-0044 addendum): no video source — decode the file
                // ONCE via the fill-thread ImagePass into the Filmstrip Cache. It is
                // freeze-placed, so source_at_timeline is a constant source_in and
                // this one thumbnail tiles the whole span (the Freeze shape), read
                // back unchanged by filmstrip_sample.
                if (clips[ci].is_image) {
                    if (img_enqueued[ci]) continue;
                    const ClipRt& c       = clips[ci];
                    const int64_t src_pts =
                        placed->source_at_timeline(ClockTime{tl}).nanoseconds();
                    // Source-keyed reuse: if this image's thumbnail is already
                    // resident (a prior sweep / a sibling clip of the SAME uri /
                    // survived a reconcile), skip the decode entirely — the cache
                    // is keyed by source, not clip index (剪映 texture reuse).
                    CachedFrame ihit;
                    if (filmstrip->lookup_at_or_before(c.film_key, src_pts, ihit)) {
                        img_enqueued[ci] = 1;
                        continue;
                    }
                    if (!ensure_film_image_pass()) { img_enqueued[ci] = 1; continue; }
                    CachedFrame imf = film_image_pass_->render(c.image);
                    if (imf.texture_lease && imf.width > 0 && imf.height > 0) {
                        filmstrip->enqueue_proxy_texture(c.film_key, src_pts,
                                                         imf.texture_lease,
                                                         imf.width, imf.height,
                                                         kFilmstripProxyMaxDim);
                        ++enq;
                    }
                    img_enqueued[ci] = 1;
                    continue;
                }

                const ClipRt& c      = clips[ci];
                const bool    still  = c.is_still();   // Freeze: one held frame
                // Use the trim-preview in/out for the dragged clip so an EXTEND
                // fills the newly-exposed source range (its guard widens with it).
                const int64_t in_ns  = overridden ? ft.in_ns
                                                  : c.source_in.nanoseconds();
                const int64_t out_ns = overridden
                                           ? ft.out_ns
                                           : (c.source_out.is_valid()
                                                  ? c.source_out.nanoseconds()
                                                  : INT64_MAX);
                const int64_t src_pts_target =
                    placed->source_at_timeline(ClockTime{tl}).nanoseconds();

                // A Freeze holds ONE frame (source_at_timeline is constant), so like
                // an Image it only needs a single decode+enqueue per sweep.
                if (still && img_enqueued[ci]) continue;

                // Ladder reuse, SOURCE-keyed (剪映 texture reuse): skip if a thumbnail
                // within half a rung of the target source-time is already resident
                // for THIS SOURCE. Keyed by film_key (source content) not clip index,
                // so a trim/split/Freeze reuses sibling clips' thumbnails instead of
                // re-decoding — a Freeze is served straight from its neighbour's
                // cached frame at source_in.
                int64_t src_tol = static_cast<int64_t>(rung * c.speed * 0.5);
                if (src_tol < 1) src_tol = 1;
                CachedFrame hit;
                if (filmstrip->lookup_at_or_before(c.film_key, src_pts_target, hit)) {
                    int64_t d = hit.pts.nanoseconds() - src_pts_target;
                    if (d < 0) d = -d;
                    if (d <= src_tol) { if (still) img_enqueued[ci] = 1; continue; }
                }

                // Open (or switch to) this clip's decode source. One at a time.
                if (src_ci != ci) {
                    if (src) { filmstrip->flush(); src->close(); src.reset(); }
                    src    = open_fill_source(ci);
                    src_ci = ci;
                    if (!src) { src_ci = -1; continue; }   // e.g. image uri: skip
                }

                CachedFrame f;
                const bool coarse_pass = (step > rung) && !still;
                if (auto rc = src->get_frame_at(ClockTime{src_pts_target}, f,
                        /*force_decode=*/false, preempted,
                    coarse_pass);
                    rc && f.texture_lease) {
                    const int64_t pts = f.pts.nanoseconds();
                    if (still) {
                        // The covering frame's pts can sit just BEFORE source_in, so
                        // skip the clip-range guard and enqueue at the TARGET
                        // (source_in) — that makes filmstrip_sample's constant-
                        // source_in lookup an exact hit. This is why a Freeze thumb
                        // showed nothing before: the pts>=in_ns guard rejected it.
                        filmstrip->enqueue_proxy_texture(c.film_key, src_pts_target,
                                                         f.texture_lease, f.width,
                                                         f.height, kFilmstripProxyMaxDim);
                        ++enq;
                        img_enqueued[ci] = 1;
                    } else if (pts >= in_ns && pts < out_ns) {
                        filmstrip->enqueue_proxy_texture(c.film_key, pts,
                                                         f.texture_lease, f.width,
                                                         f.height, kFilmstripProxyMaxDim);
                        ++enq;
                    }
                }
            }
            if (step <= rung) break;   // finest pass done
        }

        if (src) { filmstrip->flush(); src->close(); src.reset(); }
        if (enq) {
            const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            AVF_INFO(TAG,
                     "[%s] filmstrip: filled %zu thumbs in %lldms "
                     "(total=%zu, %zu MB resident)",
                     name.c_str(), enq, (long long)dt, filmstrip->count(),
                     filmstrip->resident_bytes() / (1024 * 1024));
        }
    }

    // Bounded activation: the streaming clip (active) + a prefetched neighbour.
    std::unique_ptr<VideoTrackSource> active_src;
    std::unique_ptr<VideoTrackSource> next_src;
    int       active_ci = -1;   // logical playhead clip (-1: none / in a gap)
    // TRUE clip index of whatever active_src currently holds (-1 only when
    // active_src is null). Distinct from active_ci, which the gap branch of
    // get_frame_at / the clip-end branch of advance_next force to -1 while
    // active_src still holds the just-ended clip. retire_/revival key off THIS
    // so a source is never mis-tagged as a gap (ci<0) and wrongly GC'd instead
    // of warm-retained (the every-step cold-reopen near a Transition).
    int       active_src_ci_ = -1;
    int       next_ci   = -1;   // clip index of next_src   (-1: none)
    int       gap_next_ci = -1; // deferred: after a gap, the clip to resume at
    ClockTime cursor_tl{0};     // timeline pts of the last returned frame

    // Sources whose preview clip has ended but whose GL textures may still be
    // referenced by the downstream pump ring (preview last-frame). Destroying
    // a source eagerly here would invoke GlFrameCache::teardown(), which calls
    // glDeleteTextures unconditionally on every pool entry — invalidating the
    // GL ID that the ring's CachedFrame.texture still references. The next
    // glGenTextures (e.g. clip+1's first capture_current_lease) then resurrects
    // that same ID with new content, so the ring frame visually mutates into
    // whatever the new clip's decoder is latching. On a multi-clip play this
    // showed up as a ~170ms "black flash" at every clip boundary because the
    // new clip's decoder was draining its first GOP (source pts 0..in_point)
    // through the same texture object. Park retired sources here and let GC
    // (ring-cycle detector) destroy them once their pool is no longer
    // externally referenced.
    //
    // Doubles as the warm-source pool (ADR-0008 amendment): each entry carries
    // its clip index so activate()/prefetch() can REVIVE a still-open retired
    // source instead of cold-reopening it. gc_retired_ keeps the
    // kWarmRetainedSources newest GL-safe entries for this; the rest are freed.
    std::deque<std::pair<int, std::unique_ptr<VideoTrackSource>>> retired_sources_;

    // Async pre-decode of the next clip's in-point. Avoids the synchronous
    // 170ms get_frame_at(source_in) hit inside first_frame() at clip boundary
    // crossings during play. Single one-shot thread per prefetch; activate()
    // joins it before move(next_src) to guarantee no in-flight decode sees a
    // dangling source pointer.
    std::thread prefetch_th_;

    // --- helpers -----------------------------------------------------------
    ClockTime remap_to_timeline(ClockTime src_pts, int ci) const {
        return clips[ci].placed.timeline_of_source(src_pts);
    }
    ClockTime source_time_for(int ci, ClockTime tl) const {
        return clips[ci].placed.source_at_timeline(tl);
    }
    int find_clip_at(ClockTime tl) const {
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (clips[i].placed.contains(tl)) return i;
        }
        return -1;
    }
    int next_clip_after(ClockTime tl) const {  // first clip starting strictly after tl
        for (int i = 0; i < (int)clips.size(); ++i) {
            if (clips[i].timeline_start > tl) return i;
        }
        return -1;
    }

    std::unique_ptr<VideoTrackSource> make_source(int ci) {
        auto s = std::make_unique<VideoTrackSource>(name + ".clip" + std::to_string(ci));
        s->set_source_url(clips[ci].source_uri);
        s->set_shared_egl_context(egl_display, egl_share, egl_config);
        if (auto rc = s->open(); !rc) {
            AVF_ERROR(TAG, "[%s] open clip %d (%s) failed: %s", name.c_str(), ci,
                      clips[ci].source_uri.c_str(), rc.error().message().c_str());
            return nullptr;
        }
        return s;
    }

    // Block until any in-flight prefetch pre-decode finishes. MUST be called
    // before mutating next_src (the prefetch thread holds a raw pointer into it).
    void wait_prefetch_() {
        if (prefetch_th_.joinable()) prefetch_th_.join();
    }

    // GC retired sources, with warm retention (ADR-0008 amendment). Two reasons
    // to keep a retired source alive:
    //   1. GL safety: its pool textures may still be referenced by the pump ring
    //      (pool_leases_unique() == false) — destroying it would glDeleteTextures
    //      a live ring texture (the historic clip-boundary "black flash").
    //   2. Warmth: even when GL-safe, retain the kWarmRetainedSources NEWEST so
    //      activate()/prefetch() can revive (no cold reopen, cache often hot).
    // Everything else is freed. Called on every activate() — bounded, cheap.
    void gc_retired_() {
        size_t warm_budget = kWarmRetainedSources;
        size_t freed       = 0;
        std::deque<std::pair<int, std::unique_ptr<VideoTrackSource>>> kept;
        // Walk newest→oldest so the warm budget retains the most recent sources.
        for (auto it = retired_sources_.rbegin(); it != retired_sources_.rend();
             ++it) {
            const bool gl_safe = !it->second || it->second->pool_leases_unique();
            if (!gl_safe) {
                kept.push_front(std::move(*it));            // keep: GL safety
            } else if (warm_budget > 0 && it->second && it->first >= 0) {
                // Warm pool is for real clips only; gap/black sources (ci < 0)
                // are never revived, so don't let them consume a warm slot.
                --warm_budget;
                kept.push_front(std::move(*it));            // keep: warm pool
            } else {
                ++freed;                                    // free (dtor here)
            }
        }
        retired_sources_ = std::move(kept);
        if (freed) {
            AVF_INFO(TAG, "[%s] gc_retired: freed %zu source(s) (still %zu held)",
                     name.c_str(), freed, retired_sources_.size());
        }
    }

    void retire_(int ci, std::unique_ptr<VideoTrackSource> s) {
        if (!s) return;
        AVF_INFO(TAG, "[%s] retire source clip %d (warm pool / GC; %zu in flight)",
                 name.c_str(), ci, retired_sources_.size() + 1);
        retired_sources_.push_back({ci, std::move(s)});
    }

    // Revive a still-open retired source for clip `ci` from the warm pool, or
    // nullptr if none. Avoids make_source (codec open) and usually a keyframe
    // re-decode (the source's GlFrameCache is typically still hot). Searches
    // newest-first so the most recently retired source wins.
    std::unique_ptr<VideoTrackSource> take_retired_(int ci) {
        for (auto it = retired_sources_.rbegin(); it != retired_sources_.rend();
             ++it) {
            if (it->first == ci && it->second) {
                auto s = std::move(it->second);
                retired_sources_.erase(std::next(it).base());
                AVF_INFO(TAG, "[%s] revive clip %d from warm pool (no reopen)",
                         name.c_str(), ci);
                return s;
            }
        }
        return nullptr;
    }

    // Make active_src serve clip `ci`, reusing the prefetched next_src if it
    // matches, then prefetch ci+1. Keeps at most two VideoTrackSources open
    // (plus retired ones that are still GC-pending). Joins any in-flight
    // prefetch thread before mutating next_src so the worker never reads a
    // dangling pointer.
    Result<void> activate(int ci) {
        // Text Clip (ADR-0036): no decodable source. Don't open/retire anything;
        // just mark it active. Reads (first_frame/get_frame_at) emit black and
        // the Compositor's Text Pass injects the real picture. active_src is left
        // untouched but never read while a Text Clip is active (callers gate on
        // is_text), so a stale prior source here is harmless.
        if (ci >= 0 && ci < (int)clips.size() && clips[ci].injected_still()) {
            active_ci = ci;
            return ok();
        }
        // active_src already holds clip ci (even if active_ci was forced to -1 by
        // a gap / clip-end): just re-adopt it, no retire/reopen.
        if (active_src && active_src_ci_ == ci) {
            active_ci = ci;
            prefetch(ci + 1);
            return ok();
        }

        wait_prefetch_();   // safe to mutate next_src now

        if (next_ci == ci && next_src) {
            retire_(active_src_ci_, std::move(active_src));
            active_src = std::move(next_src);
            next_ci = -1;
        } else if (auto warm = take_retired_(ci)) {
            // Warm pool hit (ADR-0008 amendment): the just-crossed clip is still
            // open — revive it instead of reopening. This is the backward-step /
            // scrub-across-a-boundary fast path.
            retire_(active_src_ci_, std::move(active_src));
            next_src.reset(); next_ci = -1;
            active_src = std::move(warm);
        } else {
            retire_(active_src_ci_, std::move(active_src));
            // Stale prefetch (next_src points at the wrong clip): drop it.
            next_src.reset(); next_ci = -1;
            AVF_INFO(TAG, "[%s] cold reopen clip %d (no prefetch/warm source to "
                          "reuse)", name.c_str(), ci);
            auto s = make_source(ci);
            if (!s) return fail(ErrorCode::IoFailed, "VideoTrack: clip open failed");
            active_src = std::move(s);
        }
        active_ci     = ci;
        active_src_ci_ = ci;   // active_src now genuinely holds clip ci
        gc_retired_();
        prefetch(ci + 1);
        return ok();
    }

    // Open the next clip in advance AND kick off an asynchronous get_frame_at()
    // on the in-point so first_frame(ci) hits cache and returns immediately
    // instead of stalling 170ms on a seek+drain inside the pump worker. The
    // worker thread is joinable, owned by Impl, and joined by activate() before
    // it touches next_src — guaranteeing the raw pointer the worker captures
    // never dangles.
    void prefetch(int ci) {
        if (ci < 0 || ci >= (int)clips.size()) {
            wait_prefetch_();
            next_src.reset(); next_ci = -1;
            return;
        }
        if (clips[ci].injected_still()) {   // Text/Image Clip: no source to pre-open
            wait_prefetch_();
            next_src.reset(); next_ci = -1;
            return;
        }
        if (next_ci == ci && next_src) return;   // already armed for this clip

        wait_prefetch_();   // any prior worker is done with the old next_src
        // Prefer a warm-pool revival over a fresh open (ADR-0008 amendment): a
        // back-and-forth scrub retires clip N then immediately prefetches it as
        // the neighbour — reuse the still-open source instead of reopening.
        auto s = take_retired_(ci);
        if (!s) s = make_source(ci);
        if (!s) { next_src.reset(); next_ci = -1; return; }
        next_src = std::move(s);
        next_ci  = ci;

        // Fire-and-forget pre-decode. activate() / wait_prefetch_() will join
        // before the next mutation. Capture by raw ptr to avoid aliasing the
        // unique_ptr; the calling-thread invariant above prevents UAF.
        VideoTrackSource* raw = next_src.get();
        const ClockTime in   = clips[ci].source_in;
        const std::string nm = name + ".prefetch[" + std::to_string(ci) + "]";
        prefetch_th_ = std::thread([raw, in, nm] {
            AVF_INFO(TAG, "[%s] pre-decode in_point=%lldus starting",
                     nm.c_str(), (long long)(in.nanoseconds() / 1000));
            CachedFrame f;
            auto rc = raw->get_frame_at(in, f);
            AVF_INFO(TAG, "[%s] pre-decode in_point=%lldus done ok=%d",
                     nm.c_str(), (long long)(in.nanoseconds() / 1000),
                     rc.has_value() ? 1 : 0);
        });
    }

    void fill_from(CachedFrame& out, const CachedFrame& f, int ci) {
        out.texture       = f.texture;
        out.width         = f.width;
        out.height        = f.height;
        out.pts           = remap_to_timeline(f.pts, ci);
        out.black         = false;
        out.texture_lease = f.texture_lease;
    }
    static void fill_black(CachedFrame& out, ClockTime pts) {
        out.texture = 0; out.width = 0; out.height = 0; out.pts = pts; out.black = true;
        out.texture_lease.reset();
    }

    // Activate clip `ci` and return its first frame (at source_in), stamped at
    // the clip's timeline_start.
    Result<void> first_frame(int ci, CachedFrame& out) {
        if (auto rc = activate(ci); !rc) return rc;
        if (clips[ci].injected_still()) {   // Text/Image Clip: black placeholder, Compositor injects
            fill_black(out, clips[ci].timeline_start);
            cursor_tl   = out.pts;
            gap_next_ci = -1;
            return ok();
        }
        CachedFrame f;
        if (auto rc = active_src->get_frame_at(clips[ci].source_in, f); !rc) return rc;
        fill_from(out, f, ci);
        cursor_tl   = out.pts;
        gap_next_ci = -1;
        return ok();
    }
};

VideoTrack::VideoTrack(std::string name) : impl_(std::make_unique<Impl>(std::move(name))) {}
VideoTrack::~VideoTrack() { close(); }

void VideoTrack::set_clips(std::vector<TrackClip> clips) {
    impl_->film_trim_ = {};   // any live trim preview is superseded by the new set
    impl_->clips.clear();
    impl_->clips.reserve(clips.size());
    for (auto& c : clips) {
        Impl::ClipRt rt;
        rt.id              = std::move(c.id);
        rt.source_uri      = std::move(c.source_uri);
        rt.source_in       = c.source_in;
        rt.source_out      = c.source_out;
        rt.timeline_start  = c.timeline_start;
        rt.timeline_duration = c.timeline_duration;
        rt.speed           = c.speed;
        rt.still_duration = c.still_duration;   // Freeze frame (ADR-0032)
        rt.is_text        = !c.text.content.empty();  // Text Clip (ADR-0036)
        rt.is_image       = !c.image.uri.empty();     // Image Clip
        rt.image          = c.image;                  // Filmstrip decode source
        // Stable per-source Filmstrip key (剪映 texture reuse): key images by their
        // file uri, everything else (video / Freeze) by the source_uri.
        rt.film_key       = impl_->source_key_for(rt.is_image ? rt.image.uri
                                                              : rt.source_uri);
        impl_->clips.push_back(std::move(rt));
    }
    std::sort(impl_->clips.begin(), impl_->clips.end(),
              [](const Impl::ClipRt& a, const Impl::ClipRt& b) {
                  return a.timeline_start < b.timeline_start;
              });
}

Result<void> VideoTrack::reconcile(std::vector<TrackClip> clips) {
    auto& I = *impl_;

    // Not opened yet: reconcile degenerates to set_clips (no live source to keep).
    if (!I.opened) {
        set_clips(std::move(clips));
        return ok();
    }
    if (clips.empty()) {
        return fail(ErrorCode::InvalidArgument, "VideoTrack::reconcile: no clips");
    }

    // The identity + source the live active source currently serves. We re-adopt
    // it by id after the swap; if its source_uri no longer matches, the desired
    // set is NOT a pure re-parameterisation of THIS track and the caller must
    // rebuild. (active_src may legitimately be null — a gap/black landing.)
    const bool        had_active = (I.active_src_ci_ >= 0 && I.active_src &&
                             I.active_src_ci_ < (int)I.clips.size());
    const std::string active_id  = had_active ? I.clips[I.active_src_ci_].id : "";
    const std::string active_uri = had_active ? I.clips[I.active_src_ci_].source_uri : "";

    // Quiesce the background fill sweep (it reads `clips` on its own thread) and
    // any in-flight prefetch before we mutate the clip set. Drop the prefetched /
    // warm-retained sources: they are re-armed lazily by the post-reconcile seek;
    // only the visible active source must survive for seamlessness.
    I.stop_fill();
    I.wait_prefetch_();
    if (I.next_src) { I.next_src->close(); I.next_src.reset(); }
    I.next_ci = -1;
    for (auto& pr : I.retired_sources_) {
        if (pr.second) pr.second->close();
    }
    I.retired_sources_.clear();

    // Build the fresh clip set (mirrors set_clips: copy fields, sort by start).
    std::vector<Impl::ClipRt> next;
    next.reserve(clips.size());
    for (auto& c : clips) {
        Impl::ClipRt rt;
        rt.id             = c.id;
        rt.source_uri     = c.source_uri;
        rt.source_in      = c.source_in;
        rt.source_out     = c.source_out;
        rt.timeline_start = c.timeline_start;
        rt.timeline_duration = c.timeline_duration;
        rt.speed          = c.speed;
        rt.still_duration = c.still_duration;
        rt.is_text        = !c.text.content.empty();
        rt.is_image       = !c.image.uri.empty();
        rt.image          = c.image;
        rt.film_key       = I.source_key_for(rt.is_image ? rt.image.uri
                                                         : rt.source_uri);
        next.push_back(std::move(rt));
    }
    std::sort(next.begin(), next.end(),
              [](const Impl::ClipRt& a, const Impl::ClipRt& b) {
                  return a.timeline_start < b.timeline_start;
              });

    // Re-adopt the active source by identity in the NEW ordering, and resolve
    // each clip's placement. A non-still clip with an unresolved source_out can
    // only be resolved for the active clip (the one source still open); the
    // Editor guarantees multi-clip tracks carry explicit source_outs, so any
    // other unresolved out is a precondition violation → rebuild.
    int new_active_ci = -1;
    for (int i = 0; i < (int)next.size(); ++i) {
        if (had_active && next[i].id == active_id) new_active_ci = i;
    }
    if (had_active && new_active_ci < 0) {
        // The active clip vanished — its id is gone from the desired set, i.e.
        // the user deleted the clip currently under the playhead (ripple-delete).
        // A vanished source can't be re-parameterised, but a warm rebuild is
        // overkill: drop ONLY this source and let the post-reconcile seek
        // re-activate whatever clip now occupies the landing playhead (a later
        // clip rippled left into it, or — if the deleted one was last — the new
        // last clip). The Compositor/pumps/Mixer/audio all stay in-place; only
        // the new active clip cold-opens. Its last-presented frame's texture is
        // lease-owned (reaper), so Compositor hold-last sustains it across the
        // swap with no black and no orphaned texture. We do NOT retire_() the
        // source under its old index: ripple shifts indices, so a later
        // take_retired_(ci) could otherwise revive this DELETED clip's source
        // for a different clip that now sits at that index.
        AVF_INFO(TAG, "[%s] reconcile: active clip deleted; dropping source, "
                      "seek will re-activate the landing clip", I.name.c_str());
        I.active_src.reset();
        I.active_src_ci_ = -1;
        // new_active_ci stays -1: commit below records "no active source",
        // exactly like a gap landing.
    } else if (had_active) {
        if (next[new_active_ci].source_uri != active_uri) {
            I.start_fill();
            return fail(ErrorCode::InvalidState,
                        "VideoTrack::reconcile: active clip source changed");
        }
        if (!next[new_active_ci].is_still() &&
            !next[new_active_ci].source_out.is_valid()) {
            next[new_active_ci].source_out = I.active_src->duration();
        }
    }
    for (auto& c : next) {
        if (c.is_still()) {
            const ClockTime still = c.timeline_duration.is_valid()
                                            ? c.timeline_duration
                                            : c.still_duration;
            c.placed = PlacedClipMap::freeze(c.source_in, still,
                                             c.timeline_start);
            continue;
        }
        if (!c.source_out.is_valid()) {
            I.start_fill();
            return fail(ErrorCode::InvalidArgument,
                        "VideoTrack::reconcile: clip missing source_out");
        }
        c.placed = PlacedClipMap(c.source_in, c.source_out, c.speed,
                                 c.timeline_start, c.timeline_duration);
    }

    // Commit the new clip set, keeping the live active source bound to its new
    // index. active_ci is left to the post-reconcile seek (the pump issues a
    // get_frame_at immediately), which re-derives it from the landing time.
    {
        // Serialise with the Filmstrip render thread's filmstrip_sample read.
        std::lock_guard<std::mutex> lk(I.clips_mu_);
        I.clips = std::move(next);
        I.film_trim_ = {};   // this commit makes the dragged trim real (剪映 跟手)
    }
    I.active_src_ci_ = new_active_ci;     // -1 when there was no active source
    I.active_ci      = -1;                // re-derived by the upcoming seek
    I.gap_next_ci    = -1;

    // Refresh the Scrub Cache layout for the new placement and discard proxies
    // that mapped through the old trim, then restart the background sweep.
    if (I.scrub) {
        I.push_clip_layout_to_cache();
        I.scrub->flush();
    }
    // The coarse safety grid mapped through the OLD layout — rebuild it (A). The
    // dedicated coarse_fill_loop parks once done, so wake it explicitly here.
    {
        std::lock_guard<std::mutex> lk(I.window_mu_);
        I.coarse_prepass_done_ = false;
    }
    I.window_cv_.notify_all();
    I.start_fill();

    AVF_INFO(TAG, "[%s] reconcile: %zu clip(s) re-parameterised in place "
                  "(active_ci=%d, decoders kept)",
             I.name.c_str(), I.clips.size(), new_active_ci);
    return ok();
}

void VideoTrack::set_shared_egl_context(void* display, void* share_context,
                                   void* config) noexcept {
    impl_->egl_display = display;
    impl_->egl_share   = share_context;
    impl_->egl_config  = config;
}

Result<void> VideoTrack::open() {
    // Idempotent: the track is opened once by Compositor::open() (to validate
    // and resolve timeline extents) and again by the pump's loop after the same
    // track object is moved into the pump. The second call must NOT re-run setup
    // — re-creating the Scrub Cache would churn its context/thread, and (since
    // ADR-0014) re-entering start_fill() would move-assign over an already
    // running fill thread, which std::terminate()s.
    if (impl_->opened) return ok();
    if (impl_->clips.empty()) return fail(ErrorCode::InvalidState, "VideoTrack: no clips");

    // Open the first clip as the active source (also resolves a missing
    // source_out for the single-clip case from the source duration). A Freeze
    // (ADR-0032) ignores source_out, so leave it unresolved for that case.
    if (auto rc = impl_->activate(0); !rc) return rc;
    // Resolve the sole clip's open-ended out from its source duration. Guard on a
    // live source: an injected still (Text/Image) opens none, and if it slipped
    // through without a still_duration (invariant bypassed) `active_src` is null —
    // fall through to the placement loop, which fails cleanly instead of deref'ing.
    if (!impl_->clips[0].is_still() && impl_->active_src &&
        !impl_->clips[0].source_out.is_valid()) {
        impl_->clips[0].source_out = impl_->active_src->duration();
    }
    // Resolve timeline extents. A Freeze uses the constant freeze map (its extent
    // is still_duration, no source_out needed). Every other multi-clip clip must
    // carry a source_out (Editor::prepare validates this); a single non-Freeze
    // clip got it resolved above.
    for (auto& c : impl_->clips) {
        if (c.is_still()) {
            const ClockTime still = c.timeline_duration.is_valid()
                                            ? c.timeline_duration
                                            : c.still_duration;
            c.placed = PlacedClipMap::freeze(c.source_in, still,
                                             c.timeline_start);
            continue;
        }
        if (!c.source_out.is_valid()) {
            return fail(ErrorCode::InvalidArgument,
                        "VideoTrack: clip missing source_out (required for multi-clip)");
        }
        c.placed = PlacedClipMap(c.source_in, c.source_out, c.speed,
             c.timeline_start, c.timeline_duration);
    }
    impl_->cursor_tl   = impl_->clips[0].timeline_start;
    impl_->active_ci   = 0;
    impl_->gap_next_ci = -1;

    // Bring up the persistent Scrub Cache. An enhancement, not a prerequisite:
    // if its context fails (or no EGL handles), preview still works without
    // proxies, so log and continue.
    if (impl_->egl_display && impl_->egl_share) {
        if (kEnableScrubProxyCache) {
            impl_->scrub = std::make_unique<ScrubCache>();
            if (!impl_->scrub->start(impl_->egl_display, impl_->egl_share,
                                     impl_->egl_config)) {
                AVF_WARN(TAG, "[%s] scrub cache unavailable (context init failed)",
                         impl_->name.c_str());
                impl_->scrub.reset();
            } else {
                impl_->push_clip_layout_to_cache();
                impl_->scrub->set_byte_budget(impl_->scrub_byte_budget_);
                impl_->scrub->set_eviction_center(impl_->scrub_center_tl_ns_);
            }
            impl_->filmstrip = std::make_unique<FilmstripCache>();
            if (!impl_->filmstrip->start(impl_->egl_display, impl_->egl_share,
                                         impl_->egl_config)) {
                AVF_WARN(TAG, "[%s] filmstrip cache unavailable (context init failed)",
                         impl_->name.c_str());
                impl_->filmstrip.reset();
            } else {
                impl_->filmstrip->set_clip_layout(nullptr, nullptr, nullptr, 0);
                impl_->filmstrip->set_byte_budget(impl_->film_byte_budget_);
                impl_->filmstrip->set_eviction_center(impl_->scrub_center_tl_ns_);
            }
            impl_->start_fill();
        }
    }
    impl_->opened = true;
    return ok();
}

void VideoTrack::close() {
    // Stop the background fill sweep first: it drives its own decode sources and
    // feeds the scrub cache, so it must be quiesced before either is torn down.
    impl_->stop_fill();
    // Stop the cache(s) (joins the upload thread + tears down the context),
    // independent of the decode sources.
    impl_->scrub.reset();
    impl_->filmstrip.reset();
    impl_->wait_prefetch_();   // join any in-flight pre-decode worker
    if (impl_->active_src) impl_->active_src->close();
    if (impl_->next_src)   impl_->next_src->close();
    impl_->active_src.reset();
    impl_->next_src.reset();
    // Retired sources that are still alive at close() time: the pump ring is
    // expected to be torn down before this point (Compositor stops pumps before
    // closing tracks), so any leftover lease references are stale. Drop them;
    // teardown's defensive retire path keeps still-referenced textures alive
    // via lease-owned cleanup if anything slipped through.
    impl_->retired_sources_.clear();
    impl_->active_ci = impl_->active_src_ci_ = impl_->next_ci =
        impl_->gap_next_ci = -1;
    impl_->opened = false;
}

Result<void> VideoTrack::get_frame_at(ClockTime timeline_time, CachedFrame& out,
                                        SeekDecodeMode mode,
                                        const std::function<bool()>& should_abort,
                                        const std::function<ClockTime()>& latest_target) {
    auto& I = *impl_;
    const int ci = I.find_clip_at(timeline_time);
    if (ci < 0) {
        // Gap (or before the first / after the last clip): render black, and
        // arm the next clip so a following play() resumes there.
        Impl::fill_black(out, timeline_time);
        I.cursor_tl   = timeline_time;
        I.active_ci   = -1;
        I.gap_next_ci = I.next_clip_after(timeline_time);
        return ok();
    }
    if (auto rc = I.activate(ci); !rc) return rc;
    if (I.clips[ci].injected_still()) {   // Text/Image Clip: black placeholder, Compositor injects
        Impl::fill_black(out, timeline_time);
        I.cursor_tl   = timeline_time;
        I.active_ci   = ci;
        I.gap_next_ci = -1;
        return ok();
    }

    std::function<ClockTime()> src_latest;
    if (latest_target) {
        src_latest = [&I, ci, &latest_target]() -> ClockTime {
            const ClockTime tl = latest_target();
            if (!tl.is_valid()) return kClockTimeNone;
            if (I.find_clip_at(tl) != ci) return kClockTimeNone;
            return I.source_time_for(ci, tl);
        };
    }

    CachedFrame f;
    if (auto rc = I.active_src->get_frame_at(I.source_time_for(ci, timeline_time),
                                             f, mode, should_abort, src_latest); !rc)
        return rc;
    I.fill_from(out, f, ci);
    I.cursor_tl   = out.pts;
    I.active_ci   = ci;
    I.gap_next_ci = -1;
    return ok();
}

Result<void> VideoTrack::advance_next(CachedFrame& out, bool& reached_eos) {
    auto& I = *impl_;
    reached_eos = false;

    // A deferred gap: the black was already shown; resume at the next clip
    // (the worker holds black until this frame's timeline pts is due).
    if (I.gap_next_ci >= 0) {
        const int n = I.gap_next_ci;
        I.gap_next_ci = -1;
        return I.first_frame(n, out);
    }

    // Streaming within the active clip.
    if (I.active_ci >= 0) {
        const auto& c = I.clips[I.active_ci];
        // A Freeze holds a single frame, already emitted at clip entry by
        // first_frame()/get_frame_at() (stamped at timeline_start). advance_next
        // must NOT stream its source forward — it crosses straight to the next
        // clip, so the Compositor's hold-last sustains the frozen picture across
        // the whole span (ADR-0032).
        if (!c.is_still()) {
            CachedFrame f;
            bool src_eos = false;
            if (auto rc = I.active_src->advance_next(f, src_eos); !rc) return rc;
            const bool past = c.source_out.is_valid() && f.pts >= c.source_out;
            if (!src_eos && !past) {
                I.fill_from(out, f, I.active_ci);
                I.cursor_tl = out.pts;
                return ok();
            }
        }
        // Active clip ended (or a Freeze, which crosses after its one frame):
        // advance to the next clip or a gap.
        const ClockTime end_tl = c.placed.timeline_end();
        const int n = I.active_ci + 1;
        I.active_ci = -1;
        I.cursor_tl = end_tl;
        if (n >= (int)I.clips.size()) { reached_eos = true; return ok(); }
        if (I.clips[n].timeline_start > end_tl) {
            // Gap: present black now, resume the next clip on the following call.
            I.gap_next_ci = n;
            Impl::fill_black(out, end_tl);
            return ok();
        }
        return I.first_frame(n, out);  // contiguous
    }

    // Not streaming and no deferred gap (fresh open, or after a seek that left
    // the cursor outside any clip): jump to the clip covering the cursor, else
    // the next clip after it.
    const int c = I.find_clip_at(I.cursor_tl);
    if (c >= 0) {
        if (I.clips[c].injected_still()) return I.first_frame(c, out);  // Text/Image Clip
        if (auto rc = I.activate(c); !rc) return rc;
        CachedFrame f;
        if (auto rc = I.active_src->get_frame_at(I.source_time_for(c, I.cursor_tl), f); !rc)
            return rc;
        I.fill_from(out, f, c);
        I.cursor_tl = out.pts;
        I.active_ci = c;
        return ok();
    }
    const int n = I.next_clip_after(I.cursor_tl);
    if (n < 0) { reached_eos = true; return ok(); }
    return I.first_frame(n, out);
}

Result<void> VideoTrack::step_forward(CachedFrame& out, bool& reached_eos) {
    // Forward neighbour == the next frame in presentation order (VideoTrackSource
    // contract); identical to advance_next, including clip crossing and gaps.
    return advance_next(out, reached_eos);
}

Result<void> VideoTrack::step_backward(CachedFrame& out) {
    auto& I = *impl_;

    // Within the active clip: step back one decoded frame, as long as it stays
    // inside the clip's source trim [source_in, source_out).
    if (I.active_ci >= 0) {
        CachedFrame f;
        if (auto rc = I.active_src->step_backward(f); !rc) return rc;
        if (f.pts >= I.clips[I.active_ci].source_in) {
            I.fill_from(out, f, I.active_ci);
            I.cursor_tl = out.pts;
            return ok();
        }
        // Fell before the clip's in-point → cross to the previous clip.
    }

    // Determine the previous clip to cross into.
    int prev = -1;
    if (I.active_ci > 0) {
        prev = I.active_ci - 1;
    } else if (I.active_ci < 0) {
        for (int i = 0; i < (int)I.clips.size(); ++i) {
            if (I.clips[i].timeline_start <= I.cursor_tl) prev = i;
        }
        // Don't pick a clip that actually covers the cursor (that would be active).
        if (prev >= 0 && I.cursor_tl < I.clips[prev].placed.timeline_end()) prev = prev - 1;
    }
    if (prev < 0) {
        // At the very start: clamp to the first clip's first frame.
        return I.first_frame(0, out);
    }
    // Land on the previous clip's LAST frame (steps directly across any gap).
    if (auto rc = I.activate(prev); !rc) return rc;
    const ClockTime last_src =
        I.clips[prev].source_out.is_valid() ? I.clips[prev].source_out - kOneTick
                                            : I.clips[prev].source_in;
    CachedFrame f;
    if (auto rc = I.active_src->get_frame_at(last_src, f); !rc) return rc;
    I.fill_from(out, f, prev);
    I.cursor_tl   = out.pts;
    I.active_ci   = prev;
    I.gap_next_ci = -1;
    return ok();
}

bool VideoTrack::forward_resume_ready_at(ClockTime timeline_time,
                                         int64_t ring_min_ns, int64_t ring_max_ns,
                                         int64_t tolerance_ns) const {
    auto& I = *impl_;
    const int ci = I.find_clip_at(timeline_time);
    if (ci < 0) return true;  // gap: black needs no decode, always ready
    // Only the clip currently mounted as active_src can be primed; a play resume
    // that crosses into a different clip must (re)activate + decode anyway.
    if (I.active_ci != ci || !I.active_src) return false;
    // The ring is timeline-stamped, as is timeline_time — compare directly. The
    // source only reports whether its demux free-runs forward; the ring decides
    // coverage (core::forward_resume_ready).
    const int64_t tn = timeline_time.is_valid() ? timeline_time.nanoseconds() : 0;
    return forward_resume_ready(I.active_src->is_forward_primed(), ring_min_ns,
                                ring_max_ns, tn, tolerance_ns);
}

ClockTime VideoTrack::duration() const noexcept {
    ClockTime d{0};
    for (const auto& c : impl_->clips) {
        if (c.placed.timeline_end() > d) d = c.placed.timeline_end();
    }
    return impl_->clips.empty() ? kClockTimeNone : d;
}

bool VideoTrack::scrub_sample(ClockTime timeline_time, bool prefer_after,
                              CachedFrame& out) const {
    auto& I = *impl_;
    if (!I.scrub) return false;
    const int ci = I.find_clip_at(timeline_time);
    if (ci < 0) return false;  // gap: no proxy
    const ClockTime src = I.source_time_for(ci, timeline_time);
    CachedFrame f;
    if (!I.scrub->lookup_directional(ci, src.nanoseconds(), prefer_after, f))
        return false;
    // Stamp back into timeline-time at the proxy's own source-pts (same
    // convention as get_frame_at / fill_from).
    I.fill_from(out, f, ci);
    return true;
}

std::size_t VideoTrack::scrub_proxy_count() const {
    return impl_->scrub ? impl_->scrub->count() : 0;
}

bool VideoTrack::filmstrip_sample(ClockTime timeline_time, CachedFrame& out,
                                  int64_t* clip_start_ns,
                                  int64_t* clip_end_ns) const {
    // Twin of scrub_sample against the Filmstrip Cache (ADR-0044): same
    // timeline→clip→source mapping, but reads the thumbnail cache and takes the
    // nearest thumbnail at/before (falling back to after) — so once a clip has
    // ANY resident thumbnail every cell shows something, refining as the sweep
    // fills. Gap (no clip) → false, so the caller leaves the cell as background.
    // Thread-safe like scrub_sample (cache lookup is): called from the Filmstrip
    // render thread while the pump/fill threads run.
    auto& I = *impl_;
    if (!I.filmstrip) return false;
    // Hold clips_mu_ across the whole clip-map read (find_clip_at + source_time_for
    // + fill_from all index `clips`) so a concurrent reconcile commit can't swap
    // the vector out from under us. The cache lookup itself is independently
    // thread-safe.
    std::lock_guard<std::mutex> lk(I.clips_mu_);
    // film_resolve honours an active trim PREVIEW (剪映 跟手): the dragged clip is
    // mapped through its live overridden placement so the strip follows the handle.
    const PlacedClipMap* placed = nullptr;
    const int ci = I.film_resolve(timeline_time, placed);
    if (ci < 0 || !placed) return false;
    if (clip_start_ns)
        *clip_start_ns = placed->timeline_start().nanoseconds();
    if (clip_end_ns)
        *clip_end_ns = placed->timeline_end().nanoseconds();
    const ClockTime src = placed->source_at_timeline(timeline_time);
    CachedFrame f;
    // Source-keyed lookup (剪映 texture reuse): thumbnails are keyed by source
    // content (film_key), not the clip index, so trims/splits/Freeze reuse them.
    if (!I.filmstrip->lookup_at_or_before(I.clips[ci].film_key, src.nanoseconds(), f))
        return false;
    I.fill_from(out, f, ci);
    return true;
}

// --- Scrub Window setters (ADR-0015) ---------------------------------------
// All cheap and thread-safe. They mutate state under window_mu_, bump the
// generation counter, and notify the fill thread which then re-evaluates
// (parks → wakes → sweeps to the new center, etc.).

void VideoTrack::set_scrub_center(ClockTime timeline_time) {
    if (!timeline_time.is_valid()) return;
    const int64_t ns = timeline_time.nanoseconds();
    int64_t  prev = 0;
    uint64_t seq  = 0;
    bool     active = false;
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        if (impl_->scrub_center_tl_ns_ == ns) return;
        prev = impl_->scrub_center_tl_ns_;
        impl_->scrub_center_tl_ns_ = ns;
        impl_->window_seq_++;
        seq = impl_->window_seq_;
        active = impl_->fill_active_;
    }
    impl_->window_cv_.notify_all();
    if (impl_->scrub) impl_->scrub->set_eviction_center(ns);
    AVF_INFO(TAG, "[%s] set_scrub_center: %.3fs -> %.3fs (seq=%llu active=%d)",
             impl_->name.c_str(), prev / 1e9, ns / 1e9,
             (unsigned long long)seq, active ? 1 : 0);
}

void VideoTrack::set_scrub_geometry(int64_t dense_span_ns,
                                    int64_t dense_interval_ns,
                                    int64_t coarse_interval_ns) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        if (dense_span_ns > 0 && impl_->scrub_dense_span_ns_ != dense_span_ns) {
            impl_->scrub_dense_span_ns_ = dense_span_ns; changed = true;
        }
        if (dense_interval_ns > 0 &&
            impl_->scrub_dense_interval_ns_ != dense_interval_ns) {
            impl_->scrub_dense_interval_ns_ = dense_interval_ns; changed = true;
        }
        if (coarse_interval_ns > 0 &&
            impl_->scrub_coarse_interval_ns_ != coarse_interval_ns) {
            impl_->scrub_coarse_interval_ns_ = coarse_interval_ns; changed = true;
        }
        if (changed) impl_->window_seq_++;
    }
    if (changed) impl_->window_cv_.notify_all();
}

void VideoTrack::set_scrub_byte_budget(std::size_t bytes) {
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        impl_->scrub_byte_budget_ = bytes;
    }
    if (impl_->scrub) impl_->scrub->set_byte_budget(bytes);
}

void VideoTrack::set_scrub_fill_active(bool active) {
    uint64_t seq = 0;
    int64_t  center_ns = 0;
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        if (impl_->fill_active_ == active) return;
        impl_->fill_active_ = active;
        // Do NOT touch coarse_prepass_done_ here: the protected 1s grid is built
        // once from import by the dedicated coarse_fill_loop (independent of
        // play/pause) and the Scrub Cache persists across play/pause (play only
        // closes the fill source, never clears proxies). Only a layout change
        // (reconcile) invalidates it.
        impl_->window_seq_++;
        seq = impl_->window_seq_;
        center_ns = impl_->scrub_center_tl_ns_;
    }
    impl_->window_cv_.notify_all();
    AVF_INFO(TAG, "[%s] set_scrub_fill_active: %d (seq=%llu center=%.3fs)",
             impl_->name.c_str(), active ? 1 : 0,
             (unsigned long long)seq, center_ns / 1e9);
}

void VideoTrack::set_filmstrip_fill_active(bool active) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        if (impl_->film_fill_active_ == active) return;
        impl_->film_fill_active_ = active;
        changed = true;
    }
    if (changed) impl_->window_cv_.notify_all();
    AVF_INFO(TAG, "[%s] set_filmstrip_fill_active: %d",
             impl_->name.c_str(), active ? 1 : 0);
}

void VideoTrack::set_coarse_fill_paused(bool paused) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        if (impl_->coarse_fill_paused_ == paused) return;
        impl_->coarse_fill_paused_ = paused;
        changed = true;
    }
    if (changed) impl_->window_cv_.notify_all();
    AVF_INFO(TAG, "[%s] set_coarse_fill_paused: %d",
             impl_->name.c_str(), paused ? 1 : 0);
}

void VideoTrack::set_filmstrip_view(ClockTime lo, ClockTime hi,
                                    int64_t rung_interval_ns) {
    const int64_t lo_ns = lo.nanoseconds();
    const int64_t hi_ns = hi.nanoseconds();
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->window_mu_);
        const bool valid = hi_ns > lo_ns && rung_interval_ns > 0;
        if (valid != impl_->film_view_valid_) { impl_->film_view_valid_ = valid; changed = true; }
        if (impl_->film_view_lo_ns_ != lo_ns) { impl_->film_view_lo_ns_ = lo_ns; changed = true; }
        if (impl_->film_view_hi_ns_ != hi_ns) { impl_->film_view_hi_ns_ = hi_ns; changed = true; }
        if (rung_interval_ns > 0 && impl_->film_rung_ns_ != rung_interval_ns) {
            impl_->film_rung_ns_ = rung_interval_ns; changed = true;
        }
        // Bump film_seq_ (NOT window_seq_): re-target the strip without forcing a
        // redundant scrub re-sweep. The fill thread's park wakes on either.
        if (changed) impl_->film_seq_++;
    }
    if (changed) impl_->window_cv_.notify_all();
}

void VideoTrack::set_filmstrip_trim(const std::string& clip_id, bool active,
                                    ClockTime timeline_start, ClockTime source_in,
                                    ClockTime source_out, ClockTime still_duration,
                                    double speed) {
    // Trim PREVIEW (剪映 跟手, ADR-0044 addendum). The Compositor broadcasts this to
    // every track; only the one OWNING clip_id acts. Overrides the FILMSTRIP's view
    // of that clip (placement + in/out) so the strip follows the handle live, then
    // bumps film_seq_ so the sweep re-runs with the new bounds (an EXTEND decodes
    // the newly-exposed source range). set_clips/reconcile clear it when the drag's
    // commit makes it real. Untouched: the pump the preview plays from.
    auto& I = *impl_;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(I.clips_mu_);
        if (!active) {
            if (I.film_trim_.active) { I.film_trim_ = {}; changed = true; }
        } else {
            int ci = -1;
            for (int i = 0; i < (int)I.clips.size(); ++i)
                if (I.clips[i].id == clip_id) { ci = i; break; }
            if (ci >= 0) {
                const bool is_still = still_duration.is_valid() &&
                                      still_duration.nanoseconds() > 0;
                I.film_trim_.active = true;
                I.film_trim_.ci     = ci;
                if (is_still) {
                    I.film_trim_.placed = PlacedClipMap::freeze(
                        source_in, still_duration, timeline_start);
                    I.film_trim_.in_ns  = source_in.nanoseconds();
                    I.film_trim_.out_ns = INT64_MAX;   // a Freeze holds one frame
                } else {
                    I.film_trim_.placed = PlacedClipMap(
                        source_in, source_out, speed, timeline_start);
                    I.film_trim_.in_ns  = source_in.nanoseconds();
                    I.film_trim_.out_ns = source_out.is_valid()
                                              ? source_out.nanoseconds() : INT64_MAX;
                }
                changed = true;
                AVF_INFO(TAG,
                         "[%s] set_filmstrip_trim: ci=%d tl=[%.3f,%.3f]s "
                         "in=%.3f out=%.3f still=%s speed=%.3f",
                         I.name.c_str(), ci,
                         I.film_trim_.placed.timeline_start().nanoseconds() / 1e9,
                         I.film_trim_.placed.timeline_end().nanoseconds() / 1e9,
                         I.film_trim_.in_ns / 1e9,
                         (I.film_trim_.out_ns == INT64_MAX
                              ? -1.0 : I.film_trim_.out_ns / 1e9),
                         is_still ? "y" : "n", speed);
            }
        }
    }
    if (changed) {
        { std::lock_guard<std::mutex> lk(I.window_mu_); impl_->film_seq_++; }
        impl_->window_cv_.notify_all();
    }
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
