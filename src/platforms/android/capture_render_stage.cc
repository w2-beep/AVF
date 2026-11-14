#include "avf/platforms/android/capture_render_stage.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>  // GL_TEXTURE_EXTERNAL_OES
#include <android/native_window.h>
#include <android/surface_texture.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include <cmath>
#include <cstring>
#include <string>

#include "avf/core/logger.h"
#include "avf/core/face_effect_geometry.h"
#include "avf/core/face_mesh_topology.h"
#include "avf/core/face_roi.h"
#include "avf/core/face_effect_warp.h"
#include "avf/core/face_track_state.h"
#include "avf/core/landmark_coords.h"
#include "avf/core/landmark_predictor.h"
#include "avf/core/landmark_set.h"
#include "avf/core/landmark_smoother.h"
#include "avf/platforms/android/android_jvm.h"
#include "avf/platforms/android/effect_shaders.h"     // kVertexShader / kFragPassthrough
#include "avf/platforms/android/face_detector.h"
#include "avf/platforms/android/face_landmark_detector.h"
#include "avf/platforms/android/gl_effect_chain.h"    // shared effect-chain core (ADR-0048)
#include "avf/platforms/android/gl_surface_texture.h"
#include "avf/platforms/android/gl_util.h"            // gl_build_program, GLQuad

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::CaptureRenderStage";
}  // namespace

struct CaptureRenderStage::Impl {
    Config          cfg{};
    ANativeWindow*  preview_window = nullptr;

    std::thread          thread;
    std::atomic<bool>    running{false};

    // init handshake: create() blocks until the render thread has finished GL
    // bring-up so camera_target_window() is valid before the camera opens.
    std::mutex              init_mu;
    std::condition_variable init_cv;
    bool                    init_done = false;
    bool                    init_ok   = false;
    NativeWindowHandle      camera_window = nullptr;

    // GL/EGL - owned and only ever touched by the render thread.
    EGLDisplay dpy  = EGL_NO_DISPLAY;
    EGLContext ctx  = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig  ecfg = nullptr;

    // sampler2D passthrough used to blit the chain's processed texture to the
    // preview window (the OES root now lives inside GLEffectChain).
    GLuint present_prog = 0;
    GLint  p_pos = -1, p_uv = -1, p_tex = -1, p_xform = -1;

    GLuint oes_tex = 0;
    GlQuad quad;
    GLEffectChain chain;  // shared effect-chain core (ADR-0048)
    DecoderSurfaceTexture st{};

    // Last processed frame + its display-oriented size. Kept across frames so a
    // loop tick with no new camera frame re-presents the last one (no black
    // flash), and so present can aspect-fit to the upright content dimensions.
    GLuint processed_tex = 0;
    int    content_w = 0;
    int    content_h = 0;

    // Live effect switch: set_effect() stashes a request; the render thread
    // recompiles the chain on its own context before the next frame.
    std::mutex  fx_mu;
    std::string fx_pending;
    bool        fx_dirty = false;

    // Landmark Detector merge-loop. Its GL context shares with this render
    // context, but inference lives on its own thread; capture rendering only
    // publishes the latest texture and consumes the latest finished geometry.
    std::thread             detector_thread;
    std::mutex              detector_mu;
    std::condition_variable detector_cv;
    bool                    detector_stop = false;
    bool                    detector_dirty = false;
    bool                    detector_busy = false;
    uint32_t                detector_tex = 0;
    int                     detector_w = 0;
    int                     detector_h = 0;
    GLuint                  detector_copy_tex = 0;
    GLuint                  detector_read_fbo = 0;
    GLuint                  detector_draw_fbo = 0;
    GLsync                  detector_fence = nullptr;
    std::chrono::steady_clock::time_point detector_submit_tp{};  // [DEBUG-lat]
    std::mutex              geometry_mu;
    // Two most-recent smoothed sets + their capture (submit) times, so the
    // render thread can extrapolate to the present and compensate detection
    // latency (predict_landmarks). Effects and the overlay both read the
    // prediction, so they track a moving face instead of trailing it.
    LandmarkSet             latest_landmarks;
    LandmarkSet             prev_landmarks;
    double                  latest_landmarks_t = 0.0;
    double                  prev_landmarks_t = 0.0;

