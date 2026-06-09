#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "avf/core/element.h"
#include "avf/core/message.h"
#include "avf/core/pipeline.h"
#include "avf/system/bus.h"

namespace {

class CountingElement : public avf::Element {
 public:
    explicit CountingElement(std::string name) : Element(std::move(name)) {}

    int   transitions_up()   const { return transitions_up_.load(); }
    int   transitions_down() const { return transitions_down_.load(); }

 protected:
    avf::StateChangeReturn change_state_null_to_ready()      override { ++transitions_up_; return avf::StateChangeReturn::Success; }
    avf::StateChangeReturn change_state_ready_to_paused()    override { ++transitions_up_; return avf::StateChangeReturn::Success; }
    avf::StateChangeReturn change_state_paused_to_playing()  override { ++transitions_up_; return avf::StateChangeReturn::Success; }
    avf::StateChangeReturn change_state_playing_to_paused()  override { ++transitions_down_; return avf::StateChangeReturn::Success; }
    avf::StateChangeReturn change_state_paused_to_ready()    override { ++transitions_down_; return avf::StateChangeReturn::Success; }
    avf::StateChangeReturn change_state_ready_to_null()      override { ++transitions_down_; return avf::StateChangeReturn::Success; }

 private:
    std::atomic<int> transitions_up_{0};
    std::atomic<int> transitions_down_{0};
};

}  // namespace

TEST(Pipeline, EmptyPipelineWalksFullStateLadder) {
    avf::Pipeline pipeline("pipeline");

    EXPECT_EQ(pipeline.current_state(), avf::State::Null);

    EXPECT_EQ(pipeline.change_state(avf::State::Playing), avf::StateChangeReturn::Success);
    EXPECT_EQ(pipeline.current_state(), avf::State::Playing);

    EXPECT_EQ(pipeline.change_state(avf::State::Null), avf::StateChangeReturn::Success);
    EXPECT_EQ(pipeline.current_state(), avf::State::Null);
}

TEST(Pipeline, EachChildReceivesAllThreeUpTransitions) {
    avf::Pipeline pipeline("pipeline");
    auto a = std::make_shared<CountingElement>("a");
    auto b = std::make_shared<CountingElement>("b");
    ASSERT_TRUE(pipeline.add(a).has_value());
    ASSERT_TRUE(pipeline.add(b).has_value());

    EXPECT_EQ(pipeline.change_state(avf::State::Playing), avf::StateChangeReturn::Success);

    EXPECT_EQ(a->transitions_up(), 3);
    EXPECT_EQ(b->transitions_up(), 3);
    EXPECT_EQ(a->current_state(),   avf::State::Playing);
    EXPECT_EQ(b->current_state(),   avf::State::Playing);

    EXPECT_EQ(pipeline.change_state(avf::State::Null), avf::StateChangeReturn::Success);
    EXPECT_EQ(a->transitions_down(), 3);
    EXPECT_EQ(b->transitions_down(), 3);
}

TEST(Pipeline, BasetimeCapturedOnPausedToPlaying) {
    avf::Pipeline pipeline("pipeline");
    ASSERT_EQ(pipeline.change_state(avf::State::Paused), avf::StateChangeReturn::Success);
    EXPECT_FALSE(pipeline.base_time().is_valid());

    ASSERT_EQ(pipeline.change_state(avf::State::Playing), avf::StateChangeReturn::Success);
    EXPECT_TRUE(pipeline.base_time().is_valid());

    ASSERT_EQ(pipeline.change_state(avf::State::Paused), avf::StateChangeReturn::Success);
    EXPECT_FALSE(pipeline.base_time().is_valid());
}

TEST(Pipeline, BusSeesStateChangeMessages) {
    avf::Pipeline pipeline("pipeline");
    auto a = std::make_shared<CountingElement>("a");
    ASSERT_TRUE(pipeline.add(a).has_value());

    ASSERT_EQ(pipeline.change_state(avf::State::Paused), avf::StateChangeReturn::Success);

    int state_changed_messages = 0;
    while (auto msg = pipeline.bus_object()->try_pop()) {
        if (msg->type() == avf::MessageType::StateChanged) ++state_changed_messages;
    }
    // Pipeline (Null->Ready, Ready->Paused) + child a (same two) = 4
    EXPECT_EQ(state_changed_messages, 4);
}
