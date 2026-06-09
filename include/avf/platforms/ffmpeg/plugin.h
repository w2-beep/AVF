// plugin.h — registration entry point for FFmpeg-backed elements.
//
// Registered factory names:
//   "ffmpeg.demux"   -> FfmpegDemux  (universal demuxer; mp4, flv, mkv, ts, …)
//
// The header is always visible, but the call site is a no-op if AVF was not
// built against FFmpeg (AVF_HAS_FFMPEG undefined).
#pragma once

#include "avf/core/result.h"

namespace avf {
namespace ffmpeg {

// Registers all FFmpeg element factories into the global Registry.
// Idempotent: calling more than once is a no-op.
Result<void> register_all_factories();

}  // namespace ffmpeg
}  // namespace avf
