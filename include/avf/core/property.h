// Property — minimal reflective property system used by Element subclasses to
// advertise tunable parameters at runtime.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace avf {

class Caps;

using PropertyValue = std::variant<bool, int64_t, double, std::string>;

enum class PropertyFlag : uint32_t {
    None        = 0,
    Readable    = 1u << 0,
    Writable    = 1u << 1,
    Construct   = 1u << 2,  // settable only before READY
};

struct PropertySpec {
    std::string   name;
    std::string   description;
    PropertyValue default_value;
    uint32_t      flags = static_cast<uint32_t>(PropertyFlag::Readable) |
                          static_cast<uint32_t>(PropertyFlag::Writable);
};

class Property {
 public:
    using Getter = std::function<PropertyValue()>;
    using Setter = std::function<bool(const PropertyValue&)>;

    Property(PropertySpec spec, Getter getter, Setter setter)
        : spec_(std::move(spec)), getter_(std::move(getter)), setter_(std::move(setter)) {}

    [[nodiscard]] const PropertySpec& spec() const noexcept { return spec_; }
    [[nodiscard]] PropertyValue       get() const           { return getter_ ? getter_() : spec_.default_value; }
    bool set(const PropertyValue& v) { return setter_ ? setter_(v) : false; }

 private:
    PropertySpec spec_;
    Getter       getter_;
    Setter       setter_;
};

class PropertyTable {
 public:
    void declare(PropertySpec spec, Property::Getter getter, Property::Setter setter) {
        const std::string name = spec.name;
        properties_.emplace(name, Property(std::move(spec), std::move(getter), std::move(setter)));
    }

    [[nodiscard]] bool has(const std::string& name) const {
        return properties_.find(name) != properties_.end();
    }

    [[nodiscard]] Property* find(const std::string& name) {
        auto it = properties_.find(name);
        return it == properties_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] std::vector<std::string> names() const {
        std::vector<std::string> out;
        out.reserve(properties_.size());
        for (const auto& kv : properties_) out.push_back(kv.first);
        return out;
    }

 private:
    std::unordered_map<std::string, Property> properties_;
};

}  // namespace avf