    // Face Effect warp strength, pushed to u_strength each frame (hot path;
    // slider-driven, no recompile). 1.0 = definition default.
    std::atomic<float>      effect_intensity{1.0f};
    // Which Face Effect warp is active (mirrors FaceWarp), so the overlay can
    // move its mesh the same way the image is warped. Set on the render thread
    // when the chain is (re)compiled.
    std::atomic<int>        current_face_warp{static_cast<int>(FaceWarp::None)};

    // Landmark Set debug overlay (contour lines + all points over the preview).
    std::atomic<bool> overlay_enabled{false};
    GLuint            overlay_prog = 0;
    GLint             ov_pos = -1, ov_color = -1, ov_point_size = -1;
    GLuint            overlay_vbo = 0;

    void render_main();
    bool init_gl(JNIEnv* env);
    void teardown_gl(JNIEnv* env);
    void draw_frame();
    void draw_landmark_overlay(const LandmarkSet& pts);
    void apply_pending_effect();
    void start_landmark_detector();
    void stop_landmark_detector();
    void landmark_main();
    bool copy_detector_frame(uint32_t texture, int width, int height);
    void teardown_detector_copy();
};

bool CaptureRenderStage::Impl::init_gl(JNIEnv* env) {
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) { AVF_ERROR(TAG, "eglGetDisplay failed"); return false; }
    EGLint maj = 0, min = 0;
    if (!eglInitialize(dpy, &maj, &min)) {
        AVF_ERROR(TAG, "eglInitialize failed: 0x%x", eglGetError());
        return false;
    }

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
        EGL_NONE,
    };
    EGLint num = 0;
    if (!eglChooseConfig(dpy, cfg_attrs, &ecfg, 1, &num) || num < 1) {
        AVF_ERROR(TAG, "eglChooseConfig failed: 0x%x", eglGetError());
        return false;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    ctx = eglCreateContext(dpy, ecfg, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT) {
        AVF_ERROR(TAG, "eglCreateContext failed: 0x%x", eglGetError());
        return false;
    }

    surf = eglCreateWindowSurface(dpy, ecfg, preview_window, nullptr);
    if (surf == EGL_NO_SURFACE) {
        AVF_ERROR(TAG, "eglCreateWindowSurface failed: 0x%x", eglGetError());
        return false;
    }
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
        AVF_ERROR(TAG, "eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }

    present_prog = gl_build_program(kVertexShader, kFragPassthrough);
    if (!present_prog) { AVF_ERROR(TAG, "present program link failed"); return false; }
    p_pos  = glGetAttribLocation (present_prog, "a_pos");
    p_uv   = glGetAttribLocation (present_prog, "a_uv");
    p_tex  = glGetUniformLocation(present_prog, "u_tex");
    p_xform= glGetUniformLocation(present_prog, "u_xform");

    overlay_prog = gl_build_program(kVertexLandmarkOverlay, kFragLandmarkOverlay);
    if (!overlay_prog) { AVF_ERROR(TAG, "overlay program link failed"); return false; }
    ov_pos        = glGetAttribLocation (overlay_prog, "a_pos");
    ov_color      = glGetUniformLocation(overlay_prog, "u_color");
    ov_point_size = glGetUniformLocation(overlay_prog, "u_point_size");
    glGenBuffers(1, &overlay_vbo);

    if (!quad.init()) { AVF_ERROR(TAG, "quad init failed"); return false; }

    // Start with a passthrough chain (OES root, no effects); set_effect() grows it.
    if (!chain.compile({})) { AVF_ERROR(TAG, "effect chain compile failed"); return false; }

    glGenTextures(1, &oes_tex);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    if (!create_decoder_surface_texture(env, oes_tex, cfg.camera_width,
                                        cfg.camera_height, st)) {
        AVF_ERROR(TAG, "create_decoder_surface_texture failed");
        release_decoder_surface_texture(env, st);
        return false;
    }
    AVF_INFO(TAG, "capture GL init ok (%dx%d), camera_win=%p", cfg.camera_width,
             cfg.camera_height, (void*)st.decoder_window);
    start_landmark_detector();
    return true;
}

void CaptureRenderStage::Impl::start_landmark_detector() {
    if (cfg.face_landmark_model.empty()) return;
    detector_thread = std::thread([this] { landmark_main(); });
}

void CaptureRenderStage::Impl::stop_landmark_detector() {
    {
        std::lock_guard<std::mutex> lk(detector_mu);
        detector_stop = true;
        detector_dirty = false;
    }
    detector_cv.notify_one();
    if (detector_thread.joinable()) detector_thread.join();
}

bool CaptureRenderStage::Impl::copy_detector_frame(uint32_t texture, int width, int height) {
    if (width <= 0 || height <= 0) return false;
    if (!detector_copy_tex) glGenTextures(1, &detector_copy_tex);
    if (!detector_read_fbo) glGenFramebuffers(1, &detector_read_fbo);
    if (!detector_draw_fbo) glGenFramebuffers(1, &detector_draw_fbo);
    if (!detector_copy_tex || !detector_read_fbo || !detector_draw_fbo) return false;

    glBindTexture(GL_TEXTURE_2D, detector_copy_tex);
    if (width != detector_w || height != detector_h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, detector_read_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, detector_draw_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, detector_copy_tex, 0);
    if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
        glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        AVF_WARN(TAG, "Landmark Detector copy framebuffer incomplete");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return false;
    }
    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                      GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (detector_fence) glDeleteSync(detector_fence);
    detector_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    detector_w = width;
    detector_h = height;
    return detector_fence != nullptr;
}

