#include "avf/api/player.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "avf/core/element.h"
#include "avf/core/event.h"
#include "avf/core/message.h"
#include "avf/core/pipeline.h"
#include "avf/elements/queue.h"
#include "avf/system/bus.h"
#include "avf/core/logger.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)
#include "avf/platforms/android/android_audio_decoder.h"
#include "avf/platforms/android/android_audio_sink.h"
#include "avf/platforms/android/android_video_decoder.h"
#include "avf/platforms/android/android_video_sink.h"
#include "avf/platforms/ffmpeg/ffmpeg_demux.h"
#endif

namespace avf {
const char* const TAG = "avf::Player";

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct Player::Impl {
    std::string uri;
    int         source_fd     = -1;  // alternative to uri; -1 = unset
    void*       video_surface = nullptr;
    std::string audio_device_id;
    std::atomic<bool> loop{false};

    Player::StateCallback              state_cb;
    Player::ErrorCallback              error_cb;
    Player::EosCallback                eos_cb;
    Player::PreparedCallback           prepared_cb;
    Player::SeekCallback               seek_cb;
    Player::SeekCompleteCallback       seek_complete_cb;
    Player::FirstFrameRenderedCallback first_frame_cb;

    std::atomic<uint32_t>        seek_request_seqnum{0};
    std::atomic<bool>            pending_seek_complete{false};
    // Armed once per prepare(). Cleared by the AsyncDone(seqnum=0) from
    // vsink's first preroll, or by stop()/teardown if the picture never
    // landed (audio-only sources never arm it in the first place).
    std::atomic<bool>            pending_first_frame{false};

    // True between prepare-complete and the first user play(). When set,
    // Player::play() runs the "ExoPlayer playWhenReady" rebase path: an
    // internal seek(0) flushes both codecs and re-seeds the demux cursor
    // so audio and video both start streaming from pts=0, eliminating the
    // ~N-frame A/V offset that would otherwise come from the codec
    // pipeline-fill buffers consumed during preview.
    std::atomic<bool>            preview_active{false};
    // Non-zero while waiting for the deferred-play AsyncDone. Matches the
    // seqnum of the seek(0) we issued from Player::play(); the AsyncDone
    // handler uses it to route the completion to change_state(PLAYING)
    // instead of the user-seek callback path.
    std::atomic<uint32_t>        play_seek_seqnum{0};

    std::unique_ptr<Pipeline> pipeline;

#if defined(__ANDROID__) || defined(AVF_ANDROID)
    // Raw pointers — ownership lives in the Pipeline's child vector.
    ffmpeg::FfmpegDemux*           demux  = nullptr;
    android::AndroidVideoDecoder*  vdec   = nullptr;
    android::AndroidVideoSink*     vsink  = nullptr;
    android::AndroidAudioDecoder*  adec   = nullptr;
    android::AndroidAudioSink*     asink  = nullptr;
#endif

    // Async prepare state machine. Hot path reads `prepare_state` lock-free;
    // `prepare_result` is published only after the worker has flipped the
    // state to Ready/Failed, so readers reaching it under the same lock get a
    // consistent view.
    std::atomic<Player::PrepareState> prepare_state{Player::PrepareState::Idle};
    std::atomic<bool>                 cancel_prepare{false};
    std::thread                       prepare_worker;
    std::mutex                        prepare_mu;
    std::condition_variable           prepare_cv;
    Result<void>                      prepare_result = ok();

    // ---- Notify thread (user callback dispatch) ---------------------------
    std::thread                              notify_thread;
    std::thread::id                          notify_thread_id;
    std::mutex                               notify_mu;
    std::condition_variable                  notify_cv;
    std::deque<std::function<void()>>        notify_queue;
    bool                                     notify_stop = false;

    [[nodiscard]] bool has_pipeline() const noexcept { return pipeline != nullptr; }
};

namespace {

template <typename Cb>
Cb snapshot(const Cb& src) { return src; }

}  // namespace

// ---------------------------------------------------------------------------
// Ctor / dtor
// ---------------------------------------------------------------------------
Player::Player() : impl_(std::make_unique<Impl>()) {
    impl_->notify_thread    = std::thread([this] { notify_loop(); });
    impl_->notify_thread_id = impl_->notify_thread.get_id();
    AVF_INFO(TAG, "Player constructor");
}

Player::~Player() {
    AVF_INFO(TAG, "Player destructor start");

    if (!impl_) return;

    impl_->cancel_prepare.store(true, std::memory_order_release);
    if (impl_->prepare_worker.joinable()) {
        impl_->prepare_worker.join();
    }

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
    if (impl_->notify_thread.joinable()) {
        impl_->notify_thread.join();
    }
    AVF_INFO(TAG, "Player destructor done");
}

Player::PrepareState Player::prepare_state() const noexcept {
    return impl_->prepare_state.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Notify thread plumbing
// ---------------------------------------------------------------------------
void Player::notify_loop() {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(impl_->notify_mu);
            impl_->notify_cv.wait(lk, [this] {
                return impl_->notify_stop || !impl_->notify_queue.empty();
            });
            if (impl_->notify_queue.empty()) {
                if (impl_->notify_stop) return;
                continue;
            }
            fn = std::move(impl_->notify_queue.front());
            impl_->notify_queue.pop_front();
        }
        try {
            fn();
        } catch (...) {
            AVF_ERROR(TAG, "notify_loop caught exception");
        }
    }
}

