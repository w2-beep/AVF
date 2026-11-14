// FaceLandmarkDetector - runs the face-landmark model on the GPU via LiteRT
// (ADR-0049) and returns the raw Landmark Set in ROI-local normalized
// coordinates. This is the model-runner edge only: cropping the camera frame to
// the Face ROI (GL preprocess), projecting landmarks back to the full frame
// (`roi_local_to_frame`), and temporal smoothing (`LandmarkSmoother`) are
// separate, host-testable core steps.
//
// PIMPL keeps LiteRT's C headers out of this interface, so callers (and the host
// build) never see EGL/GLES/LiteRT symbols.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "avf/core/face_roi.h"
#include "avf/core/landmark_set.h"

namespace avf::android {

class FaceLandmarkDetector {
public:
    // Builds a detector from an in-memory .tflite model (e.g. bytes read from
    // the app's assets). Returns nullptr if the model or GPU runtime fails to
    // initialize. `model_data` is copied; the caller may free it afterwards.
    // `shared_egl_display` / `shared_egl_context` optionally identify the GL
    // share group that owns the camera texture. The detector then creates its
    // own worker context in that group, so inference never takes the render
    // thread's context.
    static std::unique_ptr<FaceLandmarkDetector> create(
        const uint8_t* model_data, std::size_t model_size,
        void* shared_egl_display = nullptr, void* shared_egl_context = nullptr);

    ~FaceLandmarkDetector();

    FaceLandmarkDetector(const FaceLandmarkDetector&)            = delete;
    FaceLandmarkDetector& operator=(const FaceLandmarkDetector&) = delete;

    // The square side length (pixels) of the model input, e.g. 192.
    int input_size() const;

    // Runs inference on a pre-cropped, normalized RGB image. `rgb` holds
    // `width * height * 3` floats in [0, 1], row-major, and `width == height ==
    // input_size()`. Returns landmarks in the input's local [0, 1] frame, or
    // std::nullopt when no face is present (presence score below threshold) or
    // on inference failure. This is the CPU-upload path (ADR-0049).
    std::optional<LandmarkSet> detect(const float* rgb, int width, int height);

    // GPU texture-in path (ADR-0049): a GLES compute pass samples `gl_texture_id`
    // (a GL_TEXTURE_2D holding the RGB source) over the whole [0,1] UV range,
    // writes the model-input SSBO on the GPU, and inference reads it with no CPU
    // upload. `gl_texture_id` must live in the detector's EGL share group and the
    // detector must have initialized on the GPU (GL-buffer input). Returns
    // landmarks in the input's local [0, 1] frame, or std::nullopt on no-face /
    // failure / when the detector is on the CPU path. The caller must invoke this
    // on the thread whose current context shares with the detector's.
    std::optional<LandmarkSet> detect_texture(uint32_t gl_texture_id,
                                              int tex_width, int tex_height,
                                              const NormRect& roi = {0.0f, 0.0f,
                                                                     1.0f, 1.0f});

private:
    struct Impl;
    explicit FaceLandmarkDetector(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace avf::android