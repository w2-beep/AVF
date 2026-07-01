#include "avf/core/reconcile_plan.h"

#include <unordered_map>

namespace avf {

ReconcilePlan compute_reconcile_plan(
    const std::vector<ReconcileClipId>& current,
    const std::vector<ReconcileClipId>& desired) {
    ReconcilePlan plan;
    plan.entries.reserve(desired.size());

    // Index current clips by id (first occurrence wins; host ids are unique).
    std::unordered_map<std::string, std::size_t> current_by_id;
    current_by_id.reserve(current.size());
    for (std::size_t i = 0; i < current.size(); ++i) {
        current_by_id.emplace(current[i].id, i);
    }

    // Track which current clips a desired clip reused, so the leftovers (and any
    // replaced ones) can be closed.
    std::vector<bool> reused(current.size(), false);

    for (std::size_t d = 0; d < desired.size(); ++d) {
        const ReconcileClipId& want = desired[d];
        ReconcileEntry e;
        e.desired_index = d;

        auto it = current_by_id.find(want.id);
        const bool identity_match =
            it != current_by_id.end() &&
            current[it->second].source_uri == want.source_uri &&
            current[it->second].reversed == want.reversed;

        if (identity_match) {
            e.action        = ReconcileEntry::Action::Reuse;
            e.current_index = it->second;
            reused[it->second] = true;
        } else {
            e.action = ReconcileEntry::Action::Open;
            // An id present but with a changed source/reverse is a replace: the
            // stale current source is closed below (it is never marked reused).
        }
        plan.entries.push_back(e);
    }

    for (std::size_t i = 0; i < current.size(); ++i) {
        if (!reused[i]) plan.closed.push_back(i);
    }
    return plan;
}

bool reconcile_plan_is_pure_reparam(const ReconcilePlan& plan,
                                    std::size_t current_size) noexcept {
    if (!plan.closed.empty()) return false;              // a source was dropped
    if (plan.entries.size() != current_size) return false;  // a clip was added
    for (const auto& e : plan.entries) {
        if (e.action != ReconcileEntry::Action::Reuse) return false;  // an open
    }
    return true;
}

bool reconcile_plan_keeps_all_current(const ReconcilePlan& plan,
                                      std::size_t current_size) noexcept {
    if (!plan.closed.empty()) return false;  // a current source removed / replaced
    // Every current source must reappear as a Reuse in the desired set; new
    // clips (Open entries) are allowed on top.
    std::size_t reused = 0;
    for (const auto& e : plan.entries) {
        if (e.action == ReconcileEntry::Action::Reuse) ++reused;
    }
    return reused == current_size;
}

bool reconcile_plan_is_reparam_or_delete(const ReconcilePlan& plan) noexcept {
    for (const auto& e : plan.entries) {
        if (e.action != ReconcileEntry::Action::Reuse) return false;  // an open
    }
    return true;  // closes (deletions) allowed
}

bool reconcile_lane_reconciles_in_place(const ReconcilePlan& plan,
                                        std::size_t current_size) noexcept {
    return reconcile_plan_keeps_all_current(plan, current_size) ||
           reconcile_plan_is_reparam_or_delete(plan);
}

}  // namespace avf
