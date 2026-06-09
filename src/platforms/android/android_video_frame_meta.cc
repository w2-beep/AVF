#include "avf/platforms/android/android_video_frame_meta.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <media/NdkMediaCodec.h>

namespace avf {
namespace android {

namespace {

MetaInfo make_info() noexcept {
    MetaInfo i;
    i.name = "AndroidVideoFrameMeta";
    i.api  = register_meta_api(i.name);
    i.size = sizeof(AndroidVideoFrameMeta);
    return i;
}

}  // namespace

const MetaInfo* AndroidVideoFrameMeta::meta_info() noexcept {
    static const MetaInfo kInfo = make_info();
    return &kInfo;
}

AndroidVideoFrameMeta::AndroidVideoFrameMeta() {
    info = meta_info();
}

AndroidVideoFrameMeta::~AndroidVideoFrameMeta() {
    // Safety net: if the sink/preroll never released this buffer (e.g. the
    // upstream queue dropped it on FlushStart), return it to the codec pool
    // without rendering. release_now flips index to -1 after a successful
    // call, so this is a no-op for already-consumed metas.
    release_now(/*render=*/false);
}

void AndroidVideoFrameMeta::release_at(int64_t wall_target_ns) noexcept {
    if (!handle) return;
    std::lock_guard<std::mutex> lk(handle->mu);
    release_locked(index, /*render=*/true, wall_target_ns, /*use_at_time=*/true);
    index = -1;
}

void AndroidVideoFrameMeta::release_now(bool render) noexcept {
    if (!handle) return;
    // Already consumed (index flipped to -1 by a prior release_now/release_at):
    // there is no codec slot to return, so there is NOTHING to do. Crucially we
    // must NOT acquire handle->mu here — the destructor's safety-net release
    // runs on whatever thread drops the last BufferPtr ref (e.g. the timeline
    // worker at get_frame_at() scope-exit, holding get_mu). If a concurrent
    // flushing chain() on the codec ALooper is parked inside
    // AMediaCodec_releaseOutputBuffer() while holding handle->mu, acquiring it
    // for a guaranteed no-op would wedge that worker (and every seek after it).
    if (index < 0) return;
    std::lock_guard<std::mutex> lk(handle->mu);
    release_locked(index, render, /*at_ns=*/0, /*use_at_time=*/false);
    index = -1;
}

void AndroidVideoFrameMeta::release_locked(int32_t idx, bool render,
                                           int64_t at_ns,
                                           bool use_at_time) noexcept {
    if (idx < 0) return;
    if (!handle->codec) return;
    if (gen != handle->gen.load(std::memory_order_acquire)) return;

    if (use_at_time && render) {
        AMediaCodec_releaseOutputBufferAtTime(handle->codec, idx, at_ns);
    } else {
        AMediaCodec_releaseOutputBuffer(handle->codec, idx, render);
    }
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
