#include "avf/core/allocator.h"

#include <cstdlib>
#include <cstring>
#include <new>

#if defined(_WIN32)
    #include <malloc.h>
#endif

namespace avf {

namespace {

void* aligned_alloc_portable(size_t alignment, size_t size) {
    if (alignment < alignof(void*)) alignment = alignof(void*);
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#else
    void* p = nullptr;
    if (posix_memalign(&p, alignment, size) != 0) return nullptr;
    return p;
#endif
}

void aligned_free_portable(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

class CpuMemory final : public Memory {
 public:
    CpuMemory(Allocator* allocator, void* data, size_t size, size_t alignment)
        : Memory(allocator, size, alignment), data_(data) {}

    ~CpuMemory() override {
        if (data_) aligned_free_portable(data_);
    }

    bool map(MapMode mode, MapInfo* out) override {
        if (!out) return false;
        out->data       = data_;
        out->size       = size_;
        out->mode_flags = static_cast<uint32_t>(mode);
        out->user_data  = nullptr;
        return data_ != nullptr;
    }

    void unmap(MapInfo* /*info*/) override {}

 private:
    void* data_;
};

}  // namespace

CpuAllocator& CpuAllocator::instance() {
    static CpuAllocator inst;
    return inst;
}

const std::string& CpuAllocator::name() const noexcept {
    static const std::string n = "cpu";
    return n;
}

MemoryPtr CpuAllocator::allocate(size_t size, size_t alignment) {
    if (size == 0) return MemoryPtr();
    void* data = aligned_alloc_portable(alignment, size);
    if (!data) return MemoryPtr();
    return MemoryPtr(new CpuMemory(this, data, size, alignment), /*add_ref=*/false);
}

Allocator* Allocator::default_allocator() { return &CpuAllocator::instance(); }

}  // namespace avf