void Player::post_to_notify(std::function<void()> fn) {
    if (!fn) return;
    {
        std::lock_guard<std::mutex> lk(impl_->notify_mu);
        if (impl_->notify_stop) return;
        impl_->notify_queue.push_back(std::move(fn));
    }
    impl_->notify_cv.notify_one();
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
namespace {

[[nodiscard]] bool is_mutable(Player::PrepareState s) noexcept {
    return s == Player::PrepareState::Idle;
}

}  // namespace

Result<void> Player::set_uri(const std::string& uri) {
    if (!is_mutable(prepare_state())) {
        return fail(ErrorCode::InvalidState,
                    "set_uri while prepared/preparing; call stop() first");
    }
    impl_->uri       = uri;
    impl_->source_fd = -1;
    AVF_INFO(TAG, "set_uri: %s", uri.c_str());
    return ok();
}

Result<void> Player::set_source_fd(int fd) {
    if (!is_mutable(prepare_state())) {
        return fail(ErrorCode::InvalidState,
                    "set_source_fd while prepared/preparing; call stop() first");
    }
    if (fd < 0) {
        return fail(ErrorCode::InvalidArgument, "set_source_fd: negative fd");
    }
    impl_->source_fd = fd;
    impl_->uri.clear();
    AVF_INFO(TAG, "set_source_fd: %d", fd);
    return ok();
}

Result<void> Player::set_video_surface(void* native_surface) {
    if (!is_mutable(prepare_state())) {
        return fail(ErrorCode::InvalidState,
                    "set_video_surface while prepared/preparing; call stop() first");
    }
    impl_->video_surface = native_surface;
    AVF_INFO(TAG, "set_video_surface: %p", native_surface);
    return ok();
}

Result<void> Player::set_audio_device(const std::string& device_id) {
    impl_->audio_device_id = device_id;
    AVF_INFO(TAG, "set_audio_device: %s", device_id.c_str());
    return ok();
}

Result<void> Player::set_loop(bool loop) {
    impl_->loop.store(loop, std::memory_order_release);
#if defined(__ANDROID__) || defined(AVF_ANDROID)
    if (impl_->demux) impl_->demux->set_loop(loop);
#endif
    AVF_INFO(TAG, "set_loop: %d", static_cast<int>(loop));
    return ok();
}

bool Player::is_loop() const noexcept {
    return impl_->loop.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Lifecycle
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

Result<void> Player::prepare_blocking_locked() {
    AVF_INFO(TAG, "prepare_blocking_locked start");

    auto cancelled = [this] {
        return impl_->cancel_prepare.load(std::memory_order_acquire);
    };

    if (cancelled()) return fail(ErrorCode::Cancelled, "prepare cancelled");

    impl_->pipeline = std::make_unique<Pipeline>("player");

    // ---- Demuxer ----------------------------------------------------------
    auto demux = std::make_shared<ffmpeg::FfmpegDemux>("demux");
    if (impl_->source_fd >= 0) {
        demux->set_source_fd(impl_->source_fd);
    } else {
        demux->set_source_url(impl_->uri);
    }
    impl_->demux = demux.get();
    demux->set_loop(impl_->loop.load(std::memory_order_acquire));
    if (auto rc = impl_->pipeline->add(demux); !rc) return rc;

    if (demux->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::IoFailed,
                    "demuxer failed to open " +
                    (impl_->source_fd >= 0
                         ? std::string("fd:") + std::to_string(impl_->source_fd)
                         : "'" + impl_->uri + "'"));
    }
    AVF_INFO(TAG, "demuxer opened successfully");

    if (cancelled()) return fail(ErrorCode::Cancelled, "prepare cancelled");

    // ---- Video branch -----------------------------------------------------
    if (auto* vp = demux->video_pad()) {
        AVF_INFO(TAG, "video pad found");

        // q-v-pre: compressed packets demux→vdec. 500ms is the leading
        // limit; buffers=32 covers 500ms @ 60fps (≈30 packets) with headroom.
        auto v_pre  = std::make_shared<Queue>("q-v-pre");
        v_pre->set_max_size_buffers(32);
        v_pre->set_max_size_bytes(4u * 1024u * 1024u);
        v_pre->set_max_size_time(ClockTime::from_milliseconds(500));

        auto vdec  = std::make_shared<android::AndroidVideoDecoder>("vdec");

        // q-v-render: surface frame-meta vdec→vsink (no pixel data).
        // Cap by buffers — each queued frame still holds one MediaCodec
        // output-buffer slot (pool is typically 4–8), so don't go above 8.
        // time=200ms keeps the worst-case present-latency bounded.
        auto v_post = std::make_shared<Queue>("q-v-render");
        v_post->set_max_size_buffers(100);
        v_post->set_max_size_bytes(0);
        v_post->set_max_size_time(ClockTime::from_milliseconds(0));

        auto vsink = std::make_shared<android::AndroidVideoSink>("vsink");

        if (impl_->video_surface) {
            vdec->set_output_surface(static_cast<ANativeWindow*>(impl_->video_surface));
            vsink->set_target_surface(static_cast<ANativeWindow*>(impl_->video_surface));
        }
        impl_->vdec  = vdec.get();
        impl_->vsink = vsink.get();

        if (auto rc = impl_->pipeline->add(v_pre);  !rc) return rc;
        if (auto rc = impl_->pipeline->add(vdec);   !rc) return rc;
        if (auto rc = impl_->pipeline->add(v_post); !rc) return rc;
        if (auto rc = impl_->pipeline->add(vsink);  !rc) return rc;

        if (auto rc = Pad::link(vp, v_pre->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "demux:video_0 -> q-v-pre:sink");
        }
        if (auto rc = Pad::link(v_pre->src_pad(), vdec->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "q-v-pre:src -> vdec:sink");
        }
        if (auto rc = Pad::link(vdec->src_pad(), v_post->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "vdec:src -> q-v-render:sink");
        }
        if (auto rc = Pad::link(v_post->src_pad(), vsink->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "q-v-render:src -> vsink:sink");
        }
        replay_caps_to_peer(vp, vdec->sink_pad());

        AVF_INFO(TAG, "video pad linked successfully");
    }

    if (cancelled()) return fail(ErrorCode::Cancelled, "prepare cancelled");

    // ---- Audio branch -----------------------------------------------------
    if (auto* ap = demux->audio_pad()) {
        AVF_INFO(TAG, "audio pad found");

        // q-a-pre: compressed audio packets demux→adec. 500ms drives
        // pacing; buffers=32 covers ≈24 AAC frames + headroom (so the
        // limit isn't dead, like the previous 64).
        auto a_pre = std::make_shared<Queue>("q-a-pre");
        a_pre->set_max_size_buffers(32);
        a_pre->set_max_size_bytes(256u * 1024u);
        a_pre->set_max_size_time(ClockTime::from_milliseconds(500));

        auto adec  = std::make_shared<android::AndroidAudioDecoder>("adec");
        auto asink = std::make_shared<android::AndroidAudioSink>("asink");

        impl_->adec  = adec.get();
        impl_->asink = asink.get();

        if (auto rc = impl_->pipeline->add(a_pre); !rc) return rc;
        if (auto rc = impl_->pipeline->add(adec);  !rc) return rc;
        if (auto rc = impl_->pipeline->add(asink); !rc) return rc;

        if (auto rc = Pad::link(ap, a_pre->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "demux:audio_0 -> q-a-pre:sink");
        }
        if (auto rc = Pad::link(a_pre->src_pad(), adec->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "q-a-pre:src -> adec:sink");
        }
        if (auto rc = Pad::link(adec->src_pad(), asink->sink_pad()); !rc) {
            return fail(ErrorCode::LinkFailed, "adec:src -> asink:sink");
        }
        replay_caps_to_peer(ap, adec->sink_pad());

        AVF_INFO(TAG, "audio pad linked successfully");
    }

    if (!impl_->vdec && !impl_->adec) {
        return fail(ErrorCode::NotSupported,
                    "URI has no playable video/audio streams");
    }

    if (cancelled()) return fail(ErrorCode::Cancelled, "prepare cancelled");

    if (impl_->asink && impl_->asink->audio_clock()) {
        impl_->pipeline->set_clock(impl_->asink->audio_clock());
    }

    // Arm the "first-frame visible" notification before kicking the pipeline
    // into PAUSED — vsink's preroll will fire AsyncDone(seqnum=0) once the
    // first decoded frame lands on SurfaceFlinger. Audio-only sources don't
    // arm this; the callback simply never fires.
    impl_->pending_first_frame.store(impl_->vsink != nullptr,
                                     std::memory_order_release);

    if (impl_->pipeline->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "pipeline -> PAUSED");
    }
    AVF_INFO(TAG, "pipeline -> PAUSED successfully");

    // Pads are linked and every downstream element is in PAUSED with its
    // task running. NOW it's safe to spin up the demuxer read task so the
    // preroll keyframe per stream actually reaches vsink/asink. Doing this
    // any earlier (e.g. inside demux::change_state_ready_to_paused) loses
    // the first packet to NotLinked.
    impl_->demux->start_initial_preroll();

    // Arm the "first play needs a seek(0) reset" path. See Player::play().
    impl_->preview_active.store(true, std::memory_order_release);
    impl_->play_seek_seqnum.store(0, std::memory_order_release);

    if (cancelled()) return fail(ErrorCode::Cancelled, "prepare cancelled");

    // ---- Forward Bus events to user callbacks via the notify thread -------
    impl_->pipeline->bus_object()->enable_watcher(
        [this](MessagePtr msg) {
            if (!msg) return;
            switch (msg->type()) {
                case MessageType::Eos: {
                    if (impl_->loop.load(std::memory_order_acquire) &&
                        impl_->demux) {
                        AVF_INFO(TAG, "eos -> loop seek to 0");
                        (void)impl_->demux->seek(ClockTime(0), /*seqnum=*/0);
                        break;
                    }
                    auto cb = impl_->eos_cb;
                    if (cb) post_to_notify([cb]() { cb(); });
                    AVF_INFO(TAG, "eos");
                    break;
                }
                case MessageType::Error: {
                    auto cb = impl_->error_cb;
                    if (!cb) break;
                    const auto code = static_cast<int>(msg->error_payload().code());
                    auto       text = msg->error_payload().message();
                    post_to_notify([cb, code, text = std::move(text)]() {
                        cb(code, text);
                    });
                    AVF_ERROR(TAG, "error: %d, %s", code, text.c_str());
                    break;
                }
                case MessageType::StateChanged: {
                    const int from = static_cast<int>(msg->state_from());
                    const int to   = static_cast<int>(msg->state_to());
                    Element* src   = msg->source();
                    const char* who = src ? src->name().c_str() : "?";
                    AVF_INFO(TAG, "state changed [%s]: %d -> %d", who, from, to);
                    auto cb = impl_->state_cb;
                    if (cb) post_to_notify([cb, from, to]() { cb(from, to); });
                    break;
                }
                case MessageType::SeekDone: {
                    const bool      success    = msg->seek_success();
                    const ClockTime position   = msg->seek_position();
                    const uint32_t  msg_seq    = msg->seqnum();
                    const uint32_t  latest_seq =
                        impl_->seek_request_seqnum.load(
                            std::memory_order_acquire);
                    if (msg_seq != 0 && msg_seq != latest_seq) break;
                    if (!success) {
                        impl_->pending_seek_complete.store(
                            false, std::memory_order_release);
                    }
                    auto cb = impl_->seek_cb;
                    if (!cb) break;
                    post_to_notify([cb, success, position]() {
                        cb(success, position);
                    });
                    AVF_INFO(TAG, "seek done: success=%d, pos=%lld ms",
                             success, static_cast<long long>(position.milliseconds()));
                    break;
                }
                case MessageType::AsyncDone: {
                    if (!msg->source()) break;
                    Element* preferred = impl_->vsink
                                             ? static_cast<Element*>(impl_->vsink)
                                             : static_cast<Element*>(impl_->asink);
                    if (!preferred || msg->source() != preferred) break;

                    const uint32_t msg_seq = msg->seqnum();

                    // 第一次预渲染，渲染第一帧
                    if (msg_seq == 0) {
                        if (impl_->pending_first_frame.exchange(
                                false, std::memory_order_acq_rel)) {
                            auto cb = impl_->first_frame_cb;
                            if (cb) post_to_notify([cb]() { cb(); });
                            AVF_INFO(TAG, "first frame rendered on surface");
                        }
                        break;
                    }

                    // Deferred-play completion path. play() issued a seek(0)
                    // to flush both codecs and rebase the demuxer to pts=0;
                    // now that vsink has re-rendered the IDR we can finally
                    // flip PLAYING and let A/V stream together from the top.
                    const uint32_t play_seq =
                        impl_->play_seek_seqnum.load(
                            std::memory_order_acquire);
                    if (play_seq != 0 && msg_seq == play_seq) {
                        impl_->play_seek_seqnum.store(
                            0, std::memory_order_release);
                        // Also clear pending_seek_complete so any racing
                        // user-seek bookkeeping doesn't fire a stale cb.
                        impl_->pending_seek_complete.store(
                            false, std::memory_order_release);
                        if (impl_->pipeline &&
                            impl_->pipeline->change_state(State::Playing) ==
                                StateChangeReturn::Failure) {
                            AVF_ERROR(TAG,
                                      "deferred play: pipeline -> PLAYING failed");
                        } else {
                            AVF_INFO(TAG,
                                     "deferred play: PLAYING after seek(0) seq=%u",
                                     msg_seq);
                        }
                        break;
                    }

                    const uint32_t latest_seq =
                        impl_->seek_request_seqnum.load(
                            std::memory_order_acquire);
                    if (msg_seq != latest_seq) break;
                    if (!impl_->pending_seek_complete.exchange(
                            false, std::memory_order_acq_rel)) {
                        break;
                    }
                    auto cb = impl_->seek_complete_cb;
                    if (!cb) break;
                    post_to_notify([cb]() { cb(); });
                    AVF_INFO(TAG, "seek complete successfully, seqnum: %d, latest_seq: %d", msg_seq, latest_seq);
                    break;
                }
                default:
                    break;
            }
        });

    return ok();
}

