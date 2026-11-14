#include "avf/platforms/android/face_detector.h"

#include <memory>
#include <vector>

#include "avf/core/face_detection.h"
#include "avf/core/face_roi.h"  // NormRect
#include "avf/core/logger.h"
#include "avf/platforms/android/gpu_tflite_model.h"

namespace avf::android {

namespace {

constexpr char kTag[] = "AVF-FaceDet";

// A detection below this sigmoid confidence is treated as "no face" (ADR-0051).
constexpr float kScoreThreshold = 0.5f;

// BlazeFace expects its input normalized to [-1, 1] (MediaPipe ImageToTensor
// output_tensor_float_range {-1, 1}), i.e. channel*2 - 1.
constexpr GpuTfliteModel::Config kConfig{/*input_scale=*/2.0f,
                                         /*input_bias=*/-1.0f};

}  // namespace

struct FaceDetector::Impl {
    std::unique_ptr<GpuTfliteModel> model;
    // Precomputed SSD anchors for the loaded model (BlazeFace short-range).
    std::vector<FaceAnchor> anchors = face_detection_anchors();
};

FaceDetector::FaceDetector(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
FaceDetector::~FaceDetector() = default;

int FaceDetector::input_size() const { return impl_->model->input_size(); }

std::unique_ptr<FaceDetector> FaceDetector::create(const uint8_t* model_data,
                                                   std::size_t model_size,
                                                   void* shared_egl_display,
                                                   void* shared_egl_context) {
    auto model = GpuTfliteModel::create(model_data, model_size, kConfig,
                                        shared_egl_display, shared_egl_context);
    if (!model) return nullptr;

    auto impl = std::make_unique<Impl>();
    impl->model = std::move(model);
    AVF_INFO(kTag, "detector ready (input %dx%d, %zu anchors)",
             impl->model->input_size(), impl->model->input_size(),
             impl->anchors.size());
    return std::unique_ptr<FaceDetector>(new FaceDetector(std::move(impl)));
}

std::optional<FaceDetection> FaceDetector::detect_texture(uint32_t gl_texture_id,
                                                          int tex_width,
                                                          int tex_height) {
    (void)tex_width;
    (void)tex_height;
    Impl& s = *impl_;
    // DETECT scans the whole frame.
    GpuTfliteModel::LockedOutputs out =
        s.model->run_from_texture(gl_texture_id, NormRect{0.0f, 0.0f, 1.0f, 1.0f});
    if (!out.ok() || out.size() < 2) return std::nullopt;

    // Two outputs: the large one is the per-anchor box regressors
    // (num_anchors * coords), the small one is the per-anchor scores.
    GpuTfliteModel::OutputView regressors{};
    GpuTfliteModel::OutputView scores{};
    bool have_r = false;
    bool have_s = false;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const GpuTfliteModel::OutputView v = out[i];
        if (!have_r || v.elements > regressors.elements) {
            regressors = v;
            have_r = true;
        }
        if (!have_s || v.elements < scores.elements) {
            scores = v;
            have_s = true;
        }
    }
    if (regressors.data == scores.data) return std::nullopt;  // need two tensors
    const std::size_t num_anchors = scores.elements;
    // decode_face_detections indexes scores[i] and regressors[i*coords] for
    // every i < anchors.size(), so the score map must cover the anchor table
    // (guards against a model whose output layout doesn't match our anchors).
    if (num_anchors < s.anchors.size()) return std::nullopt;
    if (num_anchors == 0 || regressors.elements % num_anchors != 0) {
        return std::nullopt;
    }
    const int coords = static_cast<int>(regressors.elements / num_anchors);

    return decode_face_detections(regressors.data, scores.data, s.anchors,
                                  s.model->input_size(), kScoreThreshold, coords);
}

}  // namespace avf::android