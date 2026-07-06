#include "avf/core/decode_ahead_ring.h"

namespace avf {

bool ring_decode_wanted(bool eos, int64_t playhead_ns, std::size_t ring_size,
                        int64_t ring_max_ns, const DecodeAheadPolicy& p) noexcept {
    if (eos) return false;
    // Timeline buffer depth = farthest pts - playhead (0 if nothing ahead).
    const int64_t ahead_ns =
        (ring_max_ns == INT64_MIN || ring_max_ns <= playhead_ns)
            ? 0
            : (ring_max_ns - playhead_ns);
    const bool ring_full  = ring_size >= p.ring_max_frames;  // memory ceiling
    const bool ahead_full = ahead_ns >= p.ahead_ns;          // depth ceiling
    return !(ring_full || ahead_full);
}

std::size_t ring_evict_count(const int64_t* pts, std::size_t n,
                             int64_t playhead_ns,
                             const DecodeAheadPolicy& p) noexcept {
    const int64_t keep_after = playhead_ns - p.evict_margin_ns;
    std::size_t popped    = 0;
    std::size_t remaining = n;
    // Drop the front while the NEXT frame is still behind the playhead margin:
    // that next frame becomes the new floor, so the current front is stale.
    while (remaining > 1) {
        if (pts[popped + 1] <= keep_after) {
            ++popped;
            --remaining;
        } else {
            break;
        }
    }
    // Enforce the hard memory ceiling.
    while (remaining > p.ring_max_frames) {
        ++popped;
        --remaining;
    }
    return popped;
}

RingPick ring_pick(const int64_t* pts, std::size_t n, int64_t t_ns) noexcept {
    std::size_t best     = n;            // sentinel: none at/before t
    int64_t     best_pts = INT64_MIN;
    bool        has_after = false;
    for (std::size_t i = 0; i < n; ++i) {
        const int64_t e = pts[i];
        if (e <= t_ns) {
            if (best == n || e > best_pts) {
                best     = i;
                best_pts = e;
            }
        } else {
            has_after = true;
        }
    }
    if (best == n) return RingPick{0, false};  // hold the earliest, not exact
    return RingPick{best, has_after};
}

std::size_t ring_reposition_keep(const int64_t* pts, std::size_t n,
                                 int64_t landing_ns, int64_t gap_ns) noexcept {
    int64_t     prev = landing_ns;  // first forward frame must be adjacent to it
    std::size_t keep = 0;
    for (; keep < n; ++keep) {
        const int64_t p = pts[keep];
        if (p == INT64_MIN || p <= landing_ns) {
            continue;  // history / committed / no-pts: always kept (prefix)
        }
        if (p - prev <= gap_ns) {
            prev = p;   // still on the contiguous forward run
        } else {
            break;      // decode hole -> stale old run begins here
        }
    }
    return keep;
}

}  // namespace avf
