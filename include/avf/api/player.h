// Player — high-level playback facade. Hides element wiring behind a small
// number of business-level methods.
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"

namespace avf {

class Pipeline;

class Player {
 public:
    Player();
    ~Player();

    Player(const Player&)            = delete;
    Player& operator=(const Player&) = delete;

    Result<void> set_uri(const std::string& uri);
    Result<void> set_source_fd(int fd);

    Result<void> set_loop(bool loop);
    [[nodiscard]] bool is_loop() const noexcept;

    Result<void> prepare_async();
    Result<void> play();
    Result<void> pause();
    Result<void> stop();

    Result<void> seek(ClockTime position);

    Result<ClockTime> position() const;
    Result<ClockTime> duration() const;

    // Output sinks (platform-specific handle types).
    Result<void> set_video_surface(void* native_surface);
    Result<void> set_audio_device(const std::string& device_id);

    using StateCallback        = std::function<void(int from, int to)>;
    using ErrorCallback        = std::function<void(int code, const std::string& message)>;
    using EosCallback          = std::function<void()>;
    using PreparedCallback     = std::function<void(int code, const std::string& message)>;
    // Two-stage seek notification (GStreamer-style):
    //   on_seek_done:     the demuxer has applied (or rejected) the request.
    //                     success=false → av_seek_frame() failed.
    //                     success=true  → flush/segment events have been
    //                     dispatched, but the picture has NOT switched yet.
    //   on_seek_complete: the first frame at the new position has been
    //                     presented at a sink. Fires once per accepted seek.
    //                     Never fires when the seek failed.
    using SeekCallback              = std::function<void(bool success, ClockTime position)>;
    using SeekCompleteCallback      = std::function<void()>;
    // Fires exactly once per prepare(), when the very first decoded video
    // frame has been handed to SurfaceFlinger (via MediaCodec
    // releaseOutputBuffer with render=true) while the pipeline is still in
    // PAUSED. Use this to hide a loading spinner / poster image: at the
    // moment the callback runs, the surface shows real content. Never
    // fires for the audio-only path. Re-armed by a successful prepare()
    // after stop().
    using FirstFrameRenderedCallback = std::function<void()>;

    void on_state_changed(StateCallback cb);
    void on_error(ErrorCallback cb);
    void on_eos(EosCallback cb);
    void on_prepared(PreparedCallback cb);
    void on_seek_done(SeekCallback cb);
    void on_seek_complete(SeekCompleteCallback cb);
    void on_first_frame_rendered(FirstFrameRenderedCallback cb);

    enum class PrepareState : int { Idle = 0, InProgress = 1, Ready = 2, Failed = 3 };
    [[nodiscard]] PrepareState prepare_state() const noexcept;

 private:
    void         prepare_worker_main();
    Result<void> prepare_blocking_locked();

    // Notify-thread infrastructure.
    void         notify_loop();
    void         post_to_notify(std::function<void()> fn);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace avf
