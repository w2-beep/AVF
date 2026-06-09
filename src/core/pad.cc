#include "avf/core/pad.h"

#include <utility>

#include "avf/core/element.h"
#include "avf/core/logger.h"

namespace avf {

Pad::Pad(std::string name, PadDirection direction, Element* owner)
    : name_(std::move(name)), direction_(direction), owner_(owner) {}

CapsPtr Pad::current_caps() const noexcept {
    std::lock_guard<std::mutex> lock(caps_mutex_);
    return current_caps_;
}

void Pad::set_current_caps(CapsPtr caps) noexcept {
    std::lock_guard<std::mutex> lock(caps_mutex_);
    current_caps_ = std::move(caps);
}

Result<void> Pad::link(Pad* src, Pad* sink) {
    if (!src || !sink) return fail(ErrorCode::InvalidArgument, "null pad");
    if (src->direction_ != PadDirection::Src || sink->direction_ != PadDirection::Sink) {
        return fail(ErrorCode::LinkFailed, "direction mismatch");
    }
    if (src->peer_ || sink->peer_) {
        return fail(ErrorCode::AlreadyExists, "pad already linked");
    }
    src->peer_  = sink;
    sink->peer_ = src;

    // Replay sticky events (Caps / Segment / StreamStart / Tag) that were
    // emitted before this link existed. Without this, a decoder downstream
    // would never receive its Caps event and would refuse to start its codec.
    std::vector<EventPtr> replay;
    {
        std::lock_guard<std::mutex> lk(src->sticky_mutex_);
        replay = src->sticky_events_;
    }
    if (sink->event_fn_) {
        for (auto& ev : replay) {
            if (ev) sink->event_fn_(sink, ev);  // share reference; sticky keeps original
        }
    }
    return ok();
}

void Pad::unlink(Pad* src, Pad* sink) {
    if (src && src->peer_ == sink) src->peer_ = nullptr;
    if (sink && sink->peer_ == src) sink->peer_ = nullptr;
}

FlowReturn Pad::push(BufferPtr buffer) {
    if (direction_ != PadDirection::Src) return FlowReturn::Error;
    Pad* sink_pad = peer_;
    if (!sink_pad) return FlowReturn::NotLinked;
    if (!sink_pad->chain_fn_) return FlowReturn::NotSupported;
    return sink_pad->chain_fn_(sink_pad, std::move(buffer));
}

FlowReturn Pad::pull(BufferPtr& out) {
    if (direction_ != PadDirection::Sink) return FlowReturn::Error;
    Pad* src_pad = peer_;
    if (!src_pad) return FlowReturn::NotLinked;
    if (!src_pad->getrange_fn_) return FlowReturn::NotSupported;
    return src_pad->getrange_fn_(src_pad, out);
}

bool Pad::is_sticky_type(EventType t) noexcept {
    switch (t) {
        case EventType::StreamStart:
        case EventType::Caps:
        case EventType::Segment:
        case EventType::Tag:
            return true;
        default:
            return false;
    }
}

void Pad::store_sticky_locked(const EventPtr& ev) {
    const EventType t = ev->type();
    for (auto& slot : sticky_events_) {
        if (slot && slot->type() == t) { slot = ev; return; }
    }
    sticky_events_.push_back(ev);
}

bool Pad::send_event(EventPtr event) {
    if (!event) return false;
    // Cache sticky events on src pads so future links can replay them.
    if (direction_ == PadDirection::Src && is_sticky_type(event->type())) {
        std::lock_guard<std::mutex> lk(sticky_mutex_);
        store_sticky_locked(event);
    }
    Pad* target = peer_;
    if (!target) return false;
    if (!target->event_fn_) return false;
    return target->event_fn_(target, std::move(event));
}

bool Pad::peer_query(Query* query) {
    Pad* target = peer_;
    if (!target || !query) return false;
    if (!target->query_fn_) return false;
    return target->query_fn_(target, query);
}

}  // namespace avf
