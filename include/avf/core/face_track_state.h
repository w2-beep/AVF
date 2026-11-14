// FaceTrackState - the DETECT<->TRACK state machine inside the Landmark Detector
// (ADR-0051). Pure, host-testable value logic: it owns the current mode, the
// Face ROI the next model run should crop, and the confirm/hysteresis counters
// that decide when a Landmark Set may be published. The platform loop only asks
// `mode()` which model to run, feeds the result back via `on_detect`/`on_track`,
// and consults `publishing()` before exposing the smoothed set.
#pragma once

#include <optional>

#include "avf/core/face_detection.h"  // FaceDetection
#include "avf/core/face_roi.h"        // NormRect
#include "avf/core/landmark_set.h"

namespace avf {

struct FaceTrackParams {
    // Consecutive TRACK hits required before the Landmark Set is published
    // (suppresses the rough bootstrap frame). Consecutive misses tolerated
    // before a face is declared lost and we fall back to DETECT (rides out
    // brief occlusion / profile). Padding factors seed the ROI from a detection
    // box and grow it from the tracked landmarks respectively.
    int   confirm_hits = 2;
    int   loss_misses = 3;
    float detect_padding = 1.75f;
    float track_padding = 1.5f;
};

class FaceTrackState {
public:
    enum class Mode { Detect, Track };

    explicit FaceTrackState(FaceTrackParams params = {});

    // DETECT tick result: a hit seeds the ROI (from the detection box) and
    // switches to TRACK; a miss keeps scanning the full frame in DETECT.
    void on_detect(const std::optional<FaceDetection>& det, float frame_aspect);

    // TRACK tick result: a non-empty smoothed set is a hit - the ROI follows it
    // and, after `confirm_hits` consecutive hits, publishing latches on. An empty
    // set is a miss; after `loss_misses` consecutive misses the face is lost and
    // the machine returns to DETECT (full-frame ROI, publishing off).
    void on_track(const LandmarkSet& smoothed, float frame_aspect);

    Mode mode() const { return mode_; }
    // The region the NEXT model run should crop: full frame in DETECT, the
    // tracked/seeded ROI in TRACK.
    NormRect roi() const { return roi_; }
    // Whether the current smoothed Landmark Set should be published to effects /
    // overlay. False until confirmed, and immediately false once a face is lost.
    bool publishing() const { return publishing_; }

private:
    FaceTrackParams params_;
    Mode mode_ = Mode::Detect;
    NormRect roi_{0.0f, 0.0f, 1.0f, 1.0f};
    int hit_count_ = 0;
    int miss_count_ = 0;
    bool publishing_ = false;
};

}  // namespace avf