#include "avf/core/reconcile_plan.h"

#include <gtest/gtest.h>

using namespace avf;

namespace {
using Action = ReconcileEntry::Action;

ReconcileClipId cid(std::string id, std::string uri, bool reversed = false) {
    return ReconcileClipId{std::move(id), std::move(uri), reversed};
}

// Find the entry for a given desired index (entries follow desired order, but
// assert by index so a future reordering of the output can't mask a bug).
const ReconcileEntry& entry_at(const ReconcilePlan& p, std::size_t desired_index) {
    for (const auto& e : p.entries) {
        if (e.desired_index == desired_index) return e;
    }
    ADD_FAILURE() << "no entry for desired index " << desired_index;
    static ReconcileEntry dummy;
    return dummy;
}
}  // namespace

TEST(ReconcilePlan, EmptyToEmpty) {
    auto p = compute_reconcile_plan({}, {});
    EXPECT_TRUE(p.entries.empty());
    EXPECT_TRUE(p.closed.empty());
}

TEST(ReconcilePlan, AllNewAreOpen) {
    auto p = compute_reconcile_plan(
        {}, {cid("a", "u1"), cid("b", "u2")});
    ASSERT_EQ(p.entries.size(), 2u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Open);
    EXPECT_EQ(entry_at(p, 1).action, Action::Open);
    EXPECT_TRUE(p.closed.empty());
}

TEST(ReconcilePlan, AllRemovedAreClosed) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")}, {});
    EXPECT_TRUE(p.entries.empty());
    ASSERT_EQ(p.closed.size(), 2u);
    EXPECT_EQ(p.closed[0], 0u);
    EXPECT_EQ(p.closed[1], 1u);
}

TEST(ReconcilePlan, SameIdSameSourceIsReused) {
    // The trim tracer-bullet guarantee: identity is id+uri+reversed only, so a
    // clip present in both with the same source is reused regardless of any
    // trim/move/speed change (those aren't part of identity).
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u1")});
    ASSERT_EQ(p.entries.size(), 1u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Reuse);
    EXPECT_EQ(entry_at(p, 0).current_index, 0u);
    EXPECT_TRUE(p.closed.empty());
}

TEST(ReconcilePlan, ReuseMapsToCorrectCurrentIndexWhenReordered) {
    // current: [a, b]; desired: [b, a]. Both reused, mapped to the right source.
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")},
        {cid("b", "u2"), cid("a", "u1")});
    ASSERT_EQ(p.entries.size(), 2u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Reuse);
    EXPECT_EQ(entry_at(p, 0).current_index, 1u);  // desired[0]=b -> current[1]
    EXPECT_EQ(entry_at(p, 1).action, Action::Reuse);
    EXPECT_EQ(entry_at(p, 1).current_index, 0u);  // desired[1]=a -> current[0]
    EXPECT_TRUE(p.closed.empty());
}

TEST(ReconcilePlan, ChangedSourceUriIsReplace) {
    // Same id, different source: close the old source, open the new one.
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u2")});
    ASSERT_EQ(p.entries.size(), 1u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Open);
    ASSERT_EQ(p.closed.size(), 1u);
    EXPECT_EQ(p.closed[0], 0u);
}

TEST(ReconcilePlan, ReverseToggleIsReplace) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1", /*reversed=*/false)},
        {cid("a", "u1", /*reversed=*/true)});
    ASSERT_EQ(p.entries.size(), 1u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Open);
    ASSERT_EQ(p.closed.size(), 1u);
    EXPECT_EQ(p.closed[0], 0u);
}

TEST(ReconcilePlan, SplitReusesLeftOpensRight) {
    // Split: current [a]; desired [a (left half), b (right half, same source,
    // new id)]. a is reused (only its source_out narrowed), b opens one new
    // decoder, nothing is closed.
    auto p = compute_reconcile_plan(
        {cid("a", "u1")},
        {cid("a", "u1"), cid("b", "u1")});
    ASSERT_EQ(p.entries.size(), 2u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Reuse);
    EXPECT_EQ(entry_at(p, 0).current_index, 0u);
    EXPECT_EQ(entry_at(p, 1).action, Action::Open);
    EXPECT_TRUE(p.closed.empty());
}

