#include "avf/core/landmark_coords.h"

namespace avf {

Landmark roi_local_to_frame(const NormRect& roi, const Landmark& local) {
    return Landmark{roi.x + local.x * roi.w,
                    roi.y + local.y * roi.h,
                    local.z};
}

}  // namespace avf