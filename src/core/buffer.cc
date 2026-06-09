#include "avf/core/buffer.h"

#include <cstring>

#include "avf/core/allocator.h"

namespace avf {

BufferPtr Buffer::create() {
    return BufferPtr(new Buffer(), /*add_ref=*/false);
}

BufferPtr Buffer::create_allocated(size_t size, Allocator* allocator) {
    if (!allocator) allocator = Allocator::default_allocator();
    auto buffer = create();
    if (size > 0) {
        auto mem = allocator->allocate(size);
        if (!mem) return BufferPtr();
        buffer->append_memory(std::move(mem));
    }
    return buffer;
}

/** 
 * 为什么要支持多段内存?
 * 零拷贝拼接:H.264 SPS+PPS+IDR 来自不同地方,可以分别 append,不用 memcpy 到连续 buffer。
 * 平面格式:YUV NV12 的 Y 平面和 UV 平面可以是两个独立 Memory(尤其是 GPU 内存)。
 * 替换:加水印只替换某个平面 → replace_memory(0, new_y_plane)。
 */
void Buffer::append_memory(MemoryPtr memory) {
    if (memory) memories_.push_back(std::move(memory));
}

void Buffer::replace_memory(size_t index, MemoryPtr memory) {
    if (index < memories_.size() && memory) {
        memories_[index] = std::move(memory);
    }
}

size_t Buffer::total_size() const noexcept {
    size_t sum = 0;
    for (const auto& m : memories_) sum += m->size();
    return sum;
}

void Buffer::add_meta(std::unique_ptr<Meta> meta) {
    if (meta) metas_.push_back(std::move(meta));
}

void Buffer::make_writable(BufferPtr& buffer) {
    if (!buffer) return;
    if (buffer->is_writable()) return;
    buffer = buffer->copy_deep();
}

BufferPtr Buffer::copy_deep() const {
    auto out = create();
    out->pts      = pts;
    out->dts      = dts;
    out->duration = duration;
    out->flags    = flags;
    out->offset   = offset;

    for (const auto& src_mem : memories_) {
        if (!src_mem) continue;
        auto* alloc = src_mem->allocator() ? src_mem->allocator() : Allocator::default_allocator();
        auto dst_mem = alloc->allocate(src_mem->size(), src_mem->alignment());
        if (!dst_mem) continue;
        MapInfo src_info{}, dst_info{};
        if (const_cast<Memory*>(src_mem.get())->map(MapMode::Read, &src_info) &&
            dst_mem->map(MapMode::Write, &dst_info) &&
            src_info.data && dst_info.data) {
            std::memcpy(dst_info.data, src_info.data, src_info.size);
        }
        const_cast<Memory*>(src_mem.get())->unmap(&src_info);
        dst_mem->unmap(&dst_info);
        out->append_memory(std::move(dst_mem));
    }
    // Meta copying is intentionally not performed in skeleton; subclasses with
    // proper MetaInfo::transform support will plug in here later.
    return out;
}

}  // namespace avf
