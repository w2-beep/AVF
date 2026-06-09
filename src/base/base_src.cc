#include "avf/base/base_src.h"

namespace avf {

BaseSrc::BaseSrc(std::string name) : Element(std::move(name)) {
    src_pad_ = add_pad("src", PadDirection::Src);
}

FlowReturn BaseSrc::fill(int64_t /*offset*/, size_t /*size*/, BufferPtr* /*out*/) {
    return FlowReturn::NotSupported;
}

}  // namespace avf
