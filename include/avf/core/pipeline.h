// Pipeline — top-level Bin. Owns the Bus and selects the Clock used for
// synchronization. `base_time` is captured on PAUSED -> PLAYING and shared by
// all sinks.
#pragma once

#include <memory>

#include "avf/core/bin.h"
#include "avf/core/clock_time.h"

namespace avf {

class Bus;
class Clock;

class Pipeline : public Bin {
 public:
    explicit Pipeline(std::string name);
    ~Pipeline() override;

    [[nodiscard]] Bus*   bus_object() const noexcept { return owned_bus_.get(); }
    [[nodiscard]] Clock* select_clock() noexcept;

    [[nodiscard]] ClockTime base_time() const noexcept { return base_time_; }

 protected:
    StateChangeReturn change_state_ready_to_paused()    override;
    StateChangeReturn change_state_paused_to_playing()  override;
    StateChangeReturn change_state_playing_to_paused()  override;

 private:
    std::unique_ptr<Bus>   owned_bus_;
    std::unique_ptr<Clock> owned_clock_;
    ClockTime              base_time_ = kClockTimeNone;
};

}  // namespace avf
