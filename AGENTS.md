# Repository Guidance

## Repository Map

| Path | Role | Audience |
| --- | --- | --- |
| `/` (`co_*.h/.cpp`, `task.h`, `thread_worker.h/.cpp`) | Public headers and core coroutine/hook runtime | Library API & maintainers |
| `internal/` | Private wait, poll, I/O backend, timer, context, stack, and hook state mechanisms | Maintainers |
| `test/` | Core CTest/Make suites (`test_*.cpp`, `lint_self_test.sh`); `test/risk/` holds opt-in Linux risk probes | Maintainers |
| `example/` | Standalone examples demonstrating coroutines, `CoCond`, `poll`, hooks, threads, and echo I/O | Public (`example/README.md`) |
| `scripts/` | Format/clang-tidy runner (`lint.sh`) and opt-in Linux risk scripts (`scripts/risk/`) | Maintainers |
| `docs/` | Detailed runtime boundary index (`runtime-architecture.md`) and dated Linux risk records (`risk-*.md`) | Maintainers |

- **Public documentation:** [README.md](README.md) (usage, build, compatibility, and verification contracts) and [example/README.md](example/README.md).
- **Internal documentation:** `AGENTS.md`, [DECISIONS.md](DECISIONS.md), [architecture.html](architecture.html), and `docs/`.

## Goals and Non-Goals

- **Goals:** Provide single-thread-confined C++17 stackful coroutines, coroutine-aware `poll`/socket syscall hooks, persistent single-reader/single-writer `co::FdWatcher`, `co::CoCond`, and `co::Future`/`co::Promise`/`co::async` while keeping legacy `co_*` entry names working.
- **Non-Goals:** Cross-thread coroutine migration or cross-thread `CoCond`/`Future` sharing; `fork()` recovery after worker-thread creation or coroutine-environment initialization; suspended-stack unwinding/cancellation at thread exit; ABI compatibility across internal layout changes; shared-stack/copy-stack modes; third-party CGI/mysqlclient/SSL/`gethostbyname` adapters.

## Red Lines

These constraints may raise verification requirements and never lower global gates (such as red-green verification of behavior changes):

- Never add PID checks, `pthread_atfork` handlers, child-process recovery, or fd-metadata lock bypasses to support `fork()` after thread creation or coroutine initialization unless the user explicitly changes the lifecycle contract.
- Never free/reset a running or suspended coroutine stack, or allow a waiting `Future` to be moved/destroyed without terminating per contract.
- Never hold the global fd-metadata mutex across suspension or retain borrowed metadata entries after unlocking.
- Never resume ready coroutines before collecting the full I/O batch, processing expired timers, and detaching event/timer sources.
- Never allocate memory during timer extraction (`Timeout::TakeAll`) or completion-queue registration.
- Never weaken `-Werror`, `.clang-format`, `.clang-tidy`, `lint_self_test`, or sanitizer verification gates.

## Document Write Zones

This repository has **no separate spec or issue store**; durable project context lives in the files below:

| Document | Write zone / update rule |
| --- | --- |
| `AGENTS.md` | Routine update when architecture facts, module ownership, contracts, known gaps, or verification gates change. |
| `DECISIONS.md` | Append or update before implementing a significant architectural choice or deferral; preserve history and `#anchor` headings. |
| `architecture.html` | Sync with code whenever layered runtime or I/O wait architecture changes. |
| `README.md`, `example/README.md` | Update when user-facing APIs, build/test commands, examples, or compatibility limits change. |
| `docs/runtime-architecture.md` | Sync when runtime module boundaries, ownership contracts, or core evidence pointers change. |
| `docs/risk-reproduction.md`, `docs/risk-verification.md` | Opt-in Linux risk suite docs; preserve dated historical rows and append dated updates only when risk probes or harnesses change. |

## Process, Thread, and Coroutine Lifecycle

- The supported startup order is: complete any `fork()` calls while the process
  is single-threaded, create worker threads as needed, then initialize each
  thread's own `ThreadEnv` and create/run coroutines there. A single-threaded
  application may use its main thread as the execution thread.
