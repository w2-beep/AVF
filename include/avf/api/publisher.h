// Publisher — high-level streaming facade. Wires capture + encode + transport.
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "avf/core/result.h"

namespace avf {

struct PublisherConfig {
    std::string video_source    = "camera";  // factory name
    std::string audio_source    = "mic";
    std::string video_encoder   = "h264";
    std::string audio_encoder   = "aac";
    std::string transport       = "rtmp";    // rtmp / srt / whip / rtsp / ...
    int         width           = 1920;
    int         height          = 1080;
    int         framerate       = 30;
    int         video_bitrate   = 4'000'000;
    int         audio_bitrate   = 128'000;
};

class Publisher {
 public:
    explicit Publisher(PublisherConfig config);
    ~Publisher();

    Publisher(const Publisher&)            = delete;
    Publisher& operator=(const Publisher&) = delete;

    Result<void> start_preview(void* native_surface);
    Result<void> start_publish(const std::string& target_url);
    Result<void> stop_publish();

    Result<void> set_video_bitrate(int bps);
    Result<void> set_resolution(int width, int height);
    Result<void> set_framerate(int fps);

    Result<void> add_video_filter(const std::string& filter_name);

    using PublishedCallback     = std::function<void(const std::string& url)>;
    using DroppedFramesCallback = std::function<void(int dropped_total)>;
    using BitrateAdjustCallback = std::function<void(int new_bps)>;
    using ErrorCallback         = std::function<void(int code, const std::string& message)>;

    void on_published(PublishedCallback cb);
    void on_dropped_frames(DroppedFramesCallback cb);
    void on_bitrate_adjusted(BitrateAdjustCallback cb);
    void on_error(ErrorCallback cb);

 private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace avf
