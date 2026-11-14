#include "avf/platforms/android/video_track_pump.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "avf/core/decode_ahead_ring.h"
#include "avf/core/logger.h"
#include "avf/core/playback_clock.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::VideoTrackPump";

/**
 * 解码提前边界（ADR-0017 变速）。
 *
 * 预读量按 **timeline 时长** 衡量，而不是帧数：ring 里的帧是 timeline 时间戳的，
 * 变速后帧在 timeline 上的疏密随 speed 变化（2x 更密、0.5x 更疏）。若按帧数预读，
 * 同样的 16 帧在 2x 下只值 ~256ms、5x 下只值 ~51ms 缓冲，抗抖动余量随 speed 缩水；
 * 慢速则又会缓冲远超所需的 timeline。改成“保持 playhead 之后 kAheadNs 的 timeline”，
 * 任意 speed 都有一致的缓冲深度。
 *
 * kRingMaxFrames 仅作 **内存上限**（解码纹理数）：高 speed 想缓冲 kAheadNs 但被帧数
 * 顶住时，就缓冲到内存允许的上限为止；低 speed 在到达帧数上限前就先满足了 kAheadNs。
 */
constexpr int64_t kAheadNs        = 500'000'000LL;  // 预读 500ms timeline
constexpr size_t  kRingMaxFrames  = 24;             // 内存上限（纹理数）
// 保持一小段历史在播放头之后，以便在composition tick有小幅度后退时，仍然命中缓存的帧而不是冷样本。
constexpr int64_t kEvictMarginNs  = 120'000'000LL;  // 120ms

// 暂停态预解码暖机（ADR-0013 收敛的后续）。拖动松手时落点常是 cache-HIT：只返回那一帧、
// 周围是稀疏的拖动落点，解码器没有为连续前向播放就位。若直接 play，advance_next 的 lookup_after
// 会沿稀疏缓存跳到很远的已缓存帧才真正解码，表现为 seek→play 顿/转场闪。暖机在“暂停且空闲”时
// 对播放头做一次 force_decode（= MISS 路径：解出 keyframe..T + 16 帧 lookahead、demux 停在其后），
// 让随后的 play 直接合成预解帧、连续续流——正是 MISS 落点本就有的丝滑路径，只是提前到空闲里做。
// forward_ready()（pump）合并 source 的 forward-primed 与 ring 跨度，按
// core::forward_resume_ready 判定是否已就位（MISS 落点、播放中暂停含预读超前都算就位
// → 跳过暖机，不重复解码、不丢已缓冲帧）。
constexpr int64_t kWarmTolNs      = 100'000'000LL;  // 100ms：游标贴近播放头即视为已就位
constexpr int     kWarmDebounceMs = 120;            // 松手静默窗：抖动期内不暖机，且不挡新 seek
// do_seek 后判定「前方帧是否与新落点连续」的最大间隔:相邻帧间隔 ~1 个 frame_dur，
// 旧 run 遗留帧与落点通常相隔数秒。取 250ms 足以区分二者、又不会因抖动/丢帧误切合法
// 连续 run（极端慢放下可能偏保守多暖机一次，仍正确）。对标 source 层 kContiguousGap*。
constexpr int64_t kResumeContiguousGapNs = 250'000'000LL;

// 预读门控/驱逐/选帧的纯策略（core/decode_ahead_ring，host 可测）。
constexpr DecodeAheadPolicy kRingPolicy{kAheadNs, kRingMaxFrames, kEvictMarginNs};
}  // namespace

struct VideoTrackPump::Impl {
    Impl(std::unique_ptr<VideoTrack> t, std::string n)
        : track(std::move(t)), name(std::move(n)) {}

    std::unique_ptr<VideoTrack> track;
    std::string            name;
    std::thread            thread;

    // 帧准备好回调。
    std::function<void()> frame_ready_cb;

    // --- command state (guarded by cmd_mu) ---------------------------------
    std::mutex              cmd_mu;
    std::condition_variable cmd_cv;
    std::condition_variable ready_cv;   // signalled when a seek preview lands
    bool      stop_         = false;
    bool      playing_      = false;
    bool      seek_pending_ = false;
    ClockTime seek_target_{0};
    uint64_t  seek_seq_     = 0;   // bumped on each seek()
    uint64_t  ready_seq_    = 0;   // last seek whose preview frame is in the ring

    // --- synchronous forward advance (paused frame-stepping, project grid) --
    // advance_to() posts a command here and blocks on adv_cv_ until the pump
    // thread runs do_advance(): decode forward via advance_next until the ring
    // covers the requested grid time (a frame with pts >= target), or EOS. The
    // consumer then hold-last samples the ring at the grid time, exactly like
    // playback. Backward stepping reuses seek() (a get_frame_at cache hit).
    bool                    adv_pending_ = false;
    ClockTime               adv_target_{0};
    bool                    adv_done_    = false;
    bool                    adv_ok_      = false;
    std::condition_variable adv_cv_;
    // Floor pts (ring frame <= target) the previous forward advance landed on.
    // If a forward advance fails to move it (a gappy cache made advance_next
    // skip past the intermediate frames, so every grid tick maps to the same
    // stale floor), do_advance forces an exact decode to break the freeze.
    int64_t                 last_adv_floor_ns = INT64_MIN;