- All `fork()` calls must precede worker-thread creation. Merely avoiding
  coroutine initialization before `fork()` is insufficient: `close()`, `fcntl()`,
  and `setsockopt(SO_RCVLOWAT)` can acquire the hook fd metadata striped locks
  even when hooks are disabled and no coroutine environment exists.
- Once any thread has initialized a coroutine environment, `fork()` is unsupported
  throughout that process. Disabling hooks, finishing coroutines, or terminating
  worker threads does not restore fork support.
- This is a caller contract, not a runtime check. Preserve fd metadata locking;
  do not add PID checks, `pthread_atfork` handlers, child-process recovery, or lock
  bypasses to support excluded startup sequences unless the user explicitly
  changes this contract.
- Tests that use `fork()` must fork from a single-threaded parent that has not
  initialized a coroutine environment. Create any worker threads and coroutine
  environments independently inside the child. A reproduction that forks after
  thread creation or coroutine initialization exercises an unsupported sequence.

## Runtime Architecture and Ownership

Keep result storage, execution transitions, waiting, and platform mechanisms under
their respective owners. `ThreadEnv` owns scheduling and wait completion; the
other modules must not maintain competing execution state. Apply KISS/YAGNI:
reuse the existing mechanisms and common public APIs, and add abstractions only
when a concrete requirement justifies them.

| Module | Files | Responsibility and boundary |
| --- | --- | --- |
| `Coroutine` | `co_routine.h/.cpp` | Represents one execution and owns its function, stack, execution flags, and environment association. Keep Context, stack allocation, and main-coroutine flags in the private `Impl`; delegate resume/yield transitions to `ThreadEnv`. |
| `ThreadEnv` | `co_routine.h/.cpp` | Owns the current coroutine, call relationships, task/ready/completion queues, optional per-thread coroutine pool (`ConfigureCoroutinePool`), `EventLoopOptions` (`SetEventLoopOptions`), timers, and I/O backend. Centralizes resume, yield, wait completion, event-loop driving, and reclamation. Queue state and ordering belong to its implementation. |
| `ThreadWorker` | `thread_worker.h/.cpp` | Drives the current thread's environment through the existing `run_loop()` entry. Holds no separate Context pointer, coroutine state, or scheduling queues. |
| `Future` / `Promise` | `co_future.h` | Owns one result or exception and its lifetime. Uses `WaitRecord` to suspend or complete a wait; must not manipulate Context chains, stacks, backend events, or execution queues. |
| `CoCond` | `co_cond.h/.cpp` | Owns condition waiters and notification order. Keep waiter nodes, timer records, and list operations in the implementation; expose `Signal`, `Broadcast`, and `Timedwait`. |
| `async` / `Task` | `co_async.h`, `task.h` | Reuses the existing callable-to-Task wrapping and `schedule()` entry. `async` connects a task to a Promise; do not introduce another executor layer. |
| `WaitRecord` | `internal/wait.h`, implementation in `co_routine.cpp` | Coordinates one suspension, idempotent completion, and cleanup before resumption. Keep queue links private and accessible only to the authorized runtime and list implementation. |
| poll semantics | `internal/poll.h/.cpp` | `PollWait` serves `co_poll` and hooked `poll`. `FdWatcher` provides persistent single-reader/single-writer waiting over `EpollCtx` without per-wait `::poll(0)` probes or filter churn. On macOS, `WaitForReadableSocket` takes an echo socket directly to the shared backend wait after `read` returns `EAGAIN`. The module owns fd merging, registration/rollback, result mapping, and result counting. |
| I/O backend | `internal/io_backend.h/.cpp` | `EpollCtx` owns one kernel queue and its registration/result storage, including both one-shot (`add`/`del`) and persistent (`watchAttach`/`watchUpdate`/`watchDetach`) watches. Hide epoll/kqueue details behind poll event masks and opaque payloads. Do not place timers or coroutine ready queues here. |
| Timers | `internal/timer_queue.h` | `Timeout` owns deadlines, time-wheel placement, and `active_count_` (`empty()` fast path). `TakeAll` returns only expired items and retains future deadlines internally; `Remove` encapsulates unlinking. No platform events or coroutine resumption logic. |
| Event adapters | `internal/event.h` | `IoSource` and `WaitTimer` translate I/O readiness and timer expiry into wait completion. Keep this coordination outside the backend and pure timer implementation. |
| Context / stack | `internal/context.h/.cpp`, `internal/coctx.h/.cpp`, `internal/coctx_swap.S`, `internal/stack.h` | Saves/restores platform execution state and provides stack RAII. The execution layer explicitly supplies both sides of `RoutineContext::Switch`; Context must not read Worker or scheduler state. |
| System-call hooks | `co_hook_sys_call.cpp`, `internal/hook_state.h` | Adapts native calls to coroutine behavior. Owns real-function resolution, retry rules (skipping redundant `::poll(0)` after `EAGAIN` via `detail::PollWait`), and fd metadata synchronization via a flat lock-free-read atomic table (`read_word`/`write_word`) + 64-way striped write mutexes with cached `SO_TYPE` and `SO_RCVLOWAT`. Never retain borrowed entries or suspend while holding a lock. |

