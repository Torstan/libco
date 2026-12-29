# Libco Examples

Build examples from the repository root using legacy Make (outputs under `example/`) or CMake (outputs under `build/`):

```bash
make examples
# or
make build
```

| Binary | Concept | Arguments | Minimal command |
| --- | --- | --- | --- |
| `example_cond` | Producer/consumer coordination with `CoCond` | none | `./example/example_cond` |
| `example_echosvr` | Coroutine echo server (`co::FdWatcher` or `--hook-blocking`) | `ip port task_count worker_count [--busy-poll-us=N] [--idle-wait-ms=N] [--hook-blocking] [--quiet]` | `./example/example_echosvr 0.0.0.0 8080 100 4` |
| `example_echocli` | Coroutine echo client with QPS & latency percentiles | `ip port conns_per_worker worker_count [--busy-poll-us=N] [--idle-wait-ms=N] [--warmup=S] [--duration=S] [--hook-blocking]` | `./example/example_echocli 127.0.0.1 8080 10 4 --warmup=1 --duration=3` |
| `example_poll` | Coroutine-aware `poll` over many sockets | `ip port [ip port ...]` | `./example/example_poll 127.0.0.1 8080` |
| `example_setenv` | Coroutine-local environment hook behavior | none | `./example/example_setenv` |
| `example_thread` | Event loops in multiple pthreads | `thread_count` | `./example/example_thread 4` |

For the client and poll examples, start a compatible server first, such as
`example_echosvr`.

When adapting these examples, follow the `fork()`-before-threads startup order
in [README.md#process-and-thread-lifecycle](../README.md#process-and-thread-lifecycle).
`example_echosvr` and `example_echocli` default to persistent `co::FdWatcher` waits over nonblocking TCP sockets (with optional `--busy-poll-us` / `--idle-wait-ms` tuning and `--hook-blocking` to exercise coroutine-managed blocking syscalls). See [DECISIONS.md#low-latency-runtime-pool-monotonic-eventloop-and-lock-free-hook-table](../DECISIONS.md#low-latency-runtime-pool-monotonic-eventloop-and-lock-free-hook-table).
