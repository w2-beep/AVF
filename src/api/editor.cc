#include "avf/api/editor.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "avf/core/element.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/message.h"
#include "avf/core/pipeline.h"
#include "avf/elements/queue.h"
#include "avf/system/bus.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)
#include "avf/platforms/android/android_audio_decoder.h"
#include "avf/platforms/android/android_audio_sink.h"
#include "avf/platforms/android/android_gl_video_sink.h"
#include "avf/platforms/android/android_video_decoder.h"
#include "avf/platforms/android/compositor.h"
#include "avf/platforms/android/track_source.h"
#include "avf/platforms/ffmpeg/ffmpeg_demux.h"
#endif

namespace avf {

namespace {
const char* const TAG = "avf::Editor";
}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct Editor::Impl {
    // Timeline state.
    std::vector<std::string>     tracks;
    std::vector<ClipDescriptor>  clips;

    // Preview state.
    void* preview_surface = nullptr;

    // Callbacks (mirrors Player).
    Editor::ErrorCallback              error_cb;
    Editor::EosCallback                eos_cb;
    Editor::FirstFrameRenderedCallback first_frame_cb;

    std::unique_ptr<Pipeline> pipeline;

#if defined(__ANDROID__) || defined(AVF_ANDROID)
    ffmpeg::FfmpegDemux*           demux  = nullptr;
    android::AndroidGLVideoSink*   vsink  = nullptr;
    android::AndroidAudioDecoder*  adec   = nullptr;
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

#if defined(__ANDROID__) || defined(AVF_ANDROID)
    // Root of the by-time video pull tree (ADR-0003). Single-track pass-through
    // over one TrackSource today (issue 0011); multi-clip / multi-track later.
    std::unique_ptr<android::Compositor> tl_comp;
    std::thread                           tl_thread;
    std::mutex                            tl_mu;
    std::condition_variable               tl_cv;
    std::condition_variable               tl_open_cv;
    bool                                  tl_active     = false;
    bool                                  tl_stop       = false;
    bool                                  tl_has_target = false;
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

    bool                                  tl_audio_dirty = false;

    // Count of frames decoded but skipped (not presented) because they fell too
    // far behind the audio master clock — the catch-up release valve.
    std::atomic<uint64_t>                 tl_frames_dropped{0};

    // Build the lean preview graph: standalone audio master-clock branch + the
    // GL sink brought to PAUSED for EGL/present only (no push video branch).
    Result<void> build_preview_graph(const ClipDescriptor& clip);
    void         timeline_loop();
    void         teardown_timeline();
    // Present a single seeked frame (get_frame_at -> present). Returns the pts
    // applied (or kClockTimeNone on failure). Runs on the timeline worker.
    void         present_seek(ClockTime target);
    // Present one exact neighbour frame (issue 0007): dir>0 step_forward,
    // dir<0 step_backward. Updates tl_last_applied on success; forward-past-EOS
    // holds the current frame (no present, no eos_cb). Runs on the worker.
    void         present_step(int dir);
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
    // Tear down a prepared timeline (worker owns the TrackSource + references
    // the sink; teardown_timeline joins the worker then drops the pipeline).
    if (impl_->prepared_tl || impl_->tl_active) impl_->teardown_timeline();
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
Result<void> Editor::add_track(const std::string& id) {
    impl_->tracks.push_back(id);
    return ok();
}

Result<void> Editor::remove_track(const std::string& id) {
    for (auto it = impl_->tracks.begin(); it != impl_->tracks.end(); ++it) {
        if (*it == id) { impl_->tracks.erase(it); return ok(); }
    }
    return fail(ErrorCode::NotFound, "track not found");
}

Result<void> Editor::add_clip(ClipDescriptor c) {
    // P1: single-clip preview only. We accept the descriptor unconditionally
    // (multiple may be added), but prepare() will use only the first.
    impl_->clips.push_back(std::move(c));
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

// ---------------------------------------------------------------------------
// Preview
// ---------------------------------------------------------------------------
#if defined(__ANDROID__) || defined(AVF_ANDROID)

namespace {
void replay_caps_to_peer(Pad* upstream_src_pad, Pad* downstream_sink_pad) {
    if (!upstream_src_pad || !downstream_sink_pad) return;
    auto caps = upstream_src_pad->current_caps();
    if (!caps) return;
    auto event_fn = downstream_sink_pad->event_fn();
    if (!event_fn) return;
    event_fn(downstream_sink_pad, Event::make_caps(caps));
}
}  // namespace

Result<void> Editor::set_preview_surface(void* native_surface) {
    if (impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState,
                    "set_preview_surface after prepare; call Stop/teardown first");
    }
    impl_->preview_surface = native_surface;
    AVF_INFO(TAG, "set_preview_surface: %p", native_surface);
    return ok();
}

// ---------------------------------------------------------------------------
// Timeline preview (ADR-0004): lean graph + timeline worker
// ---------------------------------------------------------------------------
Result<void> Editor::Impl::build_preview_graph(const ClipDescriptor& clip) {
    pipeline = std::make_unique<Pipeline>("editor-preview");

    auto demux_ptr = std::make_shared<ffmpeg::FfmpegDemux>("demux");
    demux_ptr->set_source_url(clip.source_uri);
    demux = demux_ptr.get();
    if (auto rc = pipeline->add(demux_ptr); !rc) return rc;
    if (demux_ptr->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::IoFailed, "demuxer failed to open " + clip.source_uri);
    }
    if (!demux_ptr->video_pad()) {
        return fail(ErrorCode::NotSupported, "clip has no video stream");
    }
    if (!preview_surface) {
        return fail(ErrorCode::InvalidArgument, "preview surface not set");
    }

    // ---- Video sink (EGL + present only; no push video branch) ----
    auto vsink_ptr = std::make_shared<android::AndroidGLVideoSink>("vsink");
    vsink_ptr->set_display_surface(
        static_cast<android::NativeWindowHandle>(preview_surface));
    vsink_ptr->set_effects(clip.effects);
    vsink = vsink_ptr.get();
    if (auto rc = pipeline->add(vsink_ptr); !rc) return rc;
    // Bring the sink to PAUSED so its render thread comes up and EGL is ready:
    // the timeline worker shares that context, and the parked render thread
    // services present_external_2d (its wait predicate includes scrub_pending_).
    // Push mode (default) — pull mode would try to pull a non-existent upstream.
    if (vsink_ptr->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "vsink -> PAUSED");
    }

