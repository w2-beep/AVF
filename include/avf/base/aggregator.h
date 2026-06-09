// Aggregator — N-in / 1-out base class. Used by compositors, audio mixers,
// muxers. Synchronizes the input pads by timestamp and calls `aggregate()`
// when a frame from every input is ready (or marked EOS).
#pragma once

#include <vector>

#include "avf/core/buffer.h"
#include "avf/core/element.h"
#include "avf/core/pad.h"

namespace avf {

class Aggregator : public Element {
 public:
    explicit Aggregator(std::string name);

    Pad* request_sink_pad(std::string name);

    [[nodiscard]] Pad* src_pad() const noexcept { return src_pad_; }

 protected:
    virtual FlowReturn aggregate(bool eos_pending) = 0;
    FlowReturn finish_buffer(BufferPtr buffer);

    // link(上游.src_pad, 下游.sink_pad) —— 永远是上游的 src 接下游的 sink
    Pad*               src_pad_ = nullptr; // 1-out
    std::vector<Pad*>  sink_pads_; // N-in
};

}  // namespace avf
