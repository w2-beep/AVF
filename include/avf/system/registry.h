// Registry — central index of element factories. Plugins register their
// factories here so applications can call `make_element("h264enc")`.
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "avf/core/element.h"
#include "avf/core/result.h"

namespace avf {

using ElementFactoryFn = std::function<ElementPtr(std::string instance_name)>;

struct ElementFactoryEntry {
    std::string      factory_name;
    std::string      klass;        // e.g. "Source/Video", "Codec/Decoder/Video"
    std::string      description;
    ElementFactoryFn create_fn;
};

class Registry {
 public:
    static Registry& instance();

    Result<void> register_element_factory(ElementFactoryEntry entry);
    [[nodiscard]] const ElementFactoryEntry* find_factory(const std::string& name) const;

    [[nodiscard]] Result<ElementPtr> make_element(const std::string& factory_name,
                                                  std::string         instance_name) const;

    [[nodiscard]] std::vector<std::string> factory_names() const;

 private:
    Registry() = default;

    mutable std::mutex                                          lock_;
    std::unordered_map<std::string, ElementFactoryEntry>        factories_;
};

}  // namespace avf
