#include "avf/core/frame_pool_policy.h"

namespace avf {

bool frame_pool_full(size_t pool_size, size_t budget) noexcept {
    return pool_size >= budget;
}

bool frame_texture_reusable(long use_count) noexcept {
    return use_count <= 1;
}

int frame_pool_latest_le(const int64_t* pts, size_t n, int64_t target) noexcept {
    int     best     = -1;
    int64_t best_pts = INT64_MIN;
    for (size_t i = 0; i < n; ++i) {
        if (pts[i] <= target && pts[i] > best_pts) {
            best_pts = pts[i];
            best     = static_cast<int>(i);
        }
    }
    return best;
}

int frame_pool_exact(const int64_t* pts, size_t n, int64_t target) noexcept {
    for (size_t i = 0; i < n; ++i) {
        if (pts[i] == target) return static_cast<int>(i);
    }
    return -1;
}

int frame_pool_after(const int64_t* pts, size_t n, int64_t target) noexcept {
    int     best     = -1;
    int64_t best_pts = INT64_MAX;
    for (size_t i = 0; i < n; ++i) {
        if (pts[i] > target && pts[i] < best_pts) {
            best_pts = pts[i];
            best     = static_cast<int>(i);
        }
    }
    return best;
}

bool frame_pool_has_after(const int64_t* pts, size_t n, int64_t target) noexcept {
    for (size_t i = 0; i < n; ++i) {
        if (pts[i] > target) return true;
    }
    return false;
}

}  // namespace avf
