#include "avf/platforms/android/face_landmark_detector.h"

#include <memory>

#include "avf/core/face_landmark_decode.h"
#include "avf/core/logger.h"
#include "avf/platforms/android/gpu_tflite_model.h"

namespace avf::android {

namespace {

constexpr char kTag[] = "AVF-Face";

// The landmark model wants its input in [0, 1] (identity normalization), unlike
// BlazeFace's [-1, 1]. Encoded as channel*scale + bias.
constexpr GpuTfliteModel::Config kConfig{/*input_scale=*/1.0f,
                                         /*input_bias=*/0.0f};

// Decodes the runner's locked outputs into a Landmark Set: the largest output is
// the landmark tensor (num_landmarks*3), a 1-element output is the face-presence
// logit (sigmoid > 0.5 <=> logit > 0). Returns std::nullopt on no-face.
std::optional<LandmarkSet> decode(const GpuTfliteModel::LockedOutputs& out,
                                  int input_side) {
    if (!out.ok() || out.size() == 0) return std::nullopt;

    GpuTfliteModel::OutputView landmarks{};
    const float* presence = nullptr;
    bool have_landmarks = false;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const GpuTfliteModel::OutputView v = out[i];
        if (v.elements == 1) {
            presence = v.data;
        } else if (!have_landmarks || v.elements > landmarks.elements) {
            landmarks = v;
            have_landmarks = true;
        }
    }
    if (!have_landmarks) return std::nullopt;
    if (presence != nullptr && *presence <= 0.0f) return std::nullopt;  // no face

    const int count = static_cast<int>(landmarks.elements);
    const int num_landmarks = count / 3;  // (x, y, z) per landmark
    return decode_face_landmarks(landmarks.data, count, num_landmarks, input_side,
                                 input_side);
}

}  // namespace

struct FaceLandmarkDetector::Impl {
    std::unique_ptr<GpuTfliteModel> model;
};

FaceLandmarkDetector::FaceLandmarkDetector(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
FaceLandmarkDetector::~FaceLandmarkDetector() = default;

int FaceLandmarkDetector::input_size() const { return impl_->model->input_size(); }

std::unique_ptr<FaceLandmarkDetector> FaceLandmarkDetector::create(
    const uint8_t* model_data, std::size_t model_size, void* shared_egl_display,
    void* shared_egl_context) {
    auto model = GpuTfliteModel::create(model_data, model_size, kConfig,
                                        shared_egl_display, shared_egl_context);
    if (!model) return nullptr;

    auto impl = std::make_unique<Impl>();
    impl->model = std::move(model);
    AVF_INFO(kTag, "detector ready (input %dx%d)", impl->model->input_size(),
             impl->model->input_size());
    return std::unique_ptr<FaceLandmarkDetector>(
        new FaceLandmarkDetector(std::move(impl)));
}

std::optional<LandmarkSet> FaceLandmarkDetector::detect(const float* rgb,
                                                        int width, int height) {
    Impl& s = *impl_;
    if (rgb == nullptr || width != s.model->input_size() ||
        height != s.model->input_size()) {
        return std::nullopt;
    }
    return decode(s.model->run_from_host(rgb), s.model->input_size());
}

std::optional<LandmarkSet> FaceLandmarkDetector::detect_texture(
    uint32_t gl_texture_id, int tex_width, int tex_height, const NormRect& roi) {
    (void)tex_width;
    (void)tex_height;
    Impl& s = *impl_;
    return decode(s.model->run_from_texture(gl_texture_id, roi),
                  s.model->input_size());
}

}  // namespace avf::android