TEST(ReconcilePlan, DeleteMiddleClosesOnlyThatSource) {
    // current [a, b, c]; desired [a, c]: b removed, a and c reused.
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2"), cid("c", "u3")},
        {cid("a", "u1"), cid("c", "u3")});
    ASSERT_EQ(p.entries.size(), 2u);
    EXPECT_EQ(entry_at(p, 0).action, Action::Reuse);
    EXPECT_EQ(entry_at(p, 0).current_index, 0u);
    EXPECT_EQ(entry_at(p, 1).action, Action::Reuse);
    EXPECT_EQ(entry_at(p, 1).current_index, 2u);
    ASSERT_EQ(p.closed.size(), 1u);
    EXPECT_EQ(p.closed[0], 1u);  // b
}

// --- reconcile_plan_is_pure_reparam (the in-place decoder-reuse gate) -------

TEST(ReconcilePlanPureReparam, TrimOnlyIsPure) {
    // Same id+source in both: a trim/move/speed change is a pure reparam.
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u1")});
    EXPECT_TRUE(reconcile_plan_is_pure_reparam(p, /*current_size=*/1));
}

TEST(ReconcilePlanPureReparam, ReorderIsStillPure) {
    // A move that reorders clips keeps every source alive → still in-place.
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")},
        {cid("b", "u2"), cid("a", "u1")});
    EXPECT_TRUE(reconcile_plan_is_pure_reparam(p, 2));
}

TEST(ReconcilePlanPureReparam, AddIsNotPure) {
    // A split / insert opens a new decoder → not a pure reparam.
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u1"), cid("b", "u1")});
    EXPECT_FALSE(reconcile_plan_is_pure_reparam(p, 1));
}

TEST(ReconcilePlanPureReparam, DeleteIsNotPure) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")}, {cid("a", "u1")});
    EXPECT_FALSE(reconcile_plan_is_pure_reparam(p, 2));
}

TEST(ReconcilePlanPureReparam, SourceReplaceIsNotPure) {
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u2")});
    EXPECT_FALSE(reconcile_plan_is_pure_reparam(p, 1));
}

TEST(ReconcilePlanPureReparam, EmptyToEmptyIsPure) {
    auto p = compute_reconcile_plan({}, {});
    EXPECT_TRUE(reconcile_plan_is_pure_reparam(p, 0));
}

// --- reconcile_plan_keeps_all_current (the additive in-place gate) ----------
// Wider than pure-reparam: NEW clips may be opened (duplicate / split append)
// as long as every CURRENT source survives — the on-screen clip's decoder is
// kept, so the new clip is the only one to open (lazily, when first played).

TEST(ReconcilePlanKeepsAllCurrent, TrimOnlyKeepsAll) {
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u1")});
    EXPECT_TRUE(reconcile_plan_keeps_all_current(p, /*current_size=*/1));
}

TEST(ReconcilePlanKeepsAllCurrent, ReorderKeepsAll) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")},
        {cid("b", "u2"), cid("a", "u1")});
    EXPECT_TRUE(reconcile_plan_keeps_all_current(p, 2));
}

TEST(ReconcilePlanKeepsAllCurrent, AppendDuplicateKeepsAll) {
    // Duplicate appends a fresh clip; the existing clip (its open decoder) stays.
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u1"), cid("b", "u1")});
    EXPECT_TRUE(reconcile_plan_keeps_all_current(p, 1));
}

TEST(ReconcilePlanKeepsAllCurrent, SplitKeepsAll) {
    // Split reuses the left half (same id) and opens the right half.
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u1"), cid("b", "u1")});
    EXPECT_TRUE(reconcile_plan_keeps_all_current(p, 1));
}

TEST(ReconcilePlanKeepsAllCurrent, DeleteDoesNotKeepAll) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")}, {cid("a", "u1")});
    EXPECT_FALSE(reconcile_plan_keeps_all_current(p, 2));
}

TEST(ReconcilePlanKeepsAllCurrent, SourceReplaceDoesNotKeepAll) {
    // The old source is closed → not additive (must rebuild).
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u2")});
    EXPECT_FALSE(reconcile_plan_keeps_all_current(p, 1));
}

TEST(ReconcilePlanKeepsAllCurrent, EmptyToEmptyKeepsAll) {
    auto p = compute_reconcile_plan({}, {});
    EXPECT_TRUE(reconcile_plan_keeps_all_current(p, 0));
}

