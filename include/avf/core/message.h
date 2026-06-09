// Message — out-of-band notification posted by any element to the Bus. The
// application reads them asynchronously; chain functions must never block on
// messages.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "avf/core/clock_time.h"
#include "avf/core/error.h"
#include "avf/core/intrusive_ptr.h"
#include "avf/core/mini_object.h"

namespace avf {

class Element;

enum class MessageType : uint32_t {
    Unknown = 0,
    Error,
    Warning,
    Info,
    StateChanged,
    AsyncDone,
    Eos,
    Tag,
    Qos,
    StreamStatus,
    Element,
    DeviceAdded,
    DeviceRemoved,
    SeekDone,
};

enum class State : uint32_t;  // forward decl from element.h

class Message;
using MessagePtr = IntrusivePtr<Message>;

class Message : public MiniObject {
 public:
    Message(MessageType type, ::avf::Element* source)
        : type_(type), source_(source) {}

    [[nodiscard]] MessageType    type()   const noexcept { return type_; }
    [[nodiscard]] ::avf::Element* source() const noexcept { return source_; }

    static MessagePtr make_error(::avf::Element* src, Error err);
    static MessagePtr make_warning(::avf::Element* src, Error warn);
    static MessagePtr make_info(::avf::Element* src, std::string text);
    static MessagePtr make_eos(::avf::Element* src);
    static MessagePtr make_async_done(::avf::Element* src,
                                      uint32_t        seqnum = 0);
    static MessagePtr make_state_changed(::avf::Element* src, State from, State to);
    static MessagePtr make_seek_done(::avf::Element* src, bool success,
                                     ClockTime landed_position,
                                     uint32_t  seqnum = 0);

    [[nodiscard]] const Error&       error_payload() const noexcept { return error_; }
    [[nodiscard]] const std::string& text()          const noexcept { return text_; }
    [[nodiscard]] uint32_t           state_from()    const noexcept { return state_from_; }
    [[nodiscard]] uint32_t           state_to()      const noexcept { return state_to_; }
    [[nodiscard]] bool               seek_success()  const noexcept { return seek_success_; }
    [[nodiscard]] ClockTime          seek_position() const noexcept { return seek_position_; }
    [[nodiscard]] uint32_t           seqnum()        const noexcept { return seqnum_; }

 private:
    MessageType    type_;
    ::avf::Element* source_;
    Error          error_;
    std::string    text_;
    uint32_t       state_from_ = 0;
    uint32_t       state_to_   = 0;
    bool           seek_success_  = false;
    ClockTime      seek_position_ = kClockTimeNone;
    uint32_t       seqnum_        = 0;
};

}  // namespace avf
