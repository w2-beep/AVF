#include "avf/core/message.h"

#include "avf/core/element.h"

namespace avf {

MessagePtr Message::make_error(::avf::Element* src, Error err) {
    auto m   = MessagePtr(new Message(MessageType::Error, src), /*add_ref=*/false);
    m->error_ = std::move(err);
    return m;
}

MessagePtr Message::make_warning(::avf::Element* src, Error warn) {
    auto m   = MessagePtr(new Message(MessageType::Warning, src), /*add_ref=*/false);
    m->error_ = std::move(warn);
    return m;
}

MessagePtr Message::make_info(::avf::Element* src, std::string text) {
    auto m  = MessagePtr(new Message(MessageType::Info, src), /*add_ref=*/false);
    m->text_ = std::move(text);
    return m;
}

MessagePtr Message::make_eos(::avf::Element* src) {
    return MessagePtr(new Message(MessageType::Eos, src), /*add_ref=*/false);
}

MessagePtr Message::make_async_done(::avf::Element* src, uint32_t seqnum) {
    auto m      = MessagePtr(new Message(MessageType::AsyncDone, src),
                             /*add_ref=*/false);
    m->seqnum_  = seqnum;
    return m;
}

MessagePtr Message::make_state_changed(::avf::Element* src, State from, State to) {
    auto m         = MessagePtr(new Message(MessageType::StateChanged, src), /*add_ref=*/false);
    m->state_from_ = static_cast<uint32_t>(from);
    m->state_to_   = static_cast<uint32_t>(to);
    return m;
}

MessagePtr Message::make_seek_done(::avf::Element* src, bool success,
                                   ClockTime landed_position,
                                   uint32_t  seqnum) {
    auto m              = MessagePtr(new Message(MessageType::SeekDone, src),
                                     /*add_ref=*/false);
    m->seek_success_    = success;
    m->seek_position_   = landed_position;
    m->seqnum_          = seqnum;
    return m;
}

}  // namespace avf
