#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "avf/core/buffer.h"
#include "avf/core/element.h"
#include "avf/core/event.h"
#include "avf/core/pad.h"
#include "avf/elements/queue.h"

namespace {

// A trivial downstream sink — holds a single pad and records what it sees on
// chain / event callbacks. Lets tests assert on the timeline of artefacts
// crossing the Queue from upstream to downstream.
class RecordingSink : public avf::Element {
 public:
    explicit RecordingSink(std::string name) : Element(std::move(name)) {
        sink_pad_ = add_pad("sink", avf::PadDirection::Sink);
        sink_pad_->set_chain_fn(&RecordingSink::on_chain);
        sink_pad_->set_event_fn(&RecordingSink::on_event);
    }

    [[nodiscard]] avf::Pad* sink_pad() const noexcept { return sink_pad_; }

    int buffers_seen()    const { return buffers_.load(); }
    int events_seen()     const { return events_.load(); }
    int eos_seen()        const { return eos_.load(); }
    int chains_started()  const { return chains_started_.load(); }

    void block_chain(bool b) {
        std::lock_guard<std::mutex> lk(mu_);
        block_ = b;
        cv_.notify_all();
    }

 private:
    static avf::FlowReturn on_chain(avf::Pad* pad, avf::BufferPtr buffer) {
        (void)buffer;
        auto* self = static_cast<RecordingSink*>(pad->owner());
        // Increment before potentially sleeping so the test can detect that
        // the drain task has actually entered the sink and removed the buffer
        // from the queue.
        self->chains_started_.fetch_add(1);
        std::unique_lock<std::mutex> lk(self->mu_);
        self->cv_.wait(lk, [self] { return !self->block_; });
        self->buffers_.fetch_add(1);
        return avf::FlowReturn::Ok;
    }

    static bool on_event(avf::Pad* pad, avf::EventPtr event) {
        auto* self = static_cast<RecordingSink*>(pad->owner());
        self->events_.fetch_add(1);
        if (event && event->type() == avf::EventType::Eos) self->eos_.store(1);
        return true;
    }

    avf::Pad*               sink_pad_ = nullptr;
    std::atomic<int>        buffers_{0};
    std::atomic<int>        events_{0};
    std::atomic<int>        eos_{0};
    std::atomic<int>        chains_started_{0};
    std::mutex              mu_;
    std::condition_variable cv_;
    bool                    block_ = false;
};

// Returns once `pred()` becomes true or `deadline_ms` elapses. Used to bound
// flaky waits in tests on slow CI machines.
template <class Pred>
bool wait_for(Pred pred, int deadline_ms = 2000) {
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(deadline_ms);
    while (clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

avf::BufferPtr make_buffer(size_t bytes, int64_t pts_ns = 0) {
    auto b = avf::Buffer::create_allocated(bytes);
    b->pts = avf::ClockTime(pts_ns);
    return b;
}

struct Wiring {
    std::shared_ptr<avf::Queue>      queue;
    std::shared_ptr<RecordingSink>   sink;
};

Wiring make_wired_queue() {
    Wiring w;
    w.queue = std::make_shared<avf::Queue>("q");
    w.sink  = std::make_shared<RecordingSink>("sink");
    EXPECT_TRUE(avf::Pad::link(w.queue->src_pad(), w.sink->sink_pad()).has_value());
    EXPECT_EQ(w.queue->change_state(avf::State::Playing),
              avf::StateChangeReturn::Success);
    return w;
}

}  // namespace

TEST(Queue, ForwardsBuffersAndEventsInOrder) {
    auto w = make_wired_queue();

    // 1 sticky event followed by 5 buffers.
    auto* sink_in = w.queue->sink_pad();
    sink_in->event_fn()(sink_in, avf::Event::make_caps(nullptr));
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(64, i * 1'000'000)),
                  avf::FlowReturn::Ok);
    }

    ASSERT_TRUE(wait_for([&] { return w.sink->buffers_seen() == 5; }));
    EXPECT_EQ(w.sink->events_seen(), 1);

    EXPECT_EQ(w.queue->change_state(avf::State::Null),
              avf::StateChangeReturn::Success);
}

