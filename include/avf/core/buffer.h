// Buffer — the unit of media data. Carries timing fields, one or more Memory
// chunks, and optional Meta entries. Reference-counted (MiniObject) with
// copy-on-write via `make_writable()`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/intrusive_ptr.h"
#include "avf/core/memory.h"
#include "avf/core/meta.h"
#include "avf/core/mini_object.h"

namespace avf {

class Buffer;
using BufferPtr = IntrusivePtr<Buffer>;

enum class BufferFlag : uint32_t {
    None         = 0,
    Live         = 1u << 0,
    Discont      = 1u << 1,
    HeaderConfig = 1u << 2,
    KeyUnit      = 1u << 3,
    Delta        = 1u << 4,
    Corrupted    = 1u << 5,
    Marker       = 1u << 6,
    DroppedHint  = 1u << 7,
};

class Buffer : public MiniObject {
 public:
    Buffer() = default;

    static BufferPtr create();
    static BufferPtr create_allocated(size_t size, Allocator* allocator = nullptr);

    // Append/replace memory chunks. Most buffers carry exactly one.
    void append_memory(MemoryPtr memory);
    void replace_memory(size_t index, MemoryPtr memory);
    [[nodiscard]] size_t           memory_count() const noexcept { return memories_.size(); }
    [[nodiscard]] const MemoryPtr& memory_at(size_t i) const     { return memories_.at(i); }

    [[nodiscard]] size_t total_size() const noexcept;

    void add_meta(std::unique_ptr<Meta> meta);
    [[nodiscard]] const std::vector<std::unique_ptr<Meta>>& metas() const noexcept { return metas_; }

    // Timing
    ClockTime pts      = kClockTimeNone;
    ClockTime dts      = kClockTimeNone;
    ClockTime duration = kClockTimeNone;
    uint32_t  flags    = 0;
    int64_t   offset   = -1;

    // Ensures `buffer` is uniquely owned. If it is already (refcount == 1)
    // this is a no-op. Otherwise `buffer` is replaced with a deep copy and
    // the original reference is released. After this call, mutating
    // `buffer->memory_at(...)` is safe for the caller.
    static void make_writable(BufferPtr& buffer);

    // Deep copy: duplicates header fields and the underlying memory bytes.
    BufferPtr copy_deep() const;

 protected:
    void do_destroy() override { delete this; }

 private:
    std::vector<MemoryPtr>             memories_;
    std::vector<std::unique_ptr<Meta>> metas_;
};

}  // namespace avf
