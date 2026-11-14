#include "avf/platforms/android/gpu_tflite_model.h"

#include <EGL/egl.h>
#include <GLES3/gl32.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "avf/core/logger.h"
#include "litert/c/litert_any.h"
#include "litert/c/litert_common.h"
#include "litert/c/litert_compiled_model.h"
#include "litert/c/litert_environment.h"
#include "litert/c/litert_environment_options.h"
#include "litert/c/litert_model.h"
#include "litert/c/litert_model_types.h"
#include "litert/c/litert_options.h"
#include "litert/c/litert_tensor_buffer.h"
#include "litert/c/litert_tensor_buffer_requirements.h"
#include "litert/c/litert_opaque_options.h"

namespace avf::android {

namespace {

constexpr char kTag[] = "AVF-GpuModel";

bool Ok(LiteRtStatus status, const char* what) {
    if (status != kLiteRtStatusOk) {
        AVF_ERROR(kTag, "%s failed (LiteRtStatus=%d)", what, static_cast<int>(status));
        return false;
    }
    return true;
}

std::size_t ElementCount(const LiteRtRankedTensorType& type) {
    std::size_t n = 1;
    for (unsigned int i = 0; i < type.layout.rank; ++i) {
        const int32_t dim = type.layout.dimensions[i];
        n *= (dim > 0) ? static_cast<std::size_t>(dim) : 0;
    }
    return n;
}

const char* BufTypeName(LiteRtTensorBufferType t) {
    switch (t) {
        case kLiteRtTensorBufferTypeHostMemory:  return "HostMemory";
        case kLiteRtTensorBufferTypeAhwb:        return "Ahwb";
        case kLiteRtTensorBufferTypeGlBuffer:    return "GlBuffer";
        case kLiteRtTensorBufferTypeGlTexture:   return "GlTexture";
        case kLiteRtTensorBufferTypeOpenClBuffer:return "OpenClBuffer";
        default:                                 return "other";
    }
}

// Picks the tensor buffer type from those the compiled model advertises.
// `prefer_gl` (set for the model INPUT when EGL is up) keeps the zero-copy path:
// the compute preprocess writes a GL SSBO, so the input wants GLBuffer when
// offered (ADR-0049). Outputs pass prefer_gl=false and prefer HostMemory so the
// decode can read the floats on the CPU. Either way, only a type the model
// actually supports is chosen, falling back to the first advertised.
bool PickBufferType(LiteRtTensorBufferRequirements req, const char* label,
                    bool prefer_gl, LiteRtTensorBufferType* chosen) {
    int num = 0;
    if (!Ok(LiteRtGetNumTensorBufferRequirementsSupportedBufferTypes(req, &num),
            "LiteRtGetNumTensorBufferRequirementsSupportedBufferTypes") ||
        num <= 0) {
        return false;
    }
    LiteRtTensorBufferType first = kLiteRtTensorBufferTypeUnknown;
    bool host_ok = false;
    bool gl_ok = false;
    for (int i = 0; i < num; ++i) {
        LiteRtTensorBufferType t = kLiteRtTensorBufferTypeUnknown;
        if (!Ok(LiteRtGetTensorBufferRequirementsSupportedTensorBufferType(req, i, &t),
                "LiteRtGetTensorBufferRequirementsSupportedTensorBufferType")) {
            return false;
        }
        AVF_INFO(kTag, " %s supports buffer type[%d] = %s (%d)", label, i,
                 BufTypeName(t), static_cast<int>(t));
        if (i == 0) first = t;
        if (t == kLiteRtTensorBufferTypeHostMemory) host_ok = true;
        if (t == kLiteRtTensorBufferTypeGlBuffer) gl_ok = true;
    }
    if (prefer_gl && gl_ok) {
        *chosen = kLiteRtTensorBufferTypeGlBuffer;
    } else if (host_ok) {
        *chosen = kLiteRtTensorBufferTypeHostMemory;
    } else {
        *chosen = first;
    }
    return true;
}

bool InitEgl(EGLDisplay shared_display, EGLContext shared_context,
             EGLDisplay* out_display, EGLContext* out_context,
             EGLSurface* out_surface) {
    EGLDisplay display = shared_display != EGL_NO_DISPLAY
        ? shared_display
        : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY) return false;
    if (!eglInitialize(display, nullptr, nullptr)) return false;

