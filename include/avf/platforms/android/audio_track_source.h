// AudioTrackSource — a single clip's random-access audio provider.
//
// The audio mirror of VideoTrackSource (ADR-0002/0003/0005/0007): the leaf of the
// editing core's by-time AUDIO pull tree. Given a source-time it decodes the
// clip with MediaCodec (an internal FfmpegDemux -> AndroidAudioDecoder graph),
// resamples the PCM into the canonical mixing domain (48 kHz, stereo, float32
// interleaved; libswresample) and hands it out as fixed-size blocks. The Mixer
// (and, for export, the lockstep loop) pulls it by direct method call — it is
// NOT a pipeline Element and has no pads on the editing-core side.
//
// Symmetry with VideoTrackSource:
//   - get_block_at(T)  ~ get_frame_at(T): seek + decode, return the block at T.
//   - advance_next()   ~ advance_next(): stream the next block forward, no seek.
// Audio is continuous (no GOP/cache, no frame stepping), so it re-chunks decoded
// PCM into uniform canonical blocks instead of caching textures.
//
// Threading: the pull methods BLOCK (they drive the codec). Call them on the
// audio mix worker, never the UI thread. Single-flight, like VideoTrackSource.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"

namespace avf {
namespace android {

// Audio decode backend selector (ADR-0047). `Auto` resolves to `Software`.
// Software = FfmpegAudioDecoder (libavcodec); Hardware = AndroidAudioDecoder
// (MediaCodec). Software is the default: it has no hardware create/flush warmup
// silence and is deterministic across devices (issue 0027).
enum class AudioDecodeMode : uint8_t { Auto = 0, Software = 1, Hardware = 2 };

// Canonical audio mixing domain (ADR-0007). All AudioTrackSource output and all
// Mixer math is in this format; the sink converts it to the device format.
constexpr int      kAudioRate     = 48000;
constexpr int      kAudioChannels = 2;
constexpr int64_t  kAudioBlockFrames = 1024;  // ~21 ms @ 48 kHz, summing unit

// Forward-skip window for AudioTrackSource::get_block_at. When the target is at
// or after the current decode position but within this many ns, the seek is
// served by discarding the FIFO prefix (skip_to) instead of a full
// flush + demux seek. This covers the prime pre-roll -> main-read step
// (~stretch preroll = 120 ms) that otherwise triggers a second seek which can
// race the demux's park-on-EOF.
constexpr int64_t    kAudioForwardSkipNs = 500'000'000;  // 500 ms

// Upper bound for demux->wait_seek_applied() during AudioTrackSource::get_block_at.
// A normal demux seek lands in tens of ms; this only exists so a lost FLUSH_STOP
// can never park the audio worker forever (the seek still applies via the demux's
// own commit point, so the timeout is pure insurance).
constexpr int        kAudioSeekTimeoutMs = 2000;

// One block of canonical audio (the audio analog of CachedFrame). `samples` is
// interleaved float32, kAudioChannels per frame, `frames` frames (== samples /
// kAudioChannels). A silent gap carries frames>0 with samples all-zero (or
// empty, treated as zero) and silent=true. EOS is signalled out-of-band.
struct AudioBlock {
    std::vector<float> samples;            // interleaved, kAudioChannels-major
    int64_t            frames = 0;         // frames (samples per channel)
    ClockTime          pts{kClockTimeNone};
    bool               silent = false;
};

class AudioTrackSource {
public:
    explicit AudioTrackSource(std::string name);
    ~AudioTrackSource();

    AudioTrackSource(const AudioTrackSource&)            = delete;
    AudioTrackSource& operator=(const AudioTrackSource&) = delete;

    // Configuration (call before open()). Mutually exclusive (mirrors demux).
    void set_source_url(std::string url);
    void set_source_fd(int fd);

    // Select the audio decode backend (ADR-0047). Must be called before open();
    // the decoder is instantiated there. Defaults to Software.
    void set_decode_mode(AudioDecodeMode mode);

    Result<void> open();
    void         close();

    // Seek to source_time and return the first canonical block at/after it.
    Result<void> get_block_at(ClockTime source_time, AudioBlock& out);
    // Next canonical block in order; sets reached_eos at end of stream (and
    // leaves `out` with whatever tail frames remained, possibly 0).
    Result<void> advance_next(AudioBlock& out, bool& reached_eos);

    [[nodiscard]] ClockTime          duration() const noexcept;
    [[nodiscard]] bool               has_audio() const noexcept;
    [[nodiscard]] const std::string& name() const noexcept;

private:
    // Body of advance_next() assuming impl_->get_mu is already held (so the
    // seek path in get_block_at can chain into it without re-locking the
    // non-recursive mutex and dead-locking the mix worker).
    Result<void> advance_next_locked(AudioBlock& out, bool& reached_eos);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
