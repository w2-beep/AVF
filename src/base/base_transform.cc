#include "avf/base/base_transform.h"

namespace avf {

BaseTransform::BaseTransform(std::string name) : Element(std::move(name)) {
    sink_pad_ = add_pad("sink", PadDirection::Sink);
    src_pad_  = add_pad("src",  PadDirection::Src);
}

}  // namespace avf