void CaptureRenderStage::Impl::teardown_detector_copy() {
    if (detector_fence) { glDeleteSync(detector_fence); detector_fence = nullptr; }
    if (detector_read_fbo) {
        glDeleteFramebuffers(1, &detector_read_fbo);
        detector_read_fbo = 0;
    }
    if (detector_draw_fbo) {
        glDeleteFramebuffers(1, &detector_draw_fbo);
        detector_draw_fbo = 0;
    }
    if (detector_copy_tex) {
        glDeleteTextures(1, &detector_copy_tex);
        detector_copy_tex = 0;
    }
}

void CaptureRenderStage::Impl::landmark_main() {
    auto detector = FaceLandmarkDetector::create(
        cfg.face_landmark_model.data(), cfg.face_landmark_model.size(),
        static_cast<void*>(dpy), static_cast<void*>(ctx));
    if (!detector) {
        AVF_WARN(TAG, "Landmark Detector unavailable; Face Effects pass through");
        return;
    }
    // Face-detector bootstrap (ADR-0051): the FaceTrackState below drives DETECT
    // (scan the whole frame for a face box) then TRACK (landmark model on the
    // seeded ROI), so the landmark model always gets a face crop. When the
    // detection model is absent the state machine is bypassed entirely and this
    // loop falls back to the legacy scheme: run the landmark model over a
    // self-tracked ROI, full-frame on loss (degraded bootstrap).
    std::unique_ptr<FaceDetector> face_detector;
    if (!cfg.face_detection_model.empty()) {
        face_detector = FaceDetector::create(
            cfg.face_detection_model.data(), cfg.face_detection_model.size(),
            static_cast<void*>(dpy), static_cast<void*>(ctx));
        if (!face_detector) {
            AVF_WARN(TAG,
                     "Face detector unavailable; full-frame landmark bootstrap");
        }
    }
    // One-Euro: min_cutoff keeps a still face rock-steady (|dx|~0 -> ~1Hz
    // low-pass, no jitter), while a large beta lets the cutoff climb with speed
    // so a turning head is tracked with little lag instead of being dragged
    // through a heavy low-pass. beta was ~0.01, which effectively disabled the
    // speed-adaptive term and left ~150-250ms of smoothing lag (the real cause
    // of "landmarks trail the face"); the earlier jitter it masked came from a
    // now-fixed coordinate/ROI feedback bug, so we can run beta in its intended
    // range. Forward extrapolation (predict_landmarks) covers the residual
    // detector latency on top of this.
    LandmarkSmoother smoother(/*min_cutoff=*/1.0, /*beta=*/5.0);
    FaceTrackState track;
    // Fallback ROI (only used when no face_detector): the legacy scheme where the
    // landmark model tracks its own previous output and rescans full-frame on loss.
    NormRect fallback_roi{0.0f, 0.0f, 1.0f, 1.0f};

    for (;;) {
        uint32_t texture = 0;
        int width = 0;
        int height = 0;
        GLsync fence = nullptr;
        std::chrono::steady_clock::time_point submit_tp;  // [DEBUG-lat]
        {
            std::unique_lock<std::mutex> lk(detector_mu);
            detector_cv.wait(lk, [&] { return detector_stop || detector_dirty; });
            if (detector_stop) break;
            detector_dirty = false;
            texture = detector_tex;
            width = detector_w;
            height = detector_h;
            fence = detector_fence;
            detector_fence = nullptr;
            submit_tp = detector_submit_tp;  // [DEBUG-lat]
        }
        const auto t_start = std::chrono::steady_clock::now();  // [DEBUG-lat]
        if (fence) {
            glWaitSync(fence, 0, GL_TIMEOUT_IGNORED);
            glDeleteSync(fence);
        }
        const auto t_after_fence = std::chrono::steady_clock::now();  // [DEBUG-lat]
        const float aspect = (height > 0)
            ? static_cast<float>(width) / static_cast<float>(height)
            : 0.0f;

        // DETECT tick (only with a face detector): scan the whole frame for a
        // face box and hand it to the tracker. No landmarks are produced here;
        // the seeded ROI is consumed by the next (TRACK) tick.
        const bool detect_tick =
            face_detector && track.mode() == FaceTrackState::Mode::Detect;
        LandmarkSet smoothed;
        bool got_face = false;
        if (detect_tick) {
            const auto detection =
                face_detector->detect_texture(texture, width, height);
            track.on_detect(detection, aspect);
            got_face = detection.has_value();
        } else {
            // TRACK tick, or DETECT fallback when no detector: run the landmark
            // model over the current ROI and feed the result back.
            const NormRect roi = face_detector ? track.roi() : fallback_roi;
            const auto raw = detector->detect_texture(texture, width, height, roi);
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            const double seconds = std::chrono::duration<double>(now).count();
            LandmarkSet frame_landmarks;
            if (raw) {
                frame_landmarks.reserve(raw->size());
                for (const Landmark& point : *raw) {
                    frame_landmarks.push_back(roi_local_to_frame(roi, point));
                }
            }
            smoothed = smoother.smooth(frame_landmarks, seconds);
            got_face = !smoothed.empty();
            if (face_detector) {
                track.on_track(smoothed, aspect);
            } else {
                fallback_roi = smoothed.empty()
                    ? NormRect{0.0f, 0.0f, 1.0f, 1.0f}
                    : face_roi(smoothed, /*padding=*/1.5f, aspect);
            }
        }
        const auto t_after_infer = std::chrono::steady_clock::now();  // [DEBUG-lat]
        { // [DEBUG-lat] fence wait, inference, end-to-end (submit->result), period
            static std::chrono::steady_clock::time_point s_prev{};
            auto ms = [](auto d) {
                return std::chrono::duration<double, std::milli>(d).count();
            };
            const double period_ms =
                s_prev.time_since_epoch().count() == 0 ? 0.0
                : ms(t_after_infer - s_prev);
            s_prev = t_after_infer;
            AVF_INFO(TAG,
                     "[DEBUG-lat] fence=%.1fms infer=%.1fms end2end=%.1fms "
                     "period=%.1fms (~%.1f Hz) mode=%s face=%d",
                     ms(t_after_fence - t_start), ms(t_after_infer - t_after_fence),
                     ms(t_after_infer - submit_tp), period_ms,
                     period_ms > 0 ? 1000.0 / period_ms : 0.0,
                     detect_tick ? "D" : "T", got_face ? 1 : 0);
        }
        // Whether the current Landmark Set may drive effects/overlay. With a
        // detector this is the tracker's confirm/hysteresis gate; in the fallback
        // path any non-empty set publishes.
        const bool publish = face_detector ? track.publishing() : got_face;
        // Timestamp the observation at frame CAPTURE (submit) time, not now, so
        // the render thread's forward extrapolation covers the whole detection
        // latency. A lost face clears history so velocity never spans a gap.
        const double capture_t =
            std::chrono::duration<double>(submit_tp.time_since_epoch()).count();
        {
            std::lock_guard<std::mutex> lk(geometry_mu);
            if (!publish) {
                // Not confirmed (or lost): expose nothing.
                prev_landmarks.clear();
                latest_landmarks.clear();
            } else if (!smoothed.empty()) {
                // Fresh confirmed set.
                prev_landmarks = std::move(latest_landmarks);
                prev_landmarks_t = latest_landmarks_t;
                latest_landmarks = smoothed;
                latest_landmarks_t = capture_t;
            }
            // else: publishing but this tick had no update (hysteresis hold or a
            // DETECT tick) - keep the last published set for the render thread.
        }
        {
            std::lock_guard<std::mutex> lk(detector_mu);
            detector_busy = false;
        }
    }
}