void Player::prepare_worker_main() {
    Result<void> result = prepare_blocking_locked();

    if (!result) {
        if (impl_->pipeline) {
            impl_->pipeline->bus_object()->disable_watcher();
            (void)impl_->pipeline->change_state(State::Null);
            impl_->pipeline.reset();
        }
        impl_->demux = nullptr;
        impl_->vdec  = nullptr;
        impl_->vsink = nullptr;
        impl_->adec  = nullptr;
        impl_->asink = nullptr;
        impl_->pending_first_frame.store(false, std::memory_order_release);
        impl_->preview_active.store(false, std::memory_order_release);
        impl_->play_seek_seqnum.store(0, std::memory_order_release);
        AVF_ERROR(TAG, "prepare_worker_main failed");
    }

    {
        std::lock_guard<std::mutex> g(impl_->prepare_mu);
        impl_->prepare_result = result;
        impl_->prepare_state.store(result ? PrepareState::Ready : PrepareState::Failed,
                                   std::memory_order_release);
    }
    impl_->prepare_cv.notify_all();

    if (impl_->pipeline) {
        if (result) {
            impl_->pipeline->bus_object()->post(Message::make_async_done(nullptr));
        } else {
            impl_->pipeline->bus_object()->post(
                Message::make_error(nullptr, result.error()));
        }
    }

    // Dispatch the prepared callback through the notify thread so users may
    // freely call any Player API (including stop()) from inside it.
    auto cb = impl_->prepared_cb;
    if (cb) {
        const int   code = result ? 0 : static_cast<int>(result.error().code());
        std::string msg  = result ? std::string{} : result.error().message();
        post_to_notify([cb, code, msg = std::move(msg)]() { cb(code, msg); });
    }
}

