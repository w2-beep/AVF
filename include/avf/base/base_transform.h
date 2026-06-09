// BaseTransform — 1-in / 1-out element. Subclasses implement either an in-
// place transform (`transform_in_place`) or an out-of-place transform
// (`transform`). The base class manages caps negotiation and passthrough.
#pragma once

#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/element.h"
#include "avf/core/pad.h"

namespace avf {

class BaseTransform : public Element {
 public:
    explicit BaseTransform(std::string name);

    [[nodiscard]] Pad* sink_pad() const noexcept { return sink_pad_; }
    [[nodiscard]] Pad* src_pad()  const noexcept { return src_pad_; }

 protected:
    virtual CapsPtr     transform_caps(PadDirection direction, const CapsPtr& caps) { return caps; }
    virtual FlowReturn  transform(const BufferPtr& input, BufferPtr* output)        { return FlowReturn::NotSupported; }
    virtual FlowReturn  transform_in_place(BufferPtr* buffer)                       { return FlowReturn::NotSupported; }

    Pad* sink_pad_ = nullptr;
    Pad* src_pad_  = nullptr;
};

}  // namespace avf
