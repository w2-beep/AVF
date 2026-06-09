#include "avf/system/registry.h"

#include <utility>

namespace avf {

Registry& Registry::instance() {
    static Registry inst;
    return inst;
}

Result<void> Registry::register_element_factory(ElementFactoryEntry entry) {
    if (entry.factory_name.empty()) {
        return fail(ErrorCode::InvalidArgument, "empty factory name");
    }
    if (!entry.create_fn) {
        return fail(ErrorCode::InvalidArgument, "empty factory function");
    }
    std::lock_guard<std::mutex> lock(lock_);
    if (factories_.count(entry.factory_name)) {
        return fail(ErrorCode::AlreadyExists, "factory already registered");
    }
    factories_.emplace(entry.factory_name, std::move(entry));
    return ok();
}

const ElementFactoryEntry* Registry::find_factory(const std::string& name) const {
    std::lock_guard<std::mutex> lock(lock_);
    auto it = factories_.find(name);
    return it == factories_.end() ? nullptr : &it->second;
}

Result<ElementPtr> Registry::make_element(const std::string& factory_name,
                                          std::string         instance_name) const {
    const auto* entry = find_factory(factory_name);
    if (!entry) return fail_as<ElementPtr>(ErrorCode::NotFound, "factory not registered");
    auto e = entry->create_fn(std::move(instance_name));
    if (!e) return fail_as<ElementPtr>(ErrorCode::Internal, "factory returned null");
    return e;
}

std::vector<std::string> Registry::factory_names() const {
    std::lock_guard<std::mutex> lock(lock_);
    std::vector<std::string> out;
    out.reserve(factories_.size());
    for (const auto& kv : factories_) out.push_back(kv.first);
    return out;
}

}  // namespace avf