void CaptureRenderStage::Impl::apply_pending_effect() {
    std::string name;
    {
        std::lock_guard<std::mutex> lk(fx_mu);
        if (!fx_dirty) return;
        name = fx_pending;
        fx_dirty = false;
    }
    const bool ok = name.empty() ? chain.compile({})
        : chain.compile({EffectInstance(name)});
    if (!ok) {
        AVF_WARN(TAG, "effect '%s' compile failed; keeping previous chain",
                 name.c_str());
        // Restore a working passthrough chain so render() keeps producing.
        chain.compile({});
        name.clear();
    }
    FaceWarp warp = FaceWarp::None;
    if (name == "face-slim") warp = FaceWarp::Slim;
    else if (name == "face-eye-enlarge") warp = FaceWarp::EyeEnlarge;
    current_face_warp.store(static_cast<int>(warp), std::memory_order_relaxed);
}

void CaptureRenderStage::Impl::draw_frame() {
    apply_pending_effect();

    // Latch the newest camera frame (if any) into the OES texture. Returns
    // negative before the camera has produced a frame.
    const int updated = ASurfaceTexture_updateTexImage(st.surface_texture);

    // Extrapolate the Landmark Set to the present to hide the detector's
    // asynchronous latency, then derive the effect geometry from it. Both the
    // Face Effects and the debug overlay consume this prediction, so they track
    // a moving face together (static faces predict to themselves - no-op).
    const double now_t =
        std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    LandmarkSet predicted;
    double dbg_horizon = 0.0;
    float dbg_bx = 0, dbg_by = 0, dbg_px = 0, dbg_py = 0;
    std::size_t dbg_n = 0;
    {
        std::lock_guard<std::mutex> lk(geometry_mu);
        predicted = predict_landmarks(prev_landmarks, prev_landmarks_t,
                                      latest_landmarks, latest_landmarks_t, now_t);
        dbg_horizon = now_t - latest_landmarks_t;
        dbg_n = latest_landmarks.size();
        if (dbg_n > 1 && predicted.size() == dbg_n) {
            dbg_bx = latest_landmarks[1].x;
            dbg_by = latest_landmarks[1].y;
            dbg_px = predicted[1].x;
            dbg_py = predicted[1].y;
        }
    }
    { // [DEBUG-pred] extrapolation horizon + applied shift at nose (index 1)
        static int s_pred_c = 0;
        if (dbg_n > 1 && (s_pred_c++ % 15) == 0) {
            AVF_INFO(TAG,
                     "[DEBUG-pred] horizon=%.1fms base=(%.3f,%.3f) "
                     "pred=(%.3f,%.3f) shift=(%.3f,%.3f)",
                     dbg_horizon * 1000.0, dbg_bx, dbg_by, dbg_px, dbg_py,
                     dbg_px - dbg_bx, dbg_py - dbg_by);
        }
    }

    const FaceEffectGeometry face_geometry = face_effect_geometry(predicted);

    // Overlay mesh follows the effect: warp the predicted points with the same
    // strength/effect as the image so the fish-net lands on the warped face.
    // A None effect (or non-face effect) returns the points unchanged.
    const float overlay_aspect = content_h > 0
        ? static_cast<float>(content_w) / static_cast<float>(content_h)
        : 1.0f;
    const LandmarkSet overlay_pts = apply_face_effect_warp(
        predicted, face_geometry,
        static_cast<FaceWarp>(current_face_warp.load(std::memory_order_relaxed)),
        effect_intensity.load(std::memory_order_relaxed), overlay_aspect);

    // Run the effect chain to an offscreen texture, then blit that processed
    // texture to the preview window. Rendering once to a texture is what lets a
    // later slice fan out to the encoder too.
    if (updated == 0) {
        float xform[16];
        ASurfaceTexture_getTransformMatrix(st.surface_texture, xform);

        // The camera's sensor-orientation transform is baked into `xform` as a
        // 90°/270° UV rotation, which collapses element [0][0] to ~0. When that
        // happens the upright frame is portrait, so the effect FBO must swap to
        // the display orientation; otherwise the rotated 4:3 frame is squeezed
        // into a 4:3 canvas (anamorphic stretch) before it ever reaches the
        // window. Keeping the FBO at the upright content size renders once,
        // undistorted, at Project Resolution.
        const bool rotated = std::fabs(xform[0]) < 0.5f;
        content_w = rotated ? cfg.camera_height : cfg.camera_width;
        content_h = rotated ? cfg.camera_width : cfg.camera_height;
        processed_tex = chain.render(
            oes_tex, xform, content_w, content_h, &face_geometry,
            effect_intensity.load(std::memory_order_relaxed));

        // Publish, never wait; a newer frame simply replaces a pending request
        // while the Landmark Detector is inferring the previous one. Copy into
        // a detector-owned texture first; the effect chain ping-pongs its FBOs
        // on subsequent render frames, so handing either chain texture directly
        // to the worker would race its next draw.
        const uint32_t detector_source_tex = chain.source_texture();
        if (detector_source_tex && detector_thread.joinable()) {
            bool can_submit = false;
            {
                std::lock_guard<std::mutex> lk(detector_mu);
                can_submit = !detector_busy;
            }
            if (can_submit &&
                copy_detector_frame(detector_source_tex, content_w, content_h)) {
                std::lock_guard<std::mutex> lk(detector_mu);
                detector_tex = detector_copy_tex;
                detector_busy = true;
                detector_dirty = true;
                detector_submit_tp = std::chrono::steady_clock::now();  // [DEBUG-lat]
                detector_cv.notify_one();
            }
        }
    }

    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (processed_tex && content_w > 0 && content_h > 0 && w > 0 && h > 0) {
        // Aspect-FILL (center-crop) the processed frame to cover the whole
        // window: scale to the larger dimension and centre it, so the overflow
        // is clipped rather than showing black bars. This is the standard
        // full-screen camera preview. The viewport deliberately exceeds the
        // window in one axis; glViewport clips it to the framebuffer. The
        // landmark overlay shares this viewport, so it stays aligned; points
        // outside the crop are simply clipped.
        const float win_aspect     = static_cast<float>(w) / static_cast<float>(h);
        const float content_aspect = static_cast<float>(content_w) /
                                     static_cast<float>(content_h);
        int vp_w = w, vp_h = h;
        if (content_aspect > win_aspect) {
            // Content wider than window: match height, overflow the width.
            vp_w = static_cast<int>(static_cast<float>(h) * content_aspect + 0.5f);
        } else {
            // Content taller than window: match width, overflow the height.
            vp_h = static_cast<int>(static_cast<float>(w) / content_aspect + 0.5f);
        }
        glViewport((w - vp_w) / 2, (h - vp_h) / 2, vp_w, vp_h);

        float identity[16];
        std::memset(identity, 0, sizeof(identity));
        identity[0] = identity[5] = identity[10] = identity[15] = 1.f;
        glUseProgram(present_prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, processed_tex);
        if (p_tex   >= 0) glUniform1i(p_tex, 0);
        if (p_xform >= 0) glUniformMatrix4fv(p_xform, 1, GL_FALSE, identity);
        quad.draw(p_pos, p_uv);
        glBindTexture(GL_TEXTURE_2D, 0);

        // Landmark debug overlay shares the fill viewport just set, so its
        // clip-space points land exactly on the presented (cropped) face. It
        // draws the same predicted set the effects use, so overlay and warp
        // stay in sync.
        if (overlay_enabled.load(std::memory_order_relaxed)) {
            draw_landmark_overlay(overlay_pts);
        }
    }

    // Swap blocks to the display's vsync, pacing the loop (~display rate) even
    // while the camera has no new frame - no busy spin.
    eglSwapBuffers(dpy, surf);
}

