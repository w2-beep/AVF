// Allocator — factory + (optional) pool of Memory objects. Negotiated through
// ALLOCATION query during caps fixation so upstream knows what memory kind to
// hand to downstream (zero-copy entry point).
#pragma once

#include <cstddef>
#include <string>

#include "avf/core/memory.h"

namespace avf {

class Allocator {
 public:
    virtual ~Allocator() = default;

    [[nodiscard]] virtual const std::string& name() const noexcept = 0;

    virtual MemoryPtr allocate(size_t size, size_t alignment = alignof(std::max_align_t)) = 0;

    // Default allocator is process-wide. Plugins can install their own.
    static Allocator* default_allocator();
};

// Heap-backed Memory implementation. The bytes are mappable as a plain pointer.
class CpuAllocator : public Allocator {
 public:
    static CpuAllocator& instance();
    [[nodiscard]] const std::string& name() const noexcept override;
    MemoryPtr allocate(size_t size, size_t alignment = alignof(std::max_align_t)) override;
};

}  // namespace avf
