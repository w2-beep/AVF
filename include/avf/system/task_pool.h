// TaskPool — abstraction over how tasks are scheduled. The default pool
// allocates one std::thread per task ("per-pad-thread"); an alternative pool
// can multiplex multiple tasks over a fixed-size worker pool with work-
// stealing.
#pragma once

#include <memory>

#include "avf/system/task.h"

namespace avf {

class TaskPool {
 public:
    virtual ~TaskPool() = default;

    // Creates a new task bound to the pool. The caller owns the returned task.
    virtual std::unique_ptr<Task> create_task(std::string name, Task::Function fn) = 0;
};

class DefaultTaskPool : public TaskPool {
 public:
    static DefaultTaskPool& instance();
    std::unique_ptr<Task> create_task(std::string name, Task::Function fn) override;
};

}  // namespace avf