## Dependencies and Public Header Boundaries

The following arrows describe runtime collaboration, not a literal include graph:

```text
async -> Task / schedule -> ThreadEnv
ThreadWorker / Coroutine lifecycle -> ThreadEnv
Future / Promise / CoCond / PollWait / FdWatcher -> WaitRecord -> ThreadEnv
co_poll / hooked poll -> PollWait -> EpollCtx
FdWatcher -> EpollCtx
macOS echo read after EAGAIN -> WaitForReadableSocket -> EpollCtx / WaitRecord
CoCond / PollWait / FdWatcher -> WaitTimer -> ThreadEnv's Timeout
ThreadEnv -> RoutineContext / EpollCtx / Timeout
```

- `co_routine.h`: retain common Coroutine methods and existing environment entry
  points; keep concrete Context, stack, execution flags, and queue storage in
  `.cpp` implementations. Do not restore the removed runtime accessors as public
  methods.
- `thread_worker.h`: retain the constructor, destructor, and `run_loop()` driver;
  do not expose Context switching or duplicate runtime state.
- `co_future.h`: retain template result logic and the narrow waiting interface.
  Its current dependency is `internal/wait.h -> internal/co_link.h`: `wait()`
  creates a `WaitRecord` on the stack, so it needs the complete type. The link
  fields are private, but compile-time/layout coupling remains. Do not describe
  this as a forward-declaration-only dependency or add allocation/another wrapper
  solely to remove the include.
- `co_cond.h`: expose condition methods and an opaque `Impl`; keep list nodes and
  timer layouts out of the public header.
- `co_async.h` and `task.h`: continue using the existing Task and scheduling
  interfaces. Make required includes explicit instead of relying on accidental
  transitive includes.
- `detail::CoroutineEnvs` is still declared in `co_routine.h` and returns a mutable
  reference to internal hook state. Treat it as an internal hook access point,
  not a supported application API. The `detail` namespace is a usage convention,
  not access control; do not claim that every internal access point is hidden.

## Waiting and Reclamation Contracts

- A wait registers its event/timer sources before suspension. Completion is
  idempotent and queues a suspended waiter without directly resuming it.
  `ThreadEnv` collects the whole I/O batch, processes expired timers, detaches
  sources, and only then resumes ready coroutines. Preserve this ordering to avoid
  events referring to records destroyed by an earlier resumption.
- Timer-wheel filtering and reinsertion stay inside `Timeout`; the event loop
  only converts expired records into wait completion. Timer extraction and
  completion-queue registration must not allocate memory.
- Caller-owned coroutines may be reset/freed only in their owning thread and
  only before starting or after ending. A suspended coroutine still owns a live
  stack. The main coroutine cannot be freed; resetting it is a no-op.
- Task coroutines are owned by `ThreadEnv`. Task execution and destruction must
  finish before the coroutine reports completion. `ThreadEnv::Resume` registers
  the ended coroutine after switching back to its caller's stack, without
  allocating or yielding; `Reap` performs deletion. Task destructors may suspend
  or drive nested work, so do not reclaim their active stacks.
