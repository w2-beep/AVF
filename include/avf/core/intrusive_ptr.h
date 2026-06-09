// intrusive_ptr — lightweight smart pointer that uses an embedded refcount.
// Requires T to expose `ref()` and `unref()` (typically via MiniObject).
#pragma once

#include <cstddef>
#include <utility>

namespace avf {

template <typename T>
class IntrusivePtr {
 public:
    constexpr IntrusivePtr() noexcept = default;
    constexpr IntrusivePtr(std::nullptr_t) noexcept {}

    explicit IntrusivePtr(T* raw, bool add_ref = true) noexcept : ptr_(raw) {
        if (ptr_ && add_ref) ptr_->ref();
    }

    IntrusivePtr(const IntrusivePtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_) ptr_->ref();
    }

    template <typename U>
    IntrusivePtr(const IntrusivePtr<U>& other) noexcept : ptr_(other.get()) {
        if (ptr_) ptr_->ref();
    }

    IntrusivePtr(IntrusivePtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    template <typename U>
    IntrusivePtr(IntrusivePtr<U>&& other) noexcept : ptr_(other.detach()) {}

    ~IntrusivePtr() {
        if (ptr_) ptr_->unref();
    }

    IntrusivePtr& operator=(const IntrusivePtr& other) noexcept {
        IntrusivePtr(other).swap(*this);
        return *this;
    }

    IntrusivePtr& operator=(IntrusivePtr&& other) noexcept {
        IntrusivePtr(std::move(other)).swap(*this);
        return *this;
    }

    IntrusivePtr& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    void reset(T* raw = nullptr, bool add_ref = true) noexcept {
        IntrusivePtr(raw, add_ref).swap(*this);
    }

    // Release ownership without unref'ing. Caller becomes owner.
    T* detach() noexcept {
        T* tmp = ptr_;
        ptr_ = nullptr;
        return tmp;
    }

    void swap(IntrusivePtr& other) noexcept {
        T* tmp = ptr_;
        ptr_ = other.ptr_;
        other.ptr_ = tmp;
    }

    T* get() const noexcept { return ptr_; }
    T& operator*() const noexcept { return *ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

 private:
    T* ptr_ = nullptr;
};

template <typename T, typename... Args>
IntrusivePtr<T> make_intrusive(Args&&... args) {
    // Constructed objects start with refcount == 1; we adopt that count.
    return IntrusivePtr<T>(new T(std::forward<Args>(args)...), /*add_ref=*/false);
}

template <typename T, typename U>
bool operator==(const IntrusivePtr<T>& a, const IntrusivePtr<U>& b) noexcept {
    return a.get() == b.get();
}
template <typename T, typename U>
bool operator!=(const IntrusivePtr<T>& a, const IntrusivePtr<U>& b) noexcept {
    return a.get() != b.get();
}
template <typename T>
bool operator==(const IntrusivePtr<T>& a, std::nullptr_t) noexcept {
    return a.get() == nullptr;
}
template <typename T>
bool operator!=(const IntrusivePtr<T>& a, std::nullptr_t) noexcept {
    return a.get() != nullptr;
}

}  // namespace avf