    const EGLint cfg_attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                                EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(display, cfg_attrs, &cfg, 1, &num_cfg) || num_cfg < 1) {
        return false;
    }
    const EGLint ctx_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                                EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
    EGLContext context = eglCreateContext(display, cfg, shared_context, ctx_attrs);
    if (context == EGL_NO_CONTEXT) return false;

    const EGLint pb_attrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(display, cfg, pb_attrs);
    if (surface == EGL_NO_SURFACE) {
        eglDestroyContext(display, context);
        return false;
    }
    if (!eglMakeCurrent(display, surface, surface, context)) {
        eglDestroySurface(display, surface);
        eglDestroyContext(display, context);
        return false;
    }
    *out_display = display;
    *out_context = context;
    *out_surface = surface;
    return true;
}

// One model-input or -output tensor buffer, plus its GL id when GPU-backed.
struct TensorSlot {
    LiteRtTensorBuffer buffer = nullptr;
    std::size_t elements = 0;
    LiteRtTensorBufferType type = kLiteRtTensorBufferTypeHostMemory;
    GLuint gl_id = 0;
};

bool MakeBuffer(LiteRtEnvironment env, LiteRtTensorBufferType type,
                const LiteRtRankedTensorType& tensor_type,
                std::size_t size_bytes, std::size_t elements, TensorSlot* slot) {
    slot->type = type;
    slot->elements = elements;
    if (type == kLiteRtTensorBufferTypeGlBuffer) {
        GLuint id = 0;
        glGenBuffers(1, &id);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, id);
        glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(size_bytes),
                     nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        if (id == 0 || glGetError() != GL_NO_ERROR) {
            AVF_ERROR(kTag, "glGenBuffers/glBufferData failed (id=%u)", id);
            if (id) glDeleteBuffers(1, &id);
            return false;
        }
        slot->gl_id = id;
        if (!Ok(LiteRtCreateTensorBufferFromGlBuffer(
                env, &tensor_type, GL_SHADER_STORAGE_BUFFER, id, size_bytes, 0,
                /*deallocator=*/nullptr, &slot->buffer),
                "LiteRtCreateTensorBufferFromGlBuffer")) {
            glDeleteBuffers(1, &id);
            slot->gl_id = 0;
            return false;
        }
        return true;
    }
    return Ok(LiteRtCreateManagedTensorBuffer(env, type, &tensor_type, size_bytes,
                                              &slot->buffer),
              "LiteRtCreateManagedTensorBuffer");
}

}  // namespace

struct GpuTfliteModel::Impl {
    LiteRtEnvironment env = nullptr;
    LiteRtModel model = nullptr;
    LiteRtOptions options = nullptr;
    LiteRtCompiledModel compiled = nullptr;

    // Offscreen EGL context the runner owns, so LiteRT's GPU accelerator can
    // allocate/interop GL buffers (ADR-0049). display is not terminated on
    // teardown (process-shared); context/surface are ours to destroy.
    EGLDisplay egl_display = EGL_NO_DISPLAY;
    EGLContext egl_context = EGL_NO_CONTEXT;
    EGLSurface egl_surface = EGL_NO_SURFACE;

    std::vector<uint8_t> model_bytes;  // must outlive `model`
    int input_side = 0;
    float input_scale = 1.0f;
    float input_bias = 0.0f;

    TensorSlot input;
    std::vector<TensorSlot> outputs;

    // GLES compute program for the texture-in preprocessing pass (built lazily).
    GLuint compute_prog = 0;
    GLint u_side_loc = -1;
    GLint u_roi_loc = -1;
    GLint u_scale_loc = -1;
    GLint u_bias_loc = -1;

    bool make_current() {
        if (egl_display == EGL_NO_DISPLAY) return false;
        return eglMakeCurrent(egl_display, egl_surface, egl_surface, egl_context);
    }

    bool build_compute();
    void preprocess_texture(uint32_t gl_texture_id, const NormRect& roi);
    bool run();
    LockedOutputs lock_outputs();
    void unlock_outputs();

    ~Impl() {
        // GL-backed tensor buffers must be released while our context is
        // current, so bind it first: create()'s early-return teardown and the
        // detector thread's exit may not leave it current.
        make_current();
        if (compute_prog) glDeleteProgram(compute_prog);
        for (auto& o : outputs) {
            if (o.buffer) LiteRtDestroyTensorBuffer(o.buffer);
            if (o.gl_id) glDeleteBuffers(1, &o.gl_id);
        }
        if (input.buffer) LiteRtDestroyTensorBuffer(input.buffer);
        if (input.gl_id) glDeleteBuffers(1, &input.gl_id);
        if (compiled) LiteRtDestroyCompiledModel(compiled);
        if (options) LiteRtDestroyOptions(options);
        if (model) LiteRtDestroyModel(model);
        if (env) LiteRtDestroyEnvironment(env);
        if (egl_display != EGL_NO_DISPLAY) {
            eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           EGL_NO_CONTEXT);
            if (egl_surface != EGL_NO_SURFACE) {
                eglDestroySurface(egl_display, egl_surface);
            }
            if (egl_context != EGL_NO_CONTEXT) {
                eglDestroyContext(egl_display, egl_context);
            }
        }
    }
};

