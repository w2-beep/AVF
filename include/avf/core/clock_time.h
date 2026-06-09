// ClockTime — strongly-typed nanosecond duration / point used everywhere a
// timestamp or interval is needed. Trivially copyable, comparable, can be
// converted to/from std::chrono.
#pragma once

#include <chrono>
#include <cstdint>
#include <limits>

namespace avf {

class ClockTime {
 public:
    using Rep = int64_t;

    constexpr ClockTime() noexcept : ns_(0) {}
    constexpr explicit ClockTime(Rep nanoseconds) noexcept : ns_(nanoseconds) {}

    template <typename Rep2, typename Period>
    constexpr ClockTime(std::chrono::duration<Rep2, Period> dur) noexcept
        : ns_(std::chrono::duration_cast<std::chrono::nanoseconds>(dur).count()) {}

    [[nodiscard]] constexpr Rep nanoseconds()  const noexcept { return ns_; }
    [[nodiscard]] constexpr Rep microseconds() const noexcept { return ns_ / 1000; }
    [[nodiscard]] constexpr Rep milliseconds() const noexcept { return ns_ / 1'000'000; }
    [[nodiscard]] constexpr double seconds()   const noexcept { return ns_ / 1e9; }

    static constexpr ClockTime from_seconds(double sec) noexcept {
        return ClockTime(static_cast<Rep>(sec * 1e9));
    }
    static constexpr ClockTime from_milliseconds(Rep ms) noexcept {
        return ClockTime(ms * 1'000'000);
    }
    static constexpr ClockTime from_microseconds(Rep us) noexcept {
        return ClockTime(us * 1000);
    }
    static constexpr ClockTime none() noexcept {
        return ClockTime(std::numeric_limits<Rep>::min());
    }
    static constexpr ClockTime infinity() noexcept {
        return ClockTime(std::numeric_limits<Rep>::max());
    }

    [[nodiscard]] constexpr bool is_valid()    const noexcept { return ns_ != none().ns_; }
    [[nodiscard]] constexpr bool is_infinite() const noexcept { return ns_ == infinity().ns_; }

    constexpr ClockTime operator+(ClockTime o) const noexcept { return ClockTime(ns_ + o.ns_); }
    constexpr ClockTime operator-(ClockTime o) const noexcept { return ClockTime(ns_ - o.ns_); }
    constexpr ClockTime& operator+=(ClockTime o) noexcept { ns_ += o.ns_; return *this; }
    constexpr ClockTime& operator-=(ClockTime o) noexcept { ns_ -= o.ns_; return *this; }

    constexpr bool operator==(ClockTime o) const noexcept { return ns_ == o.ns_; }
    constexpr bool operator!=(ClockTime o) const noexcept { return ns_ != o.ns_; }
    constexpr bool operator< (ClockTime o) const noexcept { return ns_ <  o.ns_; }
    constexpr bool operator<=(ClockTime o) const noexcept { return ns_ <= o.ns_; }
    constexpr bool operator> (ClockTime o) const noexcept { return ns_ >  o.ns_; }
    constexpr bool operator>=(ClockTime o) const noexcept { return ns_ >= o.ns_; }

 private:
    Rep ns_;
};

constexpr ClockTime kClockTimeNone     = ClockTime::none();
constexpr ClockTime kClockTimeInfinity = ClockTime::infinity();

}  // namespace avf
