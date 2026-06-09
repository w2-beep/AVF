// Structure — a named set of typed key/value fields. Building block of Caps.
// Supports a small but expressive value language (bool/int64/double/string +
// fraction + int range + list of any of the above) sufficient for the
// negotiation tests we run in this skeleton.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace avf {

struct Fraction {
    int64_t num = 0;
    int64_t den = 1;

    constexpr Fraction() = default;
    constexpr Fraction(int64_t n, int64_t d) : num(n), den(d) {}

    constexpr bool operator==(const Fraction& other) const noexcept {
        return num * other.den == other.num * den;
    }
    constexpr bool operator!=(const Fraction& other) const noexcept { return !(*this == other); }
};

struct IntRange {
    int64_t lo = 0;
    int64_t hi = 0;

    constexpr bool contains(int64_t v) const noexcept { return v >= lo && v <= hi; }
    constexpr bool overlaps(const IntRange& other) const noexcept {
        return !(hi < other.lo || other.hi < lo);
    }
    constexpr IntRange intersect(const IntRange& other) const noexcept {
        return IntRange{lo > other.lo ? lo : other.lo, hi < other.hi ? hi : other.hi};
    }

    constexpr bool operator==(const IntRange& other) const noexcept {
        return lo == other.lo && hi == other.hi;
    }
    constexpr bool operator!=(const IntRange& other) const noexcept { return !(*this == other); }
};

class Value;
using ValueList = std::vector<Value>;

class Value {
 public:
    using Variant = std::variant<std::monostate, bool, int64_t, double,
                                 std::string, Fraction, IntRange, ValueList>;

    Value() = default;
    Value(bool v)               : storage_(v) {}
    Value(int v)                : storage_(static_cast<int64_t>(v)) {}
    Value(int64_t v)            : storage_(v) {}
    Value(double v)             : storage_(v) {}
    Value(const char* v)        : storage_(std::string(v)) {}
    Value(std::string v)        : storage_(std::move(v)) {}
    Value(Fraction v)           : storage_(v) {}
    Value(IntRange v)           : storage_(v) {}
    Value(ValueList v)          : storage_(std::move(v)) {}

    [[nodiscard]] bool empty() const noexcept { return storage_.index() == 0; }

    template <typename T>
    [[nodiscard]] bool is() const noexcept { return std::holds_alternative<T>(storage_); }

    template <typename T>
    [[nodiscard]] const T& as() const { return std::get<T>(storage_); }

    [[nodiscard]] const Variant& variant() const noexcept { return storage_; }

    bool operator==(const Value& other) const noexcept { return storage_ == other.storage_; }
    bool operator!=(const Value& other) const noexcept { return !(*this == other); }

    // Returns the intersection of two values (e.g. int x IntRange) or empty if
    // they cannot intersect. The result is always fully or partially fixated.
    std::optional<Value> intersect(const Value& other) const;

    // True if the value is fully specified (no IntRange, no ValueList).
    [[nodiscard]] bool is_fixed() const noexcept;

    // Returns the canonical fixated form (lo of a range, first of a list).
    [[nodiscard]] Value fixate() const;

    std::string to_string() const;

 private:
    Variant storage_;
};

class Structure {
 public:
    Structure() = default;
    explicit Structure(std::string name) : name_(std::move(name)) {}

    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    void set_name(std::string name) { name_ = std::move(name); }

    void set(const std::string& key, Value value) {
        fields_[key] = std::move(value);
    }
    [[nodiscard]] bool has(const std::string& key) const {
        return fields_.find(key) != fields_.end();
    }
    [[nodiscard]] const Value* find(const std::string& key) const {
        auto it = fields_.find(key);
        return it == fields_.end() ? nullptr : &it->second;
    }
    void remove(const std::string& key) { fields_.erase(key); }

    [[nodiscard]] size_t field_count() const noexcept { return fields_.size(); }
    [[nodiscard]] const std::unordered_map<std::string, Value>& fields() const noexcept {
        return fields_;
    }

    // Returns the intersection or nullopt if the structures cannot intersect.
    std::optional<Structure> intersect(const Structure& other) const;

    [[nodiscard]] bool is_fixed() const noexcept;
    [[nodiscard]] Structure fixate() const;

    std::string to_string() const;

 private:
    std::string                                  name_;
    std::unordered_map<std::string, Value>       fields_;
};

}  // namespace avf
