#include "avf/system/system_clock.h"

#include <chrono>
#include <thread>

namespace avf {

SystemClock::SystemClock() = default;

ClockTime SystemClock::now() const noexcept {
    using clock_t = std::chrono::steady_clock;
    const auto since_epoch = clock_t::now().time_since_epoch();
    return ClockTime(std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count());
}

ClockTime SystemClock::wait_until(ClockTime target_time) {
    const auto now_time = now();
    if (target_time > now_time) {
        const auto delta = target_time - now_time;
        std::this_thread::sleep_for(std::chrono::nanoseconds(delta.nanoseconds()));
    }
    return now();
}

const std::string& SystemClock::name() const noexcept {
    static const std::string n = "system";
    return n;
}

}  // namespace avf
