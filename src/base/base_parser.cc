#include "avf/base/base_parser.h"

namespace avf {

BaseParser::BaseParser(std::string name) : BaseTransform(std::move(name)) {}

FlowReturn BaseParser::finish_frame(BufferPtr framed) {
    if (!src_pad_) return FlowReturn::Error;
    return src_pad_->push(std::move(framed));
}

}  // namespace avf
