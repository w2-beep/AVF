// BaseSrc — common scaffolding for source elements. Handles segment / live /
// non-live behavior, exposes uniform start/stop/seek hooks for subclasses.
//
// Concrete sources should pick `PushSrc` (active, e.g. camera/network) or
// `PullSrc` (passive, e.g. file/memory) instead of extending BaseSrc directly.
#pragma once

#include "avf/core/buffer.h"
#include "avf/core/element.h"
#include "avf/core/pad.h"
#include "avf/core/result.h"

namespace avf {

class BaseSrc : public Element {
 public:
    explicit BaseSrc(std::string name);

    // 这个成员函数不会修改对象内部状态，所以可以声明为 const。
    // 这个函数保证不会抛出异常，所以可以声明为 noexcept。
    [[nodiscard]] Pad* src_pad() const noexcept { return src_pad_; }

 protected:
    // Hooks for subclasses.
    virtual Result<void> start() { return ok(); }
    virtual Result<void> stop()  { return ok(); }

    // For pull-mode sources: fill the buffer with `size` bytes starting at
    // `offset`. Default returns NotSupported.
    virtual FlowReturn fill(int64_t offset, size_t size, BufferPtr* out_buffer);

    Pad* src_pad_ = nullptr;
};

}  // namespace avf
