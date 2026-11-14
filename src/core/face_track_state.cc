#include "avf/core/face_track_state.h"

namespace avf {

namespace {
constexpr NormRect kFullFrame{0.0f, 0.0f, 1.0f, 1.0f};
}  // namespace

FaceTrackState::FaceTrackState(FaceTrackParams params) : params_(params) {}

void FaceTrackState::on_detect(const std::optional<FaceDetection>& det,
                               float frame_aspect) {
    if (!det.has_value()) {
        // Still hunting: keep scanning the whole frame, publish nothing.
        mode_ = Mode::Detect;
        roi_ = kFullFrame;
        hit_count_ = 0;
        miss_count_ = 0;
        publishing_ = false;
        return;
    }

    // Found a face: seed the ROI and hand off to TRACK. Publishing waits for the
    // landmark model to confirm over the next `confirm_hits` ticks.
    mode_ = Mode::Track;
    roi_ = roi_from_detection(det->box, params_.detect_padding, frame_aspect);
    hit_count_ = 0;
    miss_count_ = 0;
    publishing_ = false;
}

void FaceTrackState::on_track(const LandmarkSet& smoothed, float frame_aspect) {
    if (!smoothed.empty()) {
        miss_count_ = 0;
        ++hit_count_;
        roi_ = face_roi(smoothed, params_.track_padding, frame_aspect);
        if (hit_count_ >= params_.confirm_hits) publishing_ = true;
        return;
    }
    // Missed this tick. Ride out brief losses (keep the ROI + publishing) until
    // `loss_misses` consecutive misses declare the face truly gone.
    hit_count_ = 0;
    ++miss_count_;
    if (miss_count_ >= params_.loss_misses) {
        mode_ = Mode::Detect;
        roi_ = kFullFrame;
        miss_count_ = 0;
        publishing_ = false;
    }
}

}  // namespace avf