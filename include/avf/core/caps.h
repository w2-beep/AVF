// Caps — an ordered set of Structures representing a stream's possible
// formats. Caps form the negotiation language between elements: source pad
// advertises what it can output, sink pad advertises what it can accept, and
// the framework computes the intersection.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/intrusive_ptr.h"
#include "avf/core/mini_object.h"
#include "avf/core/structure.h"

namespace avf {

class Caps;
using CapsPtr = IntrusivePtr<Caps>;

class Caps : public MiniObject {
 public:
    Caps() = default;

    static CapsPtr create_empty();
    static CapsPtr create_any();
    static CapsPtr from_structure(Structure s);

    [[nodiscard]] bool is_empty() const noexcept { return !is_any_ && structures_.empty(); }
    [[nodiscard]] bool is_any()   const noexcept { return is_any_; }
    [[nodiscard]] bool is_fixed() const noexcept;

    [[nodiscard]] size_t           structure_count() const noexcept { return structures_.size(); }
    [[nodiscard]] const Structure& structure_at(size_t i) const     { return structures_.at(i); }
    void append(Structure s) { structures_.push_back(std::move(s)); }

    // Returns the intersection of two Caps. Empty caps result in empty
    // intersection; either side being "any" returns the other.
    static CapsPtr intersect(const Caps& a, const Caps& b);

    // Returns a fully-fixated copy. Picks the first structure and reduces all
    // values to their canonical fixed form.
    [[nodiscard]] CapsPtr fixate() const;

    [[nodiscard]] std::string to_string() const;

 private:
    bool                   is_any_ = false;
    std::vector<Structure> structures_;
};

}  // namespace avf
