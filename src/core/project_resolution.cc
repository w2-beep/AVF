#include "avf/core/project_resolution.h"

namespace avf {

CanvasSize resolve_project_resolution(int set_w, int set_h) noexcept {
    if (set_w > 0 && set_h > 0) return {set_w, set_h};
    return {kDefaultProjectWidth, kDefaultProjectHeight};
}

}  // namespace avf
