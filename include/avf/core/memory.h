// Memory — abstraction over a single contiguous chunk of bytes belonging to
// a Buffer. Concrete subclasses know how to back the bytes (CPU heap, GL
// texture, AHardwareBuffer, DMA-BUF, ...). `map()` returns a CPU-visible
// pointer if possible; some memory kinds may not be mappable on the host.
#pragma once

#include <cstddef>
#include <cstdint>

#include "avf/core/intrusive_ptr.h"
#include "avf/core/mini_object.h"

namespace avf {

class Allocator;

enum class MapMode : uint32_t {
    None  = 0,
    Read  = 1u << 0,
    Write = 1u << 1,
};

struct MapInfo {
    void*    data        = nullptr;
    size_t   size        = 0;
    uint32_t mode_flags  = 0;
    void*    user_data   = nullptr;
};

class Memory : public MiniObject {
 public:
    Memory(Allocator* allocator, size_t size, size_t alignment = alignof(std::max_align_t))
        : allocator_(allocator), size_(size), alignment_(alignment) {}

    [[nodiscard]] Allocator* allocator() const noexcept { return allocator_; }
    [[nodiscard]] size_t     size()      const noexcept { return size_; }
    [[nodiscard]] size_t     alignment() const noexcept { return alignment_; }

    virtual bool map(MapMode mode, MapInfo* out) = 0;
    virtual void unmap(MapInfo* info)            = 0;

 protected:
    Allocator* allocator_;
    size_t     size_;
    size_t     alignment_;
};

using MemoryPtr = IntrusivePtr<Memory>;

}  // namespace avf
