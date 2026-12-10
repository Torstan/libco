# Design decisions

## Coroutine-managed receive limits

Accepted on 2026-12-08. The socket hook rejects `MSG_WAITALL` and rejects
ordinary nonempty stream reads when `SO_RCVLOWAT` exceeds one. The
[compatibility notes](README.md#compatibility-notes) specify the affected calls
and error.

Emulating `MSG_WAITALL` required the hook to accumulate bytes across wakeups
and decide when to return a partial result. With a raised receive low-water
mark, a short read may also complete before the socket reports poll readiness.
Polling and checking the queued byte count only before suspension missed that
case when the byte arrived later on macOS.

The hook checks the socket's current low-water mark at read time because callers
can configure it before enabling hooks. Applications that need a complete
message can accumulate ordinary reads and handle EOF or timeout themselves.
Revisit these limits if an application requires transparent emulation and the
behavior can be verified across the supported socket backends.

## Coroutine-managed priority I/O

Accepted on 2026-12-08. Coroutine-managed `recv` and `recvfrom` reject
`MSG_OOB`. For a nonzero timeout, `co_poll` and hooked `poll` reject
`POLLPRI` on any nonnegative fd, even when another requested event is ready.
Both return `-1` with `errno = EOPNOTSUPP` before suspending. Native receive
paths and zero-timeout polling keep their platform semantics.

Supporting TCP urgent data required a separate receive wait and a third
kqueue filter. The read and write filters on the mainline cover the ordinary
socket operations. Revisit this boundary if an application needs to suspend a
coroutine until priority data arrives.

## Echo TCP read waits on macOS

Accepted on 2026-12-09. After `read` returns `EAGAIN`, the echo client and
server use an internal read wait for their nonblocking TCP sockets. The waiting
coroutine owns the socket, is its sole reader, uses the default `SO_RCVLOWAT`,
and keeps the fd open until the wait completes. On macOS, the internal entry
registers `EVFILT_READ` directly through the existing backend and `WaitRecord`.
Registration checks whether data arrived between the failed read and the wait.

With 400 connections and 8-byte requests, the native readiness probe found the
socket ready in fewer than 0.2% of measured read waits. Bypassing it removes
one system call per wait. The public `co_poll` and hooked `poll` entries use
the native probe to preserve readiness and error semantics for general
descriptors. On other platforms, the echo read wait uses `co_poll`.

Revisit this boundary if the echo sockets gain multiple readers or configurable
receive low-water marks. The internal entry can return to `co_poll` at one site.

## Native ARM64 context switching and persistent `FdWatcher`

Accepted on 2026-12-10. On ARM64 (including Apple Silicon macOS), `libco` now
uses native assembly `coctx_swap` (`internal/coctx_swap.S`) saving callee-saved
general-purpose registers (`x19`–`x30`), `sp`, and floating-point registers
(`d8`–`d15`) instead of POSIX `swapcontext`. In addition, `co::FdWatcher`
provides per-thread persistent registration over `EpollCtx` (`watchAttach`,
`watchUpdate`, `watchDetach`) for single-reader / single-writer nonblocking
descriptors, batching kqueue filter changes into `EpollCtx::wait()` and lazily
disabling filters only when an event fires without an active waiter.

Under depth-1 TCP proxy workloads on macOS arm64, `co_poll` spent ~50% of worker
time in its pre-wait `::poll(..., 0)` probe, ~12% in per-wait `kevent(EV_ADD)` /
`kevent(EV_DELETE)` and hash-table churn, and ~14% in `swapcontext` syscalls
(`sigprocmask`, `__sigaltstack`, `__getrlimit`). Replacing `swapcontext` with
native `coctx_swap` and exposing `FdWatcher` keeps the coroutine execution model
intact while eliminating those per-wait syscalls. General `co_poll` and hooked
`poll` keep their existing semantics and rollback tests unchanged.

Revisit if `FdWatcher` needs multiple concurrent waiters for the same direction
on one descriptor or cross-thread cancellation.
