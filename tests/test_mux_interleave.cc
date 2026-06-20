#include "avf/core/mux_interleave.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace avf;

TEST(MuxLeadWindow, InactiveOtherAlwaysAllowed) {
    // Other stream disabled / at EOS: nothing to interleave with.
    EXPECT_TRUE(mux_within_lead_window(/*pkt*/ 9'000'000, /*other_last*/ 0,
                                       /*other_active*/ false, /*lead*/ 1'000'000));
}

TEST(MuxLeadWindow, NothingWrittenYetAllowed) {
    EXPECT_TRUE(mux_within_lead_window(9'000'000, INT64_MIN, true, 1'000'000));
}

TEST(MuxLeadWindow, WithinWindowAllowed) {
    // other wrote up to 5s; lead 1s; a packet at 5.8s is within window.
    EXPECT_TRUE(mux_within_lead_window(5'800'000, 5'000'000, true, 1'000'000));
}

TEST(MuxLeadWindow, AtWindowEdgeAllowed) {
    // exactly other_last + lead is allowed (<=).
    EXPECT_TRUE(mux_within_lead_window(6'000'000, 5'000'000, true, 1'000'000));
}

TEST(MuxLeadWindow, BeyondWindowBlocked) {
    EXPECT_FALSE(mux_within_lead_window(6'000'001, 5'000'000, true, 1'000'000));
}

TEST(MuxLeadWindow, BehindOtherAllowed) {
    // A packet behind the other stream is trivially within window.
    EXPECT_TRUE(mux_within_lead_window(1'000'000, 5'000'000, true, 1'000'000));
}
