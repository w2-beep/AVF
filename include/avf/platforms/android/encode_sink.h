// EncodeSink — the shared offline encode write-out端 (深化 C2).
//
// Both ExportSession (timeline composite -> file) and the Reverse
// materializer (single source sampled backward -> reversed file) need the
// SAME fiddly, bug-prone write-out substrate:
//
//   - a master GL context (EGL_RECORDABLE_ANDROID, window-capable) so an
//     EGLSurface can wrap the video encoder's MediaCodec input Surface;
//   - an AndroidVideoEncoder (Surface input) + AndroidAudioEncoder (AAC, S16
//     input) + FfmpegMuxSink, linked and driven through the Paused->Playing
//     bring-up dance;
//   - a single-texture blit onto the encoder surface (with a fit policy) and
//     eglPresentationTimeANDROID stamping;
//   - f32 -> S16LE conversion feeding the AAC encoder;
//   - signal_eos on both streams and a bounded wait for the muxer to finalise.
//
// What stays with each CALLER (the adapter) is the part that genuinely
// differs: where frames come from (Compositor lockstep vs backward sampling),
// where audio comes from (Mixer vs in-memory reversed decode), and the
// threading around them. EncodeSink owns only the write-out端.
//
// Lifecycle (two-phase, because Reverse derives encode dimensions from the
// source's first frame, which needs the shared GL context to exist first):
//   1. init_gl()                       -> master GL context ready
//   2. (caller shares gl_display/context/config with its frame source(s),
//       opens them, determines dimensions)
//   3. open(video, audio, output_url)  -> encoders + mux + input surface ready
//   4. push_frame(...) / push_audio_pcm(...)   (audio may run on its own thread)
//   5. finish_video() / finish_audio() -> signal EOS on each stream
//   6. await_finalize(timeout)         -> ok once the muxer wrote the trailer
//
// IMPORTANT: a frame source that shares the EncodeSink's GL context (Compositor,
// VideoTrackSource) MUST be closed by the caller BEFORE the EncodeSink is
// destroyed — the sink tears down the GL context it owns in its destructor.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "avf/core/result.h"

namespace avf {
namespace android {

struct CachedFrame;  // video_track_source.h

// How push_frame() fits the source texture onto the encoder surface.
enum class FitPolicy {
    Stretch,    // fill the whole encoder surface (Reverse: dims already match)
    AspectFit,  // letterbox/pillarbox into the encoder surface (Export)
};

struct EncodeVideoParams {
    std::string mime         = "video/avc";
    int         width        = 0;
    int         height       = 0;
    int         framerate    = 30;
    int64_t     bitrate_bps  = 0;
    int         i_frame_interval = 2;
    FitPolicy   fit          = FitPolicy::Stretch;
};

struct EncodeAudioParams {
    int     sample_rate = 48000;
    int     channels    = 2;
    int64_t bitrate_bps = 192'000;
};

class EncodeSink {
public:
    explicit EncodeSink(std::string tag);
    ~EncodeSink();

    EncodeSink(const EncodeSink&)            = delete;
    EncodeSink& operator=(const EncodeSink&) = delete;

    // Phase 1: create the master GL context. After this, the gl_* accessors
    // return handles a frame source can share to produce textures this sink can
    // blit.
    Result<void> init_gl();

    EGLDisplay gl_display() const noexcept;
    EGLContext gl_context() const noexcept;
    EGLConfig  gl_config()  const noexcept;

    // Phase 2: create + start the encoders and muxer, wrap the encoder's input
    // Surface into an EGLSurface, and build the blit program. Requires init_gl().
    Result<void> open(const EncodeVideoParams& video,
                      const EncodeAudioParams& audio,
                      const std::string&       output_url);

    // Blit `f` onto the encoder input surface with the configured fit policy and
    // stamp it at `pts_ns`. A black/absent texture clears to black (gap frame).
    void push_frame(const CachedFrame& f, int64_t pts_ns);

    // Convert `frames` of interleaved f32 (channels per EncodeAudioParams) to
    // S16LE and feed the AAC encoder, stamped at `pts_ns`. Returns false if the
    // encoder rejected the buffer (caller should abort). May be called from a
    // dedicated audio thread, concurrently with push_frame().
    bool push_audio_pcm(const float* interleaved, int64_t frames, int64_t pts_ns);

    void finish_video();  // signal EOS to the video encoder
    void finish_audio();  // signal EOS to the audio encoder

    // Wait until the muxer has written the trailer (ok) or failed/timed out.
    Result<void> await_finalize(std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
