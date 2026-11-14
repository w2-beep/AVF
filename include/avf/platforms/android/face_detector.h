#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include "avf/core/face_detection.h" // FaceDetection

namespace avf::android {

class FaceDetector { 
public:
// Builds a detector from an in-memory. tflite model. Returns nullptr if the
// model or GPU runtime fails to initialize. model_data is copied. The
// optional shared EGL display/context identify the GL share group that owns 
// the camera texture (same contract as FaceLandmarkDetector:: create). 
static std::unique_ptr<FaceDetector> create(
    const uint8_t* model_data, std::size_t model_size,
    void* shared_egl_display = nullptr, void* shared_egl_context = nullptr);

    ~FaceDetector() ;

    FaceDetector (const FaceDetector&) = delete;
    FaceDetector& operator=( const FaceDetector&) = delete;

    // The square side length (pixels) of the model input, e.g. 128.
    int input_size() const;
// GPU texture-in path: a GLES compute pass samples the WHOLE g! texture_id
// (a GL_TEXTURE_2D holding the RB source) into the model-input SSBO, runs 
// inference, and decodes the highest-scoring face in normalized frame
// coordinates.
//'gl_texture_id' must live in the detector's EGL share group.
// Returns std:: nullopt when no face clears the score threshold, on failure,
// or when the detector is on the CPU path. Must be called on a thread whose 
// current context shares with the detector's
std::optional<FaceDetection> detect_texture(uint32_t gl_texture_id,
                                            int tex_width, int tex_height);
private:
    struct Impl;
    explicit FaceDetector(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}// namespace avf::android