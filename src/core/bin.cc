#include "avf/core/bin.h"

namespace avf {

Bin::Bin(std::string name) : Element(std::move(name)) {}

Result<void> Bin::add(ElementPtr child) {
    if (!child) return fail(ErrorCode::InvalidArgument, "null child");
    std::lock_guard<std::mutex> lock(children_lock_);
    if (name_index_.count(child->name())) {
        return fail(ErrorCode::AlreadyExists, "child name already in bin");
    }
    child->set_bus(bus());
    child->set_clock(clock());
    name_index_[child->name()] = children_.size();
    children_.push_back(std::move(child));
    return ok();
}

Result<void> Bin::remove(const std::string& name) {
    std::lock_guard<std::mutex> lock(children_lock_);
    auto it = name_index_.find(name);
    if (it == name_index_.end()) return fail(ErrorCode::NotFound, "no such child");
    children_.erase(children_.begin() + static_cast<long>(it->second));
    name_index_.erase(it);
    // Rebuild index to account for shifted positions.
    for (size_t i = 0; i < children_.size(); ++i) {
        name_index_[children_[i]->name()] = i;
    }
    return ok();
}

Element* Bin::find_child(const std::string& name) const {
    std::lock_guard<std::mutex> lock(children_lock_);
    auto it = name_index_.find(name);
    return it == name_index_.end() ? nullptr : children_[it->second].get();
}

StateChangeReturn Bin::propagate(State target, bool reverse_order) {
    std::vector<ElementPtr> snapshot;
    {
        std::lock_guard<std::mutex> lock(children_lock_);
        snapshot = children_;
    }

    const auto needs_change = [target, reverse_order](State cur) {
        const int c = static_cast<int>(cur);
        const int t = static_cast<int>(target);
        return reverse_order ? (c < t) : (c > t);
    };

    StateChangeReturn result = StateChangeReturn::Success;
    auto visit = [&](Element* el) -> bool {
        if (!needs_change(el->current_state())) return true;
        const auto rc = el->change_state(target);
        if (rc == StateChangeReturn::Failure) { result = rc; return false; }
        if (rc == StateChangeReturn::Async)   result = rc;
        return true;
    };

    if (reverse_order) {
        for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
            if (!visit(it->get())) return result;
        }
    } else {
        for (auto& c : snapshot) {
            if (!visit(c.get())) return result;
        }
    }
    return result;
}

// Upward transitions: from sink to src (children added later are downstream).
// Downward transitions: src to sink.
StateChangeReturn Bin::change_state_null_to_ready()     { return propagate(State::Ready,  /*reverse=*/true); }
StateChangeReturn Bin::change_state_ready_to_paused()   { return propagate(State::Paused, /*reverse=*/true); }
StateChangeReturn Bin::change_state_paused_to_playing() { return propagate(State::Playing,/*reverse=*/true); }
StateChangeReturn Bin::change_state_playing_to_paused() { return propagate(State::Paused, /*reverse=*/false); }
StateChangeReturn Bin::change_state_paused_to_ready()   { return propagate(State::Ready,  /*reverse=*/false); }
StateChangeReturn Bin::change_state_ready_to_null()     { return propagate(State::Null,   /*reverse=*/false); }

}  // namespace avf
