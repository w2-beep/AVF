// Event — in-band signal that flows alongside buffers (downstream) or against
// the stream (upstream). CAPS / SEGMENT / EOS / FLUSH go downstream; QOS /
// SEEK go upstream.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "avf/core/caps.h"
#include "avf/core/clock_time.h"
#include "avf/core/intrusive_ptr.h"
#include "avf/core/mini_object.h"

namespace avf {

enum class EventType : uint32_t {
    Unknown = 0,

    // Downstream
    StreamStart,
    Caps,
    Segment,
    Tag,
    Eos,
    FlushStart,
    FlushStop,
    Gap,
    CustomDownstream,

    // Upstream
    Qos,
    Seek,
    CustomUpstream,
};

struct Segment {
    double    rate     = 1.0;
    ClockTime start    = kClockTimeNone;
    ClockTime stop     = kClockTimeNone;
    ClockTime position = kClockTimeNone;
    ClockTime base     = kClockTimeNone;
};

struct QosInfo {
    double    proportion = 1.0;
    ClockTime diff       = ClockTime(0);
    ClockTime timestamp  = kClockTimeNone;
};

class Event;
using EventPtr = IntrusivePtr<Event>;

constexpr uint32_t kInvalidSeqnum = 0;

class Event : public MiniObject {
 public:
    explicit Event(EventType type) : type_(type) {}

    [[nodiscard]] EventType type()    const noexcept { return type_; }
    [[nodiscard]] uint32_t  seqnum()  const noexcept { return seqnum_; }

    // Builder-style stamp; returns *this for chaining at call sites.
    Event& set_seqnum(uint32_t seqnum) noexcept {
        seqnum_ = seqnum;
        return *this;
    }

    static EventPtr make_stream_start(std::string stream_id);
    static EventPtr make_caps(CapsPtr caps);
    static EventPtr make_segment(Segment segment);
    static EventPtr make_eos();
    static EventPtr make_flush_start();
    static EventPtr make_flush_stop(bool reset_time);
    static EventPtr make_qos(QosInfo info);

    // Optional accessors — return nullptr / default when not applicable.
    [[nodiscard]] const CapsPtr&     caps()         const noexcept { return caps_; }
    [[nodiscard]] const Segment&     segment()      const noexcept { return segment_; }
    [[nodiscard]] const QosInfo&     qos()          const noexcept { return qos_; }
    [[nodiscard]] const std::string& stream_id()    const noexcept { return stream_id_; }
    [[nodiscard]] bool               reset_time()   const noexcept { return reset_time_; }

 private:
    EventType   type_;
    uint32_t    seqnum_ = kInvalidSeqnum;
    CapsPtr     caps_;
    Segment     segment_{};
    QosInfo     qos_{};
    std::string stream_id_;
    bool        reset_time_ = false;
};

}  // namespace avf
