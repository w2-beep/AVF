#include "avf/core/element.h"

#include "avf/core/message.h"
#include "avf/system/bus.h"

namespace avf {

const char* to_string(State s) noexcept {
    switch (s) {
        case State::Null:    return "Null";
        case State::Ready:   return "Ready";
        case State::Paused:  return "Paused";
        case State::Playing: return "Playing";
    }
    return "?";
}

Element::Element(std::string name) : name_(std::move(name)) {}
Element::~Element() = default;

Pad* Element::add_pad(std::string name, PadDirection direction) {
    pads_.emplace_back(std::make_unique<Pad>(std::move(name), direction, this));
    return pads_.back().get();
}

Pad* Element::find_pad(const std::string& name) const {
    for (const auto& p : pads_) {
        if (p->name() == name) return p.get();
    }
    return nullptr;
}

namespace {

// Adjacent state pair => index for transition table. State is a 2-bit value.
constexpr uint32_t pair_index(State from, State to) {
    return (static_cast<uint32_t>(from) << 2) | static_cast<uint32_t>(to);
}

bool is_adjacent(State from, State to) {
    const int diff = static_cast<int>(to) - static_cast<int>(from);
    return diff == 1 || diff == -1;
}

}  // namespace

StateChangeReturn Element::step_state(State current, State next) {
    switch (pair_index(current, next)) {
        case pair_index(State::Null,    State::Ready):   return change_state_null_to_ready();
        case pair_index(State::Ready,   State::Paused):  return change_state_ready_to_paused();
        case pair_index(State::Paused,  State::Playing): return change_state_paused_to_playing();
        case pair_index(State::Playing, State::Paused):  return change_state_playing_to_paused();
        case pair_index(State::Paused,  State::Ready):   return change_state_paused_to_ready();
        case pair_index(State::Ready,   State::Null):    return change_state_ready_to_null();
        default: return StateChangeReturn::Failure;
    }
}

StateChangeReturn Element::change_state(State target) {
    std::lock_guard<std::mutex> lock(state_lock_);

    State current = current_state();
    if (current == target) return StateChangeReturn::Success;

    StateChangeReturn last = StateChangeReturn::Success;

    while (current != target) {
        State next;
        if (static_cast<int>(target) > static_cast<int>(current)) {
            next = static_cast<State>(static_cast<uint32_t>(current) + 1);
        } else {
            next = static_cast<State>(static_cast<uint32_t>(current) - 1);
        }
        if (!is_adjacent(current, next)) return StateChangeReturn::Failure;

        const StateChangeReturn rc = step_state(current, next);
        if (rc == StateChangeReturn::Failure) {
            return StateChangeReturn::Failure;
        }
        state_.store(static_cast<uint32_t>(next), std::memory_order_release);
        post_message(Message::make_state_changed(this, current, next));
        last    = rc;
        current = next;
    }
    return last;
}

void Element::post_message(MessagePtr message) {
    if (bus_ && message) bus_->post(std::move(message));
}

}  // namespace avf