void CaptureRenderStage::Impl::draw_landmark_overlay(const LandmarkSet& pts) {
    if (!overlay_prog || !overlay_vbo || pts.empty()) return;

    // Landmarks are top-left-origin normalized frame coords, the same
    // orientation as processed_tex; the present quad already fitted that content
    // into the current viewport, so NDC = (x*2-1, 1-2*y) aligns with the face.
    auto to_ndc = [](const Landmark& p) -> std::array<float, 2> {
        return {p.x * 2.0f - 1.0f, 1.0f - p.y * 2.0f};
    };

    std::vector<float> line_verts;
    const auto& edges = face_mesh_tessellation();
    line_verts.reserve(edges.size() * 4);
    for (const auto& e : edges) {
        if (e.a < 0 || e.b < 0 ||
            static_cast<size_t>(e.a) >= pts.size() ||
            static_cast<size_t>(e.b) >= pts.size()) {
            continue;
        }
        const auto a = to_ndc(pts[e.a]);
        const auto b = to_ndc(pts[e.b]);
        line_verts.insert(line_verts.end(), {a[0], a[1], b[0], b[1]});
    }

    std::vector<float> point_verts;
    point_verts.reserve(pts.size() * 2);
    for (const auto& p : pts) {
        const auto n = to_ndc(p);
        point_verts.insert(point_verts.end(), {n[0], n[1]});
    }

    glUseProgram(overlay_prog);
    glBindBuffer(GL_ARRAY_BUFFER, overlay_vbo);
    glEnableVertexAttribArray(ov_pos);
    glVertexAttribPointer(ov_pos, 2, GL_FLOAT, GL_FALSE, sizeof(float) * 2,
                          (void*)(uintptr_t)0);

    if (!line_verts.empty()) {
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(line_verts.size() * sizeof(float)),
                     line_verts.data(), GL_DYNAMIC_DRAW);
        if (ov_color >= 0) glUniform4f(ov_color, 0.13f, 0.90f, 0.35f, 1.0f);
        glLineWidth(2.0f);
        glDrawArrays(GL_LINES, 0, static_cast<GLsizei>(line_verts.size() / 2));
    }
    if (!point_verts.empty()) {
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(point_verts.size() * sizeof(float)),
                     point_verts.data(), GL_DYNAMIC_DRAW);
        if (ov_color >= 0) glUniform4f(ov_color, 1.0f, 0.85f, 0.10f, 1.0f);
        if (ov_point_size >= 0) glUniform1f(ov_point_size, 4.0f);
        glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(point_verts.size() / 2));
    }

    glDisableVertexAttribArray(ov_pos);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void CaptureRenderStage::Impl::teardown_gl(JNIEnv* env) {
    stop_landmark_detector();
    if (dpy != EGL_NO_DISPLAY && ctx != EGL_NO_CONTEXT && surf != EGL_NO_SURFACE) {
        eglMakeCurrent(dpy, surf, surf, ctx);
        teardown_detector_copy();
        chain.teardown();
        if (present_prog) { glDeleteProgram(present_prog); present_prog = 0; }
        if (overlay_prog) { glDeleteProgram(overlay_prog); overlay_prog = 0; }
        if (overlay_vbo)  { glDeleteBuffers(1, &overlay_vbo); overlay_vbo = 0; }
        quad.teardown();
        if (oes_tex) { glDeleteTextures(1, &oes_tex); oes_tex = 0; }
    }
    release_decoder_surface_texture(env, st);

    if (dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE) { eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE; }
        if (ctx != EGL_NO_CONTEXT) { eglDestroyContext(dpy, ctx); ctx = EGL_NO_CONTEXT; }
        // Leave the shared default display initialized (matches AndroidGLVideoSink).
    }
}

