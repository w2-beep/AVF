
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "avf/core/buffer.h"
#include "avf/core/clock_time.h"
#include "avf/core/element.h"
#include "avf/core/event.h"
#include "avf/core/pad.h"

namespace avf {

class Task;

class Queue : public Element {
 public:
    enum class LeakyMode : int {
        Off        = 0,  // block upstream
        Upstream   = 1,  // drop newest incoming buffer
        Downstream = 2,  // drop oldest queued buffer
    };

    // Scheduling mode for the SRC side.
    //   Push (default): a drain Task pops items and pushes them downstream.
    //   Pull          : no Task; a downstream consumer drives the link by
    //                   calling getrange on the src pad (Pad::pull), which
    //                   pops the next item. Events are delivered inline, in
    //                   order, ahead of the buffer they precede.
    // Must be set BEFORE the READY->PAUSED transition (it decides whether the
    // Task is created). The downstream peer must consume in the matching mode.
    enum class Mode : int { Push = 0, Pull = 1 };

    explicit Queue(std::string name);
    ~Queue() override;

    Queue(const Queue&)            = delete;
    Queue& operator=(const Queue&) = delete;

    [[nodiscard]] Pad* sink_pad() const noexcept { return sink_pad_; }
    [[nodiscard]] Pad* src_pad()  const noexcept { return src_pad_; }

    // Limits. Zero / kClockTimeNone disables that dimension. Safe to call at
    // any time and from any thread; new limits apply on the next push.
    void set_max_size_buffers(size_t buffers) noexcept;
    void set_max_size_bytes(size_t bytes)     noexcept;
    void set_max_size_time(ClockTime time)    noexcept;
    void set_leaky(LeakyMode mode)            noexcept;
    void set_mode(Mode mode)                  noexcept;

    [[nodiscard]] Mode mode() const noexcept { return mode_.load(std::memory_order_relaxed); }

    [[nodiscard]] size_t    max_size_buffers() const noexcept { return max_buffers_.load(std::memory_order_relaxed); }
    [[nodiscard]] size_t    max_size_bytes()   const noexcept { return max_bytes_.load(std::memory_order_relaxed); }
    [[nodiscard]] ClockTime max_size_time()    const noexcept;
    [[nodiscard]] LeakyMode leaky()            const noexcept { return leaky_.load(std::memory_order_relaxed); }

    struct Level {
        size_t    buffers = 0;
        size_t    bytes   = 0;
        ClockTime time    = ClockTime(0);
    };
    [[nodiscard]] Level level() const noexcept;

 protected:
    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_playing_to_paused() override;
    StateChangeReturn change_state_paused_to_ready()   override;

 private:
    struct Item {
        bool      is_event = false;
        BufferPtr buffer;
        EventPtr  event;
        size_t    bytes = 0;
        ClockTime pts   = kClockTimeNone;
    };

    void install_pad_callbacks();

    static FlowReturn on_chain      (Pad* pad, BufferPtr buffer);
    static bool       on_sink_event (Pad* pad, EventPtr  event);
    static bool       on_src_event  (Pad* pad, EventPtr  event);
    static FlowReturn on_src_getrange(Pad* pad, BufferPtr& out);

    // Pull-mode drain: pop the next item, delivering any leading events
    // downstream in order, and return the next buffer (or Eos / Flushing).
    FlowReturn pull_buffer(BufferPtr& out);

    FlowReturn enqueue_buffer(BufferPtr buffer);
    bool       enqueue_event_serialized(EventPtr event);

    // Mutex held by callers.
    bool      full_locked() const noexcept;
    ClockTime queued_time_locked() const noexcept;
    void      drop_one_front_locked();
    void      clear_buffers_locked();

    void run_loop();
    void wake_all() noexcept;

    Pad* sink_pad_ = nullptr;
    Pad* src_pad_  = nullptr;

    std::atomic<size_t>    max_buffers_{200};
    std::atomic<size_t>    max_bytes_  {16u * 1024u * 1024u}; // 16 MiB
    std::atomic<int64_t>   max_time_ns_{static_cast<int64_t>(2'000'000'000)}; // 2 s
    std::atomic<LeakyMode> leaky_      {LeakyMode::Off};
    std::atomic<Mode>      mode_       {Mode::Push};

    mutable std::mutex      mu_;
    std::condition_variable not_full_cv_;
    std::condition_variable not_empty_cv_;

    std::deque<Item> queue_;
    size_t           cur_bytes_ = 0;
    bool             flushing_  = false;
    bool             stopping_  = false;
    std::atomic<uint64_t> diag_drop_{0};

    // Run-loop-local streak counter for push failures: bumps on each
    // failed src_pad_->push, resets on Ok. Used purely to drive the warn
    // throttle (log on streak start + every 50th inside a streak) so each
    // user-initiated pause's single race-window restore is visible in the
    // log rather than silently merged into the cumulative diag_drop_
    // counter. Single-threaded access from run_loop, no atomic needed.
    uint64_t streak_fails_ = 0;

    // Push-mode "paused after preroll" gate.
    //
    // The drain task is created on READY -> PAUSED so the first buffer can
    // flow down to the sink for preroll display. After that initial buffer
    // has been pushed downstream we set preroll_done_ = true and the drain
    // task parks on not_empty_cv_ whenever the pipeline isn't PLAYING. This
    // matters when the user pauses preview mid-playback: without the gate
    // the drain task keeps popping packets and pushing them at a stalled
    // downstream (e.g. vsink parked, vdec ALooper blocked on full
    // q-v-render), where each push fails with a 200 ms timeout and the
    // packet is dropped. Dropping ~500 ms of compressed packets tears the
    // active GOP apart and resume looks garbled.
    //
    // We intentionally do NOT consult Element::current_state() from the
    // wait predicate: Element::change_state stores the new state AFTER
    // the hook returns, so a notify_all from change_state_paused_to_playing
    // can race the drain task into re-evaluating its predicate while the
    // atomic state_ is still PAUSED — it would park again and the
    // subsequent state_.store(PLAYING) never delivers a second wake-up.
    // Instead we mirror the relevant state into a dedicated atomic that
    // is set explicitly inside the hook BEFORE notify_all, in the same
    // shape AndroidGLVideoSink's playing_requested_ uses for its render
    // thread.
    //
    //   playing_:      true while the queue is between
    //                  paused_to_playing and playing_to_paused
    //                  (set in the hooks, before notify_all in the resume
    //                  case). Predicate parks when !playing_ AND
    //                  preroll_done_ — drain only first-frame preroll
    //                  during READY -> PAUSED, then wait for PLAYING.
    //   preroll_done_: set true after the first successful src_pad_->push
    //                  of a buffer. Cleared on FlushStart (re-arms preroll
    //                  for the new segment after a seek) and on
    //                  paused_to_ready (fresh attach).
    std::atomic<bool> preroll_done_{false};
    std::atomic<bool> playing_{false};

    std::unique_ptr<Task> task_;
};

}  // namespace avf
