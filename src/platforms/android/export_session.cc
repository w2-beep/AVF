#include "avf/platforms/android/export_session.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "avf/core/audio_time.h"
#include "avf/core/error.h"
#include "avf/core/logger.h"
#include "avf/platforms/android/audio_track_source.h"   // kAudioRate / kAudioChannels
#include "avf/platforms/android/compositor.h"
#include "avf/platforms/android/encode_sink.h"
#include "avf/platforms/android/mixer.h"
#include "avf/platforms/android/video_track_source.h"  // CachedFrame

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::ExportSession";

std::string venc_mime(const std::string& cfg_codec) {
    if (cfg_codec.find("hevc") != std::string::npos ||
        cfg_codec.find("h265") != std::string::npos ||
        cfg_codec.find("265") != std::string::npos) {
        return "video/hevc";
    }
    return "video/avc";
}
}  // namespace

struct ExportSession::Impl {
    ExportConfig             cfg;
    std::vector<TrackClip>   clips;
    std::vector<std::string> z_order;
    std::vector<EffectSpan>  effect_spans;  // timeline effects, mirror of preview
    std::vector<Transition>  transitions;   // boundary transitions, mirror of preview
    int                      proj_w = 0;  // Project Resolution (0 = default), ADR-0016
    int                      proj_h = 0;

    std::unique_ptr<Compositor> comp;
    std::unique_ptr<Mixer>      mixer;

    // The shared write-out端 (深化 C2): owns the master GL context (shared with
    // the Compositor), the video + audio encoders, the muxer, and finalize. The
    // composited canvas is blitted onto the encoder surface with AspectFit, the
    // same policy preview uses.
    std::unique_ptr<EncodeSink> sink;

    // Audio worker plumbing. The audio lockstep loop runs on its own thread so
    // it can pull the Mixer (which BLOCKS in MediaCodec / swresample) without
    // stalling the video loop and the GL EGL_RECORDABLE_ANDROID swap chain.
    std::thread       audio_thread;
    std::atomic<bool> audio_done{false};       // EOS pushed to AAC encoder
    std::atomic<bool> audio_failed{false};     // worker bailed early
};

ExportSession::ExportSession(ExportConfig cfg, std::vector<TrackClip> clips,
                             std::vector<std::string> z_order,
                             int proj_w, int proj_h)
    : impl_(std::make_unique<Impl>()) {
    impl_->cfg     = std::move(cfg);
    impl_->clips   = std::move(clips);
    impl_->z_order = std::move(z_order);
    impl_->proj_w  = proj_w;
    impl_->proj_h  = proj_h;
}

ExportSession::~ExportSession() {
    cancel_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
}

void ExportSession::set_effect_spans(std::vector<EffectSpan> spans) {
    impl_->effect_spans = std::move(spans);
}

void ExportSession::set_transitions(std::vector<Transition> transitions) {
    impl_->transitions = std::move(transitions);
}

Result<void> ExportSession::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return fail(ErrorCode::InvalidState, "export already running");
    }
    worker_ = std::thread([this] { run_(); });
    return ok();
}

