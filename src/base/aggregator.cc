#include "avf/base/aggregator.h"

namespace avf {

Aggregator::Aggregator(std::string name) : Element(std::move(name)) {
    src_pad_ = add_pad("src", PadDirection::Src);
}

Pad* Aggregator::request_sink_pad(std::string name) {
    auto* pad = add_pad(std::move(name), PadDirection::Sink);
    sink_pads_.push_back(pad);
    return pad;
}

FlowReturn Aggregator::finish_buffer(BufferPtr buffer) {
    if (!src_pad_) return FlowReturn::Error;
    return src_pad_->push(std::move(buffer));
}

}  // namespace avf
