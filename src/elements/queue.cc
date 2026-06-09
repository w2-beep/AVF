#include "avf/elements/queue.h"

#include <utility>

#include "avf/core/logger.h"
#include "avf/system/task.h"

namespace avf {

namespace {

bool is_serialized(EventType t) noexcept {
    switch (t) {
        case EventType::StreamStart:
        case EventType::Caps:
        case EventType::Segment:
        case EventType::Tag:
        case EventType::Gap:
        case EventType::Eos:
        case EventType::CustomDownstream:
            return true;
        default:
            return false;
    }
}

size_t buffer_bytes(const Buffer* b) noexcept {
    return b ? b->total_size() : 0;
}

}  // namespace

// ===========================================================================
// Construction
// ===========================================================================

Queue::Queue(std::string name) : Element(std::move(name)) {
    sink_pad_ = add_pad("sink", PadDirection::Sink);
    src_pad_  = add_pad("src",  PadDirection::Src);
    install_pad_callbacks();
}

Queue::~Queue() {
    // Defensive teardown — pipeline should already have walked us down to
    // READY, but make sure the drain task never outlives this object.
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopping_ = true;
        queue_.clear();
        cur_bytes_ = 0;
    }
    not_empty_cv_.notify_all();
    not_full_cv_.notify_all();
    if (task_) {
        task_->stop();
        task_.reset();
    }
}

void Queue::install_pad_callbacks() {
    sink_pad_->set_chain_fn(&Queue::on_chain);
    sink_pad_->set_event_fn(&Queue::on_sink_event);
    src_pad_->set_event_fn   (&Queue::on_src_event);
    // Pull-mode counterpart to the push drain task. Harmless in push mode
    // (downstream simply never calls it); the active path is decided by the
    // src pad's mode and whether the drain Task runs.
    src_pad_->set_getrange_fn(&Queue::on_src_getrange);
}

// ===========================================================================
// Knob accessors
// ===========================================================================

void Queue::set_max_size_buffers(size_t buffers) noexcept {
    max_buffers_.store(buffers, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(mu_);
    not_full_cv_.notify_all();
}

void Queue::set_max_size_bytes(size_t bytes) noexcept {
    max_bytes_.store(bytes, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(mu_);
    not_full_cv_.notify_all();
}

void Queue::set_max_size_time(ClockTime time) noexcept {
    max_time_ns_.store(time.is_valid() ? time.nanoseconds() : 0,
                       std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(mu_);
    not_full_cv_.notify_all();
}

void Queue::set_leaky(LeakyMode m) noexcept {
    leaky_.store(m, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(mu_);
    not_full_cv_.notify_all();
}

void Queue::set_mode(Mode m) noexcept {
    mode_.store(m, std::memory_order_relaxed);
    src_pad_->set_mode(m == Mode::Pull ? PadMode::Pull : PadMode::Push);
}

ClockTime Queue::max_size_time() const noexcept {
    const int64_t ns = max_time_ns_.load(std::memory_order_relaxed);
    return ns == 0 ? kClockTimeNone : ClockTime(ns);
}

Queue::Level Queue::level() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    Level lv;
    lv.buffers = queue_.size();
    lv.bytes   = cur_bytes_;
    lv.time    = queued_time_locked();
    return lv;
}

// ===========================================================================
// State machine
//
// The drain task runs in PAUSED + PLAYING so that downstream sinks can
// preroll on the first buffer. We only tear it down at PAUSED → READY.
// ===========================================================================

StateChangeReturn Queue::change_state_ready_to_paused() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopping_ = false;
        flushing_ = false;
    }
    // Push mode: run the drain task that pops items and pushes downstream.
    // Pull mode: NO task — a downstream consumer drains us via getrange
    // (pull_buffer); spawning a task here would race it for the same items.
    if (mode_.load(std::memory_order_relaxed) == Mode::Push) {
        if (!task_) {
            task_ = std::make_unique<Task>(name() + ":drain", [this] { run_loop(); });
        }
        task_->start();
    }
    return StateChangeReturn::Success;
}

StateChangeReturn Queue::change_state_paused_to_playing() {
    // Order matters: set the playing_ flag BEFORE notify_all. The drain
    // task's wait predicate reads playing_ directly (not
    // Element::current_state(), which Element::change_state only updates
    // AFTER this hook returns — a notify before that store would race
    // the worker into re-parking on a stale "still PAUSED" view, and
    // never wake again).
    // Close the preroll gate now that real playback is starting. Until this
    // point preroll_done_ stays false so a PAUSED preroll/seek burst can drain
    // fully to a downstream decoder (see the run_loop push-success note). From
    // here on, any PLAYING -> PAUSED keeps the gate closed so the queue holds
    // its backlog instead of bleeding it at a stalled sink.
    preroll_done_.store(true, std::memory_order_release);
    playing_.store(true, std::memory_order_release);
    not_empty_cv_.notify_all();
    return StateChangeReturn::Success;
}

StateChangeReturn Queue::change_state_playing_to_paused() {
    // Close the gate. No notify is required: the drain task either
    //   - is parked on not_empty_cv_ already (queue empty or gate
    //     already closed) — staying parked is exactly what we want;
    //   - is mid-iteration on a buffer pushed before the transition —
    //     it will finish (and if the push raced into a freshly-parked
    //     downstream, run_loop's restore path puts the buffer back at
    //     the head); next loop iteration evaluates the predicate with
    //     !playing_ and parks.
    playing_.store(false, std::memory_order_release);
    return StateChangeReturn::Success;
}

StateChangeReturn Queue::change_state_paused_to_ready() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopping_ = true;
        queue_.clear();
        cur_bytes_ = 0;
    }
    // Re-arm preroll: the next READY -> PAUSED cycle (e.g. on a fresh
    // source) again needs the drain task to push a first buffer for
    // preroll display before the gate closes. Also drop playing_ for
    // completeness — under the normal Element::change_state walk we
    // got here through PLAYING -> PAUSED -> READY which already cleared
    // it, but a fresh teardown can land here with playing_ stale.
    preroll_done_.store(false, std::memory_order_release);
    playing_.store(false, std::memory_order_release);
    not_empty_cv_.notify_all();
    not_full_cv_.notify_all();

    if (task_) {
        task_->stop();
        task_.reset();
    }
    return StateChangeReturn::Success;
}

