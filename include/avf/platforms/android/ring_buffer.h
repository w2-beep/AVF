// ring_buffer.h — single-producer / single-consumer lock-free byte ring.
// Used to bridge AVF's "push" model and Oboe's "pull" callback model.
//
// Capacity is fixed at construction; size MUST be a power of two so that
// modulo can be computed with a bitmask.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace avf {
namespace android {

class SpscByteRing {
public:
    explicit SpscByteRing(size_t capacity_bytes_pow2)
        : capacity_(capacity_bytes_pow2),
          mask_(capacity_bytes_pow2 - 1),
          data_(new uint8_t[capacity_bytes_pow2]) {
        // Best-effort guard; caller is expected to pass a power of two.
        if ((capacity_ & mask_) != 0) {
            // Fall back to a safe small power of two.
            capacity_ = 1u << 14;  // 16 KiB
            mask_     = capacity_ - 1;
            data_.reset(new uint8_t[capacity_]);
        }
    }

    [[nodiscard]] size_t capacity() const noexcept { return capacity_; }

    [[nodiscard]] size_t readable() const noexcept {
        const size_t w = write_.load(std::memory_order_acquire);
        const size_t r = read_.load(std::memory_order_relaxed);
        return w - r;
    }

    [[nodiscard]] size_t writable() const noexcept {
        const size_t r = read_.load(std::memory_order_acquire);
        const size_t w = write_.load(std::memory_order_relaxed);
        return capacity_ - (w - r);
    }

    // Producer side. Writes at most `len` bytes; returns bytes actually written.
    size_t write(const void* src, size_t len) noexcept {
        const size_t w   = write_.load(std::memory_order_relaxed);
        const size_t r   = read_.load(std::memory_order_acquire);
        const size_t cap = capacity_ - (w - r);
        const size_t n   = len < cap ? len : cap;
        if (n == 0) return 0;

        const size_t off       = w & mask_;
        const size_t first_run = (capacity_ - off) < n ? (capacity_ - off) : n;
        std::memcpy(data_.get() + off, src, first_run);
        if (n > first_run) {
            std::memcpy(data_.get(),
                        static_cast<const uint8_t*>(src) + first_run,
                        n - first_run);
        }
        write_.store(w + n, std::memory_order_release);
        return n;
    }

    // Consumer side. Reads at most `len` bytes; returns bytes actually read.
    size_t read(void* dst, size_t len) noexcept {
        const size_t r   = read_.load(std::memory_order_relaxed);
        const size_t w   = write_.load(std::memory_order_acquire);
        const size_t avl = w - r;
        const size_t n   = len < avl ? len : avl;
        if (n == 0) return 0;

        const size_t off       = r & mask_;
        const size_t first_run = (capacity_ - off) < n ? (capacity_ - off) : n;
        std::memcpy(dst, data_.get() + off, first_run);
        if (n > first_run) {
            std::memcpy(static_cast<uint8_t*>(dst) + first_run,
                        data_.get(),
                        n - first_run);
        }
        read_.store(r + n, std::memory_order_release);
        return n;
    }

    void reset() noexcept {
        // Only safe when both producer and consumer are idle.
        write_.store(0, std::memory_order_release);
        read_.store(0, std::memory_order_release);
    }

private:
    size_t                       capacity_;
    size_t                       mask_;
    std::unique_ptr<uint8_t[]>   data_;
    std::atomic<size_t>          write_{0};
    std::atomic<size_t>          read_{0};
};

}  // namespace android
}  // namespace avf
