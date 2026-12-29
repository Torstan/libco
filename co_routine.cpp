/*
* Tencent is pleased to support the open source community by making Libco
available.

* Copyright (C) 2014 THL A29 Limited, a Tencent company. All rights reserved.
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
*	http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing,
* software distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/

#include "co_routine.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <deque>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <system_error>

#include "internal/co_link.h"
#include "internal/context.h"
#include "internal/event.h"
#include "internal/hook_state.h"
#include "internal/io_backend.h"
#include "internal/poll.h"
#include "internal/stack.h"
#include "internal/timer_queue.h"
#include "internal/util.h"
#include "task.h"

namespace co {

class ThreadEnvTls {
 public:
  ~ThreadEnvTls() {
    ThreadEnv* to_delete = env;
    env = nullptr;
    delete to_delete;
  }
  ThreadEnv* env{nullptr};
};

static thread_local ThreadEnvTls gCoEnvPerThread;
static constexpr size_t kDefaultStackSize = 256 * 1024;
static constexpr size_t kMinStackSize = 16 * 1024;

static inline void CpuRelax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__)
  __asm__ __volatile__("yield" ::: "memory");
#endif
}

struct Coroutine::Impl {
  RoutineContext routine_ctx_;
  ThreadEnv* owner_{ThreadEnv::Current()};
  Coroutine* caller_{nullptr};
  detail::WaitRecord* waiting_{nullptr};
  Coroutine* finished_next_{nullptr};
  bool auto_reap_{false};
  std::function<void()> func_;
  bool started_{false};
  bool ended_{false};
  bool is_main_{false};
  bool enable_sys_hook_{false};
  void* sys_envs_{nullptr};
  std::unique_ptr<StackMem> stack_mem_;

  Impl(std::function<void()>&& func, size_t stack_size) : func_(std::move(func)) {
    if (stack_size > 0) {
      stack_mem_ = std::make_unique<StackMem>(stack_size);
      routine_ctx_.InitCtx(stack_mem_->GetStackBuffer(), stack_size);
    }
  }
};

struct ThreadEnv::Impl {
  EpollCtx epoll_ctx_;
  Coroutine* main_coroutine_{nullptr};
  Coroutine* current_{nullptr};
  Timeout timers_;
  LinkedList<detail::WaitRecord> ready_;
  std::deque<std::unique_ptr<Task>> pending_tasks_;
  Coroutine* finished_coroutines_{nullptr};
  Coroutine* coro_pool_{nullptr};
  size_t coro_pool_count_{0};
  size_t pool_max_cached_{0};
  size_t pool_stack_size_{kDefaultStackSize};
  EventLoopOptions event_loop_options_{};
};

void Coroutine::EnableHook() { impl_->enable_sys_hook_ = true; }
void Coroutine::DisableHook() { impl_->enable_sys_hook_ = false; }
bool Coroutine::IsHookEnabled() const { return impl_->enable_sys_hook_; }
void*& detail::CoroutineEnvs(Coroutine& co) { return co.impl_->sys_envs_; }

int Coroutine::Run() {
  try {
    if (impl_->func_) impl_->func_();
  } catch (...) {  // NOLINT(bugprone-empty-catch): uncaught exceptions must not escape coroutine
                   // trampoline
  }
  impl_->ended_ = true;
  co_yield_ct();
  return 0;
}

Coroutine::Coroutine(std::function<void()>&& func, size_t stack_size)
    : impl_(std::make_unique<Impl>(std::move(func), stack_size)) {}

Coroutine::~Coroutine() { co_cleanup_sys_envs(impl_->sys_envs_); }

Coroutine* ThreadEnv::AcquireCoroutine(std::function<void()>&& func) {
  if (Coroutine* pooled = impl_->coro_pool_) {
    impl_->coro_pool_ = pooled->impl_->finished_next_;
    --impl_->coro_pool_count_;
    pooled->impl_->finished_next_ = nullptr;
    pooled->impl_->owner_ = this;
    pooled->impl_->caller_ = nullptr;
    pooled->impl_->waiting_ = nullptr;
    pooled->impl_->auto_reap_ = false;
    pooled->impl_->started_ = false;
    pooled->impl_->ended_ = false;
    pooled->impl_->is_main_ = false;
    pooled->impl_->enable_sys_hook_ = false;
    pooled->impl_->sys_envs_ = nullptr;
    pooled->impl_->func_ = std::move(func);
    pooled->impl_->routine_ctx_.InitCtx(pooled->impl_->stack_mem_->GetStackBuffer(),
                                        pooled->impl_->stack_mem_->GetStackSize());
    return pooled;
  }
  return new Coroutine(std::move(func), impl_->pool_stack_size_);
}

void ThreadEnv::RecycleOrDelete(Coroutine* co) {
  std::function<void()> fn;
  fn.swap(co->impl_->func_);
  co_cleanup_sys_envs(co->impl_->sys_envs_);
  co->impl_->sys_envs_ = nullptr;
  if (impl_->pool_max_cached_ > 0 && impl_->coro_pool_count_ < impl_->pool_max_cached_ &&
      co->impl_->stack_mem_ && co->impl_->stack_mem_->GetStackSize() == impl_->pool_stack_size_) {
    co->impl_->caller_ = nullptr;
    co->impl_->waiting_ = nullptr;
    co->impl_->auto_reap_ = false;
    co->impl_->started_ = false;
    co->impl_->ended_ = false;
    co->impl_->enable_sys_hook_ = false;
    co->impl_->finished_next_ = impl_->coro_pool_;
    impl_->coro_pool_ = co;
    ++impl_->coro_pool_count_;
    return;
  }
  delete co;
}

Coroutine* Coroutine::Create(std::function<void()>&& func) {
  if (!func) {
    errno = EINVAL;
    return nullptr;
  }
  try {
    if (!ThreadEnv::Current() && !ThreadEnv::Init()) {
      if (errno == 0) errno = ENOMEM;
      return nullptr;
    }
    return ThreadEnv::Current()->AcquireCoroutine(std::move(func));
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return nullptr;
  }
}

Coroutine* Coroutine::Self() {
  ThreadEnv* env = ThreadEnv::Current();
  return env ? env->impl_->current_ : nullptr;
}

void Coroutine::Yield() { impl_->owner_->Yield(*this); }
void Coroutine::Resume() { impl_->owner_->Resume(*this); }

void ThreadEnv::Resume(Coroutine& co) {
  if (Current() != this || co.impl_->is_main_ || co.impl_->owner_ != this || co.impl_->caller_ ||
      co.impl_->waiting_ || impl_->current_ == &co) {
    throw std::logic_error("cannot resume an active or foreign coroutine");
  }
  if (co.impl_->ended_) return;
  if (!co.impl_->started_) {
    co.impl_->routine_ctx_.MakeCtx(
        [](void* arg, void*) { return static_cast<Coroutine*>(arg)->Run(); }, &co);
    co.impl_->started_ = true;
  }
  Coroutine* previous = impl_->current_;
  co.impl_->caller_ = previous;
  impl_->current_ = &co;
  RoutineContext::Switch(previous->impl_->routine_ctx_, co.impl_->routine_ctx_);
  if (co.impl_->ended_ && co.impl_->auto_reap_) {
    // Task destruction has finished and its stack is no longer active.
    // Register for reaping without allocating or yielding.
    co.impl_->finished_next_ = impl_->finished_coroutines_;
    impl_->finished_coroutines_ = &co;
  }
}

void ThreadEnv::Yield(Coroutine& co) {
  if (Current() != this || impl_->current_ != &co || !co.impl_->caller_) {
    throw std::logic_error("cannot yield without a coroutine caller");
  }
  Coroutine* caller = co.impl_->caller_;
  co.impl_->caller_ = nullptr;
  impl_->current_ = caller;
  RoutineContext::Switch(co.impl_->routine_ctx_, caller->impl_->routine_ctx_);
}

void Coroutine::Reset() {
  if (ThreadEnv::Current() != impl_->owner_ || impl_->auto_reap_ ||
      (impl_->started_ && !impl_->ended_)) {
    throw std::logic_error("cannot reset a scheduler-owned, running or suspended coroutine");
  }
  if (impl_->is_main_ || !impl_->stack_mem_) return;
  impl_->started_ = impl_->ended_ = false;
  impl_->routine_ctx_.InitCtx(impl_->stack_mem_->GetStackBuffer(),
                              impl_->stack_mem_->GetStackSize());
}

void Coroutine::Free() {
  if (ThreadEnv::Current() != impl_->owner_ || impl_->is_main_ || impl_->auto_reap_ ||
      (impl_->started_ && !impl_->ended_)) {
    throw std::logic_error("cannot free a main, scheduler-owned, running or suspended coroutine");
  }
  impl_->owner_->RecycleOrDelete(this);
}

ThreadEnv::ThreadEnv() : impl_(std::make_unique<Impl>()) {
  impl_->main_coroutine_ = new Coroutine({}, 0);
  impl_->main_coroutine_->impl_->is_main_ = true;
  impl_->main_coroutine_->impl_->owner_ = this;
  impl_->current_ = impl_->main_coroutine_;
}

void ThreadEnv::DrainCoroutinePool(size_t target_count) noexcept {
  while (impl_->coro_pool_count_ > target_count && impl_->coro_pool_) {
    Coroutine* co = impl_->coro_pool_;
    impl_->coro_pool_ = co->impl_->finished_next_;
    --impl_->coro_pool_count_;
    delete co;
  }
}

ThreadEnv::~ThreadEnv() {
  Reap();
  impl_->pending_tasks_.clear();
  DrainCoroutinePool();
  impl_->current_ = nullptr;
  delete impl_->main_coroutine_;
  impl_->main_coroutine_ = nullptr;
}

ThreadEnv* ThreadEnv::Current() { return gCoEnvPerThread.env; }

bool ThreadEnv::Init() {
  if (gCoEnvPerThread.env) return true;
  try {
    gCoEnvPerThread.env = new ThreadEnv();
    return true;
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return false;
  } catch (const std::system_error& e) {
    errno = e.code().value();
    return false;
  }
}

bool ThreadEnv::ConfigureCoroutinePool(const CoroutinePoolOptions& options) {
  if (options.stack_size < kMinStackSize ||
      options.stack_size > std::numeric_limits<size_t>::max() - 15U) {
    errno = EINVAL;
    return false;
  }
  if (!Init()) {
    if (errno == 0) errno = ENOMEM;
    return false;
  }
  const size_t aligned_stack = (options.stack_size + 15U) & ~size_t{15};
  ThreadEnv* env = Current();
  auto& impl = *env->impl_;
  impl.pool_max_cached_ = options.max_cached;
  if (impl.pool_stack_size_ != aligned_stack) {
    env->DrainCoroutinePool();
    impl.pool_stack_size_ = aligned_stack;
  }
  env->DrainCoroutinePool(impl.pool_max_cached_);
  const size_t target = std::min(options.prewarm_count, options.max_cached);
  try {
    while (impl.coro_pool_count_ < target) {
      auto* co = new Coroutine({}, aligned_stack);
      co->impl_->stack_mem_->Prefault();
      co->impl_->finished_next_ = impl.coro_pool_;
      impl.coro_pool_ = co;
      ++impl.coro_pool_count_;
    }
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return false;
  }
  return true;
}

bool ThreadEnv::SetEventLoopOptions(const EventLoopOptions& options) {
  if (options.idle_wait_ms < -1 || options.busy_poll_us < 0) {
    errno = EINVAL;
    return false;
  }
  if (!Init()) {
    if (errno == 0) errno = ENOMEM;
    return false;
  }
  Current()->impl_->event_loop_options_ = options;
  return true;
}

void ThreadEnv::Reap() {
  while (auto* co = impl_->finished_coroutines_) {
    impl_->finished_coroutines_ = co->impl_->finished_next_;
    co->impl_->finished_next_ = nullptr;
    RecycleOrDelete(co);
  }
}

void ThreadEnv::RunTasks() {
  Reap();
  do {
    while (!impl_->pending_tasks_.empty()) {
      auto task = std::move(impl_->pending_tasks_.front());
      impl_->pending_tasks_.pop_front();
      Task* borrowed = task.get();
      Coroutine* co = co_create([borrowed] {
        std::unique_ptr<Task> owned(borrowed);
        owned->run();
      });
      if (!co) throw std::bad_alloc();
      co->impl_->auto_reap_ = true;
      Task* released = task.release();
      (void)released;
      co_resume(co);
    }
    RunReady();
    Reap();
  } while (!impl_->pending_tasks_.empty());
}

void ThreadEnv::RunReady() {
  while (auto* wait = impl_->ready_.pop_head()) {
    Coroutine* co = wait->coroutine_;
    wait->Detach();
    co->impl_->waiting_ = nullptr;
    Resume(*co);
  }
}

namespace detail {
WaitRecord::WaitRecord() : coroutine_(Coroutine::Self()), owner_(ThreadEnv::Current()) {
  if (!coroutine_ || coroutine_->impl_->is_main_) {
    throw std::logic_error("cannot wait on a not-ready Future without a coroutine context");
  }
  if (coroutine_->impl_->waiting_) throw std::logic_error("coroutine already waiting");
  coroutine_->impl_->waiting_ = this;
}
WaitRecord::~WaitRecord() {
  LinkedList<WaitRecord>::remove(this);
  Detach();
  if (coroutine_->impl_->waiting_ == this) coroutine_->impl_->waiting_ = nullptr;
}
void WaitRecord::SetCleanup(void (*cleanup)(void*) noexcept, void* arg) {
  cleanup_ = cleanup;
  arg_ = arg;
}
void WaitRecord::Detach() noexcept {
  auto cleanup = cleanup_;
  cleanup_ = nullptr;
  if (cleanup) cleanup(arg_);
}
void WaitRecord::Suspend() {
  if (!coroutine_ || owner_ != ThreadEnv::Current() || coroutine_ != Coroutine::Self()) {
    throw std::logic_error("wait belongs to another coroutine");
  }
  if (completed_) return;
  suspended_ = true;
  coroutine_->Yield();
}
bool WaitRecord::Complete() {
  if (owner_ != ThreadEnv::Current()) {
    throw std::logic_error("cross-thread completion is unsupported");
  }
  if (completed_) return false;
  completed_ = true;
  if (suspended_) owner_->impl_->ready_.add_tail(this);
  return true;
}
int WaitTimer::Arm(unsigned long long deadline) {
  expire_time_ms = deadline;
  const auto now = GetTickMS();
  if (deadline <= now) {
    waiter_.Complete();
    return 0;
  }
  return waiter_.owner_->impl_->timers_.AddItem(this, now);
}
int WaitTimer::ArmAfter(int timeout_ms) {
  const auto now = GetTickMS();
  expire_time_ms = now + static_cast<unsigned long long>(timeout_ms);
  return waiter_.owner_->impl_->timers_.AddItem(this, now);
}
}  // namespace detail

void ThreadEnv::RunLoop(bool forever) {
  RunTasks();
  if (forever) {
    EventLoop(
        [](void* arg) {
          static_cast<ThreadEnv*>(arg)->RunTasks();
          return 0;
        },
        this);
  }
}

void schedule(std::unique_ptr<Task> task) {
  if (!ThreadEnv::Init()) throw std::bad_alloc();
  ThreadEnv::Current()->impl_->pending_tasks_.push_back(std::move(task));
}

void schedule_urgent(std::unique_ptr<Task> task) {
  if (!ThreadEnv::Init()) throw std::bad_alloc();
  ThreadEnv::Current()->impl_->pending_tasks_.push_front(std::move(task));
}

int co_poll(struct pollfd fds[], nfds_t nfds, int timeout_ms) {
  return detail::PollWait(fds, nfds, timeout_ms, nullptr);
}

void ThreadEnv::EventLoop(pfn_co_eventloop_t func, void* arg) {
  unsigned long long idle_since_us = 0;
  for (;;) {
    const int idle_wait_ms = impl_->event_loop_options_.idle_wait_ms;
    const int busy_poll_us = impl_->event_loop_options_.busy_poll_us;
    int wait_ms = idle_wait_ms;
    if (!impl_->ready_.empty() || !impl_->pending_tasks_.empty()) {
      wait_ms = 0;
    } else {
      if (idle_wait_ms != 0 && busy_poll_us > 0) {
        if (idle_since_us == 0 ||
            GetTickUS() - idle_since_us < static_cast<unsigned long long>(busy_poll_us)) {
          wait_ms = 0;
        }
      }
      if (!impl_->timers_.empty() && (wait_ms < 0 || wait_ms > 1)) {
        wait_ms = 1;
      }
    }

    int ret = impl_->epoll_ctx_.wait(wait_ms);
    if (ret < 0) {
      if (errno != EINTR) break;
      ret = 0;
    }
    // Collect the complete batch before any waiter may destroy registrations.
    for (int i = 0; i < ret; ++i) {
      auto ev = impl_->epoll_ctx_.event(i);
      auto* source = static_cast<detail::IoSource*>(ev.data);
      source->notify(source, ev.events);
    }
    bool had_work = (ret > 0);
    if (!impl_->timers_.empty()) {
      TimerList expired;
      impl_->timers_.TakeAll(GetTickMS(), &expired);
      while (auto* item = expired.pop_head()) {
        static_cast<detail::WaitTimer*>(item)->waiter_.Complete();
        had_work = true;
      }
    }
    if (!impl_->ready_.empty() || !impl_->pending_tasks_.empty()) had_work = true;
    RunReady();
    Reap();
    if (func && func(arg) == -1) break;

    if (had_work || !impl_->ready_.empty() || !impl_->pending_tasks_.empty()) {
      idle_since_us = 0;
    } else if (wait_ms == 0) {
      if (busy_poll_us > 0 && idle_since_us == 0) {
        idle_since_us = GetTickUS();
      }
      CpuRelax();
    }
  }
}

void co_eventloop(pfn_co_eventloop_t func, void* arg) {
  if (!ThreadEnv::Init()) return;
  ThreadEnv::Current()->EventLoop(func, arg);
}

EpollCtx* co_get_epoll_ct() {
  if (!ThreadEnv::Current() && !ThreadEnv::Init()) return nullptr;
  return &ThreadEnv::Current()->impl_->epoll_ctx_;
}

}  // namespace co
