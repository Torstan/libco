#pragma once

#include <cassert>
#include <exception>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "internal/wait.h"

namespace co {

template <typename T>
class Future;

template <typename T>
struct FutureState {
  static constexpr bool copy_noexcept = std::is_nothrow_copy_constructible_v<T>;
  static_assert(std::is_nothrow_move_constructible_v<T>,
                "Types must be no-throw move constructible");
  static_assert(std::is_nothrow_destructible_v<T>, "Types must be no-throw destructible");
  static_assert(std::is_nothrow_copy_constructible_v<std::exception_ptr> &&
                    std::is_nothrow_move_constructible_v<std::exception_ptr>,
                "std::exception_ptr must be no-throw copy/move constructible");

  struct Invalid {};
  static constexpr std::size_t kPending = 0;
  static constexpr std::size_t kValue = 1;
  static constexpr std::size_t kException = 2;
  static constexpr std::size_t kInvalid = 3;
  std::variant<std::monostate, T, std::exception_ptr, Invalid> data_{};

  FutureState() noexcept = default;
  FutureState(FutureState&& x) noexcept : data_(std::move(x.data_)) {
    x.data_.template emplace<kInvalid>();
  }
  FutureState& operator=(FutureState&& x) noexcept {
    if (this != &x) {
      this->~FutureState();
      new (this) FutureState(std::move(x));
    }
    return *this;
  }

  bool available() const noexcept { return data_.index() == kValue || data_.index() == kException; }
  bool failed() const noexcept { return data_.index() == kException; }

  void set(T&& v) noexcept { set<T>(std::move(v)); }
  template <typename... A>
  void set(A&&... a) noexcept(std::is_nothrow_constructible_v<T, A&&...>) {
    assert(data_.index() == kPending);
    data_.template emplace<kValue>(std::forward<A>(a)...);
  }
  void set_exception(const std::exception_ptr& ex) noexcept {
    assert(data_.index() == kPending || data_.valueless_by_exception());
    data_.template emplace<kException>(ex);
  }

  std::exception_ptr get_exception() && noexcept {
    auto* slot = std::get_if<kException>(&data_);
    assert(slot != nullptr);
    auto ex = std::move(*slot);
    data_.template emplace<kInvalid>();
    return ex;
  }
  std::exception_ptr get_exception() const& noexcept {
    const auto* slot = std::get_if<kException>(&data_);
    assert(slot != nullptr);
    return *slot;
  }
  T get_value() && noexcept {
    auto* slot = std::get_if<kValue>(&data_);
    assert(slot != nullptr);
    T val = std::move(*slot);
    data_.template emplace<kInvalid>();
    return val;
  }
  template <typename U = T,
            std::enable_if_t<std::is_same_v<U, T> && std::is_copy_constructible_v<U>, int> = 0>
  T get_value() const& noexcept(copy_noexcept) {
    const auto* slot = std::get_if<kValue>(&data_);
    assert(slot != nullptr);
    return *slot;
  }
  T get() && {
    assert(available());
    if (failed()) std::rethrow_exception(std::move(*this).get_exception());
    return std::move(*this).get_value();
  }
  T get() const& {
    assert(available());
    if (failed()) std::rethrow_exception(std::get<kException>(data_));
    return std::get<kValue>(data_);
  }
};

inline std::exception_ptr make_broken_promise_exception() noexcept {
  try {
    return std::make_exception_ptr(std::runtime_error("promise abandoned before setting a result"));
  } catch (...) {
    return std::current_exception();
  }
}

template <typename T>
class Promise {
  Future<T>* _future{nullptr};
  FutureState<T> _state;

 public:
  Promise() noexcept = default;
  Promise(Promise&& x) noexcept : _future(x._future), _state(std::move(x._state)) {
    x._future = nullptr;
    if (_future) _future->_promise = this;
  }
  Promise(const Promise&) = delete;
  Promise& operator=(const Promise&) = delete;
  Promise& operator=(Promise&& x) noexcept {
    if (this != &x) {
      this->~Promise();
      new (this) Promise(std::move(x));
    }
    return *this;
  }
  ~Promise() noexcept {
    if (!_future) return;
    if (!_state.available()) _state.set_exception(make_broken_promise_exception());
    _future->_local_state = std::move(_state);
    _future->_promise = nullptr;
    notify();
  }

