// PCM sample-format conversion — the pure logic behind raw/uncompressed audio
// support (see android_audio_decoder raw passthrough).
//
// Containers like .mov/.wav carry already-decoded PCM in a variety of sample
// layouts (bit depth, endianness, signedness, float). The AVF audio path has a
// single Canonical audio format — S16LE interleaved (see CONTEXT.md) — that the
// resampler and encoder expect. This module is the one place that knows how to
// turn any supported source layout into that canonical format, kept free of any
// platform/codec types so it is unit-testable on the host (the
// ClipTimeMap/PlacedClipMap pattern: hard logic as a pure value type, platform
// layer stays a thin adapter).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace avf {

// Source sample layout of a raw PCM stream. The set we know how to convert from.
enum class PcmFormat { S16LE, S16BE, S24LE, S24BE, S32LE, S32BE, F32LE, U8 };

// Parse a caps "format" string (e.g. "S24LE"). Unknown/empty -> `fallback`.
[[nodiscard]] PcmFormat pcm_format_from_string(const std::string& s,
                                               PcmFormat fallback) noexcept;

// Bytes occupied by one sample (single channel) in the given format.
[[nodiscard]] int pcm_bytes_per_sample(PcmFormat f) noexcept;

// Convert `n` bytes of interleaved PCM in `fmt` to S16LE interleaved samples,
// written into `out` (resized to the exact sample count). Semantics:
//   - 24/32-bit integer: truncated to the top 16 bits,
//   - F32LE: clamped to [-1, 1] then scaled to full-range S16,
//   - U8 (unsigned): recentered to signed and shifted to S16.
// Channel-agnostic: samples are converted one at a time, so any interleave is
// preserved. Trailing bytes that don't form a whole sample are ignored.
void pcm_to_s16le(PcmFormat fmt, const uint8_t* src, size_t n,
                  std::vector<int16_t>& out);

}  // namespace avf
