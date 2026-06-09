#include "avf/core/event.h"

namespace avf {

EventPtr Event::make_stream_start(std::string stream_id) {
    auto e = EventPtr(new Event(EventType::StreamStart), /*add_ref=*/false);
    e->stream_id_ = std::move(stream_id);
    return e;
}

EventPtr Event::make_caps(CapsPtr caps) {
    auto e = EventPtr(new Event(EventType::Caps), /*add_ref=*/false);
    e->caps_ = std::move(caps);
    return e;
}

EventPtr Event::make_segment(Segment segment) {
    auto e = EventPtr(new Event(EventType::Segment), /*add_ref=*/false);
    e->segment_ = segment;
    return e;
}

EventPtr Event::make_eos() {
    return EventPtr(new Event(EventType::Eos), /*add_ref=*/false);
}

EventPtr Event::make_flush_start() {
    return EventPtr(new Event(EventType::FlushStart), /*add_ref=*/false);
}

EventPtr Event::make_flush_stop(bool reset_time) {
    auto e = EventPtr(new Event(EventType::FlushStop), /*add_ref=*/false);
    e->reset_time_ = reset_time;
    return e;
}

EventPtr Event::make_qos(QosInfo info) {
    auto e = EventPtr(new Event(EventType::Qos), /*add_ref=*/false);
    e->qos_ = info;
    return e;
}

}  // namespace avf
