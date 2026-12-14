#include <sys/socket.h>

#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "co_future.h"
#include "co_routine.h"
#include "task.h"
#include "thread_worker.h"

using namespace co;

struct ThrowingCtor {
  explicit ThrowingCtor(int) { throw std::runtime_error("ctor"); }
  ThrowingCtor(ThrowingCtor&&) noexcept = default;
};

struct ThrowingCopy {
  ThrowingCopy() = default;
  ThrowingCopy(const ThrowingCopy&) { throw std::runtime_error("copy"); }
  ThrowingCopy(ThrowingCopy&&) noexcept = default;
};

template <typename State, typename U, typename = void>
struct has_const_get_value : std::false_type {};

template <typename State, typename U>
struct has_const_get_value<
    State, U, std::void_t<decltype(std::declval<const State&>().template get_value<U>())>>
    : std::true_type {};

static_assert(!noexcept(std::declval<co::Promise<ThrowingCtor>&>().set_value(123)));
static_assert(!noexcept(
    std::declval<co::FutureState<ThrowingCopy>&>().set(std::declval<const ThrowingCopy&>())));
static_assert(!noexcept(std::declval<const co::FutureState<ThrowingCopy>&>().get_value()));
static_assert(has_const_get_value<co::FutureState<int>, int>::value);
static_assert(!has_const_get_value<co::FutureState<int>, ThrowingCtor>::value);
static_assert(
    !has_const_get_value<co::FutureState<std::unique_ptr<int>>, std::unique_ptr<int>>::value);

int main() {
  int (*accept_fn)(int, struct sockaddr*, socklen_t*) = co_accept;
  (void)accept_fn;

  Coroutine* initializer = co_create([]() {});
  Coroutine* main_routine = co_self();
  if (main_routine) {
    main_routine->Reset();
  }

  bool ran = false;
  Coroutine* routine = co_create([&ran]() {
    ran = true;
    co_yield_ct();
  });
  co_resume(routine);
  if (!ran) {
    return 1;
  }
  bool rejected = false;
  try {
    routine->Reset();
  } catch (const std::logic_error&) {
    rejected = true;
  }
  if (!rejected) return 1;
  co_resume(routine);
  routine->Reset();
  co_free(routine);
  co_free(initializer);

  bool task_ran = false;
  auto fn = [&task_ran]() { task_ran = true; };
  co::schedule(co::make_task(fn));
  co::ThreadWorker worker(0);
  worker.run_loop(false);
  if (!task_ran) return 1;

  {
    co::Promise<ThrowingCtor> p;
    bool caught = false;
    try {
      p.set_value(123);
    } catch (const std::runtime_error&) {
      caught = true;
    }
    if (!caught) return 1;
  }
  {
    ThrowingCopy tc;
    bool caught = false;
    try {
      auto f = co::make_ready_future<ThrowingCopy>(tc);
      (void)f;
    } catch (const std::runtime_error&) {
      caught = true;
    }
    if (!caught) return 1;
  }

  return 0;
}
