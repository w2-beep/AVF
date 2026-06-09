#include "avf/system/task_pool.h"

namespace avf {

DefaultTaskPool& DefaultTaskPool::instance() {
    static DefaultTaskPool inst;
    return inst;
}

std::unique_ptr<Task> DefaultTaskPool::create_task(std::string name, Task::Function fn) {
    return std::make_unique<Task>(std::move(name), std::move(fn));
}

}  // namespace avf
