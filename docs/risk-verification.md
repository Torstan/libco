# Risk Verification Ledger

Snapshot date: 2026-05-08 (Linux x86_64 historical ledger)

This table preserves the 2026-05-08 Linux x86_64 risk-probe snapshot and is not
a live cross-platform status board. For current verification gates (`make test`,
`make lint`, `make test-sanitizers`), see
[README.md#test-and-lint](../README.md#test-and-lint) and
[AGENTS.md#architecture-evidence-and-verification](../AGENTS.md#architecture-evidence-and-verification).
Reproduction commands and probe status definitions are documented in
[docs/risk-reproduction.md](risk-reproduction.md).

Status values: `not run`, `confirmed`, `not reproduced`, `needs environment`,
`documented boundary`, `candidate regression`.

| Risk ID | Priority | Scenario | Command | Status | Evidence |
| --- | --- | --- | --- | --- | --- |
| P0-HOOK-FD-RACE | P0 | Global hook fd table race and UAF | `scripts/risk/run_tsan.sh` | needs environment | `logs/risk/P0-HOOK-FD-RACE.tsan.log`: hooked socket creation failed in sandbox; aggregate `run_tsan.sh` exits nonzero while `P1-COND-CROSS-THREAD` is documented as a single-thread design boundary |
| P0-HOOK-CLOSE-STALE | P0 | `close()` leaves stale hook metadata when hook is disabled | `make risk-check` | needs environment | `timeout 20s test/risk/build/test_hook_syscall_semantics`: socket failed with `EPERM`; child exited status 2 |
| P0-POLL-SAME-FD | P0 | Two coroutines poll the same fd | `make risk-check`; `scripts/risk/run_strace_poll.sh` | not reproduced | Fixed by `5e5e569`/`ca5d032`; `timeout 20s test/risk/build/test_poll_semantics` exits 0; `timeout 30s make risk-check`: all poll records are `not reproduced`; strace remains environment-limited when ptrace is denied |
| P0-HOOK-ALLOC-FD-LEAK | P0 | Hook metadata allocation failure leaks fd | `make risk-diagnose` | not reproduced | `timeout 30s make risk-diagnose`: `hooked_fd=-1 fd_count_before=102404 fd_count_after=102404` |
| P0-RESUME-ENDED | P0 | Resume ended coroutine | `make risk-check` | not reproduced | Fixed by `294ab24`; `timeout 20s test/risk/build/test_lifecycle_boundaries`: child exited status 0; `timeout 30s make risk-check`: P0 resume-ended record is `not reproduced` |
| P1-POLL-ZERO-TIMEOUT | P1 | `co_poll(timeout=0)` semantics | `make risk-check` | not reproduced | Fixed by `4e44aa2`/`32d93ec`; `timeout 20s test/risk/build/test_poll_semantics`: child exited status 0; `timeout 30s make risk-check`: P1 record is `not reproduced` |
| P1-POLL-FD-SEMANTICS | P1 | Invalid, closed, and regular fd polling semantics | `make risk-check` | not reproduced | Fixed by `4e44aa2`/`32d93ec`; `timeout 20s test/risk/build/test_poll_semantics`: closed fd and regular fd match system `poll` return/revents; `timeout 30s make risk-check`: P1 records are `not reproduced` |
| P1-CONNECT-ERRNO | P1 | Hooked `connect()` errno behavior | `make risk-check` | needs environment | `timeout 20s test/risk/build/test_hook_syscall_semantics`: bind local port failed with `EPERM`; child exited status 2 |
| P1-SETSOCKOPT-INVALID | P1 | Invalid timeout `setsockopt()` arguments | `make risk-check` | needs environment | `timeout 20s test/risk/build/test_hook_syscall_semantics`: socket creation failed with `EPERM`; child exited status 2 |
| P1-ENV-LEAK | P1 | Coroutine private environment leak | `scripts/risk/run_asan_lsan.sh` | needs environment | `timeout 60s scripts/risk/run_asan_lsan.sh` runs `diag_leaks_and_boundaries asan-leak-only`; `logs/risk/P1-leaks.asan-lsan.log`: wrapper appends structured `needs environment` after LeakSanitizer fatal |
| P1-THREADENV-LEAK | P1 | Per-thread `ThreadEnv` leak | `make risk-diagnose` | not reproduced | Fixed by `504bcdb`/`6fdf213`; `timeout 10s test/risk/build-threadenv/diag_leaks_and_boundaries leak-only`: `fd_count_before=7 fd_count_after=7`; `timeout 30s make risk-diagnose`: ThreadEnv leak record is `not reproduced` |
| P1-COND-CROSS-THREAD | P1 | `CoCond` cross-thread signal | `make risk-diagnose` | documented boundary | `timeout 10s test/risk/build/diag_leaks_and_boundaries cond-only`: child terminated by signal 11; by design, libco coroutines and `CoCond` execute within one thread and `CoCond` does not support cross-thread signaling |
| P1-FUTURE-NO-CONTEXT | P1 | `Future::get()` and `Future::wait()` outside coroutine context | `make risk-check` | not reproduced | Fixed by `b871db1`; risk probe tightened by `d5524b7`/`f6b80ac`; `timeout 20s test/risk/build/test_lifecycle_boundaries`: both paths catch semantic `std::logic_error`; `timeout 30s make risk-check`: future no-context record is `not reproduced` |
| P1-PROMISE-ABANDONED | P1 | Abandoned promise behavior | `make risk-check` | not reproduced | Fixed by `01df2a2`; `timeout 20s test/risk/build/test_lifecycle_boundaries`: future catches broken-promise exception; `timeout 30s make risk-check`: abandoned promise record is `not reproduced` |
| P1-COROUTINE-THROW | P1 | Exception crossing coroutine boundary | `make risk-check` | not reproduced | Fixed by `1dc880c`; `timeout 20s test/risk/build/test_lifecycle_boundaries`: child exited status 0 for throw probe; `timeout 30s make risk-check`: coroutine throw record is `not reproduced` |
| P1-ALLOC-FAILURE | P1 | Allocation failure safety | `make risk-diagnose` | not reproduced | Fixed by `df37828`/`bde5dc5`/`cb7829a`/`6911a88`; `timeout 10s test/risk/build/diag_leaks_and_boundaries alloc-only`: `co_create returned nullptr with errno=ENOMEM`; `timeout 30s make risk-diagnose`: allocation failure record is `not reproduced` |
| P2-IDLE-CPU | P2 | Event loop idle CPU | `make risk-diagnose` | not reproduced | `timeout 30s make risk-diagnose`: `cpu_us=1614 duration_ms=200` |
| P2-LONG-TIMEOUT | P2 | Timeout wheel long-timeout behavior | `make risk-diagnose` | needs environment | `timeout 30s make risk-diagnose`: manual long-duration run excluded from short diagnostic binary |
| P2-RUN-LOOP-CLEANUP | P2 | `run_loop(false)` final cleanup | `make risk-diagnose` | not reproduced | `timeout 30s make risk-diagnose`: `destructed_after_first=3 destructed_after_second=3` |
| P2-SCHEDULE-THREAD-LOCAL | P2 | `schedule()` thread-local boundary | `make risk-diagnose` | documented boundary | `timeout 30s make risk-diagnose`: cross-thread scheduled task did not run (`ran=0`) |
| P2-PLATFORM-GUARD | P2 | Platform and ABI guard | manual inspection | documented boundary | Manual inspection: `Makefile`, `CMakeLists.txt`, and `test/risk/Makefile` force `-m64`; no configure-time architecture guard beyond platform-specific linker flags |

## Dated Clarifications

- **2026-12-25 (`P2-PLATFORM-GUARD`):** The row above reflects the 2026-05-08 snapshot. Since commit `a059873` (2026-12-10), `CMakeLists.txt` restricts `-m64` to non-Apple `x86_64`/`amd64` and enables native ARM64 assembly context switching (`internal/coctx_swap.S`), falling back to `USE_UCONTEXT` on other architectures. Legacy `co.mk` still adds `-m64` on non-Darwin and sets `USE_UCONTEXT=1` on Darwin arm64. See [DECISIONS.md#native-arm64-context-switching-and-persistent-fdwatcher](../DECISIONS.md#native-arm64-context-switching-and-persistent-fdwatcher).
