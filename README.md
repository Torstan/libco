# Libco

Libco is a small C++17 coroutine library inspired by Tencent's original libco.
This repository provides stackful coroutines, coroutine-aware polling and socket
hooks, a simple condition primitive, and a small Future/Promise async layer.

The current tree keeps the legacy `co_*` API names for compatibility and also
exposes C++ classes such as `co::Coroutine`, `co::CoCond`, `co::Future`,
`co::Promise`, and `co::ThreadWorker`.

## Public API Groups

| Area | Main headers | Main names |
| --- | --- | --- |
| Coroutine lifecycle | `co_routine.h` | `co_create`, `co_resume`, `co_yield_ct`, `co_free`, `co::Coroutine`, `co::ThreadEnv::ConfigureCoroutinePool` |
| Event loop and polling | `co_routine.h` | `co_poll`, `co_eventloop`, `co::FdWatcher`, `co::ThreadEnv::SetEventLoopOptions`, hooked `poll` |
| Socket hooks | `co_routine.h` | `co_enable_hook_sys`, `co_disable_hook_sys`, `co_set_env_list`, `co_accept` |
| Conditions | `co_cond.h` | `co::CoCond::Signal`, `Broadcast`, `Timedwait` |
| Async tasks | `co_async.h`, `co_future.h` | `co::async`, `co::Future`, `co::Promise` |
| Worker loop | `thread_worker.h` | `co::ThreadWorker::run_loop` |

## Process and Thread Lifecycle

The supported startup order is:

```text
Single-threaded process: fork, if needed
  -> Each process: create worker threads, if needed
    -> Each execution thread: initialize its own ThreadEnv
      -> Create and run coroutines
```

Complete all `fork()` calls before creating worker threads. Initialize coroutine
environments within the threads that will execute their coroutines; a
single-threaded application may use its main thread.

After any thread initializes a coroutine environment, `fork()` is unsupported
throughout the process. This includes initialization performed implicitly by
coroutine or scheduling APIs. Disabling hooks, finishing coroutines, or
terminating worker threads does not restore fork support.

Avoiding coroutine initialization alone is not sufficient to make a later
multi-threaded `fork()` safe: `close()`, `fcntl()`, and `setsockopt(SO_RCVLOWAT)`
can acquire the hook fd metadata locks even when hooks are disabled and no
coroutine environment exists. A child could inherit a locked mutex whose owning
thread no longer exists.

Applications are responsible for following this startup order. Libco does not
detect violations or recover inherited runtime state after an unsupported fork.
Tests that fork must keep the parent single-threaded and free of coroutine
environments, then initialize any threads and coroutine environments in the child.

## Build

Using Make:

```bash
make all
```

Using CMake:

```bash
cmake -S . -B build
cmake --build build
```

### macOS

Native Apple Silicon (arm64 Darwin) builds are supported for the library,
examples, and tests. CMake builds (`make build`, `make test`, sanitizer targets)
use the native ARM64 assembly context switch (`internal/coctx_swap.S`), whereas
the legacy in-tree Make path (`co.mk`, `make all` / `make check`) still defaults
to `USE_UCONTEXT=1` on Darwin arm64. Both paths use the kqueue-backed `EpollCtx`
event loop layer.

## Test and Lint

Using legacy Make (in-tree build):

```bash
make check
```

Using CMake + CTest + Lint (requires Bash, Python 3, `clang-format`, and `clang-tidy`; on macOS install LLVM via `brew install llvm`, on Linux via `apt install clang-tidy`):

```bash
make test
```

`make test` configures and builds `build/` with strict compiler warnings (`-Werror`) and `compile_commands.json`, runs all CTest targets (including `lint_self_test`), and runs `make lint` (`.clang-format` check + `.clang-tidy` static analysis across root, `internal/`, `test/`, and `example/`).

Run formatting or lint checks standalone:

```bash
make format
make lint
```

Run ASan, UBSan, and TSan builds and full CTest suites (using isolated `build-asan`, `build-ubsan`, and `build-tsan` directories; CMake also accepts `-DLIBCO_SANITIZER=asan|ubsan|asan_ubsan|tsan`):

```bash
make test-asan
make test-ubsan
make test-tsan
make test-sanitizers
```

Using CMake directly:

```bash
cmake -S . -B build
cmake --build build
cd build && ctest --output-on-failure
```

On macOS, the supported test targets are the CTest / `make check` suites and sanitizer targets above. The `risk-check` and `risk-diagnose` targets remain Linux-oriented diagnostics in this phase.

## Examples

Examples live in `example/`. See `example/README.md` for each binary, the concept
it demonstrates, and a minimal command.

## Feature Status

| Feature | Status in this repository |
| --- | --- |
| Stackful coroutine create/resume/yield | Implemented and tested |
| Coroutine-aware `poll` and socket hooks | Implemented and covered by examples/tests |
| Persistent per-thread `co::FdWatcher` | Implemented and tested by `test/test_co_poll.cpp`; used by echo examples |
| Thread-local coroutine pool & busy-poll `EventLoopOptions` | Implemented (`ThreadEnv::ConfigureCoroutinePool`, `SetEventLoopOptions`) and tested by `test/test_runtime_boundaries.cpp` |
| Native ARM64 assembly context switch | Implemented in CMake builds (`co.mk` still uses `ucontext` on Darwin arm64) |
| Duplicate fd behavior in hooked `poll` | Tested by `test/test_co_poll.cpp` |
| Coroutine condition primitive | Implemented and demonstrated by `example_cond` |
| Future/Promise async helper | Implemented and tested by `test/test_co_async.cpp` |
| Echo server/client examples | Implemented in `example_echosvr` and `example_echocli` |
| CGI, mysqlclient, ssl, gethostbyname adapters | Not provided in this repository |
| Shared-stack/copy-stack examples | Not provided in this repository |

## Compatibility Notes

Coroutine-managed `recv` and `recvfrom` reject `MSG_OOB` and `MSG_WAITALL`,
including `MSG_PEEK | MSG_WAITALL`. On stream sockets, coroutine-managed
`read`, `recv`, and `recvfrom` also reject ordinary, nonzero-length reads when
the socket's current `SO_RCVLOWAT` is greater than one. These calls return
`-1` with `errno = EOPNOTSUPP` before waiting or consuming data.
Calls that bypass coroutine handling, including `MSG_DONTWAIT` and
user-configured `O_NONBLOCK`, use native socket semantics.

With a nonzero timeout, `co_poll` and hooked `poll` return `-1` with
`errno = EOPNOTSUPP` if any nonnegative fd requests `POLLPRI`, even when
another requested event is ready. Zero-timeout calls use native readiness.

`co::FdWatcher` is confined to its owning thread and supports at most one active
reader and one active writer on a nonblocking descriptor at a time. Call
`detach()` on the owning thread before closing or reusing the descriptor.

The legacy `co_*` functions remain supported. New code can use the C++ class
interfaces directly where they are clearer, but existing code does not need to
change include paths or public API names.

## Documentation

- Examples and CLI arguments: [example/README.md](example/README.md)
- Repository architecture overview and maintainer contracts: [AGENTS.md](AGENTS.md)
- Design decisions: [DECISIONS.md](DECISIONS.md)
- Layered architecture diagram: [architecture.html](architecture.html)
