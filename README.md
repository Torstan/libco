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

## Benchmarks

### Environment and Methodology

- **Hardware & OS:** Apple M5 Max (`arm64`, 18 cores: 6 performance + 12 efficiency), macOS 26.5 (Darwin 25.5.0, `kqueue`, default unpinned OS scheduler), measured on loopback (`127.0.0.1`).
- **Compiler & Build:** Apple clang 21.0.0 (`-std=c++17`), CMake `RelWithDebInfo` (`-O2 -g`), native ARM64 `internal/coctx_swap.S`, system allocator (measured on commit `a7bed95`).
- **Measurement Protocol:**
  - `example_echocli` records per-request 8-byte TCP echo RTT using per-worker cache-line-aligned stats (no shared atomic counter contention), monotonic `CLOCK_UPTIME_RAW` (~42 ns resolution), a fixed-memory multi-resolution histogram (0.1 µs steps below 1 ms, 1 µs steps from 1–10 ms), and full-payload `memcmp` verification.
  - Each configuration runs **5 rounds** with **1 s warmup + 3 s measurement** (`--warmup=1 --duration=3`) on fresh ports; all numbers below are 5-round medians with `[min–max]` QPS ranges and **0 failures / 0 payload mismatches** across every round.
  - Reproducible commands (using `build/example_echosvr` and `build/example_echocli`):

```bash
# Persistent co::FdWatcher path (example: 128 connections = 2 workers x 64 conns)
./build/example_echosvr 127.0.0.1 23400 128 2 --quiet --idle-wait-ms=1 --busy-poll-us=200
./build/example_echocli 127.0.0.1 23400 64 2 --warmup=1 --duration=3 --idle-wait-ms=1 --busy-poll-us=200

# Coroutine-managed blocking syscall hook path (64 connections = 2 workers x 32 conns)
./build/example_echosvr 127.0.0.1 23700 128 2 --quiet --hook-blocking --idle-wait-ms=1
./build/example_echocli 127.0.0.1 23700 32 2 --warmup=1 --duration=3 --hook-blocking --idle-wait-ms=1
```

### TCP Echo (`co::FdWatcher` Default Path)

| Concurrency | EventLoop Mode | QPS median `[min–max]` | avg (µs) | p50 (µs) | p99 (µs) | p99.9 (µs) | p99.99 (µs) | max (µs) |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **1 conn** (1w + 1w, pure RTT) | `idle_wait_ms=1` | 70,656 `[70.2k–71.3k]` | 14.12 | 13.60 | 23.40 | 36.60 | 64.10 | 135.83 |
| | `busy_poll_us=200` | 76,655 `[76.4k–77.2k]` | 13.02 | 11.50 | 24.80 | 42.30 | 79.10 | 139.50 |
| **32 conns** (2w × 16c) | `idle_wait_ms=1` | 331,031 `[319.4k–335.6k]` | 96.64 | 92.60 | 216.00 | 337.50 | 476.70 | 1,034.83 |
| | `busy_poll_us=200` | 324,113 `[300.9k–327.5k]` | 98.70 | 95.50 | 206.70 | 316.30 | 429.70 | 607.92 |
| **128 conns** (2w × 64c) | `idle_wait_ms=1` | 357,587 `[355.8k–359.0k]` | 357.89 | 351.60 | 583.20 | 767.60 | 952.50 | 1,244.12 |
| | `busy_poll_us=200` | 357,096 `[356.9k–357.4k]` | 358.38 | 352.80 | 567.80 | 715.70 | 889.10 | 1,167.79 |

### TCP Echo (`--hook-blocking` Syscall Hook Path)

| Concurrency | EventLoop Mode | QPS median `[min–max]` | avg (µs) | p50 (µs) | p99 (µs) | p99.9 (µs) | p99.99 (µs) | max (µs) |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **1 conn** (1w + 1w, pure RTT) | `idle_wait_ms=1` | 65,589 `[65.1k–65.8k]` | 15.22 | 15.30 | 22.90 | 31.90 | 56.10 | 136.17 |
| **64 conns** (2w × 32c) | `idle_wait_ms=1` | 319,587 `[316.4k–320.3k]` | 200.22 | 196.40 | 304.10 | 395.90 | 463.10 | 570.50 |
| | `busy_poll_us=200` | 318,206 `[317.5k–320.4k]` | 201.09 | 197.10 | 302.30 | 395.60 | 519.60 | 790.54 |

### Coroutine Pool Microbenchmark (`co_create` + `co_resume` + `co_free`)

Measured over 100,000 iterations per round across 5 rounds with `ThreadEnv::ConfigureCoroutinePool({8, 8, 64 KiB})` (64-byte-aligned pre-faulted stacks), counting steady-state `operator new` calls:

| Workload | Throughput median `[min–max]` | avg (µs) | p99 (µs) | p99.9 (µs) | p99.99 (µs) | max (µs) | Steady-state `operator new` |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Pooled `create/resume/free` | 22.99M ops/s `[17.15M–23.93M]` | 0.043 | 0.042 | 0.083 | 0.167 | 4.792 | 0 |

### Measured Limiter and Scope Notes

- **Profiling (separate uncounted `sample` runs on `example_echosvr`):**
  - On the 128-connection `co::FdWatcher` path, **99.4%** of CPU samples are in XNU kernel loopback TCP syscalls (`kevent` 35.1%, `read` 33.0%, `write` 31.3%); all `libco` user-space code combined accounts for **0.61%**.
  - On the 64-connection `--hook-blocking` path, **0.46%** of CPU samples are in `libco` user-space code (0% in `::poll(0)` or `getsockopt`), with the remainder in kernel `kevent`/`__recvfrom`/`write`.
- **Platform caveat:** Results above reflect unpinned macOS `arm64` loopback (`kqueue`), where OS preemption under `busy_poll_us=200` can slightly raise 1-connection p99.9 (`42.3` vs. `36.6` µs) while lowering 1-connection p50 (`11.50` µs) and 128-connection p99.99 (`889.10` µs). Production Linux `x86_64` deployments (`epoll`, isolated/pinned cores, `SO_BUSY_POLL`) should be benchmarked on target hardware to tune `busy_poll_us`.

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
