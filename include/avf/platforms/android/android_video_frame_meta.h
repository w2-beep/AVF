
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "avf/core/buffer.h"
#include "avf/core/meta.h"
#include "avf/platforms/android/types.h"

namespace avf {
namespace android {

class AndroidVideoFrameMeta final : public Meta {
public:
    struct CodecHandle {
        std::mutex            mu;         // serializes release vs destroy/flush
        AMediaCodec*          codec = nullptr;
        std::atomic<uint32_t> gen{0};
    };

    AndroidVideoFrameMeta();
    ~AndroidVideoFrameMeta() override;

    // Schedule render at the given monotonic ns (CLOCK_MONOTONIC domain, same
    // as std::chrono::steady_clock on Android). NDK clamps past timestamps to
    // "render ASAP".
    void release_at(int64_t wall_target_ns) noexcept;

    // Immediate release. Used by preroll and by the drop path.
    void release_now(bool render) noexcept;

    // Fields populated by the decoder before add_meta().
    std::shared_ptr<CodecHandle> handle;
    int32_t  index = -1;
    uint32_t gen   = 0;

    // Stable info pointer used by find_meta<T>().
    static const MetaInfo* meta_info() noexcept;

private:
    void release_locked(int32_t idx, bool render, int64_t at_ns,
                        bool use_at_time) noexcept;
};

// Returns first meta of type T attached to buffer, or nullptr.
template <typename T>
[[nodiscard]] T* find_meta(const Buffer* buffer) noexcept {
    if (!buffer) return nullptr;
    const auto* expected = T::meta_info();
    for (const auto& m : buffer->metas()) {
        if (m && m->info == expected) return static_cast<T*>(m.get());
    }
    return nullptr;
}

template <typename T>
[[nodiscard]] T* find_meta(const BufferPtr& buffer) noexcept {
    return find_meta<T>(buffer.get());
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