    // --- paused pre-warm (see kWarmTolNs) ----------------------------------
    // Playhead the idle warm has already ensured the decoder is primed at
    // (INT64_MIN = none). Reset on every do_seek (a new reposition unprimes the
    // forward run). Guarded by cmd_mu.
    int64_t                 warm_done_ns_ = INT64_MIN;
    // Set by play(); consumed on the first decode tick to run a resume warm if
    // the user pressed play before the idle warm fired. Guarded by cmd_mu.
    bool                    resume_check_pending_ = false;

    // --- synchronous in-place reconcile (Timeline Reconcile, ADR-0002 B) ----
    // reconcile() posts the desired clip set + landing time here and blocks on
    // recon_cv_ until the pump thread runs do_reconcile(): re-parameterise the
    // VideoTrack in place (no decoder reopen), clear + repose the ring at the
    // landing time. recon_rc_ carries VideoTrack::reconcile's result back so a
    // precondition violation degrades to a full rebuild. Guarded by cmd_mu.
    bool                    recon_pending_ = false;
    std::vector<TrackClip>  recon_clips_;
    ClockTime               recon_landing_{0};
    bool                    recon_done_    = false;
    bool                    recon_ok_      = false;
    std::string             recon_err_;
    std::condition_variable recon_cv_;

    // --- synchronous pre-warm (prewarm(), called from Editor::play()) -------
    // prewarm() posts a command here and blocks on warm_cmd_cv_ until the pump
    // thread primes the decoder for forward play at warm_cmd_target_ (or no-ops
    // if already primed). Mirrors the advance_to() handshake. Guarded by cmd_mu.
    bool                    warm_cmd_pending_ = false;
    ClockTime               warm_cmd_target_{0};
    bool                    warm_cmd_done_    = false;
    std::condition_variable warm_cmd_cv_;

    // open() handshake
    bool      open_done_ = false;
    bool      open_ok_   = false;
    std::condition_variable open_cv;

    // --- ring (guarded by ring_mu) -----------------------------------------
    std::mutex             ring_mu;
    std::deque<CachedFrame> ring;   // timeline-stamped, ascending pts

    std::atomic<int64_t> playhead_ns{0};
    std::atomic<bool>    eos{false};
    ClockTime            duration{kClockTimeNone};

    // Snapshot the ring's size and pts span under ring_mu (caller must NOT hold
    // ring_mu). Drives the decode gate: `size` vs the memory ceiling and `max_ns`
    // vs the timeline-depth target. min/max are INT64_MIN if the ring holds no
    // valid-pts frame.
    void ring_stats(size_t& size, int64_t& min_ns, int64_t& max_ns) {
        std::lock_guard<std::mutex> lk(ring_mu);
        size = ring.size();
        min_ns = INT64_MIN;
        max_ns = INT64_MIN;
        for (const auto& e : ring) {
            if (!e.pts.is_valid()) continue;
            const int64_t p = e.pts.nanoseconds();
            if (min_ns == INT64_MIN || p < min_ns) min_ns = p;
            if (p > max_ns) max_ns = p;
        }
    }

    // Span [min,max] of valid-pts frames resident in the ring (INT64_MIN if none).
    void ring_span(int64_t& min_ns, int64_t& max_ns) {
        std::lock_guard<std::mutex> lk(ring_mu);
        min_ns = INT64_MIN;
        max_ns = INT64_MIN;
        for (const auto& e : ring) {
            if (!e.pts.is_valid()) continue;
            const int64_t p = e.pts.nanoseconds();
            if (min_ns == INT64_MIN || p < min_ns) min_ns = p;
            if (p > max_ns) max_ns = p;
        }
    }

    // Can play resume contiguous forward at `t` without a flush + re-seek? The
    // source reports whether its demux is parked forward-primed; the pump owns the
    // decoded ring, so it decides coverage. A paused-overshoot landing (frontier
    // carried past the pause point by preread, but the point still buffered in the
    // ring) is ready here — where a frontier-only check wrongly forced a warm.
    bool forward_ready(ClockTime t) {
        size_t  n;
        int64_t mn, mx;
        ring_stats(n, mn, mx);
        const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
        const bool covers_resume =
            track->forward_resume_ready_at(t, mn, mx, kWarmTolNs);
        const bool reached_eos = eos.load(std::memory_order_relaxed);
        const bool covers_ahead =
            reached_eos ||
            (mx != INT64_MIN && mx >= tn + kAheadNs - kWarmTolNs);
        const bool ready = covers_resume && covers_ahead;
        (void)n;
        return ready;
    }

    // 解码是否需要。预读量按 timeline 时长（kAheadNs）衡量，ring 帧数仅作内存上限
    // （kRingMaxFrames）——见文件头常量注释。
    bool decode_wanted() {
        const bool e = eos.load(std::memory_order_relaxed);
        const int64_t ph = playhead_ns.load(std::memory_order_relaxed);
        size_t size; int64_t mn, mx;
        ring_stats(size, mn, mx);
        return ring_decode_wanted(e, ph, size, mx, kRingPolicy);
    }

