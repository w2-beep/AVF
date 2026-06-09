#include <gtest/gtest.h>

#include "avf/core/caps.h"

namespace {

avf::Structure make_raw_video(int64_t width, int64_t height) {
    avf::Structure s("video/x-raw");
    s.set("width",  width);
    s.set("height", height);
    s.set("format", std::string("I420"));
    return s;
}

}  // namespace

TEST(CapsIntersect, AnyIntersectFixedReturnsFixed) {
    auto any   = avf::Caps::create_any();
    auto fixed = avf::Caps::from_structure(make_raw_video(1920, 1080));
    auto inter = avf::Caps::intersect(*any, *fixed);
    ASSERT_TRUE(inter);
    EXPECT_FALSE(inter->is_empty());
    EXPECT_EQ(inter->structure_count(), 1u);
    EXPECT_TRUE(inter->is_fixed());
}

TEST(CapsIntersect, DifferentNameMeansEmpty) {
    auto a = avf::Caps::from_structure(make_raw_video(1280, 720));
    auto b = avf::Caps::from_structure(avf::Structure("audio/x-raw"));
    auto inter = avf::Caps::intersect(*a, *b);
    EXPECT_TRUE(inter->is_empty());
}

TEST(CapsIntersect, IntRangeIntersectsToValueWhenSingleton) {
    avf::Structure left("video/x-raw");
    left.set("width", avf::IntRange{640, 1920});

    avf::Structure right("video/x-raw");
    right.set("width", static_cast<int64_t>(1280));

    auto a = avf::Caps::from_structure(std::move(left));
    auto b = avf::Caps::from_structure(std::move(right));

    auto inter = avf::Caps::intersect(*a, *b);
    ASSERT_FALSE(inter->is_empty());
    const auto& s = inter->structure_at(0);
    ASSERT_TRUE(s.find("width"));
    ASSERT_TRUE(s.find("width")->is<int64_t>());
    EXPECT_EQ(s.find("width")->as<int64_t>(), 1280);
}

TEST(CapsIntersect, RangeRangeIntersectsAndKeepsRange) {
    avf::Structure left("video/x-raw");
    left.set("framerate", avf::IntRange{15, 60});

    avf::Structure right("video/x-raw");
    right.set("framerate", avf::IntRange{30, 120});

    auto a = avf::Caps::from_structure(std::move(left));
    auto b = avf::Caps::from_structure(std::move(right));

    auto inter = avf::Caps::intersect(*a, *b);
    ASSERT_FALSE(inter->is_empty());
    const auto& s = inter->structure_at(0);
    const auto* v = s.find("framerate");
    ASSERT_TRUE(v);
    ASSERT_TRUE(v->is<avf::IntRange>());
    EXPECT_EQ(v->as<avf::IntRange>().lo, 30);
    EXPECT_EQ(v->as<avf::IntRange>().hi, 60);
}

TEST(CapsFixate, ReducesRangeAndListToCanonical) {
    avf::Structure s("video/x-raw");
    s.set("width",  avf::IntRange{640, 1920});
    s.set("format", avf::ValueList{avf::Value(std::string("NV12")),
                                   avf::Value(std::string("I420"))});
    auto caps  = avf::Caps::from_structure(std::move(s));
    auto fixed = caps->fixate();
    ASSERT_TRUE(fixed->is_fixed());
    const auto& fs = fixed->structure_at(0);
    EXPECT_EQ(fs.find("width")->as<int64_t>(), 640);
    EXPECT_EQ(fs.find("format")->as<std::string>(), "NV12");
}

TEST(CapsIntersect, ListWithFixedNarrowsList) {
    avf::Structure left("video/x-raw");
    left.set("format", avf::ValueList{avf::Value(std::string("NV12")),
                                      avf::Value(std::string("I420")),
                                      avf::Value(std::string("RGBA"))});

    avf::Structure right("video/x-raw");
    right.set("format", std::string("I420"));

    auto a = avf::Caps::from_structure(std::move(left));
    auto b = avf::Caps::from_structure(std::move(right));
    auto inter = avf::Caps::intersect(*a, *b);
    ASSERT_FALSE(inter->is_empty());
    const auto& s = inter->structure_at(0);
    EXPECT_EQ(s.find("format")->as<std::string>(), "I420");
}
