// BaseParser — byte-stream framer. Parses arbitrary chunks of bytes into
// codec-level frames (NALUs / AU / packets). Subclasses implement a
// state-machine in `handle_input`.
#pragma once

#include "avf/base/base_transform.h"

namespace avf {

class BaseParser : public BaseTransform {
 public:
    explicit BaseParser(std::string name);

 protected:
    virtual FlowReturn handle_input(const BufferPtr& bytes) = 0;
    FlowReturn finish_frame(BufferPtr framed);
};

}  // namespace avf
