#include "avf/platforms/android/reverse_materialize.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <thread>
#include <vector>

#include "avf/core/audio_time.h"   // frames_to_ns
#include "avf/core/error.h"
#include "avf/core/logger.h"
#include "avf/platforms/android/audio_track_source.h"
#include "avf/platforms/android/encode_sink.h"
#include "avf/platforms/android/video_track_source.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::ReverseMaterialize";
constexpr int kFps = 30;  // re-encode cadence (generation loss accepted, ADR-0031)
}  // namespace

Result<void> materialize_reversed_rendition(
    const std::string& source_uri, const std::string& output_path,
    const std::function<void(double)>& progress, const std::atomic<bool>& cancel) {
    // Write-out端: owns the master GL context, encoders, muxer and finalize.
    EncodeSink sink("reverse");
    if (auto rc = sink.init_gl(); !rc) {
        return fail(ErrorCode::InvalidState,
                    "reverse: master GL init failed: " + rc.error().message());
    }

    // --- source video (random access, sampled backward) -------------------
    VideoTrackSource vsrc("reverse-vsrc");
    vsrc.set_source_url(source_uri);
    vsrc.set_shared_egl_context(sink.gl_display(), sink.gl_context(), sink.gl_config());
    if (auto rc = vsrc.open(); !rc) {
        return fail(ErrorCode::InvalidState,
                    "reverse: open source video failed: " + rc.error().message());
    }
    const ClockTime dur = vsrc.duration();
    const int64_t dur_ns = dur.is_valid() ? dur.nanoseconds() : 0;
    if (dur_ns <= 0) {
        vsrc.close();
        return fail(ErrorCode::InvalidArgument, "reverse: source has no duration");
    }

    // Probe dimensions from the first frame (also warms the decoder).
    CachedFrame probe{};
    if (auto rc = vsrc.get_frame_at(ClockTime(0), probe); !rc || probe.width <= 0) {
        vsrc.close();
        return fail(ErrorCode::InvalidState, "reverse: could not read source dims");
    }
    const int out_w = probe.width;
    const int out_h = probe.height;
    const int64_t bitrate = std::clamp<int64_t>(
        static_cast<int64_t>(out_w) * out_h * kFps / 8, 4'000'000, 20'000'000);

    EncodeVideoParams vp;
    vp.mime        = "video/avc";
    vp.width       = out_w;
    vp.height      = out_h;
    vp.framerate   = kFps;
    vp.bitrate_bps = bitrate;
    vp.fit         = FitPolicy::Stretch;  // rendition keeps the source's exact dims
    EncodeAudioParams ap;                 // 48 kHz stereo, 192 kbps defaults
    // Write to a temp path and rename onto `output_path` only on success, so a
    // cancelled/failed run never leaves a truncated file at the rendition path
    // (prepare()'s fail-fast only checks existence — a partial file there would
    // be read as a valid rendition).
    const std::string tmp_path = output_path + ".tmp";
    if (auto rc = sink.open(vp, ap, tmp_path); !rc) {
        vsrc.close();
        return fail(ErrorCode::InvalidState,
                    "reverse: encode sink open failed: " + rc.error().message());
    }

    AVF_INFO(TAG, "reverse start: %dx%d %dfps %lldkbps dur=%lldms %s -> %s", out_w,
             out_h, kFps, (long long)(bitrate / 1000),
             (long long)(dur_ns / 1'000'000), source_uri.c_str(),
             output_path.c_str());

    // --- audio worker: decode forward, reverse by frame, feed AAC ----------
    std::atomic<bool> audio_failed{false};
    std::thread audio_thread([&] {
        AudioTrackSource asrc("reverse-asrc");
        asrc.set_source_url(source_uri);
        const bool opened = static_cast<bool>(asrc.open());
        const bool has_audio = opened && asrc.has_audio();

        std::vector<float> fwd;  // interleaved, kAudioChannels-major
        if (has_audio) {
            bool eos = false;
            AudioBlock blk;
            while (!eos && !cancel.load(std::memory_order_acquire)) {
                if (auto rc = asrc.advance_next(blk, eos); !rc) break;
                const int64_t frames = blk.frames;
                if (frames <= 0) continue;
                const size_t need = static_cast<size_t>(frames) * kAudioChannels;
                const size_t base = fwd.size();
                fwd.resize(base + need, 0.0f);
                if (!blk.silent && !blk.samples.empty()) {
                    const size_t n = std::min(need, blk.samples.size());
                    std::copy(blk.samples.begin(), blk.samples.begin() + n,
                              fwd.begin() + static_cast<long>(base));
                }
            }
        }
        asrc.close();

        // No audio (or empty): fill silence for the whole duration so the
        // rendition has a consistent A/V shape (ADR-0031: audio bundled).
        int64_t total_frames = static_cast<int64_t>(fwd.size()) / kAudioChannels;
        if (total_frames <= 0) {
            total_frames = (dur_ns / 1'000'000'000.0) * kAudioRate;
            fwd.assign(static_cast<size_t>(total_frames) * kAudioChannels, 0.0f);
        }

        // Reverse by FRAME (keep L/R within a frame), then feed in blocks.
        std::vector<float> rev(fwd.size());
        for (int64_t i = 0; i < total_frames; ++i) {
            const int64_t src = total_frames - 1 - i;
            for (int c = 0; c < kAudioChannels; ++c) {
                rev[static_cast<size_t>(i) * kAudioChannels + c] =
                    fwd[static_cast<size_t>(src) * kAudioChannels + c];
            }
        }

        int64_t pos = 0, cursor_ns = 0;
        while (pos < total_frames && !cancel.load(std::memory_order_acquire)) {
            const int64_t n = std::min<int64_t>(kAudioBlockFrames, total_frames - pos);
            const float* p = rev.data() + static_cast<size_t>(pos) * kAudioChannels;
            if (!sink.push_audio_pcm(p, n, cursor_ns)) {
                audio_failed.store(true, std::memory_order_release);
                break;
            }
            cursor_ns += frames_to_ns(n, kAudioRate);
            pos += n;
        }
        sink.finish_audio();
    });

    // --- video loop: sample the source backward on a fps grid --------------
    const int64_t fdur = 1'000'000'000LL / kFps;
    int64_t emitted = 0;
    bool video_aborted = false;
    for (int64_t t = 0; t < dur_ns; t += fdur) {
        if (cancel.load(std::memory_order_acquire)) { video_aborted = true; break; }
        int64_t src_t = dur_ns - 1 - t;
        if (src_t < 0) src_t = 0;
        CachedFrame f{};
        if (auto rc = vsrc.get_frame_at(ClockTime(src_t), f); !rc) {
            video_aborted = true;
            break;
        }
        sink.push_frame(f, t);
        ++emitted;
        if (progress) progress(static_cast<double>(t) / dur_ns);
    }
    sink.finish_video();
    if (audio_thread.joinable()) audio_thread.join();

    // --- wait for the muxer to finalise ------------------------------------
    const Result<void> fin = sink.await_finalize(std::chrono::seconds(20));

    std::string err;
    bool ok_done = false;
    if (video_aborted) {
        err = "reverse: aborted";
    } else if (audio_failed.load(std::memory_order_acquire)) {
        err = "reverse: audio worker failed";
    } else if (!fin) {
        err = fin.error().message();
    } else {
        // Atomically publish the completed file onto the rendition path. The mux
        // fd may still be open (the sink tears down at scope exit) — renaming an
        // open file is safe on POSIX/Android: it only swaps the directory entry,
        // the fd keeps writing to the same inode.
        std::error_code ec;
        std::filesystem::rename(tmp_path, output_path, ec);
        if (ec) {
            err = "reverse: publish rename failed: " + ec.message();
        } else {
            ok_done = true;
        }
    }
    AVF_INFO(TAG, "reverse done: ok=%d frames=%lld %s", ok_done, (long long)emitted,
             ok_done ? output_path.c_str() : err.c_str());

    // Never leave a partial file behind: on any failure/cancel the temp file is
    // removed, and `output_path` was never written (we only rename onto it on
    // success), so prepare()'s fail-fast can't pick up a truncated rendition.
    if (!ok_done) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }

    // Close the frame source BEFORE the sink tears down the shared GL context.
    vsrc.close();
    if (progress && ok_done) progress(1.0);
    if (ok_done) return ok();
    return fail(ErrorCode::InvalidState, err);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
