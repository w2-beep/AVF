// GLEffectChain - the reusable GL effect-chain core (ADR-0048).
//
// The Effect Definition pass machinery - compile an ordered Effect Instance
// list into shader passes, ping-pong them through FBOs, bind per-instance
// params - was welded inside AndroidGLVideoSink. ADR-0048 extracts it into this
// shared module so both the editor sink (Preview) and the Capture render stage
// build on ONE tested base rather than a copy.
//
// Unlike the sink's original draw, this core renders to an OFFSCREEN texture at
// the target size (full-frame, no letterbox). Callers then blit that texture to
// wherever they present: the sink to its preview window, the Capture stage to
// both the preview window and the encoder input surface (each with its own
// aspect-fit). Rendering once and fanning out is exactly what Capture needs.
//
// GL-only (no host unit test); the owning EGL context must be current for every
// call. Pass 0 is always the OES root (samplerExternalOES -> sampler2D copy);
// the tail passes (1..N) are the Effect Instances, always sampler2D.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstddef>
#include <cstdint>
#include <vector>

#include "avf/api/editor.h"  // EffectInstance, ParamValue
#include "avf/core/face_effect_geometry.h"

namespace avf {
namespace android {

class GLEffectChain {
public:
    GLEffectChain() = default;
    ~GLEffectChain();

    GLEffectChain(const GLEffectChain&)            = delete;
    GLEffectChain& operator=(const GLEffectChain&) = delete;

    // Compile the OES root (pass 0) + a tail from `effects` (names resolved
    // against builtin_effects()); per-instance params override definition
    // defaults). Replaces any previously compiled chain. The context must be
    // current. Returns false on an unknown effect name or a shader/link
    // failure, leaving the chain empty (ready() == false).
    bool compile(const std::vector<EffectInstance>& effects) noexcept;

    [[nodiscard]] bool ready() const noexcept { return !passes_.empty(); }
    [[nodiscard]] size_t pass_count() const noexcept { return passes_.size(); }

    // Render `oes_tex` (sampled via the 4x4 `oes_xform` SurfaceTexture matrix)
    // through the chain into an internal RGBA offscreen texture of size w*h,
    // full-frame. Returns the processed texture id (owned by the chain; valid
    // until the next render()/teardown()), or 0 on failure. Context current.
    // `face_strength` scales the Face Effect warp (slim/eye) live: it is pushed
    // to the u_strength uniform every frame, so a slider drag updates in place
    // with no recompile (hot path). Ignored by non-face passes.
    uint32_t render(uint32_t oes_tex, const float* oes_xform, int w, int h,
                    const FaceEffectGeometry* face_geometry = nullptr,
                    float face_strength = 1.0f) noexcept;

    // The un-effected sampler2D copy made by the OES root pass during the most
    // recent render. Landmark Detector input must use this, not the chain's
    // final texture: Face Effects would otherwise detect their own warp.
    [[nodiscard]] uint32_t source_texture() const noexcept { return source_tex_; }

    // Release every GL object (programs, FBOs, textures, quad VBO). Context
    // must be current. Safe to call repeatedly.
    void teardown() noexcept;

private:
    struct BoundParam {
        int32_t    location = -1;
        ParamValue value{};
    };
    struct Pass {
        uint32_t program = 0;
        int32_t  u_tex = -1, u_xform = -1, a_pos = -1, a_uv = -1;
        bool     is_oes = false;
        bool     consumes_face_geometry = false;
        int32_t  u_face_valid = -1;
        int32_t  u_face_center = -1;
        int32_t  u_face_radius = -1;
        int32_t  u_left_eye_center = -1;
        int32_t  u_right_eye_center = -1;
        int32_t  u_aspect = -1;
        int32_t  u_strength = -1;
        std::vector<BoundParam> bound_params;
    };

    bool ensure_quad() noexcept;
    void resize_fbos(int w, int h) noexcept;
    void delete_passes() noexcept;

    std::vector<Pass> passes_;
    uint32_t          fbo_[2]     = {0, 0};
    uint32_t          fbo_tex_[2] = {0, 0};
    int               fbo_w_      = 0;
    int               fbo_h_      = 0;
    uint32_t          quad_vbo_   = 0;
    uint32_t          source_tex_ = 0;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__