// Task — controllable repeating function bound to an element pad. The default
// `TaskPool` runs each task on its own std::thread.
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace avf {

class Task {
 public:
    using Function = std::function<void()>;

    enum class TaskState { Stopped, Started, Paused };

    Task(std::string name, Function fn);
    ~Task();

    Task(const Task&)            = delete;
    Task& operator=(const Task&) = delete;

    bool start();
    bool stop();
    bool pause();
    bool resume();

    [[nodiscard]] TaskState state() const noexcept { return state_.load(std::memory_order_acquire); }

 private:
    void run();

    std::string             name_;
    Function                fn_;
    std::thread             worker_;
    std::mutex              lock_;
    std::condition_variable cv_;
    std::atomic<TaskState>  state_{TaskState::Stopped};
};

}  // namespace avf
