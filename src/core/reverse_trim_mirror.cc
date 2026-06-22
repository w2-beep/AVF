#include "avf/core/reverse_trim_mirror.h"

#include <algorithm>

namespace avf {

ReversedTrim mirror_reversed_trim(ClockTime source_in, ClockTime source_out,
                                  ClockTime source_duration) noexcept {
    // Undefined without a known duration: defer to the whole reversed file. The
    // caller (prepare) holds D itself and will resolve the open out from it.
    if (!source_duration.is_valid() || source_duration.nanoseconds() <= 0) {
        return {ClockTime(0), kClockTimeNone};
    }
    const int64_t d = source_duration.nanoseconds();

    // Clamp the original trim into [0, D]. An invalid/open out means "to end".
    const int64_t in = std::clamp<int64_t>(
        source_in.is_valid() ? source_in.nanoseconds() : 0, 0, d);
    const int64_t out = source_out.is_valid()
                            ? std::clamp<int64_t>(source_out.nanoseconds(), 0, d)
                            : d;

    return {ClockTime(d - out), ClockTime(d - in)};
}

}  // namespace avf