    // 移除过时的帧，但始终保留当前覆盖播放头的帧（最新的pts <= ph的帧）以及它之后的所有帧。ring_mu由调用者持有。
    // 纯粹是播放头的函数：push_frame（解码推进时）与 set_playhead（播放头推进时）
    // 都会调用它，二者任一推进都能回收落后帧——这正是 ring-full 自锁的解药。
    void evict_locked() {
        const int64_t ph = playhead_ns.load(std::memory_order_relaxed);
        std::vector<int64_t> pts;
        pts.reserve(ring.size());
        for (const auto& e : ring)
            pts.push_back(e.pts.is_valid() ? e.pts.nanoseconds() : INT64_MIN);
        size_t drop = ring_evict_count(pts.data(), pts.size(), ph, kRingPolicy);
        while (drop-- > 0) ring.pop_front();
    }

    void push_frame(const CachedFrame& f) {
        {
            std::lock_guard<std::mutex> lk(ring_mu);
            ring.push_back(f);
            evict_locked();
        }
        // 唤醒时间线工作线程，以便一个暂停的 seek 图片可以从代理收敛到精确帧。
        if (frame_ready_cb) frame_ready_cb();
    }

    // 落点后清理 ring 里前方的「非连续」残留帧。
    //
    // evict_locked() 只回收播放头后方的帧，因此往回 reposition（如播到 10.8s 后
    // 拖回 2.7s）会让 ring 里残留旧 run 的远端前向帧。这些帧把 ring_max 抬到旧位置，
    // decode_wanted()/forward_ready() 便误判「已就位」，play() 跳过 prewarm 和前向
    // 解码，pump 空转，Compositor 只能供稀疏代理，直到播放头爬回旧帧——即「先卡顿
    // 到旧位置、再恢复正常」的症状。
    //
    // 但不能无脑丢弃前方所有帧：若这次是往前小跳、落点正好落在已缓存的连续 run 里
    // （如从 2.1s 播到 2.6s 又拖到 2.2s），那段连续帧是合法预读，丢了要白白重暖。
    // 所以按连续性丢弃：ring 排序后保留历史/committed（pts <= t）帧，再从落点起沿
    // 连续 run（相邻间隔 <= kResumeContiguousGapNs）逐帧保留，遇到第一个空档即停，
    // 空档之后（旧 run 遗留、相隔数秒）全部丢弃。
    // 这样合法连续 run 得以保留（省去重暖），而真正的 stale run 被清走，
    // forward_ready() 只在真有连续预读时才为真。
    void drop_discontiguous_ahead(ClockTime t) {
        const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
        std::lock_guard<std::mutex> lk(ring_mu);
        if (ring.size() <= 1) return;
        auto pts_of = [](const CachedFrame& e) {
            return e.pts.is_valid() ? e.pts.nanoseconds() : INT64_MIN;
        };
        // push_frame appended the committed frame to the back, so the ring may no
        // longer be ascending; sort so the pure ring_reposition_keep sees the
        // front-prefix it expects (INT64_MIN sorts first, then ascending pts).
        std::sort(ring.begin(), ring.end(),
                  [&](const CachedFrame& a, const CachedFrame& b) {
                      return pts_of(a) < pts_of(b);
                  });
        std::vector<int64_t> pts;
        pts.reserve(ring.size());
        for (const auto& e : ring) pts.push_back(pts_of(e));
        const std::size_t keep = ring_reposition_keep(
            pts.data(), pts.size(), tn, kResumeContiguousGapNs);
        ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(keep), ring.end());
    }

    void do_decode_one() {
        CachedFrame f;
        bool        src_eos = false;
        auto rc = track->advance_next(f, src_eos);
        if (!rc) {
            AVF_WARN(TAG, "[%s] advance_next failed: %s", name.c_str(),
                     rc.error().message().c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return;
        }
        if (src_eos) {
            eos.store(true, std::memory_order_relaxed);
            AVF_INFO(TAG, "[%s] decode latched EOS", name.c_str());
            return;
        }
        push_frame(f);
    }

    void do_seek(ClockTime t, uint64_t seq) {
        // Decode-first, swap-when-ready (same discipline as do_warm): do NOT clear
        // the ring up front. An empty ring makes sample() return got=0 for the
        // tick(s) between this seek and get_frame_at landing on the worker thread;
        // the Compositor then falls back to a low-res Scrub-Cache proxy. That is
        // the visible "scrub goes soft then snaps sharp on stop", and at a
        // transition boundary the one-side-proxy vs full-res frozen snapshot
        // mismatch reads as an occasional flash. Keeping the previously committed
        // full-res frame resident lets sample() return the nearest sharp frame in
        // that window instead; set_playhead()'s eviction already retires frames
        // that fell behind the moved playhead (so the ring never accumulates), and
        // push_frame() below swaps the exact frame in once it lands. A genuinely
        // stale held frame (fast drag outrunning decode, >tolerance from t) still
        // fails preview_is_exact() and routes to the proxy, so fast scrub stays
        // finger-tracked rather than showing old content (ADR-0013).
        //
        // A seek repositions the cursor: the next forward advance starts fresh,
        // so forget the previous step's floor (else it could false-trigger the
        // freeze guard on the first advance after a backward step / scrub).
        last_adv_floor_ns = INT64_MIN;
        eos.store(false, std::memory_order_relaxed);

        // Run the (blocking) decode to completion before checking liveness:
        // this is the "non-preemptive" half of latest-wins. Interrupting the
        // codec mid-flush stalls subsequent decodes far worse than just
        // running this one out and discarding the result.
        CachedFrame f;
        bool got = false;
        // 过期即弃: abandon this decode as soon as a newer seek is queued. The
        // result would be discarded by the latest-wins publish check below anyway,
        // so stopping early frees the decoder to serve the freshest finger
        // position — this is what keeps a fast scrub on cheap proxies instead of
        // grinding through a backlog of stale full-res decodes.
        auto superseded = [this, seq] {
            std::lock_guard<std::mutex> lk(cmd_mu);
            return stop_ || seek_seq_ != seq;
        };
        if (auto rc = track->get_frame_at(t, f, /*force_decode=*/false, superseded);
            rc) {
            got = true;
        } else if (!superseded()) {
            // A genuine failure — an intentional 过期即弃 abort returns an error too,
            // but that is expected (a newer seek is already queued), so don't warn.
            AVF_WARN(TAG, "[%s] seek get_frame_at %lldms failed: %s", name.c_str(),
                     (long long)(t.is_valid() ? t.nanoseconds() / 1'000'000 : -1),
                     rc.error().message().c_str());
        }

        // Latest-wins: drop the frame if a newer seek superseded us during
        // the decode — pushing it would briefly flash an out-of-order picture
        // before the newer seek's frame lands. Older waiters in wait_ready()
        // are released implicitly when the newer seek's do_seek() bumps
        // ready_seq_ past their target seq.
        bool publish = false;
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            if (seq == seek_seq_) {
                publish    = got;
                ready_seq_ = seq;  // mark THIS seq complete (stale or not)
            }
        }
        if (publish) {
            push_frame(f);   // fires frame_ready_cb on success
            drop_discontiguous_ahead(t);
        }
        ready_cv.notify_all();
    }

    // Pre-warm the active source for a contiguous play resume at `t`: a
    // force_decode get_frame_at takes the MISS path (discards the sparse scrub
    // cache, decodes keyframe..t, and parks the demux at the decoded frontier),
    // then advance_next fills the forward ring on the same streaming path used
    // during playback.
    // Decode FIRST, then swap the ring in one shot, so the already-presented
    // settle frame is never replaced by an empty ring mid-decode. The warmed
    // frame is the same floor frame the settle already showed, so the recompose
    // is visually a no-op. Runs on the worker thread while paused + idle.
    void do_warm(ClockTime t,
        const std::function<bool()>& should_abort = {}) {
    eos.store(false, std::memory_order_relaxed);
        last_adv_floor_ns = INT64_MIN;
        const int64_t ph = t.is_valid() ? t.nanoseconds() : 0;
        std::deque<CachedFrame> warmed;

        CachedFrame f;
        if (auto rc = track->get_frame_at(t, f, /*force_decode=*/true,
            should_abort); !rc) {
            if (should_abort && should_abort()) return;
        AVF_WARN(TAG, "[%s] warm get_frame_at %lldms failed: %s", name.c_str(),
                     (long long)(ph / 1'000'000),
                     rc.error().message().c_str());
            return;
        }
        warmed.push_back(f);

        bool warm_eos = false;
        int  decoded_ahead = 0;
        auto warmed_max = [&]() {
            int64_t mx = INT64_MIN;
            for (const auto& e : warmed) {
                if (!e.pts.is_valid()) continue;
                const int64_t p = e.pts.nanoseconds();
                if (p > mx) mx = p;
            }
            return mx;
        };
        while (ring_decode_wanted(warm_eos, ph, warmed.size(), warmed_max(),
                                  kRingPolicy)) {
            if (should_abort && should_abort()) break;
            CachedFrame next;
            bool        src_eos = false;
            auto rc = track->advance_next(next, src_eos);
            if (!rc) {
                AVF_WARN(TAG, "[%s] warm advance_next failed: %s", name.c_str(),
                         rc.error().message().c_str());
                break;
            }
            if (src_eos) {
                warm_eos = true;
                break;
            }
            warmed.push_back(next);
            ++decoded_ahead;
        }
        {
            std::lock_guard<std::mutex> lk(ring_mu);
            ring.clear();
            ring = std::move(warmed);
            evict_locked();
        }
        eos.store(warm_eos, std::memory_order_relaxed);
        if (frame_ready_cb) frame_ready_cb();
        size_t size; int64_t mn, mx;
        ring_stats(size, mn, mx);
        AVF_INFO(TAG,
                 "[%s] warm: primed decoder at playhead=%lldms frames=%zu "
                 "decoded_ahead=%d span=[%lldms,%lldms] eos=%d",
                 name.c_str(), (long long)(ph / 1'000'000), size, decoded_ahead,
                 mn == INT64_MIN ? -1 : (long long)(mn / 1'000'000),
                 mx == INT64_MIN ? -1 : (long long)(mx / 1'000'000),
                 warm_eos ? 1 : 0);
    }

    // In-place reconcile on the pump thread (ADR-0002 Option B). Re-parameterise
    // the VideoTrack without reopening decoders, then flush + repose the ring at
    // `landing` so the consumer's next sample shows the correct frame. The
    // VideoTrack keeps its active source across this, so the landing get_frame_at
    // is a cache hit (no cold reopen) when the playhead stays in the same clip.
    void do_reconcile(std::vector<TrackClip> clips, ClockTime landing) {
        std::string err;
        bool        ok_ = true;
        if (auto rc = track->reconcile(std::move(clips)); !rc) {
            ok_ = false;
            err = rc.error().message();
            AVF_WARN(TAG, "[%s] reconcile failed: %s", name.c_str(), err.c_str());
        } else {
            // Drop the pre-reconcile ring (its frames were stamped through the
            // old trim) and reposition. A reposition starts the forward run
            // fresh, mirroring do_seek's bookkeeping.
            {
                std::lock_guard<std::mutex> lk(ring_mu);
                ring.clear();
            }
            last_adv_floor_ns = INT64_MIN;
            eos.store(false, std::memory_order_relaxed);
            duration = track->duration();

            CachedFrame f;
            if (auto rc2 = track->get_frame_at(landing, f); rc2) {
                push_frame(f);   // publish the landing frame (fires frame_ready_cb)
            } else {
                AVF_WARN(TAG, "[%s] reconcile landing get_frame_at %lldms failed: %s",
                         name.c_str(),
                         (long long)(landing.is_valid()
                                         ? landing.nanoseconds() / 1'000'000 : -1),
                         rc2.error().message().c_str());
            }
        }
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            recon_ok_   = ok_;
            recon_err_  = std::move(err);
            recon_done_ = true;
        }
        recon_cv_.notify_all();
    }

    // Synchronous forward advance to a grid time: decode forward sequentially
    // (advance_next — the cheap presentation-order successor, continues the
    // decode without a keyframe re-seek) until the ring holds a frame at/after
    // `grid_t`, or the track ends. The ring is NOT cleared — earlier frames are
    // trimmed by eviction, and the floor frame (<= grid_t) stays resident so a
    // hold-last sample at grid_t lands on it. Usually decodes 1 frame per step.
    void do_advance(ClockTime grid_t) {
        const int64_t target = grid_t.is_valid() ? grid_t.nanoseconds() : 0;
        bool          ok_    = true;
        auto covered = [&]() -> bool {
            std::lock_guard<std::mutex> lk(ring_mu);
            for (const auto& e : ring) {
                if (e.pts.is_valid() && e.pts.nanoseconds() >= target) return true;
            }
            return false;
        };
        const bool covered_on_entry = covered();
        int        decoded          = 0;
        int        budget = 480;   // safety cap on frames decoded in one step
        while (!covered() && budget-- > 0) {
            CachedFrame f;
            bool        src_eos = false;
            auto rc = track->advance_next(f, src_eos);
            if (!rc) {
                AVF_WARN(TAG, "[%s] advance_to(%lldms) advance_next failed: %s",
                         name.c_str(), (long long)(target / 1'000'000),
                         rc.error().message().c_str());
                ok_ = false;
                break;
            }
            if (src_eos) {
                // Ran off the end before reaching grid_t: latch EOS and let the
                // ring's last frame hold. Not an error.
                eos.store(true, std::memory_order_relaxed);
                break;
            }
            push_frame(f);   // evicts stale frames + fires frame_ready_cb
            ++decoded;
        }

        auto ring_floor = [&]() -> int64_t {
            std::lock_guard<std::mutex> lk(ring_mu);
            int64_t fl = INT64_MIN;
            for (const auto& e : ring) {
                if (!e.pts.is_valid()) continue;
                const int64_t p = e.pts.nanoseconds();
                if (p <= target && p > fl) fl = p;
            }
            return fl;
        };
        int64_t floor_ns = ring_floor();

        // Freeze guard: a forward advance that did NOT move the floor frame
        // (advance_next skipped across a cache hole, so the ring's only frame
        // <= target is the same stale one as last tick) — or has no frame at/
        // below target at all — forces an exact decode at the grid time so the
        // step always advances. Costs one keyframe seek to refill the cache
        // contiguously; subsequent steps go back to cheap sequential decode.
        // Skipped at EOS (the floor legitimately stops moving past the end).
        const bool stuck = !eos.load(std::memory_order_relaxed) &&
                           (floor_ns == INT64_MIN || floor_ns == last_adv_floor_ns);
        bool forced = false;
        if (stuck) {
            CachedFrame f;
            if (auto rc = track->get_frame_at(grid_t, f, /*force_decode=*/true);
                rc && f.texture != 0) {
                std::lock_guard<std::mutex> lk(ring_mu);
                ring.clear();
                ring.push_back(f);
                forced = true;
            } else if (!rc) {
                AVF_WARN(TAG, "[%s] advance_to(%lldms) forced get_frame_at failed: %s",
                         name.c_str(), (long long)(target / 1'000'000),
                         rc.error().message().c_str());
            }
            floor_ns = ring_floor();
        }
        last_adv_floor_ns = floor_ns;

        // --- step diagnostic (transient): floor should advance every tick. ----
        {
            std::lock_guard<std::mutex> lk(ring_mu);
            int64_t max_ns = INT64_MIN, min_ns = INT64_MAX;
            for (const auto& e : ring) {
                if (!e.pts.is_valid()) continue;
                const int64_t p = e.pts.nanoseconds();
                if (p > max_ns) max_ns = p;
                if (p < min_ns) min_ns = p;
            }
            AVF_INFO(TAG,
                     "[%s] advance_to(%lldms): covered_entry=%d decoded=%d "
                     "forced=%d ring=%zu floor=%lldms min=%lldms max=%lldms eos=%d",
                     name.c_str(), (long long)(target / 1'000'000),
                     covered_on_entry ? 1 : 0, decoded, forced ? 1 : 0, ring.size(),
                     floor_ns == INT64_MIN ? -1 : (long long)(floor_ns / 1'000'000),
                     min_ns == INT64_MAX ? -1 : (long long)(min_ns / 1'000'000),
                     max_ns == INT64_MIN ? -1 : (long long)(max_ns / 1'000'000),
                     eos.load(std::memory_order_relaxed) ? 1 : 0);
        }
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            adv_ok_   = ok_;
            adv_done_ = true;
        }
        adv_cv_.notify_all();
    }

    void loop() {
        auto rc = track->open();
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            open_ok_   = static_cast<bool>(rc);
            open_done_ = true;
        }
        open_cv.notify_all();
        if (!rc) {
            AVF_ERROR(TAG, "[%s] VideoTrack open failed: %s", name.c_str(),
                      rc.error().message().c_str());
            return;
        }
        duration = track->duration();

        for (;;) {
            bool      do_seek_now    = false;
            bool      do_adv_now     = false;
            bool      do_decode_now  = false;
            bool      do_warm_now    = false;
            bool      do_warm_cmd_now = false;
            bool      do_recon_now   = false;
            bool      resume_check   = false;
            ClockTime seek_t{0};
            ClockTime adv_t{0};
            ClockTime warm_t{0};
            ClockTime warm_cmd_t{0};
            ClockTime recon_landing{0};
            std::vector<TrackClip> recon_clips;
            uint64_t  seek_s = 0;
            {
                std::unique_lock<std::mutex> lk(cmd_mu);
                auto cmd_ready = [this] {
                    return stop_ || recon_pending_ || seek_pending_ ||
                           adv_pending_ || warm_cmd_pending_ ||
                           (playing_ && decode_wanted());
                };
                const int64_t ph = playhead_ns.load(std::memory_order_relaxed);
                // While paused + idle, if the playhead hasn't been warmed yet,
                // sleep only for a debounce window so a settled scrub gets
                // pre-decoded; a real command wakes us early.
                const bool warm_armed = !playing_ && warm_done_ns_ != ph;
                if (!cmd_ready()) {
                    if (warm_armed) {
                        cmd_cv.wait_for(lk, std::chrono::milliseconds(kWarmDebounceMs),
                                        cmd_ready);
                    } else {
                        cmd_cv.wait(lk, cmd_ready);
                    }
                }
                if (stop_) break;
                // An in-place reconcile is a structural change applied paused
                // with the consumer quiesced — it takes precedence over every
                // other command so it never races a queued seek/advance/warm.
                if (recon_pending_) {
                    do_recon_now  = true;
                    recon_clips   = std::move(recon_clips_);
                    recon_landing = recon_landing_;
                    recon_pending_ = false;
                    recon_clips_.clear();
                    seek_pending_ = false;          // landing supersedes any seek
                    warm_done_ns_ = INT64_MIN;      // a reparam unprimes the run
                } else if (seek_pending_) {
                // Seek (random reposition) takes precedence over a queued
                // forward advance, which takes precedence over an idle warm.
                    do_seek_now   = true;
                    seek_t        = seek_target_;
                    seek_s        = seek_seq_;
                    seek_pending_ = false;
                    warm_done_ns_ = INT64_MIN;   // a reposition unprimes the run
                } else if (warm_cmd_pending_) {
                    do_warm_cmd_now   = true;
                    warm_cmd_t        = warm_cmd_target_;
                    warm_cmd_pending_ = false;
                } else if (adv_pending_) {
                    do_adv_now   = true;
                    adv_t        = adv_target_;
                    adv_pending_ = false;
                } else if (playing_ && decode_wanted()) {
                    do_decode_now = true;
                    resume_check  = resume_check_pending_;
                    resume_check_pending_ = false;
                } else if (!playing_ && warm_done_ns_ != ph) {
                    do_warm_now = true;
                    warm_t      = ClockTime{ph};
                    warm_done_ns_ = ph;          // attempt once per playhead
                }
            }
            if (do_recon_now) {
                do_reconcile(std::move(recon_clips), recon_landing);
                continue;
            }
            if (do_seek_now) {
                do_seek(seek_t, seek_s);
                continue;
            }
            if (do_adv_now) {
                do_advance(adv_t);
                continue;
            }
            if (do_warm_cmd_now) {
                // Synchronous prewarm (Editor::play before the clock starts).
                // Prefer the command's own target: Editor::play now passes the
                // latest requested position (including a seek that the timeline
                // worker has not posted to this pump yet). The pump playhead can
                // still be at the OLD position in that window, which would warm
                // the wrong spot and waste a full keyframe decode.
                ClockTime warm_at = warm_cmd_t;
                if (!warm_at.is_valid()) {
                    warm_at = ClockTime{
                        playhead_ns.load(std::memory_order_relaxed)};
                }
                const bool ready = forward_ready(warm_at);
                if (!ready) {
                    do_warm(warm_at);
                    warm_done_ns_ = warm_at.is_valid() ? warm_at.nanoseconds()
                                                          : 0;
                }
                {
                    std::lock_guard<std::mutex> lk(cmd_mu);
                    warm_cmd_done_ = true;
                }
                warm_cmd_cv_.notify_all();
                continue;
            }
            if (do_warm_now) {
                // Skip the decode if the source is already primed at the playhead
                // (a MISS landing, or a pause taken mid-playback) — forward_ready_at
                // is a cheap worker-thread snapshot.
                if (!forward_ready(warm_t)) {
                    auto superseded = [this] {
                        std::lock_guard<std::mutex> lk(cmd_mu);
                        return stop_ || seek_pending_ || warm_cmd_pending_;
                    };
                    do_warm(warm_t, superseded);
                }
                continue;
            }
            if (do_decode_now) {
                // Resume safety net: the user pressed play before the idle warm
                // fired (settled < kWarmDebounceMs). Prime now so the first frame
                // streams from the playhead instead of walking the sparse cache.
                if (resume_check) {
                    const ClockTime ph{playhead_ns.load(std::memory_order_relaxed)};
                    if (!forward_ready(ph)) do_warm(ph);
                }
                do_decode_one();
                continue;
            }
            do_decode_one();
        }
        track->close();
    }
};

