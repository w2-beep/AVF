#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "avf/core/pcm_convert.h"

using avf::PcmFormat;
using avf::pcm_bytes_per_sample;
using avf::pcm_format_from_string;
using avf::pcm_to_s16le;

TEST(PcmConvert, FormatFromString) {
    EXPECT_EQ(pcm_format_from_string("S24LE", PcmFormat::S16LE), PcmFormat::S24LE);
    EXPECT_EQ(pcm_format_from_string("F32LE", PcmFormat::S16LE), PcmFormat::F32LE);
    EXPECT_EQ(pcm_format_from_string("U8", PcmFormat::S16LE), PcmFormat::U8);
    // Unknown / empty -> fallback.
    EXPECT_EQ(pcm_format_from_string("WAT", PcmFormat::S16LE), PcmFormat::S16LE);
    EXPECT_EQ(pcm_format_from_string("", PcmFormat::S24LE), PcmFormat::S24LE);
}

TEST(PcmConvert, BytesPerSample) {
    EXPECT_EQ(pcm_bytes_per_sample(PcmFormat::U8), 1);
    EXPECT_EQ(pcm_bytes_per_sample(PcmFormat::S16LE), 2);
    EXPECT_EQ(pcm_bytes_per_sample(PcmFormat::S24BE), 3);
    EXPECT_EQ(pcm_bytes_per_sample(PcmFormat::S32LE), 4);
    EXPECT_EQ(pcm_bytes_per_sample(PcmFormat::F32LE), 4);
}

TEST(PcmConvert, S16LEPassthrough) {
    // 0x1234 LE = bytes 34 12 ; 0xCDEF LE = EF CD (negative).
    const uint8_t in[] = {0x34, 0x12, 0xEF, 0xCD};
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S16LE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0], static_cast<int16_t>(0x1234));
    EXPECT_EQ(out[1], static_cast<int16_t>(0xCDEF));
}

TEST(PcmConvert, S16BEByteSwap) {
    // BE bytes 12 34 -> 0x1234.
    const uint8_t in[] = {0x12, 0x34, 0xCD, 0xEF};
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S16BE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0], static_cast<int16_t>(0x1234));
    EXPECT_EQ(out[1], static_cast<int16_t>(0xCDEF));
}

TEST(PcmConvert, S24LEKeepsTop16) {
    // 24-bit LE sample 0x7FABCD (bytes CD AB 7F) -> top16 = 0x7FAB.
    const uint8_t in[] = {0xCD, 0xAB, 0x7F};
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S24LE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], static_cast<int16_t>(0x7FAB));
}

TEST(PcmConvert, S24BEKeepsTop16) {
    // 24-bit BE bytes 80 00 00 -> top16 = 0x8000 (most negative).
    const uint8_t in[] = {0x80, 0x00, 0x00};
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S24BE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], static_cast<int16_t>(0x8000));
}

TEST(PcmConvert, S32LEKeepsTop16) {
    // 32-bit LE 0x12345678 (bytes 78 56 34 12) -> top16 = 0x1234.
    const uint8_t in[] = {0x78, 0x56, 0x34, 0x12};
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S32LE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], static_cast<int16_t>(0x1234));
}

TEST(PcmConvert, F32LEClampAndScale) {
    float vals[] = {0.0f, 1.0f, -1.0f, 2.0f, -2.0f};   // last two clamp
    uint8_t in[sizeof(vals)];
    std::memcpy(in, vals, sizeof(vals));
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::F32LE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 5u);
    EXPECT_EQ(out[0], 0);
    EXPECT_EQ(out[1], 32767);
    EXPECT_EQ(out[2], -32767);
    EXPECT_EQ(out[3], 32767);     // clamped from 2.0
    EXPECT_EQ(out[4], -32767);    // clamped from -2.0
}

TEST(PcmConvert, U8Recenter) {
    const uint8_t in[] = {128, 255, 0};   // mid, max, min
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::U8, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0], 0);
    EXPECT_EQ(out[1], static_cast<int16_t>(127 << 8));
    EXPECT_EQ(out[2], static_cast<int16_t>(-(128 << 8)));
}

TEST(PcmConvert, TrailingPartialBytesIgnored) {
    // 5 bytes of S16LE = 2 whole samples + 1 dangling byte (dropped).
    const uint8_t in[] = {0x00, 0x01, 0x00, 0x02, 0x7F};
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S16LE, in, sizeof(in), out);
    EXPECT_EQ(out.size(), 2u);
}

TEST(PcmConvert, InterleavePreservedStereo) {
    // Two stereo frames in S24LE: [L0,R0,L1,R1], each 3 bytes. Channel layout
    // must survive unchanged (function is channel-agnostic, sample-by-sample).
    const uint8_t in[] = {
        0x00, 0x00, 0x10,   // L0 -> 0x1000
        0x00, 0x00, 0x20,   // R0 -> 0x2000
        0x00, 0x00, 0x30,   // L1 -> 0x3000
        0x00, 0x00, 0x40,   // R1 -> 0x4000
    };
    std::vector<int16_t> out;
    pcm_to_s16le(PcmFormat::S24LE, in, sizeof(in), out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[0], 0x1000);
    EXPECT_EQ(out[1], 0x2000);
    EXPECT_EQ(out[2], 0x3000);
    EXPECT_EQ(out[3], 0x4000);
}
