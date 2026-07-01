// Timeline Reconcile diff — the pure brain behind a hot, in-place editor update
// (ADR-0002, demo). When the host commits an edit it hands the engine the WHOLE
// desired clip set; instead of tearing the Editor down and rebuilding it (the
// cold Rebuild), the engine diffs the desired set against the running one and
// keeps every unchanged clip's open source. That diff is a pure function of the
// clips' Clip Identity, so it lives here — host-testable, away from the Android
// pump machinery that consumes it.
//
// Clip Identity (CONTEXT "Clip Identity"): a clip's source (decoder + track
// source) is REUSED iff its host-assigned `id` is unchanged AND its `source_uri`
// is unchanged AND its Reverse rendition resolution is unchanged. Every other
// field (trim, timeline_start, Speed, gain, opacity, effects, Layout, Keyframes)
// is a cheap re-parameterisation of the kept source and is NOT part of identity,
// so trimming or moving a clip reuses its decoder. A changed source_uri or
// Reverse flag is a REPLACE (close the old source, open a new one).
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace avf {

// The identity of one placed clip, as far as reuse is concerned. Only the three
// fields that gate decoder reuse — everything else is re-parameterisation.
struct ReconcileClipId {
    std::string id;          // host-assigned stable Clip Identity
    std::string source_uri;  // reuse requires an unchanged source
    bool        reversed = false;  // reuse requires an unchanged Reverse resolution
};

// What to do with one desired clip during a reconcile.
struct ReconcileEntry {
    enum class Action {
        Reuse,  // keep current[current_index]'s source, re-parameterise it
        Open,   // no matching current source — open a new one
    };
    Action action          = Action::Open;
    std::size_t desired_index = 0;  // index into the desired[] passed in
    std::size_t current_index = 0;  // index into current[]; valid iff action==Reuse
};

// The reconcile plan: one entry per desired clip (in desired order) plus the
// current clips that are gone (their sources must be closed). A clip whose id is
// in both lists but whose source_uri / reversed changed appears as an Open entry
// AND a closed index (a replace).
struct ReconcilePlan {
    std::vector<ReconcileEntry> entries;  // size == desired.size()
    std::vector<std::size_t>    closed;   // indices into current[]
};

// Diff `current` against `desired` by Clip Identity. Pure; order of `entries`
// follows `desired`. Assumes ids within each list are unique (the host mints
// unique clip ids); a duplicate id matches the first occurrence.
[[nodiscard]] ReconcilePlan compute_reconcile_plan(
    const std::vector<ReconcileClipId>& current,
    const std::vector<ReconcileClipId>& desired);

// True iff `plan` reuses every current source and opens nothing — i.e. the
// desired set is a PURE re-parameterisation of the current one: only trim,
// timeline_start, Speed, gain, opacity, effects, Layout or Keyframes changed,
// with no clip added, removed, or source-replaced (a reorder is still pure —
// every source survives). This is the gate for the in-place "decoder reuse"
// reconcile (ADR-0002 Option B): when it holds the engine can re-parameterise
// the live sources in place instead of rebuilding the Compositor/Mixer.
[[nodiscard]] bool reconcile_plan_is_pure_reparam(
    const ReconcilePlan& plan, std::size_t current_size) noexcept;

// True iff `plan` keeps EVERY current source (none removed or source-replaced),
// while ALLOWING new clips to be opened. Wider than reconcile_plan_is_pure_reparam:
// a duplicate or split appends a fresh clip but every existing clip — notably the
// one currently on screen — keeps its open decoder, so the only decoder to come up
// is the new clip's, lazily, when it is first played. This is the gate for the
// ADDITIVE in-place reconcile (ADR-0002 Option B): when it holds the engine can
// re-parameterise the live sources in place and open just the added one, instead
// of warm-rebuilding the whole Compositor/Mixer (which would reopen the on-screen
// clip's decoder and flash). A removal or source-replace still degrades to the
// warm rebuild.
[[nodiscard]] bool reconcile_plan_keeps_all_current(
    const ReconcilePlan& plan, std::size_t current_size) noexcept;

// True iff `plan` opens NOTHING (every desired clip is a Reuse) — closes ARE
// allowed. The gate for the DELETE in-place reconcile: a clip is dropped (its
// source closed) and the rest keep their decoders, or it is a plain trim/reorder
// (no close either). Complements reconcile_plan_keeps_all_current (the additive
// gate): an edit that BOTH closes and opens — a source-replace, or a delete and
// an add in one commit — satisfies neither and degrades to the warm rebuild.
// Deleting the on-screen clip is caught downstream by VideoTrack::reconcile
// (active clip vanished) which fails the in-place apply → fallback.
[[nodiscard]] bool reconcile_plan_is_reparam_or_delete(
    const ReconcilePlan& plan) noexcept;

// The whole-lane in-place gate (ADR-0041): a KEPT track (present in both the
// current and desired sets) reconciles in place iff its plan is EITHER purely
// additive (keeps every current source, may open new ones) OR reparam/delete
// (opens nothing, may close). A lane that BOTH opens and closes a source —
// source-replace, or a delete + add in one commit — satisfies neither and forces
// the warm Rebuild. ADDED / REMOVED lanes are absorbed by the pump machinery and
// need not call this (an added lane is trivially additive, a removed one all
// closes). Named once here so the video (editor / Compositor) and audio (Mixer)
// reconcile gates can't drift apart.
[[nodiscard]] bool reconcile_lane_reconciles_in_place(
    const ReconcilePlan& plan, std::size_t current_size) noexcept;

}  // namespace avf