void ExportSession::run_() {
    const ExportConfig& cfg = impl_->cfg;
    std::string err;
    bool ok_done = false;

    auto finish = [&](bool success, std::string message) {
        // Tear down in reverse of bring-up: audio worker, then the frame/audio
        // sources (they share the EncodeSink's GL context, so they MUST close
        // before the sink), then the sink itself (master GL + encoders + mux).
        if (impl_->audio_thread.joinable()) impl_->audio_thread.join();
        if (impl_->mixer) impl_->mixer->close();
        if (impl_->comp)  impl_->comp->close();
        impl_->sink.reset();
        running_.store(false, std::memory_order_release);
        if (done_cb_) done_cb_(success, message);
    };

    const int fps = cfg.framerate > 0 ? cfg.framerate : 30;

    // --- write-out端: master GL context + encoders + muxer (深化 C2) --------
    impl_->sink = std::make_unique<EncodeSink>("export");
    if (auto rc = impl_->sink->init_gl(); !rc) {
        finish(false, rc.error().message());
        return;
    }

    EncodeVideoParams vp;
    vp.mime        = venc_mime(cfg.video_encoder);
    vp.width       = cfg.width;
    vp.height      = cfg.height;
    vp.framerate   = fps;
    vp.bitrate_bps = cfg.video_bitrate;
    vp.fit         = FitPolicy::AspectFit;  // fit composited canvas into export res
    EncodeAudioParams ap;
    ap.sample_rate = kAudioRate;
    ap.channels    = kAudioChannels;
    ap.bitrate_bps = cfg.audio_bitrate > 0 ? cfg.audio_bitrate : 192'000;
    if (auto rc = impl_->sink->open(vp, ap, cfg.output_url); !rc) {
        finish(false, rc.error().message());
        return;
    }

    // --- dedicated Compositor (synchronous pull, NO start_pumps) -----------
    impl_->comp = std::make_unique<Compositor>("export-comp");
    impl_->comp->set_clips(impl_->clips);
    impl_->comp->set_track_order(impl_->z_order);
    impl_->comp->set_project_resolution(impl_->proj_w, impl_->proj_h);  // ADR-0016
    impl_->comp->set_effect_spans(impl_->effect_spans);  // mirror preview (issue 0017)
    impl_->comp->set_transitions(impl_->transitions);    // mirror preview (ADR-0029)
    impl_->comp->set_shared_egl_context(impl_->sink->gl_display(),
                                        impl_->sink->gl_context(),
                                        impl_->sink->gl_config());
    if (auto rc = impl_->comp->open(); !rc) {
        finish(false, "export: compositor open failed: " + rc.error().message());
        return;
    }
    // Snapshot Transition boundary frames once, up front, so the export
    // advance_to loop only reads them (ADR-0029) — same model as preview.
    impl_->comp->prewarm_transitions();

    // --- dedicated Mixer (audio mirror of the Compositor) ------------------
    // It receives ALL clips — audio-less video clips contribute silent blocks,
    // exactly as in preview, so behaviour stays consistent with what the user
    // hears in the Mixer-driven preview.
    impl_->mixer = std::make_unique<Mixer>("export-mix");
    impl_->mixer->set_clips(impl_->clips);
    if (auto rc = impl_->mixer->open(); !rc) {
        finish(false, "export: mixer open failed: " + rc.error().message());
        return;
    }

    const ClockTime v_dur  = impl_->comp->duration();
    const ClockTime a_dur  = impl_->mixer->duration();
    const int64_t   dur_ns = std::max(
        v_dur.is_valid() ? v_dur.nanoseconds() : 0,
        a_dur.is_valid() ? a_dur.nanoseconds() : 0);
    const int64_t   fdur   = 1'000'000'000LL / fps;
    if (dur_ns <= 0) {
        finish(false, "export: timeline has zero duration");
        return;
    }
    AVF_INFO(TAG, "export start: dur=%lldms fps=%d %dx%d audio=%dHz/ch%d -> %s",
             (long long)(dur_ns / 1'000'000), fps, cfg.width, cfg.height,
             kAudioRate, kAudioChannels, cfg.output_url.c_str());

    // --- audio worker thread (Mixer -> S16 -> AAC encoder) -----------------
    // Runs concurrently with the video lockstep loop. The muxer's writer
    // thread interleaves both streams by PTS, with the bounded lead window
    // back-pressuring whichever side runs ahead.
    impl_->audio_thread = std::thread([this] {
        // P1: render the WHOLE audio timeline in parallel (per-clip workers),
        // then feed the result to the AAC encoder. This overlaps the long
        // time-stretch pole with the video loop instead of serialising it.
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<float> mixed;
        int64_t            total_frames = 0;
        if (auto rc = impl_->mixer->render_parallel(mixed, total_frames); !rc) {
            AVF_ERROR(TAG, "audio worker: render_parallel failed: %s",
                      rc.error().message().c_str());
            impl_->audio_failed.store(true, std::memory_order_release);
            impl_->sink->finish_audio();
            impl_->audio_done.store(true, std::memory_order_release);
            return;
        }
        const auto t1 = std::chrono::steady_clock::now();
        AVF_INFO(TAG, "audio worker: parallel render %lldms (%lld frames)",
                 (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                     t1 - t0)
                     .count(),
                 (long long)total_frames);

        // Feed the mixed buffer to the encode sink in canonical blocks. PTS is
        // accumulated as cursor += frames_to_ns(n), identical to the serial
        // mixer's block timestamps.
        int64_t pos       = 0;
        int64_t cursor_ns = 0;
        while (pos < total_frames) {
            if (cancel_.load(std::memory_order_acquire)) break;
            const int64_t n   = std::min<int64_t>(kAudioBlockFrames, total_frames - pos);
            const size_t  off = static_cast<size_t>(pos) * kAudioChannels;
            if (!impl_->sink->push_audio_pcm(mixed.data() + off, n, cursor_ns)) {
                AVF_ERROR(TAG, "audio worker: push_audio_pcm failed");
                impl_->audio_failed.store(true, std::memory_order_release);
                break;
            }
            cursor_ns += frames_to_ns(n, kAudioRate);
            pos += n;
        }
        AVF_INFO(TAG, "audio worker: signalling EOS to AAC encoder");
        impl_->sink->finish_audio();
        impl_->audio_done.store(true, std::memory_order_release);
    });

    // --- video lockstep loop (output-grid driven) --------------------------
    // For each grid time T = N/fps, Compositor::advance_to() streams every
    // track independently up to T (per-track hold/drop resampling) and
    // composites. Tracks that end early contribute black while longer tracks
    // keep producing.
    CachedFrame cur{};
    int64_t emitted = 0;
    bool    video_aborted = false;

    for (int64_t t = 0; t < dur_ns; t += fdur) {
        if (cancel_.load(std::memory_order_acquire)) {
            AVF_WARN(TAG, "export cancelled at %lldms", (long long)(t / 1'000'000));
            break;
        }
        bool all_eos = false;
        if (auto rc = impl_->comp->advance_to(ClockTime(t), cur, all_eos); !rc) {
            err = "export: advance_to(" + std::to_string(t / 1'000'000) +
                  "ms) failed: " + rc.error().message();
            video_aborted = true;
            break;
        }

        impl_->sink->push_frame(cur, t);
        ++emitted;
        if (progress_cb_) progress_cb_(static_cast<double>(t) / dur_ns);

        if (all_eos) break;
    }
    AVF_INFO(TAG, "video lockstep: %lld grid frames rendered", (long long)emitted);

    // --- drain video encoder -----------------------------------------------
    // finish_video() asks MediaCodec to finalise queued frames; the EOS-flagged
    // output -> EOS event -> muxer's video sink. The encoder input Surface
    // (owned by the sink) stays alive until the sink is reset in finish().
    impl_->sink->finish_video();

    // The audio worker signals EOS itself when it finishes. Wait for it so
    // both streams have entered drain before we wait on the muxer.
    if (impl_->audio_thread.joinable()) impl_->audio_thread.join();

    // --- wait for muxer to finalise (both streams' EOS + queues drained) ---
    const Result<void> fin = impl_->sink->await_finalize(std::chrono::seconds(15));

    if (video_aborted) {
        // err already set above
    } else if (impl_->audio_failed.load(std::memory_order_acquire)) {
        err = "export: audio worker failed";
    } else if (!fin) {
        err = fin.error().message();
    } else {
        ok_done = true;
    }

    if (progress_cb_ && ok_done) progress_cb_(1.0);
    finish(ok_done, ok_done ? std::string("export complete") : err);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
