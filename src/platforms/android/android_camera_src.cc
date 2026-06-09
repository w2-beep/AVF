#include "avf/platforms/android/android_camera_src.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCaptureRequest.h>
#include <thread>

#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/message.h"
#include "avf/core/structure.h"

namespace avf {
namespace android {

const char* const TAG = "avf::android::AndroidCameraSrc";

namespace {

void on_device_disconnected(void*, ACameraDevice*) {}
void on_device_error(void*, ACameraDevice*, int) {}

void on_session_active(void*, ACameraCaptureSession*) {}
void on_session_ready(void*, ACameraCaptureSession*)  {}
void on_session_closed(void*, ACameraCaptureSession*) {}

ACameraDevice_StateCallbacks kDevCallbacks{
    /*context=*/nullptr,
    on_device_disconnected,
    on_device_error,
};

ACameraCaptureSession_stateCallbacks kSessionCallbacks{
    /*context=*/nullptr,
    on_session_closed,
    on_session_ready,
    on_session_active,
};

}  // namespace

AndroidCameraSrc::AndroidCameraSrc(std::string name) : PushSrc(std::move(name)) {}
AndroidCameraSrc::~AndroidCameraSrc() { close_camera(); }

Result<void> AndroidCameraSrc::start() { return open_camera() ? ok() : fail(ErrorCode::Internal, "camera open failed"); }
Result<void> AndroidCameraSrc::stop()  { close_camera(); return ok(); }

StateChangeReturn AndroidCameraSrc::change_state_ready_to_paused() {
    if (!target_window_) {
        AVF_ERROR(TAG, "CameraSrc: target_window not set");
        return StateChangeReturn::Failure;
    }
    if (!open_camera()) return StateChangeReturn::Failure;
    if (!create_session()) {
        close_camera();
        return StateChangeReturn::Failure;
    }
    // Publish caps even though no pixel data flows through the pad.
    if (src_pad_) {
        Structure s("video/x-raw");
        s.set("format", Value(std::string("NV12")));
        s.set("width",  Value(static_cast<int64_t>(cfg_.width)));
        s.set("height", Value(static_cast<int64_t>(cfg_.height)));
        s.set("framerate", Value(Fraction(cfg_.framerate, 1)));
        src_pad_->set_current_caps(Caps::from_structure(std::move(s)));
        src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
    }
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidCameraSrc::change_state_paused_to_playing() {
    if (session_ && request_) {
        ACameraCaptureSession_setRepeatingRequest(session_, /*callbacks=*/nullptr,
                                                  /*numRequests=*/1, &request_,
                                                  /*captureSequenceId=*/nullptr);
        start_ns_.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count(),
            std::memory_order_release);
    }
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidCameraSrc::change_state_paused_to_ready() {
    if (session_) ACameraCaptureSession_stopRepeating(session_);
    return StateChangeReturn::Success;
}

bool AndroidCameraSrc::open_camera() {
    if (camera_device_) return true;
    camera_manager_ = ACameraManager_create();
    if (!camera_manager_) return false;

    if (ACameraManager_openCamera(camera_manager_, cfg_.camera_id.c_str(),
                                  &kDevCallbacks, &camera_device_) != ACAMERA_OK) {
        AVF_ERROR(TAG, "openCamera %s failed", cfg_.camera_id.c_str());
        ACameraManager_delete(camera_manager_);
        camera_manager_ = nullptr;
        return false;
    }
    return true;
}

bool AndroidCameraSrc::create_session() {
    if (!camera_device_ || !target_window_) return false;
    if (ACaptureSessionOutputContainer_create(&outputs_) != ACAMERA_OK) return false;
    if (ACaptureSessionOutput_create(target_window_, &output_) != ACAMERA_OK) return false;
    if (ACaptureSessionOutputContainer_add(outputs_, output_) != ACAMERA_OK) return false;
    if (ACameraOutputTarget_create(target_window_, &target_) != ACAMERA_OK) return false;
    if (ACameraDevice_createCaptureRequest(camera_device_, TEMPLATE_PREVIEW, &request_)
        != ACAMERA_OK) return false;
    if (ACaptureRequest_addTarget(request_, target_) != ACAMERA_OK) return false;
    if (ACameraDevice_createCaptureSession(camera_device_, outputs_, &kSessionCallbacks,
                                           &session_) != ACAMERA_OK) {
        AVF_ERROR(TAG, "createCaptureSession failed");
        return false;
    }
    return true;
}

void AndroidCameraSrc::close_camera() {
    if (session_)  { ACameraCaptureSession_close(session_); session_ = nullptr; }
    if (request_)  { ACaptureRequest_free(request_);        request_ = nullptr; }
    if (target_)   { ACameraOutputTarget_free(target_);     target_  = nullptr; }
    if (output_)   { ACaptureSessionOutput_free(output_);   output_  = nullptr; }
    if (outputs_)  { ACaptureSessionOutputContainer_free(outputs_); outputs_ = nullptr; }
    if (camera_device_)  { ACameraDevice_close(camera_device_); camera_device_ = nullptr; }
    if (camera_manager_) { ACameraManager_delete(camera_manager_); camera_manager_ = nullptr; }
}

FlowReturn AndroidCameraSrc::create(BufferPtr* out_buffer) {
    if (!out_buffer) return FlowReturn::Error;
    // Frame-tick rate: emit one empty buffer per nominal frame interval. This
    // lets the encoder/AVF graph observe pacing even though pixel data flows
    // outside the pad chain.
    const int64_t period_ns = 1'000'000'000LL / std::max(1, cfg_.framerate);
    std::this_thread::sleep_for(std::chrono::nanoseconds(period_ns));

    auto buf = Buffer::create();
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t start = start_ns_.load(std::memory_order_acquire);
    buf->pts      = ClockTime(start ? now_ns - start : 0);
    buf->duration = ClockTime(period_ns);
    buf->flags    = static_cast<uint32_t>(BufferFlag::Live);
    frame_count_.fetch_add(1, std::memory_order_release);
    *out_buffer = std::move(buf);
    return FlowReturn::Ok;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
