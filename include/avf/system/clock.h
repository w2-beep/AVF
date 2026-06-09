// Clock — abstract synchronization source. Concrete clocks: SystemClock,
// AudioClock, NetworkClock, ManualClock (for tests).
#pragma once

#include <cstdint>
#include <string>

#include "avf/core/clock_time.h"

namespace avf {

class Clock {
 public:
    virtual ~Clock() = default;

    [[nodiscard]] virtual ClockTime now() const noexcept = 0;

    // Blocks the calling thread until `target_time` is reached (or returns
    // immediately if already past). Returns the actual wakeup time.
    virtual ClockTime wait_until(ClockTime target_time) = 0;

    [[nodiscard]] virtual const std::string& name() const noexcept = 0;

    // Optional rate-locked anchor. Implementations backed by a hardware
    // device clock (audio output, video capture, PTP, …) override this to
    // expose the most recent (system_ns, frame_pos, frame_rate_hz) sample.
    // Downstream sinks use the anchor to PLL-correct their pacing against
    // device-clock drift relative to CLOCK_MONOTONIC. Default: no anchor.
    //
    // Must be safe to call from per-frame render paths (non-blocking).
    virtual bool sync_anchor(int64_t* /*out_system_ns*/,
                             int64_t* /*out_frame_pos*/,
                             int32_t* /*out_sample_rate*/) const noexcept {
        return false;
    }
};

}  // namespace avf