VideoTrackPump::VideoTrackPump(std::unique_ptr<VideoTrack> track, std::string name)
    : impl_(std::make_unique<Impl>(std::move(track), std::move(name))) {}

VideoTrackPump::~VideoTrackPump() { stop(); }

Result<void> VideoTrackPump::start() {
    if (impl_->thread.joinable()) return ok();  // already started
    impl_->thread = std::thread([impl = impl_.get()] { impl->loop(); });
    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->open_cv.wait(lk, [this] { return impl_->open_done_; });
    if (!impl_->open_ok_) {
        return fail(ErrorCode::IoFailed, "VideoTrackPump: VideoTrack open failed");
    }
    return ok();
}

void VideoTrackPump::stop() {
    if (!impl_->thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->stop_ = true;
    }
    impl_->cmd_cv.notify_all();
    impl_->ready_cv.notify_all();
    impl_->adv_cv_.notify_all();
    impl_->warm_cmd_cv_.notify_all();
    impl_->recon_cv_.notify_all();
    impl_->thread.join();
}

Result<void> VideoTrackPump::reconcile(std::vector<TrackClip> clips,
                                       ClockTime landing) {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->recon_pending_ = true;
        impl_->recon_clips_   = std::move(clips);
        impl_->recon_landing_ = landing;
        impl_->recon_done_    = false;
    }
    impl_->cmd_cv.notify_all();

    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->recon_cv_.wait(lk, [this] {
        return impl_->stop_ || impl_->recon_done_;
    });
    if (impl_->stop_) {
        return fail(ErrorCode::Cancelled, "VideoTrackPump: stopped during reconcile");
    }
    return impl_->recon_ok_
               ? ok()
               : fail(ErrorCode::InvalidState,
                      impl_->recon_err_.empty() ? "VideoTrackPump: reconcile failed"
                                                : impl_->recon_err_);
}

