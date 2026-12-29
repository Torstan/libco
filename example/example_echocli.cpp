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

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#include "co_routine.h"
#include "internal/util.h"
#include "thread_worker.h"

using namespace co;

namespace {

struct EndPoint {
  const char* ip{nullptr};
  unsigned short port{0};
};

struct ClientConfig {
  EventLoopOptions loop_opts{};
  int warmup_sec{0};
  int duration_sec{0};
  bool hook_blocking{false};
};

// Fixed-memory multi-resolution latency histogram (zero heap allocation in hot path):
//   [0, 1000 us):       0.1 us (100 ns) step   -> 10,000 buckets
//   [1 ms, 10 ms):      1 us step              ->  9,000 buckets
//   [10 ms, 100 ms):    10 us step             ->  9,000 buckets
//   [100 ms, 1000 ms):  100 us step            ->  9,000 buckets
//   >= 1000 ms:         overflow bucket        ->      1 bucket
struct LatencyHistogram {
  static constexpr size_t kB0 = 10000;
  static constexpr size_t kB1 = 9000;
  static constexpr size_t kB2 = 9000;
  static constexpr size_t kB3 = 9000;
  static constexpr size_t kTotalBuckets = kB0 + kB1 + kB2 + kB3 + 1;

  uint64_t count{0};
  uint64_t sum_ns{0};
  uint64_t max_ns{0};
  std::vector<uint32_t> buckets;

  LatencyHistogram() : buckets(kTotalBuckets, 0) {}

  static size_t BucketIndex(uint64_t ns) {
    if (ns < 1000000ULL) {
      return static_cast<size_t>(ns / 100ULL);
    }
    if (ns < 10000000ULL) {
      return kB0 + static_cast<size_t>((ns - 1000000ULL) / 1000ULL);
    }
    if (ns < 100000000ULL) {
      return kB0 + kB1 + static_cast<size_t>((ns - 10000000ULL) / 10000ULL);
    }
    if (ns < 1000000000ULL) {
      return kB0 + kB1 + kB2 + static_cast<size_t>((ns - 100000000ULL) / 100000ULL);
    }
    return kTotalBuckets - 1;
  }

  static double BucketUpperUs(size_t idx, uint64_t exact_max_ns) {
    if (idx < kB0) return static_cast<double>(idx + 1) * 0.1;
    if (idx < kB0 + kB1) return 1000.0 + static_cast<double>(idx - kB0 + 1);
    if (idx < kB0 + kB1 + kB2) return 10000.0 + static_cast<double>(idx - kB0 - kB1 + 1) * 10.0;
    if (idx < kB0 + kB1 + kB2 + kB3) {
      return 100000.0 + static_cast<double>(idx - kB0 - kB1 - kB2 + 1) * 100.0;
    }
    return static_cast<double>(exact_max_ns) / 1000.0;
  }

  void Record(uint64_t ns) {
    ++count;
    sum_ns += ns;
    if (ns > max_ns) max_ns = ns;
    ++buckets[BucketIndex(ns)];
  }

  void MergeFrom(const LatencyHistogram& other) {
    count += other.count;
    sum_ns += other.sum_ns;
    if (other.max_ns > max_ns) max_ns = other.max_ns;
    for (size_t i = 0; i < kTotalBuckets; ++i) {
      buckets[i] += other.buckets[i];
    }
  }

