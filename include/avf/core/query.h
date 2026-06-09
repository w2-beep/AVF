// Query — synchronous bidirectional probe used during caps / allocation /
// latency negotiation and for runtime introspection (DURATION, POSITION,
// SEEKING, ...).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/caps.h"
#include "avf/core/clock_time.h"
#include "avf/core/intrusive_ptr.h"
#include "avf/core/mini_object.h"

namespace avf {

enum class QueryType : uint32_t {
    Unknown = 0,
    Duration,
    Position,
    Seeking,
    Caps,
    AcceptCaps,
    Allocation,
    Latency,
    Context,
    Uri,
};

class Query;
using QueryPtr = IntrusivePtr<Query>;

class Query : public MiniObject {
 public:
    explicit Query(QueryType type) : type_(type) {}

    [[nodiscard]] QueryType type() const noexcept { return type_; }

    // Convenience constructors.
    static QueryPtr make(QueryType type) {
        return QueryPtr(new Query(type), /*add_ref=*/false);
    }

    // Optional response carriers.
    ClockTime     duration      = kClockTimeNone;
    ClockTime     position      = kClockTimeNone;
    ClockTime     min_latency   = ClockTime(0);
    ClockTime     max_latency   = kClockTimeInfinity;
    bool          seekable      = false;
    CapsPtr       caps;
    CapsPtr       caps_filter;
    bool          accepted      = false;
    std::string   uri;
    std::vector<std::string> allocation_pools;  // placeholder

 private:
    QueryType type_;
};

}  // namespace avf
