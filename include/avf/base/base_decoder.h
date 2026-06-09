// BaseDecoder — decoder scaffolding. Accepts encoded packets, produces raw
// frames. Subclasses implement set_format / handle_frame / drain.
#pragma once

#include "avf/base/base_transform.h"

namespace avf {

class BaseDecoder : public BaseTransform {
 public:
    explicit BaseDecoder(std::string name);

 protected:
    virtual Result<void> set_format(const CapsPtr& caps)                = 0;
    virtual FlowReturn   handle_frame(const BufferPtr& encoded_packet)  = 0;
    virtual Result<void> drain()                                        { return ok(); }

    // Subclasses call this with a fully-decoded frame to push downstream.
    FlowReturn finish_frame(BufferPtr decoded_frame);
};

}  // namespace avf