- Future/Promise and CoCond operations are confined to one thread. A Future has
  at most one active waiter and must remain alive and unmoved while waiting;
  moving/destroying a waiting Future terminates the process. A ready Future can
  be read on the main coroutine; waiting for a pending result there throws
  `std::logic_error`. Consumed/moved-from Futures reject further result access or
  waiting. Destroying a Promise before it has produced a result completes its
  Future with a broken-promise exception.
- A CoCond must outlive its waiters. `run_loop(false)` processes runnable work;
  it does not guarantee that all pending waits have completed. There is no
  cancellation mechanism that unwinds suspended stacks at thread exit: complete
  active coroutines before their owning thread exits.
- Keep these behavior contracts close to the public APIs when updating their
  comments, particularly Future waiting and `run_loop(false)` semantics.

## Architecture Evidence and Verification

- Architecture diagram: [architecture.html](architecture.html) (layered runtime and echo wait diagrams).
- Detailed runtime design and evidence index: [docs/runtime-architecture.md](docs/runtime-architecture.md) (the startup contract in this file also applies to examples and tests).
- Design decisions:
  - [Coroutine-managed receive limits](DECISIONS.md#coroutine-managed-receive-limits) (`MSG_WAITALL`, raised `SO_RCVLOWAT`)
  - [Coroutine-managed priority I/O](DECISIONS.md#coroutine-managed-priority-io) (`MSG_OOB`, `POLLPRI`)
  - [Echo TCP read waits on macOS](DECISIONS.md#echo-tcp-read-waits-on-macos) (`WaitForReadableSocket`)
  - [Native ARM64 context switching and persistent `FdWatcher`](DECISIONS.md#native-arm64-context-switching-and-persistent-fdwatcher) (`coctx_swap.S`, `FdWatcher`, batched kqueue watches)
  - [Stack-top x86_64 context switching with FP control-word isolation](DECISIONS.md#stack-top-x86_64-context-switching-with-fp-control-word-isolation) (`internal/coctx_swap.S`, `internal/coctx.h/.cpp`)
  - [Low-latency runtime pool, monotonic EventLoop, and lock-free hook table](DECISIONS.md#low-latency-runtime-pool-monotonic-eventloop-and-lock-free-hook-table) (`ConfigureCoroutinePool`, `SetEventLoopOptions`, monotonic `GetTickNS`/`GetTickUS`/`GetTickMS`, empty-timer fast path, flat atomic hook fd table, `FdWatcher` echo migration)
- Known implementation and documentation gaps:
  - Legacy Make (`co.mk`) still forces `USE_UCONTEXT=1` on Darwin arm64, whereas CMake builds (`CMakeLists.txt`) use native ARM64 `internal/coctx_swap.S`.
  - When timers are armed, `ThreadEnv::EventLoop` still clamps waiting to 1 ms because `Timeout` uses a flat 60,000-slot (~960 KiB) timing wheel without an O(1) next-deadline query (Phase 2 candidate).
  - Allocation-failure paths are not exhaustively covered beyond existing boundary tests.
- Test coverage pointers:
  - Boundary, lifetime, hook, Darwin `fcntl` forwarding, and multi-thread concurrency: `test/test_runtime_boundaries.cpp`
  - Backend failure/rollback paths: `test/test_io_backend.cpp`; connection results: `test/test_connect.cpp`
  - Public APIs, lifecycle/ABI context isolation, and async: `test/test_public_api.cpp`, `test/test_co_routine.cpp`, `test/test_co_async.cpp`
  - Poll duplicate-fd, `FdWatcher`, and ARM64 FP context switching: `test/test_co_poll.cpp`; opt-in Linux risk probes: `test/risk/`
- Verification commands:
  - For public-header changes, verify that affected headers compile independently and inspect their transitive includes. For waiting/scheduling changes, exercise completion, cleanup, suspended lifetime, and task-destructor reentrancy paths.
  - Run `make test` to verify CMake strict-warning builds (`-Werror`), CTest (including `lint_self_test`), `.clang-format`, and `.clang-tidy`; use `make format` and `make lint` for standalone formatting/lint checks, and `make test-asan`, `make test-ubsan`, `make test-tsan`, or `make test-sanitizers` when changing memory, concurrency, or low-level runtime paths. Do not treat a passing test suite as proof that all implementation details are hidden.