void VideoTrackPump::play() {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->playing_ = true;
        // The idle warm normally primes the decoder during the paused settle;
        // arm a resume check in case play arrives before it fired (see the
        // worker loop's resume_check branch).
        impl_->resume_check_pending_ = true;
    }
    AVF_INFO(TAG, "[%s] pump play()", impl_->name.c_str());
    impl_->cmd_cv.notify_all();
}

void VideoTrackPump::pause() {
    std::lock_guard<std::mutex> lk(impl_->cmd_mu);
    impl_->playing_ = false;
    AVF_INFO(TAG, "[%s] pump pause()", impl_->name.c_str());
}

void VideoTrackPump::seek(ClockTime timeline_t) {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->seek_pending_ = true;
        impl_->seek_target_  = timeline_t;
        ++impl_->seek_seq_;
        impl_->playhead_ns.store(
            timeline_t.is_valid() ? timeline_t.nanoseconds() : 0,
            std::memory_order_relaxed);
    }
    impl_->cmd_cv.notify_all();
}

bool VideoTrackPump::wait_ready(int timeout_ms) {
    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    const uint64_t want = impl_->seek_seq_;
    return impl_->ready_cv.wait_for(
        lk, std::chrono::milliseconds(timeout_ms),
        [this, want] { return impl_->stop_ || impl_->ready_seq_ >= want; }) &&
           !impl_->stop_;
}

