#include "avf/core/face_landmark_decode.h"

namespace avf {

LandmarkSet decode_face_landmarks(const float* raw, int count, int num_landmarks,
                                  int input_w, int input_h) {
    if (raw == nullptr || num_landmarks <= 0 || count <= 0 || input_w <= 0 ||
        input_h <= 0) {
        return {};
    }
    const int stride = count / num_landmarks;
    if (stride < 2) {
        return {};
    }

    LandmarkSet lms;
    lms.reserve(static_cast<std::size_t>(num_landmarks));
    for (int i = 0; i < num_landmarks; ++i) {
        const int o = i * stride;
        Landmark lm;
        lm.x = raw[o] / static_cast<float>(input_w);
        lm.y = raw[o + 1] / static_cast<float>(input_h);
        lm.z = (stride > 2) ? raw[o + 2] / static_cast<float>(input_w) : 0.0f;
        lms.push_back(lm);
    }
    return lms;
}

}  // namespace avf