TEST(Queue, BlocksUpstreamWhenFullThenUnblocksOnDrain) {
    auto w = make_wired_queue();
    w.queue->set_max_size_buffers(2);
    w.queue->set_max_size_bytes(0);   // disable byte limit
    w.queue->set_max_size_time(avf::kClockTimeNone);
    w.sink->block_chain(true);        // pin the queue full

    auto* sink_in = w.queue->sink_pad();

    // Send buffer #0, then wait until the drain thread has actually lifted it
    // into (and stalled inside) the sink. The FIFO is now provably empty.
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);
    ASSERT_TRUE(wait_for([&] { return w.sink->chains_started() == 1; }));

    // Fill the FIFO to its 2-buffer capacity.
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);

    // Any further push must block until somebody drains.
    std::atomic<bool> pushed{false};
    std::thread t([&] {
        sink_in->chain_fn()(sink_in, make_buffer(8));
        pushed.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(pushed.load());

    w.sink->block_chain(false);
    ASSERT_TRUE(wait_for([&] { return pushed.load(); }));
    t.join();

    EXPECT_EQ(w.queue->change_state(avf::State::Null),
              avf::StateChangeReturn::Success);
}

TEST(Queue, LeakyUpstreamDropsIncomingBuffer) {
    auto w = make_wired_queue();
    w.queue->set_max_size_buffers(2);
    w.queue->set_max_size_bytes(0);
    w.queue->set_max_size_time(avf::kClockTimeNone);
    w.queue->set_leaky(avf::Queue::LeakyMode::Upstream);
    w.sink->block_chain(true);

    auto* sink_in = w.queue->sink_pad();
    // Two fit, third would block → must be silently dropped under Upstream.
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);

    auto rc = sink_in->chain_fn()(sink_in, make_buffer(8));
    EXPECT_EQ(rc, avf::FlowReturn::Ok);  // Upstream leak: never blocks/fails

    w.sink->block_chain(false);
    ASSERT_TRUE(wait_for([&] { return w.sink->buffers_seen() == 2; }));

    EXPECT_EQ(w.queue->change_state(avf::State::Null),
              avf::StateChangeReturn::Success);
}

TEST(Queue, FlushStartUnblocksAndClearsBuffers) {
    auto w = make_wired_queue();
    w.queue->set_max_size_buffers(1);
    w.queue->set_max_size_bytes(0);
    w.queue->set_max_size_time(avf::kClockTimeNone);
    w.sink->block_chain(true);

    auto* sink_in = w.queue->sink_pad();
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);
    // Wait for the drain task to consume buffer #0 and stall in the sink, so
    // that the next push provably finds the FIFO at its 1-buffer cap.
    ASSERT_TRUE(wait_for([&] { return w.sink->chains_started() == 1; }));
    ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);

    std::atomic<avf::FlowReturn> blocked_rc{avf::FlowReturn::Ok};
    std::thread t([&] {
        blocked_rc.store(sink_in->chain_fn()(sink_in, make_buffer(8)));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // FlushStart must wake the blocked producer with Flushing.
    sink_in->event_fn()(sink_in, avf::Event::make_flush_start());
    t.join();
    EXPECT_EQ(blocked_rc.load(), avf::FlowReturn::Flushing);

    // The buffer that was in-flight downstream is the only one to surface.
    w.sink->block_chain(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_LE(w.sink->buffers_seen(), 1);

    sink_in->event_fn()(sink_in, avf::Event::make_flush_stop(true));
    // After FlushStop, chain works again.
    EXPECT_EQ(sink_in->chain_fn()(sink_in, make_buffer(8)), avf::FlowReturn::Ok);

    EXPECT_EQ(w.queue->change_state(avf::State::Null),
              avf::StateChangeReturn::Success);
}

TEST(Queue, LevelReportsCurrentOccupancy) {
    auto w = make_wired_queue();
    w.queue->set_max_size_buffers(10);
    w.queue->set_max_size_bytes(0);
    w.queue->set_max_size_time(avf::kClockTimeNone);
    w.sink->block_chain(true);

    auto* sink_in = w.queue->sink_pad();
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(sink_in->chain_fn()(sink_in, make_buffer(64, i * 1'000'000)),
                  avf::FlowReturn::Ok);
    }

    // The drain task may have lifted one item into the (blocked) downstream
    // call, so allow either 2 or 3 queued. Bytes follow the same accounting.
    ASSERT_TRUE(wait_for([&] {
        auto lv = w.queue->level();
        return lv.buffers == 2 || lv.buffers == 3;
    }));

    w.sink->block_chain(false);
    ASSERT_TRUE(wait_for([&] { return w.sink->buffers_seen() == 3; }));

    EXPECT_EQ(w.queue->change_state(avf::State::Null),
              avf::StateChangeReturn::Success);
}