void CaptureRenderStage::Impl::render_main() {
    EnvAttacher att;
    JNIEnv* env = att.ok() ? att.env() : nullptr;

    bool ok = false;
    if (!env) {
        AVF_ERROR(TAG, "no JavaVM registered (call avf::android::set_jvm)");
    } else {
        ok = init_gl(env);
    }

    {
        std::lock_guard<std::mutex> lk(init_mu);
        camera_window = ok ? st.decoder_window : nullptr;
        init_ok   = ok;
        init_done = true;
    }
    init_cv.notify_one();

    if (!ok) {
        teardown_gl(env);
        return;
    }

    while (running.load(std::memory_order_acquire)) {
        draw_frame();
    }

    teardown_gl(env);
}

CaptureRenderStage::CaptureRenderStage(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

CaptureRenderStage::~CaptureRenderStage() {
    if (!impl_) return;
    impl_->running.store(false, std::memory_order_release);
    if (impl_->thread.joinable()) impl_->thread.join();
}

NativeWindowHandle CaptureRenderStage::camera_target_window() const noexcept {
    return impl_ ? impl_->camera_window : nullptr;
}

int CaptureRenderStage::camera_width() const noexcept {
    return impl_ ? impl_->cfg.camera_width : 0;
}

int CaptureRenderStage::camera_height() const noexcept {
    return impl_ ? impl_->cfg.camera_height : 0;
}

void CaptureRenderStage::set_effect(std::string effect_name) noexcept {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->fx_mu);
    impl_->fx_pending = std::move(effect_name);
    impl_->fx_dirty   = true;
}

