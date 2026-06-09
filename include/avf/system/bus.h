// Bus — thread-safe message queue. Elements post asynchronous notifications
// here; the application reads them via `pop`, `pop_timed`, or watcher
// callbacks installed on the bus's worker thread.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "avf/core/intrusive_ptr.h"
#include "avf/core/message.h"

namespace avf {

class Bus {
 public:
    using SyncHandler  = std::function<void(const MessagePtr&)>;
    using AsyncHandler = std::function<void(MessagePtr)>;

    Bus();
    ~Bus();

    Bus(const Bus&)            = delete;
    Bus& operator=(const Bus&) = delete;

    // Post a message. Synchronous handler (if installed) runs on the caller's
    // thread before queueing.
    void post(MessagePtr message);

    // Returns the oldest message, blocking up to `timeout`. Empty pointer on
    // timeout.
    MessagePtr pop_timed(std::chrono::milliseconds timeout);
    MessagePtr try_pop();

    void set_sync_handler(SyncHandler handler);

    // Start a watcher thread that calls `handler` for every message received.
    void enable_watcher(AsyncHandler handler);
    void disable_watcher();

 private:
    void watcher_loop();

    mutable std::mutex            queue_lock_;
    std::condition_variable       not_empty_;
    std::deque<MessagePtr>        queue_;

    SyncHandler                   sync_handler_;

    std::thread                   watcher_thread_;
    AsyncHandler                  watcher_handler_;
    std::atomic<bool>             watcher_running_{false};
};

}  // namespace avf