Result<void> VideoTrackPump::advance_to(ClockTime grid_t) {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->adv_pending_ = true;
        impl_->adv_target_  = grid_t;
        impl_->adv_done_    = false;
    }
    impl_->cmd_cv.notify_all();

    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->adv_cv_.wait(lk, [this] {
        return impl_->stop_ || impl_->adv_done_;
    });
    if (impl_->stop_) {
        return fail(ErrorCode::Cancelled, "VideoTrackPump: stopped during advance");
    }
    return impl_->adv_ok_
               ? ok()
               : fail(ErrorCode::Internal, "VideoTrackPump: advance decode failed");
}

void VideoTrackPump::prewarm(ClockTime t) {
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->warm_cmd_pending_ = true;
        impl_->warm_cmd_target_  = t;
        impl_->warm_cmd_done_    = false;
    }
    impl_->cmd_cv.notify_all();

    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->warm_cmd_cv_.wait(lk, [this] {
        return impl_->stop_ || impl_->warm_cmd_done_;
    });
}

void VideoTrackPump::set_playhead(ClockTime t) noexcept {
    {
        // Store under cmd_mu so the pump's wait predicate (also under cmd_mu)
        // can't miss the wakeup when the moved playhead re-opens the
        // decode-ahead window.
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->playhead_ns.store(t.is_valid() ? t.nanoseconds() : 0,
                                 std::memory_order_relaxed);

        // Eviction tracks the playhead, not decode. A moved playhead retires the
        // frames that fell behind it, freeing ring slots right here. Without this
        // the ring would only drain inside push_frame — and at speed>1 the
        // timeline-stamped frames pack denser, so the ring hits kRingMaxFrames
        // *before* the kAheadNs depth target. The ring-full gate then stops
        // decode, no push fires, nothing evicts, and the pump self-locks (video
        // freezes while audio keeps playing). Draining on the playhead keeps the
        // ahead-depth the sole steady-state gate at any speed. Lock order matches
        // the pump's wait predicate (cmd_mu → ring_mu), so no deadlock.
        std::lock_guard<std::mutex> rlk(impl_->ring_mu);
        impl_->evict_locked();
    }
    impl_->cmd_cv.notify_all();
}

