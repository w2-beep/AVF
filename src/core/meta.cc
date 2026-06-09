#include "avf/core/meta.h"

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

namespace avf {

uint32_t register_meta_api(const std::string& name) {
    static std::mutex                                lock;
    static std::unordered_map<std::string, uint32_t> table;
    static std::atomic<uint32_t>                     next_id{1};

    std::lock_guard<std::mutex> guard(lock);
    auto it = table.find(name);
    if (it != table.end()) return it->second;
    uint32_t id   = next_id.fetch_add(1);
    table[name] = id;
    return id;
}

}  // namespace avf
