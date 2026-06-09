// AndroidCameraSrc — Camera2 NDK source. The camera writes frames directly
// into an ANativeWindow supplied by the application (typically the input
// surface of an AndroidVideoEncoder), achieving end-to-end zero-copy capture →
// encode on the GPU side.
//
// Topology hint: the src pad is still present so that the AVF Pipeline can
// own this element and propagate state changes. In Surface-output mode the
// buffers pushed via the src pad are empty "frame tick" markers carrying
// only pts; the actual pixel data flows through the surface to the encoder.
//
// The class encapsulates camera lifecycle (open / capture session / repeating
// request) but does not expose Camera2 details to the AVF graph.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <chrono>
#include <string>

#include "avf/base/push_src.h"
#include "avf/platforms/android/types.h"

namespace avf {
namespace android {

struct CameraConfig {
    std::string camera_id    = "0";   // "0" = back, "1" = front; resolved via NDK.
    int32_t     width        = 1280;
    int32_t     height       = 720;
    int32_t     framerate    = 30;
};

class AndroidCameraSrc final : public PushSrc {
public:
    explicit AndroidCameraSrc(std::string name);
    ~AndroidCameraSrc() override;

    void set_config(CameraConfig cfg)                          { cfg_ = std::move(cfg); }
    void set_target_surface(NativeWindowHandle window) noexcept { target_window_ = window; }

protected:
    FlowReturn create(BufferPtr* out_buffer) override;

    Result<void> start() override;
    Result<void> stop()  override;

    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_paused_to_ready()   override;

private:
    bool open_camera();
    bool create_session();
    void close_camera();

    CameraConfig                          cfg_;
    NativeWindowHandle                    target_window_ = nullptr;
    ACameraManager*                       camera_manager_ = nullptr;
    ACameraDevice*                        camera_device_  = nullptr;
    ACaptureSessionOutputContainer*       outputs_        = nullptr;
    ACaptureSessionOutput*                output_         = nullptr;
    ACameraOutputTarget*                  target_         = nullptr;
    ACaptureRequest*                      request_        = nullptr;
    ACameraCaptureSession*                session_        = nullptr;

    std::atomic<int64_t>                  start_ns_{0};
    std::atomic<int64_t>                  frame_count_{0};
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