// ----------------- LockedOutputs -----------------

GpuTfliteModel::LockedOutputs::LockedOutputs(LockedOutputs&& other) noexcept
    : owner_(other.owner_), views_(std::move(other.views_)), ok_(other.ok_) {
    other.owner_ = nullptr;
    other.ok_ = false;
}

GpuTfliteModel::LockedOutputs& GpuTfliteModel::LockedOutputs::operator=(
    LockedOutputs&& other) noexcept {
    if (this != &other) {
        if (owner_) owner_->unlock_outputs();
        owner_ = other.owner_;
        views_ = std::move(other.views_);
        ok_ = other.ok_;
        other.owner_ = nullptr;
        other.ok_ = false;
    }
    return *this;
}

GpuTfliteModel::LockedOutputs::~LockedOutputs() {
    if (owner_) owner_->unlock_outputs();
}

// ---------------- Impl inference helpers ----------------

bool GpuTfliteModel::Impl::build_compute() {
    if (compute_prog != 0) return true;
    // Samples u_src over the requested top-down Face ROI into a side*side*3 NHWC
    // float SSBO, normalizing each channel as c*u_scale + u_bias (per-model;
    // [0,1] landmark -> 1/0; [-1,1] BlazeFace -> 2/-1). The shader flips only at
    // the GL sampling boundary, so SSBO row 0 stays the model/CPU path's top row.
    static const char* kComputeSrc = R"(#version 310 es
layout(local_size_x = 8, local_size_y = 8) in;
precision highp float;
uniform sampler2D u_src;
uniform int u_side;
uniform vec4 u_roi;
uniform float u_scale;
uniform float u_bias;
layout(std430, binding = 0) writeonly buffer OutBuf { float data[]; };
void main() {
    int x = int(gl_GlobalInvocationID.x);
    int y = int(gl_GlobalInvocationID.y);
    if (x >= u_side || y >= u_side) return;
    // Model rows and Face ROI coordinates are top-down; OpenGL texture UVs are
    // bottom-up. Convert precisely at this sampling boundary.
    vec2 model_uv = (vec2(float(x), float(y)) + 0.5) / float(u_side);
    vec2 src_top_down = u_roi.xy + model_uv * u_roi.zw;
    vec2 src_uv = vec2(src_top_down.x, 1.0 - src_top_down.y);
    vec3 c = texture(u_src, clamp(src_uv, 0.0, 1.0)).rgb * u_scale + u_bias;
    int idx = (y * u_side + x) * 3;
    data[idx]     = c.r;
    data[idx + 1] = c.g;
    data[idx + 2] = c.b;
}
)";

    GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(sh, 1, &kComputeSrc, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        AVF_ERROR(kTag, "compute compile failed: %s", log);
        glDeleteShader(sh);
        return false;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, sh);
    glLinkProgram(prog);
    glDeleteShader(sh);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        AVF_ERROR(kTag, "compute link failed: %s", log);
        glDeleteProgram(prog);
        return false;
    }
    compute_prog = prog;
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "u_src"), 0);
    u_side_loc = glGetUniformLocation(prog, "u_side");
    u_roi_loc = glGetUniformLocation(prog, "u_roi");
    u_scale_loc = glGetUniformLocation(prog, "u_scale");
    u_bias_loc = glGetUniformLocation(prog, "u_bias");
    return true;
}

void GpuTfliteModel::Impl::preprocess_texture(uint32_t gl_texture_id,
                                              const NormRect& roi) {
    glUseProgram(compute_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, gl_texture_id);
    glUniform1i(u_side_loc, input_side);
    glUniform4f(u_roi_loc, roi.x, roi.y, roi.w, roi.h);
    glUniform1f(u_scale_loc, input_scale);
    glUniform1f(u_bias_loc, input_bias);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, input.gl_id);
    const GLuint groups = static_cast<GLuint>((input_side + 7) / 8);
    glDispatchCompute(groups, groups, 1);
    // Ensure the SSBO write is visible to LiteRT's read before inference.
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glFinish();
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
}