// --- reconcile_plan_is_reparam_or_delete (the delete in-place gate) ---------
// Every DESIRED clip is reused (no Open) — closes ARE allowed. Covers delete
// (drop a clip, keep the rest) and plain trim/reorder. An Open (add / split /
// source-replace) is out: keeps_all_current handles the additive case, and an
// edit that BOTH closes and opens (delete+add, or a source-replace) degrades to
// the warm rebuild. Deleting the on-screen clip is rejected later by
// VideoTrack::reconcile (active clip vanished) → fallback.

TEST(ReconcilePlanReparamOrDelete, TrimOnlyOk) {
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u1")});
    EXPECT_TRUE(reconcile_plan_is_reparam_or_delete(p));
}

TEST(ReconcilePlanReparamOrDelete, DeleteMiddleOk) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2"), cid("c", "u3")},
        {cid("a", "u1"), cid("c", "u3")});
    EXPECT_TRUE(reconcile_plan_is_reparam_or_delete(p));
}

TEST(ReconcilePlanReparamOrDelete, DeleteAllOk) {
    auto p = compute_reconcile_plan({cid("a", "u1"), cid("b", "u2")}, {});
    EXPECT_TRUE(reconcile_plan_is_reparam_or_delete(p));
}

TEST(ReconcilePlanReparamOrDelete, AddIsNotDelete) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u1"), cid("b", "u1")});
    EXPECT_FALSE(reconcile_plan_is_reparam_or_delete(p));  // has an Open
}

TEST(ReconcilePlanReparamOrDelete, SourceReplaceIsNotDelete) {
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u2")});
    EXPECT_FALSE(reconcile_plan_is_reparam_or_delete(p));  // close + open
}

TEST(ReconcilePlanReparamOrDelete, EmptyToEmptyOk) {
    auto p = compute_reconcile_plan({}, {});
    EXPECT_TRUE(reconcile_plan_is_reparam_or_delete(p));
}

// --- reconcile_lane_reconciles_in_place (the whole-lane gate, ADR-0041) ------
// The named union used by both the editor and Compositor reconcile gates:
// additive OR reparam/delete is in-place; a lane that both opens and closes is
// out. Kept identical to `keeps_all_current || is_reparam_or_delete` so the two
// call sites can never drift.

TEST(ReconcileLaneInPlace, AdditiveSplitIsInPlace) {
    // Split appends a new clip; every current source is kept.
    auto p = compute_reconcile_plan(
        {cid("a", "u1")}, {cid("a", "u1"), cid("b", "u1")});
    EXPECT_TRUE(reconcile_lane_reconciles_in_place(p, 1));
}

TEST(ReconcileLaneInPlace, TrimReparamIsInPlace) {
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u1")});
    EXPECT_TRUE(reconcile_lane_reconciles_in_place(p, 1));
}

TEST(ReconcileLaneInPlace, DeleteIsInPlace) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")}, {cid("a", "u1")});
    EXPECT_TRUE(reconcile_lane_reconciles_in_place(p, 2));
}

TEST(ReconcileLaneInPlace, SourceReplaceForcesRebuild) {
    // Closes u1 AND opens u2 on the same id → neither gate holds.
    auto p = compute_reconcile_plan({cid("a", "u1")}, {cid("a", "u2")});
    EXPECT_FALSE(reconcile_lane_reconciles_in_place(p, 1));
}

TEST(ReconcileLaneInPlace, DeletePlusAddForcesRebuild) {
    // Drop b (close), add c (open) in one commit → both directions → rebuild.
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")}, {cid("a", "u1"), cid("c", "u3")});
    EXPECT_FALSE(reconcile_lane_reconciles_in_place(p, 2));
}

TEST(ReconcileLaneInPlace, MatchesUnionOfTheTwoGates) {
    auto p = compute_reconcile_plan(
        {cid("a", "u1"), cid("b", "u2")}, {cid("a", "u1"), cid("c", "u3")});
    EXPECT_EQ(reconcile_lane_reconciles_in_place(p, 2),
              reconcile_plan_keeps_all_current(p, 2) ||
                  reconcile_plan_is_reparam_or_delete(p));
}
