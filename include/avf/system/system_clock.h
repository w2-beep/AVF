// SystemClock — clock backed by std::chrono::steady_clock. Monotonic, never
// jumps. Default choice for non-A/V-synchronized pipelines.
#pragma once

#include "avf/system/clock.h"

namespace avf {

class SystemClock final : public Clock {
 public:
    SystemClock();

    [[nodiscard]] ClockTime now() const noexcept override;
    ClockTime              wait_until(ClockTime target_time) override;
    [[nodiscard]] const std::string& name() const noexcept override;
};

}  // namespace avf