    // ---- Audio branch (standalone push branch → master clock) ----
    if (auto* ap = demux_ptr->audio_pad()) {
        auto a_pre = std::make_shared<Queue>("q-a-pre");
        a_pre->set_max_size_buffers(32);
        a_pre->set_max_size_bytes(256u * 1024u);
        a_pre->set_max_size_time(ClockTime::from_milliseconds(500));

        auto adec_ptr  = std::make_shared<android::AndroidAudioDecoder>("adec");
        auto asink_ptr = std::make_shared<android::AndroidAudioSink>("asink");
        adec  = adec_ptr.get();
        asink = asink_ptr.get();

        if (auto rc = pipeline->add(a_pre);     !rc) return rc;
        if (auto rc = pipeline->add(adec_ptr);  !rc) return rc;
        if (auto rc = pipeline->add(asink_ptr); !rc) return rc;

        if (auto rc = Pad::link(ap, a_pre->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "demux:audio_0 -> q-a-pre:sink");
        }
        if (auto rc = Pad::link(a_pre->src_pad(), adec_ptr->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "q-a-pre:src -> adec:sink");
        }
        if (auto rc = Pad::link(adec_ptr->src_pad(), asink_ptr->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "adec:src -> asink:sink");
        }
        replay_caps_to_peer(ap, adec_ptr->sink_pad());
    }

