#include "avf/base/base_decoder.h"

#include <utility>

#include "avf/core/event.h"
#include "avf/core/message.h"

namespace avf {

BaseDecoder::BaseDecoder(std::string name) : BaseTransform(std::move(name)) {
    sink_pad_->set_chain_fn([](Pad* pad, BufferPtr buffer) -> FlowReturn {
        auto* self = static_cast<BaseDecoder*>(pad->owner());
        if (!self) return FlowReturn::Error;
        return self->handle_frame(buffer);
    });

    sink_pad_->set_event_fn([](Pad* pad, EventPtr event) -> bool {
        auto* self = static_cast<BaseDecoder*>(pad->owner());
        if (!self || !event) return false;

        switch (event->type()) {
            case EventType::Caps: {
                auto rc = self->set_format(event->caps());
                if (!rc) {
                    self->post_message(Message::make_error(self, rc.error()));
                    return false;
                }
                // Do NOT forward upstream's encoded-format CAPS downstream:
                // subclasses emit their own raw-format CAPS once the codec
                // produces the first decoded frame.
                return true;
            }
            case EventType::Eos:
                self->drain();
                if (self->src_pad_) {
                    return self->src_pad_->send_event(std::move(event));
                }
                return true;
            default:
                // Pass-through for Segment / FlushStart / FlushStop / Tag /
                // StreamStart and any custom events.
                if (self->src_pad_) {
                    return self->src_pad_->send_event(std::move(event));
                }
                return true;
        }
    });
}

FlowReturn BaseDecoder::finish_frame(BufferPtr decoded_frame) {
    if (!src_pad_) return FlowReturn::Error;
    return src_pad_->push(std::move(decoded_frame));
}

}  // namespace avf
