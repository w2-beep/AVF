#include "avf/system/task.h"

#include <utility>

namespace avf {

Task::Task(std::string name, Function fn) : name_(std::move(name)), fn_(std::move(fn)) {}

Task::~Task() { stop(); }

bool Task::start() {
    auto expected = TaskState::Stopped;
    if (!state_.compare_exchange_strong(expected, TaskState::Started)) {
        if (expected == TaskState::Paused) {
            return resume();
        }
        return false;
    }
    worker_ = std::thread([this] { run(); });
    return true;
}

bool Task::stop() {
    auto previous = state_.exchange(TaskState::Stopped);
    if (previous == TaskState::Stopped) return false;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    return true;
}

bool Task::pause() {
    auto expected = TaskState::Started;
    return state_.compare_exchange_strong(expected, TaskState::Paused);
}

bool Task::resume() {
    auto expected = TaskState::Paused;
    if (!state_.compare_exchange_strong(expected, TaskState::Started)) return false;
    cv_.notify_all();
    return true;
}

void Task::run() {
    while (true) {
        TaskState st = state_.load(std::memory_order_acquire);
        if (st == TaskState::Stopped) return;
        if (st == TaskState::Paused) {
            std::unique_lock<std::mutex> lock(lock_);
            cv_.wait(lock, [this] {
                return state_.load(std::memory_order_acquire) != TaskState::Paused;
            });
            continue;
        }
        if (fn_) fn_();
    }
}

}  // namespace avf