Result<void> Player::prepare_async() {
    if (impl_->uri.empty() && impl_->source_fd < 0) {
        return fail(ErrorCode::InvalidArgument, "source not set");
    }

    auto try_acquire = [this](PrepareState from) {
        auto expected = from;
        return impl_->prepare_state.compare_exchange_strong(
            expected, PrepareState::InProgress, std::memory_order_acq_rel);
    };

    if (!try_acquire(PrepareState::Idle) && !try_acquire(PrepareState::Failed)) {
        const auto st = prepare_state();
        if (st == PrepareState::InProgress || st == PrepareState::Ready) {
            return ok();
        }
        return fail(ErrorCode::InvalidState, "unexpected prepare state");
    }

    impl_->cancel_prepare.store(false, std::memory_order_release);
    impl_->prepare_result = ok();

    if (impl_->prepare_worker.joinable()) {
        impl_->prepare_worker.join();
    }
    impl_->prepare_worker = std::thread([this] { prepare_worker_main(); });
    return ok();
}

Result<void> Player::play() {
    AVF_INFO(TAG, "play start");

    auto st = prepare_state();
    if (st == PrepareState::Idle || st == PrepareState::Failed) {
        if (auto rc = prepare_async(); !rc) return rc;
        if (impl_->prepare_worker.joinable()) impl_->prepare_worker.join();
        if (!impl_->prepare_result) return impl_->prepare_result;
    } else if (st == PrepareState::InProgress) {
        return fail(ErrorCode::InvalidState,
                    "prepare in progress; wait for on_prepared before play");
    }

    if (!impl_->has_pipeline()) {
        return fail(ErrorCode::InvalidState, "no pipeline");
    }

    // ExoPlayer-style "playWhenReady" reset on first play after prepare.
    //
    // Why: vsink's preview frame comes from the first decoded picture, but
    // hardware H.264 decoders need ~5 input packets to fill their reorder
    // buffer + pipeline before emitting that first output. We push 8 packets
    // during preroll and drop the surplus 4-5 frames back to the codec. If
    // we'd let pipeline.change_state(PLAYING) just fire here, the codec
    // would resume from its current position (~packet #9, pts ≈ N×33ms)
    // while audio starts from pts=0 — an N-frame A/V offset that the PLL
    // would correct over a few seconds but is visibly ugly at play time.
    //
    // Instead: issue a seek(0). The seek's FlushStart drives codec.flush()
    // on both vdec/adec (drops all in-flight frames + clears reorder buffer)
    // and re-seeds av_seek_frame at pts=0. vsink's FlushStop re-arms
    // first_preroll_done_, so the re-rendered IDR lands on the surface
    // exactly where the preview frame was (same pts=0). Then on AsyncDone
    // we kick PLAYING and both A and V stream from pts=0 in lock-step.
    //
    // The deferred change_state(PLAYING) lives in the AsyncDone handler
    // matched on play_seek_seqnum_. Subsequent play() calls (after a user
    // pause()) hit the direct change_state path because preview_active was
    // cleared on the first play().
    if (impl_->preview_active.exchange(false, std::memory_order_acq_rel) &&
        impl_->demux) {
        const uint32_t seq = impl_->seek_request_seqnum.fetch_add(
                                 1, std::memory_order_acq_rel) + 1;
        impl_->play_seek_seqnum.store(seq, std::memory_order_release);
        // Re-arm first_frame too? No: the user already got the preview-time
        // callback. Don't fire again on the re-rendered IDR.
        impl_->pending_first_frame.store(false, std::memory_order_release);
        if (!impl_->demux->seek(ClockTime(0), seq)) {
            // Demuxer rejected the seek (shouldn't happen for pts=0 on a
            // seekable source, but degrade gracefully). Roll back the
            // bookkeeping and fall through to the direct PLAYING path —
            // the A/V offset re-appears but at least playback starts.
            impl_->play_seek_seqnum.store(0, std::memory_order_release);
            impl_->seek_request_seqnum.fetch_sub(1, std::memory_order_acq_rel);
            AVF_WARN(TAG, "play: seek(0) rejected, falling back to direct PLAYING");
        } else {
            AVF_INFO(TAG,
                     "play: seek(0) issued seq=%u, deferring PLAYING to AsyncDone",
                     seq);
            // Pipeline stays in PAUSED; change_state(PLAYING) happens
            // from the AsyncDone handler when the seek completes.
            return ok();
        }
    }

    if (impl_->pipeline->change_state(State::Playing) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "pipeline -> PLAYING");
    }

    AVF_INFO(TAG, "play done");
    return ok();
}

