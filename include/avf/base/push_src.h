// PushSrc — active source. The framework runs a dedicated task that calls
// `create()` in a loop and pushes the returned buffer downstream.
#pragma once

#include "avf/base/base_src.h"

namespace avf {

class PushSrc : public BaseSrc {
 public:
    explicit PushSrc(std::string name); // C++ explicit 关键字：禁止构造函数发生隐式转换。

 protected:
    virtual FlowReturn create(BufferPtr* out_buffer) = 0;
};

}  // namespace avf
