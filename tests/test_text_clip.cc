// Text Clip data model (ADR-0036, issue 0034): a Text Clip is an ordinary
// ClipDescriptor marked by non-empty TextSpec content, occupying a stored
// still-clip duration. These guard the public predicates and v1 TextSpec
// defaults — the host-checkable half of the API slice (JNI + GL Text Pass land
// on device).
#include "avf/api/editor.h"

#include <gtest/gtest.h>

TEST(TextClipDescriptor, DefaultIsNeitherTextNorStill) {
    avf::ClipDescriptor c;
    EXPECT_FALSE(c.is_text_clip());
    EXPECT_FALSE(c.is_still());
}

TEST(TextClipDescriptor, NonEmptyTextContentMarksTextClip) {
    avf::ClipDescriptor c;
    c.text.content = "字幕";
    EXPECT_TRUE(c.is_text_clip());
}

TEST(TextClipDescriptor, TextSpecV1Defaults) {
    avf::TextSpec s;
    EXPECT_TRUE(s.content.empty());
    EXPECT_TRUE(s.font_id.empty());
    EXPECT_GT(s.size, 0.0f);                 // resolution-relative caption size
    EXPECT_EQ(s.fill_rgba, 0xFFFFFFFFu);     // opaque white
}

TEST(TextClipDescriptor, StoredDurationMakesItAStillTextClip) {
    avf::ClipDescriptor c;
    c.text.content   = "hello";
    c.still_duration = avf::ClockTime(2'000'000'000);  // 2 s
    EXPECT_TRUE(c.is_text_clip());
    EXPECT_TRUE(c.is_still());
}