bool GpuTfliteModel::Impl::run() {
    std::vector<LiteRtTensorBuffer> ins{input.buffer};
    std::vector<LiteRtTensorBuffer> outs;
    outs.reserve(outputs.size());
    for (auto& o : outputs) outs.push_back(o.buffer);

    if (!Ok(LiteRtRunCompiledModel(compiled, 0, ins.size(), ins.data(),
                                   outs.size(), outs.data()),
            "LiteRtRunCompiledModel")) {
        char* msgs = nullptr;
        if (LiteRtCompiledModelGetErrorMessages(compiled, &msgs) ==
            kLiteRtStatusOk && msgs != nullptr) {
            AVF_ERROR(kTag, "run error detail: %s", msgs);
            free(msgs);
        }
        return false;
    }
    return true;
}

GpuTfliteModel::LockedOutputs GpuTfliteModel::Impl::lock_outputs() {
    LockedOutputs locked;
    locked.views_.reserve(outputs.size());
    for (auto& o : outputs) {
        void* host = nullptr;
        if (!Ok(LiteRtLockTensorBuffer(o.buffer, &host,
                                       kLiteRtTensorBufferLockModeRead),
                "LiteRtLockTensorBuffer(output)")) {
            // Roll back the buffers already locked this call, report failure.
            for (auto& done : outputs) {
                if (&done == &o) break;
                LiteRtUnlockTensorBuffer(done.buffer);
            }
            return LockedOutputs{};
        }
        locked.views_.push_back(
            OutputView{static_cast<const float*>(host), o.elements});
    }
    locked.owner_ = this;
    locked.ok_ = true;
    return locked;
}

void GpuTfliteModel::Impl::unlock_outputs() {
    for (auto& o : outputs) {
        if (o.buffer) LiteRtUnlockTensorBuffer(o.buffer);
    }
}

// ---------------- GpuTfliteModel ----------------

