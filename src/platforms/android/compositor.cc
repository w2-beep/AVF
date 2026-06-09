#include "avf/platforms/android/compositor.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <utility>

#include "avf/core/logger.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::Compositor";
}  // namespace

// Single-track slice (issue 0011): the Compositor owns one TrackSource and
// forwards the pull-by-time tree API to it. Multi-clip Tracks (0012) and the
// N-track z-order blend (0013) replace this Impl with a real fan-out + FBO
// composite; the public surface above stays the same.
struct Compositor::Impl {
    explicit Impl(std::string name) : name(std::move(name)) {}

    std::string                   name;
    std::unique_ptr<TrackSource>  track;  // the single clip's source
    std::string                   source_url;
    void* egl_display = nullptr;
    void* egl_share   = nullptr;
    void* egl_config  = nullptr;
};

Compositor::Compositor(std::string name)
    : impl_(std::make_unique<Impl>(std::move(name))) {}

Compositor::~Compositor() { close(); }

void Compositor::set_source_url(std::string url) {
    impl_->source_url = std::move(url);
}

void Compositor::set_shared_egl_context(void* display, void* share_context,
                                        void* config) noexcept {
    impl_->egl_display = display;
    impl_->egl_share   = share_context;
    impl_->egl_config  = config;
}

Result<void> Compositor::open() {
    if (impl_->track) return ok();  // already open (idempotent)
    auto track = std::make_unique<TrackSource>(impl_->name + ".track0");
    track->set_source_url(impl_->source_url);
    track->set_shared_egl_context(impl_->egl_display, impl_->egl_share,
                                  impl_->egl_config);
    if (auto rc = track->open(); !rc) {
        AVF_ERROR(TAG, "[%s] track open failed: %s", impl_->name.c_str(),
                  rc.error().message().c_str());
        return rc;
    }
    impl_->track = std::move(track);
    return ok();
}

void Compositor::close() {
    if (impl_->track) {
        impl_->track->close();
        impl_->track.reset();
    }
}

Result<void> Compositor::get_frame_at(ClockTime timeline_time, CachedFrame& out) {
    if (!impl_->track) return fail(ErrorCode::InvalidState, "Compositor: not open");
    // Single-track pass-through: timeline-time == source-time (one clip at 0).
    return impl_->track->get_frame_at(timeline_time, out);
}

Result<void> Compositor::advance_next(CachedFrame& out, bool& reached_eos) {
    if (!impl_->track) return fail(ErrorCode::InvalidState, "Compositor: not open");
    return impl_->track->advance_next(out, reached_eos);
}

Result<void> Compositor::step_forward(CachedFrame& out, bool& reached_eos) {
    if (!impl_->track) return fail(ErrorCode::InvalidState, "Compositor: not open");
    return impl_->track->step_forward(out, reached_eos);
}

Result<void> Compositor::step_backward(CachedFrame& out) {
    if (!impl_->track) return fail(ErrorCode::InvalidState, "Compositor: not open");
    return impl_->track->step_backward(out);
}

ClockTime Compositor::duration() const noexcept {
    return impl_->track ? impl_->track->duration() : kClockTimeNone;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