// ===========================================================================
// Pad callbacks
// ===========================================================================

FlowReturn Queue::on_chain(Pad* pad, BufferPtr buffer) {
    auto* self = static_cast<Queue*>(pad->owner());
    return self->enqueue_buffer(std::move(buffer));
}

bool Queue::on_sink_event(Pad* pad, EventPtr event) {
    if (!event) return false;
    auto* self = static_cast<Queue*>(pad->owner());

    const EventType t = event->type();
    // 如果事件是序列化的，则将其放入队列中，必须按顺序处理
    if (is_serialized(t)) {
        return self->enqueue_event_serialized(std::move(event));
    }

    // Non-serialized — handle locally, then forward immediately.
    switch (t) {
        case EventType::FlushStart: {
            std::lock_guard<std::mutex> lk(self->mu_);
            self->flushing_ = true;
            // 清空队列中的缓冲区和EOS; 保持粘性事件 (Caps / Segment / StreamStart / Tag) 
            // 以便下游在匹配的 FlushStop 后保持协商状态
            auto it = self->queue_.begin();
            while (it != self->queue_.end()) {
                const bool is_eos = it->is_event && it->event &&
                                    it->event->type() == EventType::Eos;
                if (!it->is_event || is_eos) {
                    self->cur_bytes_ -= it->bytes;
                    it = self->queue_.erase(it);
                } else {
                    ++it;
                }
            }
            // Re-arm the preroll gate: after a flush (typically a seek)
            // the next buffer to arrive represents the new playback origin
            // and should be drained even if we happen to be in PAUSED, so
            // the downstream sink can refresh its preroll frame at the
            // new position.
            self->preroll_done_.store(false, std::memory_order_release);
            self->not_full_cv_.notify_all();
            self->not_empty_cv_.notify_all();
            break;
        }
        case EventType::FlushStop: {
            std::lock_guard<std::mutex> lk(self->mu_);
            self->flushing_ = false;
            self->not_full_cv_.notify_all();
            break;
        }
        default:
            break;
    }
    return self->src_pad_->send_event(std::move(event));
}

bool Queue::on_src_event(Pad* pad, EventPtr event) {
    // Upstream-direction events (Seek / Qos / CustomUpstream). Forward to
    // sink peer (i.e. upstream).
    auto* self = static_cast<Queue*>(pad->owner());
    return self->sink_pad_->send_event(std::move(event));
}

// ===========================================================================
// Enqueue paths
// ===========================================================================

