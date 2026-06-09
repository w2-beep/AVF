# AVF Editing

The editing module arranges source media on a timeline and renders it, either
live to the screen (preview) or to an encoded file (export). It is built on the
push-based GStreamer-style element/pad/queue framework that also powers AVF
playback.

## Language

**Timeline**:
The editable arrangement of clips across tracks, measured in timeline-time
(the output's own clock, independent of any source's timestamps).

**Track**:
An ordered layer of non-overlapping clips. Tracks stack: at a given
timeline-time several tracks may be active and are composited together.

**Clip**:
A positioned reference to a segment of a source: a source URI plus an in/out
trim (source-time) and a position on a track (timeline-time).
_Avoid_: segment (means a GStreamer playback range elsewhere in the codebase).

**Compositor**:
The element that combines one frame from each active video track into a single
output frame at a given timeline-time. The audio equivalent is the Mixer.
_Avoid_: mixer (reserve for audio), blender.

**TrackSource**:
A single clip's random-access video provider: given a source-time, it yields the
decoded frame presented at that time. Backs scrubbing and feeds the Compositor.
_Avoid_: decoder (a TrackSource owns one but is not one), reader.

**Seek**:
Jumping the timeline cursor to an absolute time. State-dependent: while paused
it lands on the exact frame and holds; while playing it lands and auto-resumes
from there, audio converging.

**Step**:
Moving the timeline cursor to an exact adjacent frame while paused — by real
decoded frames, not a fixed time offset, so it is correct on variable-frame-rate
content. `step(±n)` moves n frames in the given direction.

**Scrubbing**:
Interactively inspecting individual frames, including backwards, without
real-time playback. Not a separate mechanism or API: scrubbing is Seek and Step
while paused.

**Preview**:
Real-time, clock-paced rendering of the timeline to the screen. Drops late
frames; audio is the master clock.

**Export**:
Non-real-time rendering of the timeline to an encoded file. Deterministic,
lockstep, no real-time clock, no dropped frames.
_Avoid_: render, transcode.