GpuTfliteModel::GpuTfliteModel(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
GpuTfliteModel::~GpuTfliteModel() = default;

int GpuTfliteModel::input_size() const { return impl_->input_side; }

std::unique_ptr<GpuTfliteModel> GpuTfliteModel::create(
    const uint8_t* model_data, std::size_t model_size, const Config& config,
    void* shared_egl_display, void* shared_egl_context) {
    if (model_data == nullptr || model_size == 0) return nullptr;

    auto impl = std::make_unique<Impl>();
    impl->model_bytes.assign(model_data, model_data + model_size);
    impl->input_scale = config.input_scale;
    impl->input_bias = config.input_bias;

    // Bring up an EGL context so the GPU accelerator can allocate GL buffers; if
    // that fails we still run (LiteRT falls back to CPU / host memory).
    const EGLDisplay requested_display =
        shared_egl_display ? static_cast<EGLDisplay>(shared_egl_display)
                           : EGL_NO_DISPLAY;
    const EGLContext requested_context =
        shared_egl_context ? static_cast<EGLContext>(shared_egl_context)
                           : EGL_NO_CONTEXT;
    const bool have_egl = InitEgl(requested_display, requested_context,
                                  &impl->egl_display, &impl->egl_context,
                                  &impl->egl_surface);
    AVF_INFO(kTag, "EGL %s", have_egl ? "ready (GPU eligible)" : "unavailable (CPU)");

    std::vector<LiteRtEnvOption> env_opts;
    if (have_egl) {
        LiteRtEnvOption d;
        d.tag = kLiteRtEnvOptionTagEglDisplay;
        d.value.type = kLiteRtAnyTypeVoidPtr;
        d.value.ptr_value = impl->egl_display;
        env_opts.push_back(d);
        LiteRtEnvOption c;
        c.tag = kLiteRtEnvOptionTagEglContext;
        c.value.type = kLiteRtAnyTypeVoidPtr;
        c.value.ptr_value = impl->egl_context;
        env_opts.push_back(c);
    }
    if (!Ok(LiteRtCreateEnvironment(static_cast<int>(env_opts.size()),
                                    env_opts.empty() ? nullptr : env_opts.data(),
                                    &impl->env),
            "LiteRtCreateEnvironment")) {
        return nullptr;
    }
    if (!Ok(LiteRtCreateModelFromBuffer(impl->env, impl->model_bytes.data(),
                                        impl->model_bytes.size(), &impl->model),
            "LiteRtCreateModelFromBuffer")) {
        return nullptr;
    }

    const LiteRtHwAcceleratorSet accel =
        have_egl ? (kLiteRtHwAcceleratorGpu | kLiteRtHwAcceleratorCpu)
                 : kLiteRtHwAcceleratorCpu;
    if (!Ok(LiteRtCreateOptions(&impl->options), "LiteRtCreateOptions")) {
        return nullptr;
    }
    if (!Ok(LiteRtSetOptionsHardwareAccelerators(impl->options, accel),
            "LiteRtSetOptionsHardwareAccelerators")) {
        return nullptr;
    }

    // FP16 roughly halves GPU inference time on mobile GPUs (ADR-0049 perf).
    // The vendored LiteRT prebuilt does not export the Lrt*Gpu* options helpers,
    // so we build the opaque option directly: the GPU accelerator keys its
    // options by "gpu_options" and parses the payload as TOML. Best-effort — on
    // any failure we fall back to FP32 and log.
    if (have_egl) {
        static const char kGpuPrecisionToml[] = "precision = \"fp16\"";
        LiteRtOpaqueOptions gpu_opts = nullptr;
        if (Ok(LiteRtCreateOpaqueOptions("gpu_options",
                                         const_cast<char*>(kGpuPrecisionToml),
                                         /*payload_destructor=*/nullptr,
                                         &gpu_opts),
               "LiteRtCreateOpaqueOptions(gpu)")) {
            if (Ok(LiteRtAddOpaqueOptions(impl->options, gpu_opts),
                   "LiteRtAddOpaqueOptions(gpu)")) {
                AVF_INFO(kTag, "GPU FP16 precision requested");
            } else {
                LiteRtDestroyOpaqueOptions(gpu_opts);
            }
        }
    }

    if (!Ok(LiteRtCreateCompiledModel(impl->env, impl->model, impl->options,
                                      &impl->compiled),
            "LiteRtCreateCompiledModel")) {
        return nullptr;
    }

    LiteRtSignature signature = nullptr;
    if (!Ok(LiteRtGetModelSignature(impl->model, 0, &signature),
            "LiteRtGetModelSignature")) {
        return nullptr;
    }
    constexpr LiteRtParamIndex kSignatureIndex = 0;

    // ---- Input buffer (NHWC 1, side, side, 3) ----
    LiteRtTensor in_tensor = nullptr;
    if (!Ok(LiteRtGetSignatureInputTensorByIndex(signature, 0, &in_tensor),
            "LiteRtGetSignatureInputTensorByIndex")) {
        return nullptr;
    }
    LiteRtRankedTensorType in_type;
    if (!Ok(LiteRtGetRankedTensorType(in_tensor, &in_type),
            "LiteRtGetRankedTensorType(input)")) {
        return nullptr;
    }

    // Validate the input geometry we trust downstream before allocating: the
    // compute preprocess writes side*side*3 floats and run_from_host memcpy's
    // input.elements, and `groups = (side+7)/8` is cast to GLuint. A malformed
    // model advertising a non-square, non-3-channel, or non-positive input must
    // be rejected here rather than overrun an SSBO / wrap a dispatch later.
    if (in_type.layout.rank < 4) {
        AVF_ERROR(kTag, "unexpected input rank %u (want NHWC)",
                  in_type.layout.rank);
        return nullptr;
    }
    const int32_t in_h = in_type.layout.dimensions[1];
    const int32_t in_w = in_type.layout.dimensions[2];
    const int32_t in_c = in_type.layout.dimensions[3];
    if (in_h <= 0 || in_w <= 0 || in_h != in_w || in_c != 3) {
        AVF_ERROR(kTag,
                  "unsupported input shape (h=%d w=%d c=%d; want square RGB)",
                  in_h, in_w, in_c);
        return nullptr;
    }
    impl->input_side = in_h;
    if (ElementCount(in_type) !=
        static_cast<std::size_t>(in_h) * static_cast<std::size_t>(in_h) * 3) {
        AVF_ERROR(kTag, "input element count %zu != %d*%d*3",
                  ElementCount(in_type), in_h, in_h);
        return nullptr;
    }

    LiteRtTensorBufferRequirements in_req = nullptr;
    if (!Ok(LiteRtGetCompiledModelInputBufferRequirements(
                impl->compiled, kSignatureIndex, 0, &in_req),
            "LiteRtGetCompiledModelInputBufferRequirements")) {
        return nullptr;
    }
    std::size_t in_size = 0;
    if (!Ok(LiteRtGetTensorBufferRequirementsBufferSize(in_req, &in_size),
            "LiteRtGetTensorBufferRequirementsBufferSize(input)")) {
        return nullptr;
    }
    LiteRtTensorBufferType in_buf_type = kLiteRtTensorBufferTypeHostMemory;
    if (!PickBufferType(in_req, "input", /*prefer_gl=*/have_egl, &in_buf_type)) {
        return nullptr;
    }
    if (!MakeBuffer(impl->env, in_buf_type, in_type, in_size,
                    ElementCount(in_type), &impl->input)) {
        return nullptr;
    }

    // ---- Output buffers ----
    LiteRtParamIndex num_outputs = 0;
    if (!Ok(LiteRtGetNumSignatureOutputs(signature, &num_outputs),
            "LiteRtGetNumSignatureOutputs")) {
        return nullptr;
    }
    for (LiteRtParamIndex i = 0; i < num_outputs; ++i) {
        LiteRtTensor out_tensor = nullptr;
        if (!Ok(LiteRtGetSignatureOutputTensorByIndex(signature, i, &out_tensor),
                "LiteRtGetSignatureOutputTensorByIndex")) {
            return nullptr;
        }
        LiteRtRankedTensorType out_type;
        if (!Ok(LiteRtGetRankedTensorType(out_tensor, &out_type),
                "LiteRtGetRankedTensorType(output)")) {
            return nullptr;
        }
        LiteRtTensorBufferRequirements out_req = nullptr;
        if (!Ok(LiteRtGetCompiledModelOutputBufferRequirements(
                    impl->compiled, kSignatureIndex, i, &out_req),
                "LiteRtGetCompiledModelOutputBufferRequirements")) {
            return nullptr;
        }
        std::size_t out_size = 0;
        if (!Ok(LiteRtGetTensorBufferRequirementsBufferSize(out_req, &out_size),
                "LiteRtGetTensorBufferRequirementsBufferSize(output)")) {
            return nullptr;
        }
        LiteRtTensorBufferType out_buf_type = kLiteRtTensorBufferTypeHostMemory;
        if (!PickBufferType(out_req, "output", /*prefer_gl=*/false, &out_buf_type)) {
            return nullptr;
        }
        TensorSlot slot;
        if (!MakeBuffer(impl->env, out_buf_type, out_type, out_size,
                        ElementCount(out_type), &slot)) {
            return nullptr;
        }
        impl->outputs.push_back(slot);
    }
    AVF_INFO(kTag, "runner ready (input %dx%d, %zu outputs, egl=%d, norm=%.1f/%.1f)",
             impl->input_side, impl->input_side, impl->outputs.size(),
             have_egl ? 1 : 0, impl->input_scale, impl->input_bias);
    return std::unique_ptr<GpuTfliteModel>(new GpuTfliteModel(std::move(impl)));
}

GpuTfliteModel::LockedOutputs GpuTfliteModel::run_from_texture(
    uint32_t gl_texture_id, const NormRect& roi) {
    Impl& s = *impl_;
    if (!s.make_current()) {
        AVF_ERROR(kTag, "run_from_texture: eglMakeCurrent failed");
        return LockedOutputs{};
    }
    if (s.input.gl_id == 0) {
        AVF_ERROR(kTag, "run_from_texture requires the GPU (GL-buffer) input path");
        return LockedOutputs{};
    }
    if (!s.build_compute()) return LockedOutputs{};
    s.preprocess_texture(gl_texture_id, roi);
    if (!s.run()) return LockedOutputs{};
    return s.lock_outputs();
}

GpuTfliteModel::LockedOutputs GpuTfliteModel::run_from_host(const float* rgb) {
    Impl& s = *impl_;
    if (s.egl_display != EGL_NO_DISPLAY && !s.make_current()) {
        AVF_ERROR(kTag, "run_from_host: eglMakeCurrent failed");
        return LockedOutputs{};
    }
    if (rgb == nullptr) return LockedOutputs{};

    void* host = nullptr;
    if (!Ok(LiteRtLockTensorBuffer(s.input.buffer, &host,
                                   kLiteRtTensorBufferLockModeWrite),
            "LiteRtLockTensorBuffer(input)")) {
        return LockedOutputs{};
    }
    std::memcpy(host, rgb, s.input.elements * sizeof(float));
    LiteRtUnlockTensorBuffer(s.input.buffer);

    if (!s.run()) return LockedOutputs{};
    return s.lock_outputs();
}

}  // namespace avf::android