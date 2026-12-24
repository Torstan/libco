# Design decisions

Decision status is tracked separately from implementation and verification (`Accepted` records adoption of a choice, not completion across every build path or platform). Existing headings and anchors are kept stable.

## Coroutine-managed receive limits

- **Status:** Accepted (2026-12-08)
- **Implementation & verification:** Implemented in `co_hook_sys_call.cpp`; covered by `hook_rejects_waitall` and `hook_rejects_stream_rcvlowat` in `test/test_runtime_boundaries.cpp`. Affected calls and `EOPNOTSUPP` semantics are documented in [README.md#compatibility-notes](README.md#compatibility-notes).
- **Context & choice:** The socket hook rejects `MSG_WAITALL` (including `MSG_PEEK | MSG_WAITALL`) and rejects ordinary nonempty stream reads when `SO_RCVLOWAT` exceeds one, returning `-1` with `errno = EOPNOTSUPP` before waiting or consuming data. The hook checks the socket's current low-water mark at read time because callers can configure it before enabling hooks.
- **Rationale:** Emulating `MSG_WAITALL` required accumulating bytes across wakeups and deciding when to return partial results. With a raised receive low-water mark, a short read may also complete before the socket reports poll readiness; polling and checking queued byte counts only before suspension missed bytes arriving later on macOS. Applications needing a complete message can accumulate ordinary reads and handle EOF or timeout themselves.
- **Relevant alternatives:** (1) Emulate `MSG_WAITALL` and custom `SO_RCVLOWAT` loops inside the hook; (2) silently ignore `MSG_WAITALL` / low-water marks and return short reads, breaking caller expectations. Both were rejected in favor of failing fast with `EOPNOTSUPP`.
- **Reversal cost:** Medium. Lifting the restriction requires implementing accumulation/readiness handling in `co_hook_sys_call.cpp` and verifying consistent behavior on both kqueue and epoll.
- **Revisit conditions:** Revisit if an application requires transparent `MSG_WAITALL` or raised-`SO_RCVLOWAT` emulation and the behavior can be verified across all supported socket backends.

## Coroutine-managed priority I/O

- **Status:** Accepted (2026-12-08)
- **Implementation & verification:** Implemented in `co_hook_sys_call.cpp` and `internal/poll.cpp`; covered by `hook_rejects_msg_oob` and `poll_rejects_priority_wait` in `test/test_runtime_boundaries.cpp`. User-facing behavior is documented in [README.md#compatibility-notes](README.md#compatibility-notes).
- **Context & choice:** Coroutine-managed `recv` and `recvfrom` reject `MSG_OOB`. For a nonzero timeout, `co_poll` and hooked `poll` reject `POLLPRI` on any nonnegative fd, even when another requested event is ready. Both return `-1` with `errno = EOPNOTSUPP` before suspending. Native receive paths and zero-timeout polling keep their platform semantics.
- **Rationale:** Supporting TCP urgent data required a separate receive wait and a third kqueue filter. The read and write filters on the mainline cover ordinary socket operations without adding a third event path.
- **Relevant alternatives:** (1) Add `EVFILT_EXCEPT` / `EPOLLPRI` registration and separate OOB receive-wait plumbing across `EpollCtx`, `PollWait`, and socket hooks; (2) silently drop `POLLPRI` when registering waits. Rejected to avoid extra backend complexity or silent event loss.
- **Reversal cost:** Medium. Requires extending `EpollCtx` (`internal/io_backend.cpp`), `PollWait` (`internal/poll.cpp`), and hooked receive paths plus cross-platform OOB/urgent-data tests.
- **Revisit conditions:** Revisit if an application needs to suspend a coroutine until priority/urgent data arrives.

## Echo TCP read waits on macOS

- **Status:** Accepted (2026-12-09)
- **Implementation & verification:** Implemented via `WaitForReadableSocket` in `internal/poll.h/.cpp`, used by `example/example_echocli.cpp` and `example/example_echosvr.cpp`; covered by `owned_socket_read_wait` in `test/test_runtime_boundaries.cpp`.
- **Context & choice:** After `read` returns `EAGAIN`, the echo client and server use an internal read wait for their nonblocking TCP sockets. The waiting coroutine owns the socket, is its sole reader, uses the default `SO_RCVLOWAT`, and keeps the fd open until the wait completes. On macOS, the internal entry registers `EVFILT_READ` directly through `EpollCtx` and `WaitRecord`; registration checks whether data arrived between the failed read and the wait. On other platforms, the echo read wait uses `co_poll`.
- **Rationale:** With 400 connections and 8-byte requests, the native readiness probe found the socket ready in fewer than 0.2% of measured read waits. Bypassing it removes one system call per wait while public `co_poll` and hooked `poll` keep the native probe to preserve readiness and error semantics for general descriptors.
- **Relevant alternatives:** (1) Keep `co_poll` in the echo examples (retains one unnecessary `::poll(0)` syscall per wait); (2) remove the native readiness probe from `co_poll` globally (breaks general descriptor readiness and error semantics).
- **Reversal cost:** Low. The internal entry can return to `co_poll` at one call site in `internal/poll.cpp`.
- **Revisit conditions:** Revisit if the echo sockets gain multiple concurrent readers or configurable receive low-water marks, or if the echo examples migrate to `co::FdWatcher`.

## Native ARM64 context switching and persistent `FdWatcher`

- **Status:** Accepted (2026-12-10)
- **Implementation & verification:** Implemented in `internal/coctx_swap.S`, `internal/coctx.h/.cpp`, `CMakeLists.txt`, `co_routine.h`, `internal/io_backend.h/.cpp`, and `internal/poll.cpp`; covered by `test_fd_watcher_and_fp_context` in `test/test_co_poll.cpp`. **Build-path gap:** CMake builds (`CMakeLists.txt`) enable native ARM64 `coctx_swap`, whereas legacy Make (`co.mk`) still forces `USE_UCONTEXT=1` on Darwin arm64.
- **Context & choice:** On ARM64 (including Apple Silicon macOS), `libco` uses native assembly `coctx_swap` (`internal/coctx_swap.S`) saving callee-saved general-purpose registers (`x19`–`x30`), `sp`, and floating-point registers (`d8`–`d15`) instead of POSIX `swapcontext`. In addition, `co::FdWatcher` provides per-thread persistent registration over `EpollCtx` (`watchAttach`, `watchUpdate`, `watchDetach`) for single-reader/single-writer nonblocking descriptors, batching kqueue filter changes into `EpollCtx::wait()` and lazily disabling filters only when an event fires without an active waiter.
- **Rationale:** Under depth-1 TCP proxy workloads on macOS arm64, `co_poll` spent ~50% of worker time in its pre-wait `::poll(..., 0)` probe, ~12% in per-wait `kevent(EV_ADD)` / `kevent(EV_DELETE)` and hash-table churn, and ~14% in `swapcontext` syscalls (`sigprocmask`, `__sigaltstack`, `__getrlimit`). Native `coctx_swap` and `FdWatcher` preserve the coroutine execution model while eliminating those per-wait syscalls, leaving general `co_poll` and hooked `poll` semantics and rollback tests unchanged.
- **Relevant alternatives:** (1) Keep POSIX `ucontext` on ARM64 and optimize only poll paths (leaves `swapcontext` syscall overhead); (2) alter `co_poll` to cache persistent kernel registrations implicitly per fd (complicates close/dup/fd-reuse tracking and rollback semantics for arbitrary descriptors).
- **Reversal cost:** Low for `coctx_swap` (re-enabling `USE_UCONTEXT` in `CMakeLists.txt` restores `swapcontext`); medium for `FdWatcher` once external callers depend on the public class in `co_routine.h`.
- **Revisit conditions:** Revisit if `FdWatcher` needs multiple concurrent waiters for the same direction on one descriptor, cross-thread cancellation, or if legacy `co.mk` should be aligned with CMake on Darwin arm64.
