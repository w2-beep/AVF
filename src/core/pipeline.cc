#include "avf/core/pipeline.h"

#include "avf/system/bus.h"
#include "avf/system/clock.h"
#include "avf/system/system_clock.h"

namespace avf {

Pipeline::Pipeline(std::string name)
    : Bin(std::move(name)),
      owned_bus_(std::make_unique<Bus>()),
      owned_clock_(std::make_unique<SystemClock>()) {
    set_bus(owned_bus_.get());
    set_clock(owned_clock_.get());
}

Pipeline::~Pipeline() = default;

Clock* Pipeline::select_clock() noexcept { return owned_clock_.get(); }

StateChangeReturn Pipeline::change_state_ready_to_paused() {
    // Ensure all children inherit bus / clock from us before propagating.
    for (const auto& child : children()) {
        child->set_bus(bus());
        child->set_clock(clock());
    }
    return Bin::change_state_ready_to_paused();
}

StateChangeReturn Pipeline::change_state_paused_to_playing() {
    base_time_ = clock() ? clock()->now() : kClockTimeNone;
    return Bin::change_state_paused_to_playing();
}

StateChangeReturn Pipeline::change_state_playing_to_paused() {
    auto rc    = Bin::change_state_playing_to_paused();
    base_time_ = kClockTimeNone;
    return rc;
}

}  // namespace avf
