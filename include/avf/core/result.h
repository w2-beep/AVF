// Result<T> — minimal expected-style type for C++17.
// Public APIs return `Result<T>` (or `Result<void>`). Move-only payloads work
// too. Designed to be replaced wholesale by `std::expected` when we bump to
// C++23.
#pragma once

#include <new>
#include <type_traits>
#include <utility>

#include "avf/core/error.h"

namespace avf {

template <typename T>
class Result {
 public:
    Result(const T& value) : has_value_(true) { new (&storage_.value) T(value); }
    Result(T&& value)      : has_value_(true) { new (&storage_.value) T(std::move(value)); }
    Result(Error error)    : has_value_(false) { new (&storage_.error) Error(std::move(error)); }

    Result(const Result& other) : has_value_(other.has_value_) {
        if (has_value_) new (&storage_.value) T(other.storage_.value);
        else            new (&storage_.error) Error(other.storage_.error);
    }
    Result(Result&& other) noexcept : has_value_(other.has_value_) {
        if (has_value_) new (&storage_.value) T(std::move(other.storage_.value));
        else            new (&storage_.error) Error(std::move(other.storage_.error));
    }

    Result& operator=(Result other) noexcept {
        this->~Result();
        new (this) Result(std::move(other));
        return *this;
    }

    ~Result() {
        if (has_value_) storage_.value.~T();
        else            storage_.error.~Error();
    }

    [[nodiscard]] bool has_value() const noexcept { return has_value_; }
    explicit operator bool()        const noexcept { return has_value_; }

    T&        value()       & { return storage_.value; }
    const T&  value() const & { return storage_.value; }
    T&&       value()      && { return std::move(storage_.value); }

    const Error& error() const & { return storage_.error; }
    Error&&      error()      && { return std::move(storage_.error); }

    T&        operator*()       & { return storage_.value; }
    const T&  operator*() const & { return storage_.value; }
    T*        operator->()       { return &storage_.value; }
    const T*  operator->() const { return &storage_.value; }

 private:
    union Storage {
        Storage() {}
        ~Storage() {}
        T     value;
        Error error;
    } storage_;
    bool has_value_;
};

template <>
class Result<void> {
 public:
    Result() : has_value_(true) {}
    Result(Error error) : has_value_(false), error_(std::move(error)) {}

    [[nodiscard]] bool has_value() const noexcept { return has_value_; }
    explicit operator bool()        const noexcept { return has_value_; }
    const Error& error() const noexcept { return error_; }

 private:
    bool  has_value_;
    Error error_;
};

inline Result<void> ok() { return Result<void>{}; }
template <typename T>
inline Result<T> ok(T&& v) { return Result<T>(std::forward<T>(v)); }
inline Result<void> fail(ErrorCode code, std::string msg) {
    return Result<void>(Error(code, std::move(msg)));
}
template <typename T>
inline Result<T> fail_as(ErrorCode code, std::string msg) {
    return Result<T>(Error(code, std::move(msg)));
}

}  // namespace avf
