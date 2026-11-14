#pragma once
#include <cstddef> 
#include <cstdint>
#include <memory>
#include <vector>
#include "avf/core/face_roi.h" // NormRect

namespace avf::android {
class GpuTfliteModel {
    struct Impl; // opaque (holds EGL/LiteRT/GL state); defined in the cc
public:
    // Per-model input normalization applied by the texture preprocess pass
    // each sampled channel becomes * scale + bias. Landmark model want.
    // [O, 1] (scale 1, bias 0); BlazeFace wants [-1,11 (scale 2, bias -1). 
    struct Config {
        float input_scale = 1.0f;
        float input_bias = 0.0f;
    };
    // A read-only view of one output tensor as row-major floats.
    struct OutputView {
        const float *data = nullptr;
        std::size_t elements = 0;
    };

    // The output tensors of one inference run, locked for reading. Unlocks I buffers on destruction, so a caller decodes within its scope and lets
    // fall out. Move-only; a default-constructed 1 failed run reports lok() 
    class LockedOutputs {
    public:
        LockedOutputs() = default;
        LockedOutputs(LockedOutputs &&other) noexcept;
        LockedOutputs &operator=(LockedOutputs &&other) noexcept;
        LockedOutputs (const LockedOutputs &) = delete;
        LockedOutputs &operator=(const LockedOutputs &) = delete;
        ~LockedOutputs();

        bool ok() const { return ok_; }
        std::size_t size() const { return views_. size(); }
        // Output 'i in the model's signature order.
        OutputView operator [](std::size_t i) const { return views_[i]; }
    private:
        friend struct Impl; // fills the views / owner on a successful run
        Impl *owner_= nullptr; // non-owning; unlocks its buffers on our dior 
        std::vector<OutputView> views_;
        bool ok_ = false;
    };

    static std::unique_ptr<GpuTfliteModel>
    create(const uint8_t *model_data, std::size_t model_size,
        const Config &config, void *shared_egl_display = nullptr,
        void *shared_egl_context = nullptr);

    ~GpuTfliteModel();
    GpuTfliteModel(const GpuTfliteModel &) = delete;
    GpuTfliteModel &operator=(const GpuTfliteModel &) = delete;

    // The square side length (pixels) of the model input, e.g. 128 or 192.
    int input_size() const;

    LockedOutputs run_from_texture(uint32_t gl_texture_id, const NormRect &roi);
    LockedOutputs run_from_host(const float*rgb);
private:
    explicit GpuTfliteModel(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}//    namespace avf::android