    // Bring the audio branch up to PAUSED (vsink already PAUSED). Async PAUSED
    // with no data is expected and fine — we only need the clock, not flow.
    if (pipeline->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "pipeline -> PAUSED");
    }
    if (asink && asink->audio_clock()) {
        pipeline->set_clock(asink->audio_clock());
    }

    // Bus wiring: errors / EOS. The first-frame signal fires from the timeline
    // worker (first successful present), not from a push preroll AsyncDone.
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

    AVF_INFO(TAG, "build_preview_graph: lean graph at PAUSED (audio=%s)",
             asink ? "yes" : "no");
    return ok();
}

void Editor::Impl::timeline_loop() {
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

    /**
     * 这个 for(;;) 是时间线工作线程的事件循环:在锁内睡着等"停止/跳转/播放"三类事件,
     * 醒来后取状态快照立即解锁;停止就退出、有跳转就定格那一帧、
     * 在播放就顺序取帧并用音频主时钟节拍同步呈现——
     * 所有耗时操作都在锁外且可被随时打断,保证 UI 操作响应迅速、音视频同步、seek 与播放互不打架。
     */
    for (;;) {
        bool      do_seek = false;
        bool      playing = false;
        int       step_dir = 0;   // -1 / 0 / +1 — consume one frame per loop
        ClockTime target;
        {
            std::unique_lock<std::mutex> lk(tl_mu);
            tl_cv.wait(lk, [this] {
                return tl_stop || tl_has_target || tl_playing || tl_step_pending != 0;
            });
            if (tl_stop) break;
            if (tl_has_target) {
                target          = tl_target;   // 合并最新的目标时间
                tl_has_target   = false;
                do_seek         = true;
                tl_step_pending = 0;           // Q3: 绝对 seek 作废排队的相对 step
            } else if (tl_step_pending != 0) {
                // Q2: 带符号累加器，一次消费一帧，前进/后退自然抵消。
                step_dir         = (tl_step_pending > 0) ? +1 : -1;
                tl_step_pending -= step_dir;
            } else {
                playing = tl_playing;
            }
        }

        if (do_seek) {
            present_seek(target);
            std::lock_guard<std::mutex> lk(tl_mu);
            pace_wall_base_ns = -1;
            pace_pts_base_ns  = -1;
            continue;
        }

        if (step_dir != 0) {
            present_step(step_dir);
            continue;
        }

        if (!playing) continue;

        // 检查音频主时钟是否存在且是否已经准备好
        const bool audio_master = (asink && asink->audio_clock());
        if (audio_master && master_now_ns() < 0) {
            std::unique_lock<std::mutex> lk(tl_mu);
            tl_cv.wait_for(lk, std::chrono::milliseconds(10), [this] {
                return tl_stop || tl_has_target || !tl_playing;
            });
            continue;
        }

        // 时钟paced 前进，获取下一帧，并将其渲染到SurfaceTexture中
        android::CachedFrame f;
        bool reached_eos = false;
        auto rc = tl_comp->advance_next(f, reached_eos);
        if (!rc) {
            AVF_WARN(TAG, "timeline: advance_next failed: %s",
                     rc.error().message().c_str());
            continue;
        }
        if (reached_eos) {
            AVF_INFO(TAG, "timeline: playback reached EOS");
            { std::lock_guard<std::mutex> lk(tl_mu); tl_playing = false; }
            auto cb = eos_cb;
            if (cb) post_to_notify([cb]() { cb(); });
            continue;
        }

        // 等待帧的PTS，如果停止或中断，则返回false
        if (!pace_until(f.pts)) continue;

        // 如果帧的PTS落后于音频主时钟太远，则跳过呈现，并继续下一个帧
        constexpr int64_t kLateDropThresholdNs = 300'000'000LL;  // 300ms
        const int64_t now_ns  = master_now_ns();
        const int64_t late_ns = (now_ns >= 0 && f.pts.is_valid())
                                    ? now_ns - f.pts.nanoseconds()
                                    : 0;
        if (late_ns > kLateDropThresholdNs && tl_first_presented) {
            tl_last_applied = f.pts;  // playhead still advances past the drop
            const uint64_t d =
                tl_frames_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
            if (d == 1 || (d % 30) == 0) {
                AVF_WARN(TAG,
                         "timeline: dropped late frame pts=%lldms late=%lldms "
                         "(total dropped=%llu)",
                         (long long)(f.pts.nanoseconds() / 1'000'000),
                         (long long)(late_ns / 1'000'000),
                         (unsigned long long)d);
            }
            continue;
        }

        if (f.texture && vsink) {
            vsink->present_external_2d(f.texture, f.width, f.height);
            tl_last_applied = f.pts;
            if (!tl_first_presented) {
                tl_first_presented = true;
                auto cb = first_frame_cb;
                if (cb) post_to_notify([cb]() { cb(); });
                AVF_INFO(TAG, "timeline: first frame presented");
            }
        }
    }
    tl_comp->close();
}