  double PercentileUs(double q) const {
    if (count == 0) return 0.0;
    uint64_t target = static_cast<uint64_t>(std::ceil(q * static_cast<double>(count)));
    if (target == 0) target = 1;
    if (target > count) target = count;
    uint64_t seen = 0;
    for (size_t i = 0; i < kTotalBuckets; ++i) {
      seen += buckets[i];
      if (seen >= target) {
        double upper = BucketUpperUs(i, max_ns);
        double max_us = static_cast<double>(max_ns) / 1000.0;
        return upper < max_us ? upper : max_us;
      }
    }
    return static_cast<double>(max_ns) / 1000.0;
  }
};

struct alignas(64) WorkerStats {
  uint64_t succ_cnt{0};
  uint64_t fail_cnt{0};
  uint64_t mismatch_cnt{0};
  LatencyHistogram hist;
  std::atomic<uint64_t> live_succ{0};
  std::atomic<uint64_t> live_fail{0};
};

enum RunPhase : uint8_t {
  kWarmup = 0,
  kMeasure = 1,
  kStop = 2,
};

ClientConfig g_config{};
std::atomic<uint8_t> g_phase{kMeasure};
std::vector<std::unique_ptr<WorkerStats>> g_worker_stats;

int SetNonBlock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void SetAddr(const char* ip, unsigned short port, struct sockaddr_in& addr) {
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  in_addr_t ip_val = 0;
  if (!ip || '\0' == *ip || strcmp(ip, "0") == 0 || strcmp(ip, "0.0.0.0") == 0 ||
      strcmp(ip, "*") == 0) {
    ip_val = htonl(INADDR_ANY);
  } else {
    ip_val = inet_addr(ip);
  }
  addr.sin_addr.s_addr = ip_val;
}

bool WriteAllFdWatcher(int fd, FdWatcher& watcher, const char* buf, size_t len) {
  size_t written = 0;
  while (written < len) {
    ssize_t ret = write(fd, buf + written, len - written);
    if (ret > 0) {
      written += static_cast<size_t>(ret);
      continue;
    }
    if (ret == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      short revents = 0;
      int wret = watcher.waitWrite(fd, 1000, &revents);
      if (wret <= 0 || (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
      continue;
    }
    return false;
  }
  return true;
}

bool WriteAllHookBlocking(int fd, const char* buf, size_t len) {
  size_t written = 0;
  while (written < len) {
    ssize_t ret = write(fd, buf + written, len - written);
    if (ret > 0) {
      written += static_cast<size_t>(ret);
      continue;
    }
    if (ret == -1 && errno == EINTR) continue;
    return false;
  }
  return true;
}

struct ClientConn {
  EndPoint ep;
  WorkerStats* stats{nullptr};
  int* active_coros{nullptr};
};

void readwrite_routine(ClientConn* conn) {
  if (g_config.hook_blocking) {
    co_enable_hook_sys();
  }

  constexpr size_t kSendBufSize = 8;
  const char payload[kSendBufSize] = "sarlmol";
  char buf[kSendBufSize];
  int fd = -1;
  FdWatcher watcher;

  auto close_conn = [&]() {
    if (fd >= 0) {
      watcher.detach();
      close(fd);
      fd = -1;
    }
  };

  auto record_fail = [&]() {
    if (g_phase.load(std::memory_order_relaxed) == kMeasure) {
      ++conn->stats->fail_cnt;
      if (g_config.duration_sec <= 0) {
        conn->stats->live_fail.fetch_add(1, std::memory_order_relaxed);
      }
    }
  };

  while (g_phase.load(std::memory_order_relaxed) != kStop) {
    if (fd < 0) {
      fd = socket(PF_INET, SOCK_STREAM, 0);
      if (fd < 0) {
        record_fail();
        co_poll(nullptr, 0, 1);
        continue;
      }
      if (!g_config.hook_blocking && SetNonBlock(fd) != 0) {
        close_conn();
        record_fail();
        continue;
      }

      struct sockaddr_in addr{};
      SetAddr(conn->ep.ip, conn->ep.port, addr);
      int ret = connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
      if (ret < 0 && (errno == EALREADY || errno == EINPROGRESS)) {
        short revents = 0;
        int wret = watcher.waitWrite(fd, 200, &revents);
        int err = 0;
        socklen_t socklen = sizeof(err);
        if (wret <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &socklen) == -1 || err != 0) {
          close_conn();
          record_fail();
          continue;
        }
      } else if (ret < 0) {
        close_conn();
        record_fail();
        co_poll(nullptr, 0, 1);
        continue;
      }

      if (g_config.hook_blocking) {
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      }
    }

    while (g_phase.load(std::memory_order_relaxed) != kStop) {
      const int start_phase = g_phase.load(std::memory_order_relaxed);
      const uint64_t t0 = (start_phase == kMeasure && g_config.duration_sec > 0) ? GetTickNS() : 0;

      const bool write_ok = g_config.hook_blocking
                                ? WriteAllHookBlocking(fd, payload, kSendBufSize)
                                : WriteAllFdWatcher(fd, watcher, payload, kSendBufSize);
      if (!write_ok) {
        close_conn();
        record_fail();
        break;
      }

      size_t received = 0;
      bool read_ok = true;
      while (received < kSendBufSize) {
        ssize_t ret = read(fd, buf + received, kSendBufSize - received);
        if (ret > 0) {
          received += static_cast<size_t>(ret);
          continue;
        }
        if (g_config.hook_blocking) {
          if (ret == -1 && errno == EINTR) continue;
          read_ok = false;
          break;
        }
        if (ret == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          short revents = 0;
          int wret = watcher.waitRead(fd, 1000, &revents);
          if (wret > 0 && ((revents & POLLIN) != 0 || (revents & (POLLERR | POLLHUP)) == 0)) {
            continue;
          }
        }
        read_ok = false;
        break;
      }

      if (!read_ok) {
        close_conn();
        record_fail();
        break;
      }

      const int end_phase = g_phase.load(std::memory_order_relaxed);
      if (memcmp(buf, payload, kSendBufSize) != 0) {
        if (end_phase == kMeasure) ++conn->stats->mismatch_cnt;
        close_conn();
        record_fail();
        break;
      }

      if (start_phase == kMeasure && end_phase == kMeasure) {
        ++conn->stats->succ_cnt;
        if (g_config.duration_sec > 0) {
          conn->stats->hist.Record(GetTickNS() - t0);
        } else {
          conn->stats->live_succ.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  }

  close_conn();
  --(*conn->active_coros);
}

int stop_when_all_done(void* arg) { return *static_cast<int*>(arg) <= 0 ? -1 : 0; }

}  // namespace

int main(int argc, char* argv[]) {
  if (argc < 5) {
    printf(
        "Usage:\n"
        "example_echocli [IP] [PORT] [CONNS_PER_WORKER] [WORKER_COUNT] "
        "[--busy-poll-us=N] [--idle-wait-ms=N] [--warmup=S] [--duration=S] [--hook-blocking]\n");
    return -1;
  }

  EndPoint endpoint{};
  endpoint.ip = argv[1];
  endpoint.port = static_cast<unsigned short>(strtol(argv[2], nullptr, 10));
  int cnt = static_cast<int>(strtol(argv[3], nullptr, 10));
  int proccnt = static_cast<int>(strtol(argv[4], nullptr, 10));
  if (cnt <= 0 || proccnt <= 0) {
    fprintf(stderr, "CONNS_PER_WORKER and WORKER_COUNT must be positive\n");
    return -1;
  }

  for (int i = 5; i < argc; ++i) {
    if (strncmp(argv[i], "--busy-poll-us=", 15) == 0) {
      g_config.loop_opts.busy_poll_us = static_cast<int>(strtol(argv[i] + 15, nullptr, 10));
    } else if (strncmp(argv[i], "--idle-wait-ms=", 15) == 0) {
      g_config.loop_opts.idle_wait_ms = static_cast<int>(strtol(argv[i] + 15, nullptr, 10));
    } else if (strncmp(argv[i], "--warmup=", 9) == 0) {
      g_config.warmup_sec = static_cast<int>(strtol(argv[i] + 9, nullptr, 10));
    } else if (strncmp(argv[i], "--duration=", 11) == 0) {
      g_config.duration_sec = static_cast<int>(strtol(argv[i] + 11, nullptr, 10));
    } else if (strcmp(argv[i], "--hook-blocking") == 0) {
      g_config.hook_blocking = true;
    }
  }

  struct sigaction sa{};
  sa.sa_handler = SIG_IGN;
  sigaction(SIGPIPE, &sa, nullptr);

  g_phase.store(g_config.duration_sec > 0 ? kWarmup : kMeasure, std::memory_order_release);

  g_worker_stats.reserve(static_cast<size_t>(proccnt));
  std::vector<std::thread> threads;
  threads.reserve(static_cast<size_t>(proccnt));

  for (int k = 0; k < proccnt; ++k) {
    g_worker_stats.push_back(std::make_unique<WorkerStats>());
    WorkerStats* stats = g_worker_stats.back().get();
    threads.emplace_back([k, cnt, endpoint, stats]() {
      ThreadEnv::Init();
      if (!ThreadEnv::SetEventLoopOptions(g_config.loop_opts)) {
        fprintf(stderr, "invalid event loop options: idle_wait_ms=%d busy_poll_us=%d\n",
                g_config.loop_opts.idle_wait_ms, g_config.loop_opts.busy_poll_us);
        _exit(1);
      }
      CoroutinePoolOptions pool_opts{};
      pool_opts.max_cached = static_cast<size_t>(cnt);
      pool_opts.prewarm_count = static_cast<size_t>(cnt);
      if (!ThreadEnv::ConfigureCoroutinePool(pool_opts)) {
        fprintf(stderr, "failed to configure coroutine pool\n");
        _exit(1);
      }

      int active_coros = cnt;
      std::vector<ClientConn> conns(static_cast<size_t>(cnt));
      std::vector<Coroutine*> coros;
      coros.reserve(static_cast<size_t>(cnt));
      for (int i = 0; i < cnt; ++i) {
        conns[static_cast<size_t>(i)] = {endpoint, stats, &active_coros};
        ClientConn* c = &conns[static_cast<size_t>(i)];
        Coroutine* co = co_create([c]() { readwrite_routine(c); });
        coros.push_back(co);
        co->Resume();
      }
      if (g_config.duration_sec > 0) {
        co_eventloop(stop_when_all_done, &active_coros);
        for (Coroutine* co : coros) co_free(co);
      } else {
        ThreadWorker worker(k);
        worker.run_loop();
      }
    });
  }

  if (g_config.duration_sec > 0) {
    if (g_config.warmup_sec > 0) {
      std::this_thread::sleep_for(std::chrono::seconds(g_config.warmup_sec));
    }
    const uint64_t t_start = GetTickNS();
    g_phase.store(kMeasure, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::seconds(g_config.duration_sec));
    g_phase.store(kStop, std::memory_order_release);
    const uint64_t t_end = GetTickNS();

    for (auto& t : threads) t.join();

    LatencyHistogram merged;
    uint64_t total_succ = 0;
    uint64_t total_fail = 0;
    uint64_t total_mismatch = 0;
    for (const auto& ws : g_worker_stats) {
      total_succ += ws->succ_cnt;
      total_fail += ws->fail_cnt;
      total_mismatch += ws->mismatch_cnt;
      merged.MergeFrom(ws->hist);
    }
    const double elapsed_sec = static_cast<double>(t_end - t_start) / 1e9;
    const double qps = elapsed_sec > 0.0 ? static_cast<double>(total_succ) / elapsed_sec : 0.0;
    const double avg_us =
        merged.count > 0
            ? (static_cast<double>(merged.sum_ns) / static_cast<double>(merged.count)) / 1000.0
            : 0.0;
    const double max_us = static_cast<double>(merged.max_ns) / 1000.0;
    printf(
        "RESULT elapsed_s=%.3f qps=%.1f avg_us=%.2f p50_us=%.2f p99_us=%.2f p999_us=%.2f "
        "p9999_us=%.2f max_us=%.2f succ=%llu fail=%llu mismatch=%llu\n",
        elapsed_sec, qps, avg_us, merged.PercentileUs(0.50), merged.PercentileUs(0.99),
        merged.PercentileUs(0.999), merged.PercentileUs(0.9999), max_us,
        static_cast<unsigned long long>(total_succ), static_cast<unsigned long long>(total_fail),
        static_cast<unsigned long long>(total_mismatch));
    return (total_fail == 0 && total_mismatch == 0 && total_succ > 0) ? 0 : 1;
  }

  uint64_t last_us = GetTickUS();
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const uint64_t now_us = GetTickUS();
    const uint64_t delta_us = now_us - last_us;
    last_us = now_us;
    uint64_t succ_cnt = 0;
    uint64_t fail_cnt = 0;
    for (auto& ws : g_worker_stats) {
      succ_cnt += ws->live_succ.exchange(0, std::memory_order_relaxed);
      fail_cnt += ws->live_fail.exchange(0, std::memory_order_relaxed);
    }
    if (delta_us > 0) {
      printf("time delta %.2lf qps %llu Succ Cnt %llu Fail Cnt %llu\n",
             static_cast<double>(delta_us) / 1000000.0,
             static_cast<unsigned long long>(succ_cnt * 1000000ULL / delta_us),
             static_cast<unsigned long long>(succ_cnt), static_cast<unsigned long long>(fail_cnt));
    }
  }
  return 0;
}
