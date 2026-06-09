// Element — base class for every node in a pipeline. Holds pads, properties,
// state, and the link to a clock and bus.
//
// Subclasses normally don't inherit from Element directly; they pick one of
// the L3 base classes (`BaseSrc`, `BaseSink`, `BaseTransform`, ...).
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "avf/core/buffer.h"
#include "avf/core/event.h"
#include "avf/core/pad.h"
#include "avf/core/property.h"
#include "avf/core/query.h"
#include "avf/core/result.h"

namespace avf {

class Bus;
class Clock;
class Element;
class Message;
using MessagePtr = IntrusivePtr<Message>;
using ElementPtr = std::shared_ptr<Element>;

enum class State : uint32_t {
    Null    = 0,
    Ready   = 1,
    Paused  = 2,
    Playing = 3,
};

enum class StateChangeReturn : int {
    Success = 0,
    Async,
    Failure,
    NoPreroll,
};

const char* to_string(State s) noexcept;

class Element {
 public:
    explicit Element(std::string name);
    virtual ~Element();

    Element(const Element&)            = delete;
    Element& operator=(const Element&) = delete;

    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    void set_name(std::string name) { name_ = std::move(name); }

    // Pads
    Pad* add_pad(std::string name, PadDirection direction);
    [[nodiscard]] Pad* find_pad(const std::string& name) const;
    [[nodiscard]] const std::vector<std::unique_ptr<Pad>>& pads() const noexcept { return pads_; }

    // State machine
    [[nodiscard]] State current_state() const noexcept {
        return static_cast<State>(state_.load(std::memory_order_acquire));
    }
    StateChangeReturn change_state(State target);

    // Bus / clock wiring (typically set by the owning Pipeline).
    void set_bus(Bus* bus) noexcept   { bus_ = bus; }
    [[nodiscard]] Bus* bus()  const noexcept { return bus_; }

    void set_clock(Clock* clock) noexcept { clock_ = clock; }
    [[nodiscard]] Clock* clock() const noexcept { return clock_; }

    // Properties
    [[nodiscard]] PropertyTable& properties() noexcept { return properties_; }
    [[nodiscard]] const PropertyTable& properties() const noexcept { return properties_; }

    // Post a message to the bus, if any.
    void post_message(MessagePtr message);

 protected:
    // Subclass extension points. The default implementations succeed without
    // doing anything; concrete elements override.
    virtual StateChangeReturn change_state_null_to_ready()      { return StateChangeReturn::Success; }
    virtual StateChangeReturn change_state_ready_to_paused()    { return StateChangeReturn::Success; }
    virtual StateChangeReturn change_state_paused_to_playing()  { return StateChangeReturn::Success; }
    virtual StateChangeReturn change_state_playing_to_paused()  { return StateChangeReturn::Success; }
    virtual StateChangeReturn change_state_paused_to_ready()    { return StateChangeReturn::Success; }
    virtual StateChangeReturn change_state_ready_to_null()      { return StateChangeReturn::Success; }

 private:
    StateChangeReturn step_state(State current, State next);

    std::string                       name_;
    std::vector<std::unique_ptr<Pad>> pads_;
    std::atomic<uint32_t>             state_{static_cast<uint32_t>(State::Null)};
    Bus*                              bus_   = nullptr;
    Clock*                            clock_ = nullptr;
    PropertyTable                     properties_;
    std::mutex                        state_lock_;
};

}  // namespace avf