Result<void> Player::pause() {
    AVF_INFO(TAG, "pause start");

    if (prepare_state() != PrepareState::Ready || !impl_->has_pipeline()) {
        return fail(ErrorCode::InvalidState, "not prepared");
    }
    if (impl_->pipeline->change_state(State::Paused) == StateChangeReturn::Failure) {
        return fail(ErrorCode::StateChangeFailed, "pipeline -> PAUSED");
    }

    AVF_INFO(TAG, "pause done");
    return ok();
}

Result<void> Player::stop() {
    AVF_INFO(TAG, "stop start");

    impl_->cancel_prepare.store(true, std::memory_order_release);
    if (impl_->prepare_worker.joinable()) {
        impl_->prepare_worker.join();
    }
    impl_->cancel_prepare.store(false, std::memory_order_release);

    if (impl_->has_pipeline()) {
        (void)impl_->pipeline->change_state(State::Null);
        impl_->pipeline->bus_object()->disable_watcher();
        impl_->pipeline.reset();
    }
    impl_->demux = nullptr;
    impl_->vdec  = nullptr;
    impl_->vsink = nullptr;
    impl_->adec  = nullptr;
    impl_->asink = nullptr;

    {
        std::lock_guard<std::mutex> lk(impl_->notify_mu);
        impl_->notify_queue.clear();
    }

    impl_->prepare_state.store(PrepareState::Idle, std::memory_order_release);
    impl_->prepare_result = ok();
    impl_->pending_seek_complete.store(false, std::memory_order_release);
    impl_->seek_request_seqnum.store(0, std::memory_order_release);
    impl_->pending_first_frame.store(false, std::memory_order_release);
    impl_->preview_active.store(false, std::memory_order_release);
    impl_->play_seek_seqnum.store(0, std::memory_order_release);

    AVF_INFO(TAG, "stop done");
    return ok();
}