void Editor::Impl::present_seek(ClockTime target) {
    AVF_INFO(TAG, "timeline worker: target=%lldms",
             static_cast<long long>(target.nanoseconds() / 1'000'000));
    android::CachedFrame f;
    auto rc = tl_comp->get_frame_at(target, f);
    if (!rc) {
        AVF_WARN(TAG, "timeline: get_frame_at(%lld ns) failed: %s",
                 static_cast<long long>(target.nanoseconds()),
                 rc.error().message().c_str());
        return;
    }
    if (f.texture && vsink) {
        vsink->present_external_2d(f.texture, f.width, f.height);
        tl_last_applied = f.pts;
        if (!tl_first_presented) {
            tl_first_presented = true;
            auto cb = first_frame_cb;
            if (cb) post_to_notify([cb]() { cb(); });
            AVF_INFO(TAG, "timeline: first frame presented");
        }
    } else {
        AVF_WARN(TAG, "timeline worker: no texture/vsink (tex=%u)", f.texture);
    }
}

void Editor::Impl::present_step(int dir) {
    android::CachedFrame f;
    if (dir > 0) {
        bool reached_eos = false;
        auto rc = tl_comp->step_forward(f, reached_eos);
        if (!rc) {
            AVF_WARN(TAG, "timeline: step_forward failed: %s",
                     rc.error().message().c_str());
            return;
        }
        // Q4: 顶到 EOS —— 静默保持当前帧，不 present、不更新游标、不触发 eos_cb。
        if (reached_eos) {
            AVF_INFO(TAG, "timeline: step_forward at EOS, holding last frame");
            return;
        }
    } else {
        // step_backward 在游标 <=0 时自动 clamp 到首帧（返回首帧纹理）。
        auto rc = tl_comp->step_backward(f);
        if (!rc) {
            AVF_WARN(TAG, "timeline: step_backward failed: %s",
                     rc.error().message().c_str());
            return;
        }
    }

    if (f.texture && vsink) {
        vsink->present_external_2d(f.texture, f.width, f.height);
        tl_last_applied = f.pts;
        if (!tl_first_presented) {
            tl_first_presented = true;
            auto cb = first_frame_cb;
            if (cb) post_to_notify([cb]() { cb(); });
        }
        AVF_INFO(TAG, "timeline: stepped %s -> pts=%lldms",
                 dir > 0 ? "fwd" : "back",
                 static_cast<long long>(f.pts.nanoseconds() / 1'000'000));
    } else {
        AVF_WARN(TAG, "timeline: step produced no texture (tex=%u)", f.texture);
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

    if (!clk_anchored.load(std::memory_order_acquire)) {
        if (monotonic_now_ns() <
            clk_grace_deadline_ns.load(std::memory_order_acquire)) {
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
    return media_base + played_ns + (monotonic_now_ns() - sys_ns);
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

void Editor::Impl::teardown_timeline() {
    if (tl_active) {
        {
            std::lock_guard<std::mutex> lk(tl_mu);
            tl_stop    = true;
            tl_playing = false;
        }
        tl_cv.notify_all();
        if (tl_thread.joinable()) tl_thread.join();
        // Worker gone: drop any pending present BEFORE destroying the source
        // (its context owns the texture).
        if (vsink) vsink->clear_scrub();
        tl_comp.reset();
        tl_active = false;
    }
    if (pipeline) {
        (void)pipeline->change_state(State::Null);
        pipeline->bus_object()->disable_watcher();
        pipeline.reset();
    }
    demux = nullptr;
    vsink = nullptr;
    adec  = nullptr;
    asink = nullptr;
    prepared_tl = false;
    tl_first_presented = false;
    tl_last_applied = ClockTime{kClockTimeNone};
    pace_wall_base_ns = -1;
    pace_pts_base_ns  = -1;
}

Result<void> Editor::prepare() {
    if (impl_->prepared_tl) return ok();  // idempotent
    if (impl_->clips.empty()) {
        return fail(ErrorCode::InvalidState, "no clip added; call add_clip first");
    }
    if (impl_->clips.size() > 1) {
        return fail(ErrorCode::NotSupported,
                    "multi-clip preview not supported in P1");
    }

    const ClipDescriptor& clip = impl_->clips.front();
    if (auto rc = impl_->build_preview_graph(clip); !rc) {
        impl_->teardown_timeline();
        return rc;
    }

    if (!impl_->vsink || !impl_->vsink->egl_display() || !impl_->vsink->egl_context()) {
        impl_->teardown_timeline();
        return fail(ErrorCode::InvalidState, "prepare: sink EGL not ready");
    }

    // Compositor (pull-tree root) over the clip, sharing the sink's GL context.
    // Single-track pass-through for now (issue 0011).
    impl_->tl_uri = clip.source_uri;
    impl_->tl_comp = std::make_unique<android::Compositor>("timeline-comp");
    impl_->tl_comp->set_source_url(impl_->tl_uri);
    impl_->tl_comp->set_shared_egl_context(impl_->vsink->egl_display(),
                                           impl_->vsink->egl_context(),
                                           impl_->vsink->egl_config());
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_stop            = false;
        impl_->tl_has_target      = false;
        impl_->tl_open_done       = false;
        impl_->tl_open_ok         = false;
        impl_->tl_first_presented = false;
        impl_->tl_playing         = false;
        impl_->pace_wall_base_ns  = -1;
        impl_->pace_pts_base_ns   = -1;
        impl_->tl_active          = true;
    }
    impl_->tl_thread = std::thread([impl = impl_.get()] { impl->timeline_loop(); });

    // Block until open() resolves so callers see open errors synchronously.
    {
        std::unique_lock<std::mutex> lk(impl_->tl_mu);
        impl_->tl_open_cv.wait(lk, [&] { return impl_->tl_open_done; });
        const bool ok_open = impl_->tl_open_ok;
        lk.unlock();
        if (!ok_open) {
            impl_->teardown_timeline();
            return fail(ErrorCode::IoFailed, "prepare: source open failed");
        }
    }

    impl_->prepared_tl = true;
    AVF_INFO(TAG, "prepared timeline over %s", impl_->tl_uri.c_str());

    // 呈现第一帧
    const ClockTime in = clip.t_start.is_valid() ? clip.t_start : ClockTime(0);
    (void)seek(in);
    return ok();
}

Result<void> Editor::seek(ClockTime position) {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "seek before prepare");
    }

    // 等待音频主时钟重新锚定的时间
    constexpr int64_t kSeekReanchorGraceNs = 150'000'000LL;
    const int64_t     target_ns = position.is_valid() ? position.nanoseconds() : 0;

    bool playing = false;
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->tl_target       = position;   // latest target wins (coalesced)
        impl_->tl_has_target   = true;
        impl_->tl_step_pending = 0;          // Q3: 绝对 seek 作废排队的相对 step
        playing                = impl_->tl_playing;
    }

    if (playing) {
        // 重新定位音频主分支到目标位置。
        // 它的 demux 与视频 TrackSource 独立（ADR-0005），并独自进行 seek；
        // GStreamer 风格的 flush + 新段重新定位音频。
        // 然后重新锚定音频主时钟，以便工作线程持有 seeked 视频帧，直到新的音频可听为止，然后从目标位置恢复。
        if (impl_->demux) impl_->demux->seek(position, /*seqnum=*/0);
        if (impl_->asink && impl_->asink->audio_clock()) {
            impl_->asink->audio_clock()->reset_anchor();
        }
        impl_->invalidate_clock_anchor(target_ns, kSeekReanchorGraceNs);
    } else {
        // 暂停：音频读取器是空闲的。现在定位视频帧并保持；
        // 延迟音频重新定位到下一个 play()，以便我们不会在这里过早启动读取器。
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
        cursor                = impl_->tl_last_applied;
        audio_dirty           = impl_->tl_audio_dirty;
        impl_->tl_audio_dirty = false;
    }

    const int64_t cursor_ns = cursor.is_valid() ? cursor.nanoseconds() : 0;

    // 如果一个 seek 在暂停时落地，音频读取器是空闲的，从未移动。
    if (audio_dirty && impl_->demux && cursor_ns > 0) {
        impl_->demux->seek(cursor, /*seqnum=*/0);
    }
    if (impl_->asink && impl_->asink->audio_clock()) {
        impl_->asink->audio_clock()->reset_anchor();
    }

    if (impl_->pipeline &&
        impl_->pipeline->change_state(State::Playing) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "play: pipeline -> PLAYING");
    }

    // 重新锚定音频主时钟到 cursor。
    constexpr int64_t kSeekReanchorGraceNs = 150'000'000LL;
    impl_->invalidate_clock_anchor(
        cursor_ns, (audio_dirty && cursor_ns > 0) ? kSeekReanchorGraceNs : 0);

    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        impl_->pace_wall_base_ns = -1;
        impl_->pace_pts_base_ns  = -1;
        impl_->tl_playing        = true;
    }
    impl_->tl_cv.notify_one();
    AVF_INFO(TAG, "play: clock-paced advance started");
    return ok();
}

