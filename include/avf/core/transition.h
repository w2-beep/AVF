// TransitionKind — the authoring vocabulary for a boundary Transition
// (ADR-0029), shared by the public Editor API and the host-testable render-plan
// synthesis core so the enum is spelled ONCE.
//
// A Transition straddles the boundary between two adjacent clips on one track.
// The kind selects how the executor blends the outgoing + incoming pictures
// from the same scalar progress p in [0,1]; every kind is derived from that one
// progress so the core stays kind-agnostic (synthesis and validation treat the
// kind opaquely — only the Android executor switches on it). Adding a kind is
// therefore one new branch in the executor's transition blit, no core change.
//
// IMPORTANT: the integer values are part of the JNI/demo contract (the Kotlin
// picker passes the ordinal straight through to add_transition). Append new
// kinds at the end; do not renumber.
#pragma once

namespace avf {

enum class TransitionKind {
    kNone = 0,             // no transition active (sentinel used by synthesis)
    kDissolve         = 1, // cross-dissolve: out*(1-p) + in*p
    kFadeThroughBlack = 2, // out fades to black over [0,0.5], in from black over [0.5,1]
    kWipeRight        = 3, // hard wipe, reveal sweeps left → right
    kWipeLeft         = 4, // hard wipe, reveal sweeps right → left
    kWipeDown         = 5, // hard wipe, reveal sweeps top → bottom
    kWipeUp           = 6, // hard wipe, reveal sweeps bottom → top
};

}  // namespace avf
