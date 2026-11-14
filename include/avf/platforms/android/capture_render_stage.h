// CaptureRenderStage - the GL capture-render stage of the Capture path
// (CONTEXT.md: Capture; ADR-0048). It owns a window-capable EGL context, latches
// the live camera's OES SurfaceTexture, and draws every camera frame as it
// arrives to the preview window on its own render thread.
//
// This is the live-input sibling of AndroidGLVideoSink's present path, but is a
// SEPARATE object (ADR-0048): it has none of the sink's editor-playback
// machinery (audio-master PLL, codec-slot release, scrub) and will grow the
// one-render-to-two-surfaces fan-out (preview + encoder) that sink semantics
// cannot express.
//
// Pixel flow is entirely out of band from the AVF pad graph: the camera writes
// into the SurfaceTexture producer window returned by camera_target_window(),
// and this stage reads it via ASurfaceTexture_updateTexImage. The caller wires
// an AndroidCameraSrc to that window and drives its state.
//
// Slice 1 (this file): OES -> preview window passthrough (video-only, no
// effects, no landmarks). Effects and the encoder fan-out land in later slices.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "avf/platforms/android/types.h"

namespace avf {
namespace android {

class CaptureRenderStage {
public:
    struct Config {
        int32_t camera_width  = 1280;  // producer buffer geometry for the ST
        int32_t camera_height = 720;
        // Optional `face_landmark.tflite` bytes. Supplying the model enables
        // Landmark Set injection for the built-in Face Effects.
        std::vector<uint8_t> face_landmark_model;
        // Optional `face_detection_short_range.tflite` bytes (ADR-0051). Enables
        // the DETECT->TRACK bootstrap; when absent, the detector falls back to the
        // legacy full-frame-landmark scan (degraded, but still functional).
        std::vector<uint8_t> face_detection_model;
    };

    // Builds the stage: spins a render thread that creates a GLES3 window EGL
    // context on `preview_window`, an OES SurfaceTexture the camera will write
    // into, and starts drawing camera frames to the window. Blocks until GL
    // init has finished. Returns nullptr if EGL/SurfaceTexture init fails (e.g.,
    // no JavaVM registered via avf::android::set_jvm, or a bad window).
    //
    // `preview_window` must outlive the returned stage; the caller owns it (it
    // is not released here).
    static std::unique_ptr<CaptureRenderStage> create(NativeWindowHandle preview_window,
                                                      Config cfg);

    ~CaptureRenderStage();  // stops the render thread and tears down GL

    CaptureRenderStage(const CaptureRenderStage&)            = delete;
    CaptureRenderStage& operator=(const CaptureRenderStage&) = delete;

    // The ANativeWindow the camera should target (the SurfaceTexture producer
    // side). Valid for the lifetime of the stage. Hand this to
    // AndroidCameraSrc::set_target_surface() before starting the camera.
    NativeWindowHandle camera_target_window() const noexcept;

    // The actual capture resolution in use (the Project Resolution of the
    // offscreen effect render), for display/telemetry.
    int camera_width()  const noexcept;
    int camera_height() const noexcept;

    // Set the live effect chain. `effect_name` is a builtin_effects() name (e.g.
    // "grayscale", "retro", "mosaic"); empty clears effects (passthrough). The
    // render thread recompiles the chain on its own GL context before the next
    // frame - safe to call from any thread. Unknown names are logged and leave
    // the previous chain in place.
    void set_effect(std::string effect_name) noexcept;

    // Toggle the Landmark Set debug overlay. When enabled, the render thread
    // draws the full face-mesh tessellation (fish-net) plus every landmark point
    // on top of the presented frame (aligned via the same letterbox as the
    // preview). The points are warped by the active Face Effect first, so the
    // mesh lands on the effect-warped face. Off by default; any thread.
    void set_landmark_overlay(bool enabled) noexcept;

    // Set the Face Effect warp strength (slim/eye). 0 = off (pass-through),
    // 1 = the definition's default; larger exaggerates. Pushed to the shader's
    // u_strength uniform on the next frame with no chain recompile, so it is
    // safe to call at slider-drag rates from any thread.
    void set_effect_intensity(float strength) noexcept;

private:
    struct Impl;
    explicit CaptureRenderStage(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__