FlowReturn Queue::enqueue_buffer(BufferPtr buffer) {
    if (!buffer) return FlowReturn::Error;

    const size_t    bytes = buffer_bytes(buffer.get());
    const ClockTime pts   = buffer->pts;

    std::unique_lock<std::mutex> lk(mu_);

    while (true) {
        if (flushing_ || stopping_) return FlowReturn::Flushing;
        if (!full_locked()) break;

        const LeakyMode m = leaky_.load(std::memory_order_relaxed);
        if (m == LeakyMode::Upstream) {
            // Silently drop the just-arrived buffer.
            return FlowReturn::Ok;
        }
        if (m == LeakyMode::Downstream) {
            bool dropped = false;
            for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                if (!it->is_event) {
                    cur_bytes_ -= it->bytes;
                    queue_.erase(it);
                    dropped = true;
                    break;
                }
            }
            if (dropped) {
                not_full_cv_.notify_one();
                continue;
            }
        }
        not_full_cv_.wait(lk);
    }

    Item item;
    item.is_event = false;
    item.buffer   = std::move(buffer);
    item.bytes    = bytes;
    item.pts      = pts;
    queue_.push_back(std::move(item));
    cur_bytes_ += bytes;
    not_empty_cv_.notify_one();
    return FlowReturn::Ok;
}

bool Queue::enqueue_event_serialized(EventPtr event) {
    const EventType t = event ? event->type() : EventType::Unknown;
    std::unique_lock<std::mutex> lk(mu_);
    if (stopping_) {
        AVF_INFO("avf::Queue", "[%s] enqueue_event_serialized type=%d DROPPED (stopping)",
                 name().c_str(), static_cast<int>(t));
        return false;
    }

    if (flushing_ && (t == EventType::Eos || t == EventType::Gap)) {
        AVF_INFO("avf::Queue",
                 "[%s] enqueue_event_serialized type=%d DROPPED (flushing)",
                 name().c_str(), static_cast<int>(t));
        return false;
    }

    Item item;
    item.is_event = true;
    item.event    = std::move(event);
    queue_.push_back(std::move(item));
    if (t == EventType::Eos) {
        AVF_INFO("avf::Queue",
                 "[%s] enqueue_event_serialized EOS queued, size=%zu flushing=%d",
                 name().c_str(), queue_.size(), flushing_ ? 1 : 0);
    }
    not_empty_cv_.notify_one();
    return true;
}

// ===========================================================================
// Internals (mu_ held)
// ===========================================================================

bool Queue::full_locked() const noexcept {
    const size_t  mb  = max_buffers_.load(std::memory_order_relaxed);
    const size_t  mB  = max_bytes_  .load(std::memory_order_relaxed);
    const int64_t mt  = max_time_ns_.load(std::memory_order_relaxed);

    if (mb > 0 && queue_.size() >= mb) return true;
    if (mB > 0 && cur_bytes_   >= mB) return true;
    if (mt > 0) {
        if (queued_time_locked().nanoseconds() >= mt) return true;
    }
    return false;
}

ClockTime Queue::queued_time_locked() const noexcept {
    ClockTime first = kClockTimeNone;
    ClockTime last  = kClockTimeNone;
    for (const auto& it : queue_) {
        if (it.is_event || !it.pts.is_valid()) continue;
        if (!first.is_valid()) first = it.pts;
        last = it.pts;
    }
    if (!first.is_valid() || !last.is_valid()) return ClockTime(0);
    if (last < first) return ClockTime(0);
    return last - first;
}

void Queue::drop_one_front_locked() {
    if (queue_.empty()) return;
    Item it = std::move(queue_.front());
    queue_.pop_front();
    cur_bytes_ -= it.bytes;
}

void Queue::clear_buffers_locked() {
    queue_.clear();
    cur_bytes_ = 0;
}

void Queue::wake_all() noexcept {
    not_empty_cv_.notify_all();
    not_full_cv_.notify_all();
}

// ===========================================================================
// Drain task body — invoked repeatedly by the Task worker until stopping_.
// ===========================================================================