Result<void> Player::seek(ClockTime position) {
    AVF_INFO(TAG, "seek start: pos=%lld ms",
        static_cast<long long>(position.milliseconds()));

    if (prepare_state() != PrepareState::Ready || !impl_->demux) {
        return fail(ErrorCode::InvalidState, "not prepared");
    }
    // User-issued seek supersedes the implicit "preview → play seek(0)
    // rebase". Otherwise a user seek(t) during preview would be overwritten
    // by the next play()'s seek(0).
    impl_->preview_active.store(false, std::memory_order_release);

    const uint32_t my_seq = impl_->seek_request_seqnum.fetch_add(
                                 1, std::memory_order_acq_rel) + 1;
    if (!impl_->demux->seek(position, my_seq)) {
        impl_->seek_request_seqnum.fetch_sub(1, std::memory_order_acq_rel);
        return fail(ErrorCode::InvalidArgument, "demuxer rejected seek target");
    }
    impl_->pending_seek_complete.store(true, std::memory_order_release);

    AVF_INFO(TAG, "seek done");
    return ok();
}

Result<ClockTime> Player::position() const {
    if (prepare_state() != PrepareState::Ready) {
        return fail_as<ClockTime>(ErrorCode::InvalidState, "not prepared");
    }
    if (impl_->vsink) {
        const auto pos = impl_->vsink->current_position();
        if (pos.is_valid()) return pos;
    }
    if (impl_->asink) {
        const auto pos = impl_->asink->current_position();
        if (pos.is_valid()) return pos;
    }
    return fail_as<ClockTime>(ErrorCode::NotSupported, "position not yet available");
}

