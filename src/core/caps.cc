#include "avf/core/caps.h"

#include <sstream>

namespace avf {

CapsPtr Caps::create_empty() {
    return CapsPtr(new Caps(), /*add_ref=*/false);
}

CapsPtr Caps::create_any() {
    auto c    = create_empty();
    c->is_any_ = true;
    return c;
}

CapsPtr Caps::from_structure(Structure s) {
    auto c = create_empty();
    c->append(std::move(s));
    return c;
}

bool Caps::is_fixed() const noexcept {
    if (is_any_ || structures_.size() != 1) return false;
    return structures_.front().is_fixed();
}

CapsPtr Caps::intersect(const Caps& a, const Caps& b) {
    if (a.is_empty() || b.is_empty()) return create_empty();
    if (a.is_any())  return CapsPtr(const_cast<Caps*>(&b), /*add_ref=*/true);
    if (b.is_any())  return CapsPtr(const_cast<Caps*>(&a), /*add_ref=*/true);

    auto out = create_empty();
    for (const auto& sa : a.structures_) {
        for (const auto& sb : b.structures_) {
            if (auto inter = sa.intersect(sb)) out->append(*inter);
        }
    }
    return out;
}

CapsPtr Caps::fixate() const {
    if (is_empty() || is_any_) return create_empty();
    auto out = create_empty();
    out->append(structures_.front().fixate());
    return out;
}

std::string Caps::to_string() const {
    if (is_any_)   return "ANY";
    if (is_empty()) return "EMPTY";
    std::ostringstream os;
    for (size_t i = 0; i < structures_.size(); ++i) {
        if (i) os << " ; ";
        os << structures_[i].to_string();
    }
    return os.str();
}

}  // namespace avf
