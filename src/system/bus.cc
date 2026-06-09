#include "avf/system/bus.h"

#include <utility>

namespace avf {

Bus::Bus() = default;

Bus::~Bus() { disable_watcher(); }

void Bus::post(MessagePtr message) {
    if (!message) return;
    if (sync_handler_) sync_handler_(message);
    {
        std::lock_guard<std::mutex> lock(queue_lock_);
        queue_.push_back(std::move(message));
    }
    not_empty_.notify_one();
}

MessagePtr Bus::pop_timed(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(queue_lock_);
    if (queue_.empty()) {
        not_empty_.wait_for(lock, timeout, [this] { return !queue_.empty(); });
        if (queue_.empty()) return MessagePtr();
    }
    auto m = std::move(queue_.front());
    queue_.pop_front();
    return m;
}

MessagePtr Bus::try_pop() {
    std::lock_guard<std::mutex> lock(queue_lock_);
    if (queue_.empty()) return MessagePtr();
    auto m = std::move(queue_.front());
    queue_.pop_front();
    return m;
}

void Bus::set_sync_handler(SyncHandler handler) { sync_handler_ = std::move(handler); }

void Bus::enable_watcher(AsyncHandler handler) {
    disable_watcher();
    watcher_handler_ = std::move(handler);
    watcher_running_.store(true, std::memory_order_release);
    watcher_thread_  = std::thread([this] { watcher_loop(); });
}

void Bus::disable_watcher() {
    if (!watcher_running_.exchange(false)) {
        if (watcher_thread_.joinable()) watcher_thread_.join();
        return;
    }
    not_empty_.notify_all();
    if (watcher_thread_.joinable()) watcher_thread_.join();
    watcher_handler_ = nullptr;
}

void Bus::watcher_loop() {
    while (watcher_running_.load(std::memory_order_acquire)) {
        MessagePtr msg;
        {
            std::unique_lock<std::mutex> lock(queue_lock_);
            not_empty_.wait(lock, [this] {
                return !queue_.empty() || !watcher_running_.load(std::memory_order_acquire);
            });
            if (!watcher_running_.load(std::memory_order_acquire)) return;
            msg = std::move(queue_.front());
            queue_.pop_front();
        }
        if (msg && watcher_handler_) watcher_handler_(std::move(msg));
    }
}

}  // namespace avf
