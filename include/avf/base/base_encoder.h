// BaseEncoder — encoder scaffolding. Accepts raw frames, produces encoded
// packets. Symmetric to BaseDecoder.
#pragma once

#include "avf/base/base_transform.h"

namespace avf {

class BaseEncoder : public BaseTransform {
 public:
    explicit BaseEncoder(std::string name);

 protected:
    virtual Result<void> set_format(const CapsPtr& caps)               = 0;
    virtual FlowReturn   handle_frame(const BufferPtr& raw_frame)      = 0;
    virtual Result<void> drain()                                       { return ok(); }

    FlowReturn finish_packet(BufferPtr encoded_packet);
};

}  // namespace avf
