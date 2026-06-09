// BufferPool — pre-allocates and recycles Buffer instances to keep the hot
// push path free of allocator calls. Declaration only in this skeleton; a
// concrete pool implementation will land alongside the first real plugin.
#pragma once

#include <cstddef>

#include "avf/core/buffer.h"
#include "avf/core/result.h"

namespace avf {

struct BufferPoolConfig {
    size_t buffer_size  = 0;
    size_t min_buffers  = 0;
    size_t max_buffers  = 0;
    size_t alignment    = alignof(std::max_align_t);
};

class BufferPool {
 public:
    virtual ~BufferPool() = default;

    [[nodiscard]] virtual const BufferPoolConfig& config() const noexcept = 0;

    virtual Result<void> set_active(bool active)              = 0;
    virtual Result<BufferPtr> acquire()                       = 0;
    virtual void release(BufferPtr buffer)                    = 0;

    [[nodiscard]] virtual bool is_active() const noexcept     = 0;
};

}  // namespace avf
