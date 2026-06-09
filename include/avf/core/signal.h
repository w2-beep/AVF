// Signal — type-safe multicast callback list.
// Hot-path safe: emit takes an immutable snapshot of the listener list, so
// listeners can connect/disconnect during emission without invalidating the
// iteration. (C++17 compatible.)
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace avf {

template <typename... Args>
class Signal {
 public:
    using Slot = std::function<void(Args...)>;

    Signal() : entries_(std::make_shared<EntryList>()) {}

    Signal(const Signal&)            = delete;
    Signal& operator=(const Signal&) = delete;

    uint64_t connect(Slot slot) {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t id = ++next_id_;
        auto next = std::make_shared<EntryList>(*entries_);
        next->push_back(Entry{id, std::move(slot)});
        entries_ = std::move(next);
        return id;
    }

    void disconnect(uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto next = std::make_shared<EntryList>();
        next->reserve(entries_->size());
        for (const auto& e : *entries_) {
            if (e.id != id) next->push_back(e);
        }
        entries_ = std::move(next);
    }

    void emit(Args... args) const {
        std::shared_ptr<const EntryList> snapshot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot = entries_;
        }
        for (const auto& e : *snapshot) {
            e.slot(args...);
        }
    }

    void operator()(Args... args) const { emit(args...); }

 private:
    struct Entry {
        uint64_t id;
        Slot     slot;
    };
    using EntryList = std::vector<Entry>;

    mutable std::mutex             mutex_;
    std::shared_ptr<const EntryList> entries_;
    uint64_t                       next_id_ = 0;
};

}  // namespace avf
