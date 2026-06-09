// MiniObject — common base for all reference-counted data carriers
// (Buffer / Event / Query / Message / Caps / Memory ...).
//
// Designed for hot-path use: atomic refcount, no vtable allocation unless the
// subclass declares virtual methods. Subclasses overriding `do_destroy()`
// control how the object is freed (delete vs pool release).
#pragma once

#include <atomic>
#include <cstdint>

namespace avf {

enum class MiniObjectFlag : uint32_t {
    None         = 0,
    Locked       = 1u << 0,
    LockReadOnly = 1u << 1,
    // Reserved bits 2..7 for subclass use.
};

class MiniObject {
 public:
    MiniObject() noexcept : refcount_(1), flags_(0) {}
    virtual ~MiniObject() = default;

    MiniObject(const MiniObject&)            = delete;
    MiniObject& operator=(const MiniObject&) = delete;

    void ref() const noexcept {
        refcount_.fetch_add(1, std::memory_order_relaxed);
    }

    void unref() const noexcept {
        if (refcount_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            const_cast<MiniObject*>(this)->do_destroy();
        }
    }

    [[nodiscard]] int refcount() const noexcept {
        return refcount_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool is_writable() const noexcept { return refcount() == 1; }

    void set_flag(uint32_t flag) noexcept {
        flags_.fetch_or(flag, std::memory_order_acq_rel);
    }
    void clear_flag(uint32_t flag) noexcept {
        flags_.fetch_and(~flag, std::memory_order_acq_rel);
    }
    [[nodiscard]] bool has_flag(uint32_t flag) const noexcept {
        return (flags_.load(std::memory_order_acquire) & flag) != 0;
    }

 protected:
    // Default policy: object came from `new`. Override to integrate with pools.
    virtual void do_destroy() { delete this; }

    // Subclasses needing COW expose this via their own `make_writable`.
    virtual MiniObject* do_copy() const { return nullptr; }

 private:
    mutable std::atomic<int>      refcount_;
    mutable std::atomic<uint32_t> flags_;
};

}  // namespace avf
