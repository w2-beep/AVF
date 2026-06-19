// AndroidAudioSink — terminal audio consumer backed by Oboe.
//
// Accepts S16 interleaved PCM buffers (caps:
//   audio/x-raw, format=S16LE, rate=<int>, channels=<int>, layout=interleaved).
// Drains them into an SPSC ring buffer; Oboe's high-priority audio callback
// pulls from the ring and writes to the hardware.
//
// The sink also owns the AndroidAudioClock so it can serve as the master clock
// for the pipeline.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <memory>
#include <mutex>

#include "avf/base/base_sink.h"
#include "avf/core/event.h"
#include "avf/platforms/android/android_audio_clock.h"
#include "avf/platforms/android/ring_buffer.h"

namespace oboe {
class AudioStream;
class AudioStreamBuilder;
enum class DataCallbackResult : int32_t;
}  // namespace oboe

namespace avf {
namespace android {

class AndroidAudioSink final : public BaseSink {
public:
    explicit AndroidAudioSink(std::string name);
    ~AndroidAudioSink() override;

    // Exposed so the application (or a Player facade) can install this sink's
    // clock onto the Pipeline.
    [[nodiscard]] AndroidAudioClock* audio_clock() const noexcept { return clock_.get(); }

    [[nodiscard]] ClockTime current_position() const noexcept;

    // Override default ring capacity (bytes, must be power of two).
    // Must be called before Ready state.
    void set_ring_capacity(size_t bytes_pow2) noexcept { ring_capacity_ = bytes_pow2; }

    // Optional explicit format. If unset, format is derived from the first
    // CAPS event arriving on the sink pad.
    void set_format(int32_t sample_rate, int32_t channels) noexcept {
        sample_rate_  = sample_rate;
        channels_     = channels;
        format_known_ = true;
    }

    // External (pull-mode) feed (ADR-0007). Write interleaved S16 PCM directly
    // into the ring, bypassing the pad/push path: the audio timeline mixer
    // produces timeline-continuous PCM (gaps = silence) on its own thread and
    // the Oboe callback drains the ring as the master clock. Single-producer:
    // only ONE thread may call write_external. Returns bytes accepted (may be
    // < bytes when the ring is full; the caller retries — that is the
    // back-pressure that paces the mixer). flush_external drops buffered audio
    // (e.g. on seek) and must be called while no write_external is in flight.
    size_t write_external(const void* data, size_t bytes) noexcept;
    void   flush_external() noexcept;

    // Free space (bytes) currently available in the ring. Lets the pull producer
    // pre-stage ("prime") PCM up to ring-full while paused without spinning on a
    // full ring. Safe to call from the single producer thread.
    [[nodiscard]] size_t writable_external() const noexcept;

protected:
    // Element state hooks.
    StateChangeReturn change_state_null_to_ready()     override;
    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_playing_to_paused() override;
    StateChangeReturn change_state_paused_to_ready()   override;
    StateChangeReturn change_state_ready_to_null()     override;

    // BaseSink hooks.
    FlowReturn preroll(const BufferPtr& buffer) override;
    FlowReturn render(const BufferPtr& buffer)  override;

private:
    void install_pad_callbacks();
    bool open_stream();
    void close_stream();
    bool handle_caps(const CapsPtr& caps);

    static FlowReturn on_chain(Pad* pad, BufferPtr buffer);
    static bool       on_event(Pad* pad, EventPtr event);

    // Oboe callback bridge — declared as a class member of a tiny helper to
    // avoid pulling oboe headers into this header.
    class OboeBridge;

    std::unique_ptr<OboeBridge>            bridge_;
    std::unique_ptr<AndroidAudioClock>     clock_;
    std::unique_ptr<SpscByteRing>          ring_;
    std::atomic<oboe::AudioStream*>        stream_{nullptr};

    size_t   ring_capacity_ = 1u << 20;  // 1 MiB default (~2.7s @ 48k stereo s16)
    int32_t  sample_rate_   = 48000;
    int32_t  channels_      = 2;
    bool     format_known_  = false;
    std::atomic<bool>     eos_seen_{false};
    std::atomic<uint64_t> render_count_{0};
    std::atomic<uint64_t> drop_bytes_{0};

    mutable std::mutex pos_mu_;
    Segment            segment_{};
    ClockTime          last_render_pts_{kClockTimeNone};

    // Set on FlushStop, cleared by the first successful render() that pushes AsyncDone(this, seqnum).
    std::atomic<bool>      pending_async_done_{false};
    std::atomic<uint32_t>  last_flush_seqnum_{0};

    // Anti-click fade envelope (declick). requestPause()/requestStart() park /
    // resume the DAC mid-waveform at an arbitrary amplitude, so a hard stop/start
    // snaps the speaker cone and produces an audible "pop". The Oboe callback
    // multiplies its output by a gain that ramps toward `fade_target_` (1.0 =
    // playing, 0.0 = silent) by `fade_step_` per frame (a ~kFadeMs ramp, set in
    // open_stream), so pause fades OUT before the hardware pause and resume fades
    // IN from silence; a seek (FlushStart) also
    // re-arms the fade-in. `fade_gain_` mirrors the callback's current gain so
    // the pause transition can wait for the fade-out to finish before pausing.
    std::atomic<float> fade_target_{0.0f};  // 1.0 playing, 0.0 paused/pre-start
    std::atomic<float> fade_gain_{0.0f};    // callback-current gain (for the wait)
    std::atomic<float> fade_step_{0.0f};    // per-frame increment, set in open_stream
    std::atomic<bool>  fade_reset_{false};  // snap gain to 0 on next callback (fade-in)
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