bool VideoTrackPump::sample(ClockTime t, CachedFrame& out, bool* bracketed) {
    const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
    std::lock_guard<std::mutex> lk(impl_->ring_mu);
    if (bracketed) *bracketed = false;
    if (impl_->ring.empty()) return false;
    // hold-last pick + bracketed exactness flag live in core/decode_ahead_ring
    // (speed-agnostic; see ring_pick). The ring is deque<CachedFrame>, so snapshot
    // the timestamps and let the pure policy choose the slot.
    std::vector<int64_t> pts;
    pts.reserve(impl_->ring.size());
    for (const auto& e : impl_->ring)
        pts.push_back(e.pts.is_valid() ? e.pts.nanoseconds() : INT64_MIN);
    const RingPick pick = ring_pick(pts.data(), pts.size(), tn);
    if (bracketed) *bracketed = pick.bracketed;
    out = impl_->ring[pick.index];
    return true;
}

bool VideoTrackPump::scrub_sample(ClockTime t, bool prefer_after,
                                  CachedFrame& out) const {
    return impl_->track ? impl_->track->scrub_sample(t, prefer_after, out) : false;
}

bool VideoTrackPump::filmstrip_sample(ClockTime t, CachedFrame& out,
                                      int64_t* clip_start_ns,
                                      int64_t* clip_end_ns) const {
    return impl_->track
               ? impl_->track->filmstrip_sample(t, out, clip_start_ns, clip_end_ns)
               : false;
}

