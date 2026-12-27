#include "avf/core/clip_time_map.h"

#include <algorithm>
#include <cmath>

namespace avf {

namespace {

// Source-time sampling step for the cumulative table (~10 ms). The grid only
// affects fidelity to the authored curve, never A/V sync or preview/export
// agreement (every consumer queries the same table). Constant Speed is exact.
constexpr int64_t kGridStepNs = 10'000'000;  // 10 ms

// Linear interpolation of the Speed Curve at normalised source position p.
double speed_at_pos(const std::vector<SpeedPoint>& curve, double p) {
    if (curve.empty()) return 1.0;
    if (curve.size() == 1) return curve.front().speed;
    if (p <= curve.front().pos) return curve.front().speed;
    if (p >= curve.back().pos)  return curve.back().speed;
    for (size_t i = 1; i < curve.size(); ++i) {
        if (p <= curve[i].pos) {
            const auto& a = curve[i - 1];
            const auto& b = curve[i];
            const double span = b.pos - a.pos;
            if (span <= 0.0) return b.speed;
            const double f = (p - a.pos) / span;
            return a.speed + f * (b.speed - a.speed);
        }
    }
    return curve.back().speed;
}

// Index of the cell [i, i+1] whose `axis` interval contains v (clamped).
size_t lower_cell(const std::vector<int64_t>& axis, int64_t v) {
    // axis is sorted ascending with >= 2 entries here.
    auto it = std::upper_bound(axis.begin(), axis.end(), v);
    size_t i = static_cast<size_t>(it - axis.begin());
    if (i == 0) return 0;
    if (i >= axis.size()) i = axis.size() - 1;
    return i - 1;
}

int64_t interp(const std::vector<int64_t>& from, const std::vector<int64_t>& to,
               int64_t v) {
    const int64_t lo = from.front();
    const int64_t hi = from.back();
    if (v <= lo) return to.front();
    if (v >= hi) return to.back();
    const size_t i = lower_cell(from, v);
    const int64_t f0 = from[i], f1 = from[i + 1];
    const int64_t t0 = to[i],   t1 = to[i + 1];
    const int64_t fspan = f1 - f0;
    if (fspan <= 0) return t0;
    const double frac = static_cast<double>(v - f0) / static_cast<double>(fspan);
    return t0 + static_cast<int64_t>(std::llround(frac * static_cast<double>(t1 - t0)));
}

}  // namespace

ClipTimeMap::ClipTimeMap(ClockTime source_in, ClockTime source_out, double speed)
    : ClipTimeMap(source_in, source_out,
                  std::vector<SpeedPoint>{{0.0, speed}, {1.0, speed}}) {}

ClipTimeMap::ClipTimeMap(ClockTime source_in, ClockTime source_out,
                         std::vector<SpeedPoint> curve)
    : src_in_ns_(source_in.nanoseconds()), src_out_ns_(source_out.nanoseconds()) {
    build(std::move(curve));
}

ClipTimeMap ClipTimeMap::freeze(ClockTime source_at, ClockTime timeline_duration) {
    ClipTimeMap m;
    const int64_t s = source_at.nanoseconds();
    const int64_t d = std::max<int64_t>(0, timeline_duration.nanoseconds());
    m.src_in_ns_  = s;
    m.src_out_ns_ = s;
    // Two-node constant table: source is `s` across [0, d]. With both source
    // nodes equal, interp() returns `s` for any timeline-time; the back of tl_ns_
    // is the stored duration; speed_at() reads dsrc/dtl = 0.
    m.src_ns_ = {s, s};
    m.tl_ns_  = {0, d};
    return m;
}

void ClipTimeMap::build(std::vector<SpeedPoint> curve) {
    for (auto& pt : curve) {
        if (!(pt.speed > 0.0)) pt.speed = kMinSpeed;  // keep the map well-defined
    }

    const int64_t span = src_out_ns_ - src_in_ns_;
    if (span <= 0) {
        src_ns_ = {src_in_ns_};
        tl_ns_  = {0};
        return;
    }

    bool uniform = true;
    const double s0 = curve.empty() ? 1.0 : curve.front().speed;
    for (const auto& pt : curve) {
        if (std::abs(pt.speed - s0) > 1e-9) {
            uniform = false;
            break;
        }
    }
    if (uniform) {
        const int64_t dur = std::max<int64_t>(
            1, static_cast<int64_t>(std::llround(static_cast<double>(span) / s0)));
        src_ns_ = {src_in_ns_, src_out_ns_};
        tl_ns_  = {0, dur};
        return;
    }

    const int64_t cells = std::max<int64_t>(1, (span + kGridStepNs - 1) / kGridStepNs);
    const int64_t nodes = cells + 1;

    src_ns_.assign(static_cast<size_t>(nodes), 0);
    tl_ns_.assign(static_cast<size_t>(nodes), 0);

    std::vector<double> inv_speed(static_cast<size_t>(nodes));
    for (int64_t i = 0; i < nodes; ++i) {
        const double p = static_cast<double>(i) / static_cast<double>(cells);
        // Pin endpoints to exact source bounds; interior follows the grid.
        src_ns_[static_cast<size_t>(i)] =
            (i == cells) ? src_out_ns_
                         : src_in_ns_ + static_cast<int64_t>(std::llround(
                                            static_cast<double>(span) * p));
        inv_speed[static_cast<size_t>(i)] = 1.0 / speed_at_pos(curve, p);
    }

    double acc = 0.0;
    tl_ns_[0] = 0;
    for (int64_t i = 1; i < nodes; ++i) {
        const double ds = static_cast<double>(src_ns_[static_cast<size_t>(i)] -
                                              src_ns_[static_cast<size_t>(i - 1)]);
        const double dt = ds * 0.5 *
                          (inv_speed[static_cast<size_t>(i)] +
                           inv_speed[static_cast<size_t>(i - 1)]);
        acc += dt;
        tl_ns_[static_cast<size_t>(i)] = static_cast<int64_t>(std::llround(acc));
    }
}

ClockTime ClipTimeMap::timeline_duration() const noexcept {
    return ClockTime(tl_ns_.back());
}

ClockTime ClipTimeMap::source_at(ClockTime timeline) const noexcept {
    if (src_ns_.size() < 2) return ClockTime(src_in_ns_);
    return ClockTime(interp(tl_ns_, src_ns_, timeline.nanoseconds()));
}

ClockTime ClipTimeMap::timeline_at(ClockTime source) const noexcept {
    if (src_ns_.size() < 2) return ClockTime(0);
    return ClockTime(interp(src_ns_, tl_ns_, source.nanoseconds()));
}

double ClipTimeMap::speed_at(ClockTime timeline) const noexcept {
    if (src_ns_.size() < 2) return 1.0;
    int64_t t = timeline.nanoseconds();
    t = std::clamp(t, tl_ns_.front(), tl_ns_.back());
    const size_t i = lower_cell(tl_ns_, t);
    const int64_t dtl = tl_ns_[i + 1] - tl_ns_[i];
    if (dtl <= 0) return 1.0;
    const int64_t dsrc = src_ns_[i + 1] - src_ns_[i];
    return static_cast<double>(dsrc) / static_cast<double>(dtl);
}

}  // namespace avf