  Future<T> get_future() noexcept;
  void set_value(T&& v) noexcept {
    _state.set(std::move(v));
    notify();
  }
  template <typename... A>
  void set_value(A&&... a) noexcept(std::is_nothrow_constructible_v<T, A&&...>) {
    _state.set(std::forward<A>(a)...);
    notify();
  }
  void set_exception(const std::exception_ptr& ex) noexcept {
    _state.set_exception(ex);
    notify();
  }
  template <typename Exception,
            std::enable_if_t<!std::is_same_v<std::decay_t<Exception>, std::exception_ptr>, int> = 0>
  void set_exception(Exception&& ex) noexcept {
    set_exception(std::make_exception_ptr(std::forward<Exception>(ex)));
  }

 private:
  void notify() noexcept {
    if (_future && _future->_waiter) _future->_waiter->Complete();
  }
  friend class Future<T>;
};

template <typename T>
class Future {
  Promise<T>* _promise{nullptr};
  detail::WaitRecord* _waiter{nullptr};
  FutureState<T> _local_state;  // valid if !_promise

  explicit Future(Promise<T>* promise) noexcept : _promise(promise) { _promise->_future = this; }
  explicit Future(FutureState<T>&& state) noexcept : _local_state(std::move(state)) {}

  FutureState<T>* state() noexcept { return _promise ? &_promise->_state : &_local_state; }
  FutureState<T> take_available_state() noexcept {
    auto* st = state();
    if (_promise) {
      _promise->_future = nullptr;
      _promise = nullptr;
    }
    return std::move(*st);
  }

 public:
  using value_type = T;
  using promise_type = Promise<T>;

  Future(Future&& x) noexcept : _promise(x._promise) {
    // An object with an active member call must remain alive and stationary.
    if (x._waiter) std::terminate();
    if (!_promise) _local_state = std::move(x._local_state);
    x._promise = nullptr;
    if (_promise) _promise->_future = this;
  }
  ~Future() {
    if (_waiter) std::terminate();
    if (_promise) _promise->_future = nullptr;
  }
  Future(const Future&) = delete;
  void operator=(const Future&) = delete;
  Future& operator=(Future&& x) noexcept {
    if (this != &x) {
      this->~Future();
      new (this) Future(std::move(x));
    }
    return *this;
  }

  T get() {
    wait();
    return take_available_state().get();
  }
  // Waits if pending, then consumes and returns the stored exception.
  // Throws std::logic_error without consuming state if the Future holds a value
  // or has no result state.
  std::exception_ptr get_exception() {
    wait();
    if (!state()->failed()) {
      throw std::logic_error("Future does not hold an exception");
    }
    return take_available_state().get_exception();
  }
  void wait() {
    if (_waiter) throw std::logic_error("Future already has a waiter");
    if (state()->available()) return;
    if (!_promise) throw std::logic_error("Future has no result state");
    detail::WaitRecord wait;
    _waiter = &wait;
    wait.SetCleanup([](void* ptr) noexcept { static_cast<Future*>(ptr)->_waiter = nullptr; }, this);
    wait.Suspend();
  }
  bool available() noexcept { return state()->available(); }
  bool failed() noexcept { return state()->failed(); }

  friend class Promise<T>;
  template <typename U, typename A>
  friend Future<U> make_ready_future(A&& value);
  template <typename U>
  friend Future<U> make_exception_future(std::exception_ptr ex) noexcept;
};

template <typename T>
inline Future<T> Promise<T>::get_future() noexcept {
  assert(!_future && _state.data_.index() != FutureState<T>::kInvalid);
  return Future<T>(this);
}

template <typename T, typename A>
inline Future<T> make_ready_future(A&& value) {
  FutureState<T> state;
  state.set(std::forward<A>(value));
  return Future<T>(std::move(state));
}

template <typename T>
inline Future<T> make_exception_future(std::exception_ptr ex) noexcept {
  FutureState<T> state;
  state.set_exception(std::move(ex));
  return Future<T>(std::move(state));
}

template <typename T, typename Exception>
inline Future<T> make_exception_future(Exception&& ex) noexcept {
  return make_exception_future<T>(std::make_exception_ptr(std::forward<Exception>(ex)));
}

}  // namespace co