void VideoTrackPump::set_frame_ready_callback(std::function<void()> cb) {
    impl_->frame_ready_cb = std::move(cb);
}

std::size_t VideoTrackPump::scrub_proxy_count() const {
    return impl_->track ? impl_->track->scrub_proxy_count() : 0;
}

void VideoTrackPump::set_scrub_center(ClockTime timeline_time) {
    if (impl_->track) impl_->track->set_scrub_center(timeline_time);
}

void VideoTrackPump::set_scrub_geometry(int64_t dense_span_ns,
                                        int64_t dense_interval_ns,
                                        int64_t coarse_interval_ns) {
    if (impl_->track)
        impl_->track->set_scrub_geometry(dense_span_ns, dense_interval_ns,
                                         coarse_interval_ns);
}

void VideoTrackPump::set_scrub_byte_budget(std::size_t bytes) {
    if (impl_->track) impl_->track->set_scrub_byte_budget(bytes);
}

void VideoTrackPump::set_scrub_fill_active(bool active) {
    if (impl_->track) impl_->track->set_scrub_fill_active(active);
}

void VideoTrackPump::set_filmstrip_fill_active(bool active) {
    if (impl_->track) impl_->track->set_filmstrip_fill_active(active);
}

void VideoTrackPump::set_coarse_fill_paused(bool paused) {
    if (impl_->track) impl_->track->set_coarse_fill_paused(paused);
}

void VideoTrackPump::set_filmstrip_view(ClockTime lo, ClockTime hi,
                                        int64_t rung_interval_ns) {
    if (impl_->track) impl_->track->set_filmstrip_view(lo, hi, rung_interval_ns);
}

void VideoTrackPump::set_filmstrip_trim(const std::string& clip_id, bool active,
                                        ClockTime timeline_start,
                                        ClockTime source_in, ClockTime source_out,
                                        ClockTime still_duration, double speed) {
    if (impl_->track)
        impl_->track->set_filmstrip_trim(clip_id, active, timeline_start, source_in,
                                         source_out, still_duration, speed);
}

bool VideoTrackPump::open_ok() const noexcept { return impl_->open_ok_; }

ClockTime VideoTrackPump::duration() const noexcept {
    // The owned VideoTrack derives its duration synchronously from its placed
    // clip set, so it is correct the instant the pump is constructed — unlike
    // the `duration` cache, which the worker thread only writes after open()
    // (line ~548). A duration() query in the startup window (e.g. the reconcile
    // landing clamp, right after start_pumps) must not see a None here, or the
    // Compositor drops this track from its max and clamps the playhead onto a
    // shorter track's end (a text overlay). Prefer the track; fall back to the
    // cache only if the track was somehow released.
    if (impl_->track) return impl_->track->duration();
    return impl_->duration;
}

bool VideoTrackPump::reached_eos() const noexcept {
    return impl_->eos.load(std::memory_order_relaxed);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