void CaptureRenderStage::set_landmark_overlay(bool enabled) noexcept {
    if (!impl_) return;
    impl_->overlay_enabled.store(enabled, std::memory_order_relaxed);
}

void CaptureRenderStage::set_effect_intensity(float strength) noexcept {
    if (!impl_) return;
    if (strength < 0.0f) strength = 0.0f;
    impl_->effect_intensity.store(strength, std::memory_order_relaxed);
}

std::unique_ptr<CaptureRenderStage> CaptureRenderStage::create(
    NativeWindowHandle preview_window, Config cfg) {
    if (!preview_window) {
        AVF_ERROR(TAG, "create: null preview_window");
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->cfg            = cfg;
    impl->preview_window = preview_window;
    impl->running.store(true, std::memory_order_release);
    impl->thread = std::thread([p = impl.get()] { p->render_main(); });

    {
        std::unique_lock<std::mutex> lk(impl->init_mu);
        impl->init_cv.wait(lk, [&] { return impl->init_done; });
    }
    if (!impl->init_ok) {
        impl->running.store(false, std::memory_order_release);
        if (impl->thread.joinable()) impl->thread.join();
        return nullptr;
    }
    return std::unique_ptr<CaptureRenderStage>(new CaptureRenderStage(std::move(impl)));
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__