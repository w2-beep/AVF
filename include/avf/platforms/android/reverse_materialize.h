// Reverse materialization (倒放, ADR-0031) — produce a reversed rendition of a
// WHOLE source, offline. Reads the source from its tail, re-encodes the frames
// (and audio) in reverse into a normal mp4 so a reversed clip can later play
// that file FORWARD like any other clip.
//
// Single-source and synchronous: it drives an EncodeSink (the shared write-out端
// — master GL context, video + audio encoder, muxer, finalize) with a
// VideoTrackSource (random-access, sampled backward via get_frame_at) for the
// reversed frames and an AudioTrackSource (decoded forward then sample-reversed)
// for the reversed audio — the same EncodeSink ExportSession uses, but with no
// timeline Compositor/Mixer. The caller (Editor::materialize_reversals) runs
// this on a worker thread and aggregates progress across pending files.
//
// Android-only (uses MediaCodec encoders + EGL). The host build is not provided.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <functional>
#include <string>

#include "avf/core/result.h"

namespace avf {
namespace android {

// Reverse `source_uri` into `output_path` (an .mp4). `progress` is invoked with
// this file's completion in [0,1]; `cancel` is polled between frames and aborts
// early. Writes to a temp file and renames onto `output_path` only on success,
// so a cancelled/failed run leaves NO file at `output_path` (never a truncated
// one). Overwrites output_path if it already exists.
Result<void> materialize_reversed_rendition(
    const std::string& source_uri, const std::string& output_path,
    const std::function<void(double)>& progress, const std::atomic<bool>& cancel);

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
