#include "avf/api/publisher.h"

namespace avf {

struct Publisher::Impl {
    PublisherConfig            config;
    Publisher::PublishedCallback     published_cb;
    Publisher::DroppedFramesCallback dropped_cb;
    Publisher::BitrateAdjustCallback bitrate_cb;
    Publisher::ErrorCallback         error_cb;
};

Publisher::Publisher(PublisherConfig config) : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
}
Publisher::~Publisher() = default;

Result<void> Publisher::start_preview(void*)               { return fail(ErrorCode::NotSupported, "skeleton"); }
Result<void> Publisher::start_publish(const std::string&)  { return fail(ErrorCode::NotSupported, "skeleton"); }
Result<void> Publisher::stop_publish()                     { return fail(ErrorCode::NotSupported, "skeleton"); }
Result<void> Publisher::set_video_bitrate(int bps)         { impl_->config.video_bitrate = bps; return ok(); }
Result<void> Publisher::set_resolution(int w, int h)       { impl_->config.width = w; impl_->config.height = h; return ok(); }
Result<void> Publisher::set_framerate(int fps)             { impl_->config.framerate = fps; return ok(); }
Result<void> Publisher::add_video_filter(const std::string&) { return fail(ErrorCode::NotSupported, "skeleton"); }

void Publisher::on_published(PublishedCallback cb)         { impl_->published_cb = std::move(cb); }
void Publisher::on_dropped_frames(DroppedFramesCallback cb){ impl_->dropped_cb   = std::move(cb); }
void Publisher::on_bitrate_adjusted(BitrateAdjustCallback cb){ impl_->bitrate_cb = std::move(cb); }
void Publisher::on_error(ErrorCallback cb)                 { impl_->error_cb    = std::move(cb); }

}  // namespace avf
