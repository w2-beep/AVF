// BaseSink — terminal consumer. Subclasses implement `preroll` (called once
// during PAUSED for the first buffer) and `render` (called for every buffer
// thereafter). The base class handles clock waiting & QoS feedback.
#pragma once

#include "avf/core/buffer.h"
#include "avf/core/element.h"
#include "avf/core/pad.h"

namespace avf {

class BaseSink : public Element {
 public:
    explicit BaseSink(std::string name);

    [[nodiscard]] Pad* sink_pad() const noexcept { return sink_pad_; }

 protected:
    virtual FlowReturn preroll(const BufferPtr& buffer) { return FlowReturn::Ok; }
    virtual FlowReturn render(const BufferPtr& buffer)  = 0;

    Pad* sink_pad_ = nullptr;
};

}  // namespace avf
