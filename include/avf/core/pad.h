// Pad — input or output port on an Element. Pads are linked in pairs (src ->
// sink) and carry buffers, events, and queries between elements.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/event.h"
#include "avf/core/query.h"
#include "avf/core/result.h"

namespace avf {

class Element;
class Pad;

enum class PadDirection : uint8_t { Src = 0, Sink = 1 };
enum class PadMode      : uint8_t { Push = 0, Pull = 1 };

// Result code returned by chain / push / query functions.
enum class FlowReturn : int {
    Ok = 0,
    NotLinked,
    Flushing,
    Eos,
    NotNegotiated,
    Error,
    NotSupported,
};

// Function objects an element installs on its pads. The framework default
// implementations forward to the owning element's virtual methods.
using PadChainFn = std::function<FlowReturn(Pad* sink_pad, BufferPtr buffer)>;
using PadEventFn = std::function<bool(Pad* pad, EventPtr event)>;
using PadQueryFn = std::function<bool(Pad* pad, Query* query)>;
// Pull-mode data path: installed on a SRC pad. Produces the next buffer for a
// downstream consumer that drives the dataflow itself (no upstream task). The
// counterpart to PadChainFn (push). Returns Eos when the stream ends and
// Flushing when interrupted by a flush/stop.
using PadGetRangeFn = std::function<FlowReturn(Pad* src_pad, BufferPtr& out)>;

class Pad {
 public:
    Pad(std::string name, PadDirection direction, Element* owner);

    [[nodiscard]] const std::string& name()     const noexcept { return name_; }
    [[nodiscard]] PadDirection       direction() const noexcept { return direction_; }
    [[nodiscard]] PadMode            mode()     const noexcept { return mode_; }
    [[nodiscard]] Element*           owner()    const noexcept { return owner_; }
    [[nodiscard]] Pad*               peer()     const noexcept { return peer_; }
    [[nodiscard]] bool               is_linked() const noexcept { return peer_ != nullptr; }

    [[nodiscard]] CapsPtr current_caps() const noexcept;
    void                 set_current_caps(CapsPtr caps) noexcept;

    void set_chain_fn(PadChainFn fn) { chain_fn_ = std::move(fn); }
    void set_event_fn(PadEventFn fn) { event_fn_ = std::move(fn); }
    void set_query_fn(PadQueryFn fn) { query_fn_ = std::move(fn); }
    void set_getrange_fn(PadGetRangeFn fn) { getrange_fn_ = std::move(fn); }

    // Scheduling mode. Push (default) means data flows via chain_fn; Pull means
    // a downstream consumer drives the link via getrange (Pad::pull). Set
    // explicitly by the pipeline builder; the data path must agree on both ends.
    void set_mode(PadMode m) noexcept { mode_ = m; }

    // Linking. Returns LinkFailed if pads cannot be joined (e.g. same direction).
    static Result<void> link(Pad* src, Pad* sink);
    static void         unlink(Pad* src, Pad* sink);

    // Downstream push (called on a src pad): delivers the buffer to peer sink.
    FlowReturn push(BufferPtr buffer);

    // Upstream pull (called on a sink pad): asks the peer src pad's getrange
    // for the next buffer. The inverse of push. Used by pull-mode consumers.
    FlowReturn pull(BufferPtr& out);

    // Send an event to peer (direction depends on pad direction):
    // - src pad: event goes to peer sink (downstream)
    // - sink pad: event goes to peer src (upstream)
    bool send_event(EventPtr event);

    // Run a query against the peer pad.
    bool peer_query(Query* query);

    [[nodiscard]] PadChainFn    chain_fn()    const { return chain_fn_; }
    [[nodiscard]] PadEventFn    event_fn()    const { return event_fn_; }
    [[nodiscard]] PadQueryFn    query_fn()    const { return query_fn_; }
    [[nodiscard]] PadGetRangeFn getrange_fn() const { return getrange_fn_; }

 private:
    static bool is_sticky_type(EventType t) noexcept;
    void        store_sticky_locked(const EventPtr& ev);

    std::string  name_;
    PadDirection direction_;
    PadMode      mode_ = PadMode::Push;
    Element*     owner_;
    Pad*         peer_ = nullptr;

    mutable std::mutex caps_mutex_;
    CapsPtr            current_caps_;

    mutable std::mutex     sticky_mutex_;
    std::vector<EventPtr>  sticky_events_;  // insertion-ordered, dedup by type

    PadChainFn    chain_fn_;
    PadEventFn    event_fn_;
    PadQueryFn    query_fn_;
    PadGetRangeFn getrange_fn_;
};

}  // namespace avf
