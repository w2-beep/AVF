#include "avf/core/pcm_convert.h"

#include <cmath>
#include <cstring>

namespace avf {

PcmFormat pcm_format_from_string(const std::string& s, PcmFormat fallback) noexcept {
    if (s == "S16LE") return PcmFormat::S16LE;
    if (s == "S16BE") return PcmFormat::S16BE;
    if (s == "S24LE") return PcmFormat::S24LE;
    if (s == "S24BE") return PcmFormat::S24BE;
    if (s == "S32LE") return PcmFormat::S32LE;
    if (s == "S32BE") return PcmFormat::S32BE;
    if (s == "F32LE") return PcmFormat::F32LE;
    if (s == "U8")    return PcmFormat::U8;
    return fallback;
}

int pcm_bytes_per_sample(PcmFormat f) noexcept {
    switch (f) {
        case PcmFormat::U8:                       return 1;
        case PcmFormat::S16LE: case PcmFormat::S16BE: return 2;
        case PcmFormat::S24LE: case PcmFormat::S24BE: return 3;
        case PcmFormat::S32LE: case PcmFormat::S32BE:
        case PcmFormat::F32LE:                    return 4;
    }
    return 2;
}

void pcm_to_s16le(PcmFormat fmt, const uint8_t* d, size_t n,
                  std::vector<int16_t>& out) {
    auto clampf = [](float x) -> int16_t {
        if (x < -1.0f) x = -1.0f;
        else if (x > 1.0f) x = 1.0f;
        return static_cast<int16_t>(std::lrintf(x * 32767.0f));
    };
    switch (fmt) {
        case PcmFormat::S16LE: {
            const size_t ns = n / 2;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>(d[2 * i] | (d[2 * i + 1] << 8));
            break;
        }
        case PcmFormat::S16BE: {
            const size_t ns = n / 2;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[2 * i] << 8) | d[2 * i + 1]);
            break;
        }
        case PcmFormat::S24LE: {  // keep the top 16 bits (b2,b1)
            const size_t ns = n / 3;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[3 * i + 2] << 8) | d[3 * i + 1]);
            break;
        }
        case PcmFormat::S24BE: {
            const size_t ns = n / 3;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[3 * i] << 8) | d[3 * i + 1]);
            break;
        }
        case PcmFormat::S32LE: {  // keep the top 16 bits (b3,b2)
            const size_t ns = n / 4;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[4 * i + 3] << 8) | d[4 * i + 2]);
            break;
        }
        case PcmFormat::S32BE: {
            const size_t ns = n / 4;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[4 * i] << 8) | d[4 * i + 1]);
            break;
        }
        case PcmFormat::F32LE: {
            const size_t ns = n / 4;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i) {
                float f;
                std::memcpy(&f, d + 4 * i, 4);
                out[i] = clampf(f);
            }
            break;
        }
        case PcmFormat::U8: {
            out.resize(n);
            for (size_t i = 0; i < n; ++i)
                out[i] = static_cast<int16_t>((static_cast<int>(d[i]) - 128) << 8);
            break;
        }
    }
}

}  // namespace avf