Result<ClockTime> Player::duration() const {
    if (prepare_state() != PrepareState::Ready || !impl_->demux) {
        return fail_as<ClockTime>(ErrorCode::InvalidState, "not prepared");
    }
    const auto dur = impl_->demux->duration();
    if (!dur.is_valid()) {
        return fail_as<ClockTime>(ErrorCode::NotSupported,
                                  "duration unknown (live or unseekable source)");
    }
    return dur;
}

#else  // non-Android host build

Result<void> Player::prepare_async() {
    return fail(ErrorCode::NotSupported,
                "Player::prepare_async requires the Android backend");
}
Result<void> Player::play()  { return fail(ErrorCode::NotSupported, "Player::play requires Android"); }
Result<void> Player::pause() { return fail(ErrorCode::NotSupported, "Player::pause requires Android"); }
Result<void> Player::stop()  {
    {
        std::lock_guard<std::mutex> lk(impl_->notify_mu);
        impl_->notify_queue.clear();
    }
    return ok();
}
Result<void> Player::seek(ClockTime) {
    return fail(ErrorCode::NotSupported, "Player::seek requires Android");
}
Result<ClockTime> Player::position() const {
    return fail_as<ClockTime>(ErrorCode::NotSupported, "Player requires Android");
}
Result<ClockTime> Player::duration() const {
    return fail_as<ClockTime>(ErrorCode::NotSupported, "Player requires Android");
}

void         Player::prepare_worker_main()      {}
Result<void> Player::prepare_blocking_locked()  {
    return fail(ErrorCode::NotSupported, "Android-only");
}

#endif  // AVF_ANDROID

// ---------------------------------------------------------------------------
// Callback installers (platform-agnostic)
// ---------------------------------------------------------------------------
void Player::on_state_changed(StateCallback cb)    { impl_->state_cb         = std::move(cb); }
void Player::on_error(ErrorCallback cb)            { impl_->error_cb         = std::move(cb); }
void Player::on_eos(EosCallback cb)                { impl_->eos_cb           = std::move(cb); }
void Player::on_prepared(PreparedCallback cb)      { impl_->prepared_cb      = std::move(cb); }
void Player::on_seek_done(SeekCallback cb)         { impl_->seek_cb          = std::move(cb); }
void Player::on_seek_complete(SeekCompleteCallback cb) {
    impl_->seek_complete_cb = std::move(cb);
}
void Player::on_first_frame_rendered(FirstFrameRenderedCallback cb) {
    impl_->first_frame_cb = std::move(cb);
}

}  // namespace avf
