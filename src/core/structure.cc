#include "avf/core/structure.h"

#include <cstdio>
#include <sstream>

namespace avf {

namespace {

std::optional<Value> intersect_int_with_range(int64_t v, const IntRange& r) {
    if (r.contains(v)) return Value(v);
    return std::nullopt;
}

std::optional<Value> intersect_lists(const ValueList& a, const ValueList& b) {
    ValueList out;
    for (const auto& av : a) {
        for (const auto& bv : b) {
            if (auto x = av.intersect(bv)) out.push_back(*x);
        }
    }
    if (out.empty()) return std::nullopt;
    if (out.size() == 1) return out.front();
    return Value(std::move(out));
}

std::optional<Value> intersect_value_with_list(const Value& v, const ValueList& list) {
    ValueList out;
    for (const auto& candidate : list) {
        if (auto x = v.intersect(candidate)) out.push_back(*x);
    }
    if (out.empty()) return std::nullopt;
    if (out.size() == 1) return out.front();
    return Value(std::move(out));
}

}  // namespace

std::optional<Value> Value::intersect(const Value& other) const {
    if (empty() || other.empty()) return std::nullopt;

    // ValueList disjunctions.
    if (is<ValueList>() && other.is<ValueList>()) {
        return intersect_lists(as<ValueList>(), other.as<ValueList>());
    }
    if (is<ValueList>())       return intersect_value_with_list(other, as<ValueList>());
    if (other.is<ValueList>()) return intersect_value_with_list(*this, other.as<ValueList>());

    // IntRange combinations.
    if (is<IntRange>() && other.is<IntRange>()) {
        auto a = as<IntRange>();
        auto b = other.as<IntRange>();
        if (!a.overlaps(b)) return std::nullopt;
        auto r = a.intersect(b);
        if (r.lo == r.hi) return Value(r.lo);
        return Value(r);
    }
    if (is<IntRange>() && other.is<int64_t>())
        return intersect_int_with_range(other.as<int64_t>(), as<IntRange>());
    if (is<int64_t>() && other.is<IntRange>())
        return intersect_int_with_range(as<int64_t>(), other.as<IntRange>());

    // Same-type direct compare.
    if (variant().index() == other.variant().index()) {
        if (*this == other) return *this;
        return std::nullopt;
    }
    return std::nullopt;
}

bool Value::is_fixed() const noexcept {
    if (empty()) return false;
    if (is<IntRange>())  return false;
    if (is<ValueList>()) {
        const auto& list = as<ValueList>();
        return list.size() == 1 && list.front().is_fixed();
    }
    return true;
}

Value Value::fixate() const {
    if (is<IntRange>())  return Value(as<IntRange>().lo);
    if (is<ValueList>()) {
        const auto& list = as<ValueList>();
        if (list.empty()) return Value();
        return list.front().fixate();
    }
    return *this;
}

std::string Value::to_string() const {
    std::ostringstream os;
    switch (storage_.index()) {
        case 0: os << "<empty>"; break;
        case 1: os << (as<bool>() ? "true" : "false"); break;
        case 2: os << as<int64_t>(); break;
        case 3: os << as<double>(); break;
        case 4: os << '"' << as<std::string>() << '"'; break;
        case 5: {
            auto f = as<Fraction>();
            os << f.num << '/' << f.den;
            break;
        }
        case 6: {
            auto r = as<IntRange>();
            os << '[' << r.lo << ',' << r.hi << ']';
            break;
        }
        case 7: {
            os << '{';
            bool first = true;
            for (const auto& v : as<ValueList>()) {
                if (!first) os << ',';
                os << v.to_string();
                first = false;
            }
            os << '}';
            break;
        }
        default: os << "?"; break;
    }
    return os.str();
}

std::optional<Structure> Structure::intersect(const Structure& other) const {
    if (name_ != other.name_) return std::nullopt;

    Structure result(name_);
    // Start with fields from `this`. Intersect with same-name fields in
    // `other`; copy through fields only present on one side.
    for (const auto& kv : fields_) {
        auto it = other.fields_.find(kv.first);
        if (it == other.fields_.end()) {
            result.set(kv.first, kv.second);
            continue;
        }
        auto x = kv.second.intersect(it->second);
        if (!x) return std::nullopt;
        result.set(kv.first, *x);
    }
    for (const auto& kv : other.fields_) {
        if (result.has(kv.first)) continue;
        result.set(kv.first, kv.second);
    }
    return result;
}

bool Structure::is_fixed() const noexcept {
    for (const auto& kv : fields_) {
        if (!kv.second.is_fixed()) return false;
    }
    return true;
}

Structure Structure::fixate() const {
    Structure out(name_);
    for (const auto& kv : fields_) {
        out.set(kv.first, kv.second.fixate());
    }
    return out;
}

std::string Structure::to_string() const {
    std::ostringstream os;
    os << name_;
    for (const auto& kv : fields_) {
        os << ", " << kv.first << '=' << kv.second.to_string();
    }
    return os.str();
}

}  // namespace avf