void Queue::run_loop() {
    Item item;
    {
        std::unique_lock<std::mutex> lk(mu_);
        // Wait predicate:
        //   - stopping_ wins (paused->ready / shutdown).
        //   - queue empty -> sleep regardless of state.
        //   - PAUSED + preroll_done_ -> park on the gate so we stop
        //     draining packets at a stalled sink during user-initiated
        //     pause. Released by change_state_paused_to_playing() (which
        //     notifies) or by change_state_paused_to_ready() (which
        //     clears preroll_done_ and notifies).
        not_empty_cv_.wait(lk, [this] {
            if (stopping_)      return true;
            if (queue_.empty()) return false;
            // Gate: park once we've done preroll and are not (yet) in
            // PLAYING. See preroll_done_/playing_ docs in queue.h for
            // why this checks our own atomic instead of
            // Element::current_state() (would race the post-hook
            // state_.store).
            if (preroll_done_.load(std::memory_order_acquire) &&
                !playing_.load(std::memory_order_acquire)) {
                return false;
            }
            return true;
        });
        if (stopping_)      return;
        if (queue_.empty()) return;  // post-flush spurious wake-up

        item = std::move(queue_.front());
        queue_.pop_front();
        cur_bytes_ -= item.bytes;
        not_full_cv_.notify_one();
    }

    if (item.is_event) {
        // Events stay on a best-effort send_event path: failures are rare
        // (typically only when downstream is unlinked or refuses sticky
        // updates), and silently re-injecting an event into the queue head
        // would re-trigger the same handler ad infinitum. Caller-visible
        // failures still surface via the returned bool / downstream state.
        const EventType t = item.event ? item.event->type() : EventType::Unknown;
        if (t == EventType::Eos) {
            AVF_INFO("avf::Queue", "[%s] run_loop forwarding EOS downstream",
                     name().c_str());
        }
        const bool sent = src_pad_->send_event(std::move(item.event));
        if (t == EventType::Eos) {
            AVF_INFO("avf::Queue", "[%s] run_loop EOS send_event returned %d",
                     name().c_str(), sent ? 1 : 0);
        }
    } else {
        // Push the buffer directly — no clone, no restore-to-head. Downstream
        // now applies real back-pressure: both hardware decoders (vdec/adec)
        // BLOCK in feed_one_input until they can accept input, returning non-Ok
        // only on teardown (Flushing) or a genuine error (Error), never a
        // transient "try again". A non-Ok here is therefore either a flush/stop
        // (the buffer is meant to be discarded) or a hard error; dropping is
        // correct in both cases, and restoring + retrying would only busy-spin
        // (the footgun the old restore branch carried once feeds stopped
        // timing out). Keep a throttled diagnostic for visibility.
        const auto rc = src_pad_->push(std::move(item.buffer));
        if (rc == FlowReturn::Ok) {
            // NOTE: the preroll gate is closed at PLAYING-request time
            // (change_state_paused_to_playing), NOT after the first push, so a
            // PAUSED preroll/seek burst drains fully here — a hardware decoder
            // needs several input packets before it emits its first frame, and
            // the upstream demuxer already bounds the burst (it self-pauses
            // after its preroll). Reset the failure streak so the next failure
            // prints fresh instead of hiding inside the cumulative throttle.
            streak_fails_ = 0;
        } else {
            const uint64_t total =
                diag_drop_.fetch_add(1, std::memory_order_relaxed) + 1;
            ++streak_fails_;
            if (streak_fails_ == 1 || (streak_fails_ % 50) == 0) {
                AVF_WARN("avf::Queue",
                         "[%s] downstream push returned %d (streak=%llu, "
                         "lifetime=%llu, dropped)",
                         name().c_str(), static_cast<int>(rc),
                         (unsigned long long)streak_fails_,
                         (unsigned long long)total);
            }
        }
    }
}

// ===========================================================================
// Pull-mode drain — invoked by a downstream consumer via the src pad's
// getrange (Pad::pull). Pops the next item; leading events are delivered
// downstream in order (same as run_loop's push path) ahead of the buffer
// they precede, EOS surfaces as FlowReturn::Eos, and a flush/stop surfaces
// as FlowReturn::Flushing so the consumer can unwind.
// ===========================================================================

FlowReturn Queue::on_src_getrange(Pad* pad, BufferPtr& out) {
    auto* self = static_cast<Queue*>(pad->owner());
    return self->pull_buffer(out);
}

FlowReturn Queue::pull_buffer(BufferPtr& out) {
    for (;;) {
        EventPtr ev;
        bool     is_eos = false;
        {
            std::unique_lock<std::mutex> lk(mu_);
            not_empty_cv_.wait(lk, [this] {
                return !queue_.empty() || stopping_ || flushing_;
            });
            if (stopping_ || flushing_) return FlowReturn::Flushing;
            if (queue_.empty())         continue;  // spurious wake-up

            Item item = std::move(queue_.front());
            queue_.pop_front();
            cur_bytes_ -= item.bytes;
            not_full_cv_.notify_one();

            if (!item.is_event) {
                out = std::move(item.buffer);
                return FlowReturn::Ok;
            }
            ev     = std::move(item.event);
            is_eos = ev && ev->type() == EventType::Eos;
        }

        // Deliver the event downstream outside the lock (mirrors run_loop;
        // src_pad_->send_event also caches sticky caps/segment).
        if (ev) src_pad_->send_event(std::move(ev));
        if (is_eos) return FlowReturn::Eos;
        // Otherwise (caps/segment/...): keep popping until we reach a buffer.
    }
}

}  // namespace avf