Result<void> Editor::pause() {
    if (!impl_->prepared_tl) {
        return fail(ErrorCode::InvalidState, "pause before prepare");
    }
    {
        std::lock_guard<std::mutex> lk(impl_->tl_mu);
        if (!impl_->tl_playing) return ok();  // idempotent
        impl_->tl_playing = false;
    }
    impl_->tl_cv.notify_all();  // wake a pace_until() wait promptly

    // 暂停音频主分支，并忘记时钟锚点，以便恢复的 paced 不会与陈旧的时间戳失准。
    if (impl_->pipeline) {
        (void)impl_->pipeline->change_state(State::Paused);
    }
    if (impl_->asink && impl_->asink->audio_clock()) {
        impl_->asink->audio_clock()->reset_anchor();
    }
    AVF_INFO(TAG, "pause: advance stopped, holding frame");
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

ClockTime Editor::duration() const {
    if (!impl_->demux || !impl_->prepared_tl) {
        return ClockTime{kClockTimeNone};
    }
    return impl_->demux->duration();
}

ClockTime Editor::position() const {
    if (impl_->prepared_tl) return impl_->tl_last_applied;
    return ClockTime{kClockTimeNone};
}

Result<void> Editor::start_export(ExportConfig, ProgressCallback, DoneCallback) {
    return fail(ErrorCode::NotSupported, "export not implemented in P1");
}

#else  // non-Android host build

Result<void> Editor::set_preview_surface(void*) {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::prepare() {
    return fail(ErrorCode::NotSupported, "Editor preview requires Android backend");
}
Result<void> Editor::seek(ClockTime) {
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
ClockTime Editor::duration() const { return ClockTime{kClockTimeNone}; }
ClockTime Editor::position() const { return ClockTime{kClockTimeNone}; }
Result<void> Editor::start_export(ExportConfig, ProgressCallback, DoneCallback) {
    return fail(ErrorCode::NotSupported, "Editor export requires Android backend");
}

#endif

// ---------------------------------------------------------------------------
// Callback installers (platform-agnostic)
// ---------------------------------------------------------------------------
void Editor::on_error(ErrorCallback cb)            { impl_->error_cb       = std::move(cb); }
void Editor::on_eos(EosCallback cb)                { impl_->eos_cb         = std::move(cb); }
void Editor::on_first_frame_rendered(FirstFrameRenderedCallback cb) {
    impl_->first_frame_cb = std::move(cb);
}

}  // namespace avf
