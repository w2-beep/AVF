#include "avf/base/base_encoder.h"

namespace avf {

BaseEncoder::BaseEncoder(std::string name) : BaseTransform(std::move(name)) {}

FlowReturn BaseEncoder::finish_packet(BufferPtr encoded_packet) {
    if (!src_pad_) return FlowReturn::Error;
    return src_pad_->push(std::move(encoded_packet));
}

}  // namespace avf
