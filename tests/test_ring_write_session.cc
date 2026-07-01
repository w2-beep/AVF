#include "avf/core/ring_write_session.h"

#include <gtest/gtest.h>

using avf::RingWriteCursor;

TEST(RingWriteCursor, FreshCursorStartsAtZeroAndCompletesInOneWrite) {
    RingWriteCursor c;
    EXPECT_EQ(c.begin(100), 0u);
    EXPECT_FALSE(c.done(100));
    c.advance(100);
    EXPECT_TRUE(c.done(100));
    c.reset();
    EXPECT_EQ(c.written(), 0u);
}

TEST(RingWriteCursor, ResumesFromUnwrittenTailAfterInterruption) {
    RingWriteCursor c;
    c.begin(100);
    c.advance(40);          // ring filled up; interrupted
    EXPECT_FALSE(c.done(100));
    EXPECT_EQ(c.written(), 40u);
    // Re-attempt the SAME block: resume at 40, never re-send the first 40 bytes.
    EXPECT_EQ(c.begin(100), 40u);
    c.advance(60);
    EXPECT_TRUE(c.done(100));
}

TEST(RingWriteCursor, ShrinkGuardResetsWhenBlockShrinks) {
    RingWriteCursor c;
    c.begin(100);
    c.advance(80);
    // Next block is smaller than the persisted offset (block changed under us):
    // the guard resets so we don't index past the new block.
    EXPECT_EQ(c.begin(50), 0u);
    EXPECT_FALSE(c.done(50));
}

TEST(RingWriteCursor, BeginAtExactTotalIsNotTreatedAsShrink) {
    RingWriteCursor c;
    c.begin(100);
    c.advance(100);
    // written == total is "done", not a shrink; begin() keeps it (done() true).
    EXPECT_EQ(c.begin(100), 100u);
    EXPECT_TRUE(c.done(100));
}

TEST(RingWriteCursor, ResetForcesWriteFromStartAfterFlush) {
    RingWriteCursor c;
    c.begin(100);
    c.advance(70);
    c.reset();  // seek/flush discarded the ring
    EXPECT_EQ(c.begin(100), 0u);
}
