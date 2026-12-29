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

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <stack>
#include <thread>
#include <vector>

#include "co_routine.h"
#include "thread_worker.h"

using namespace co;

namespace {

struct ServerConfig {
  EventLoopOptions loop_opts{};
  bool hook_blocking{false};
  bool quiet{false};
};

class Worker;

struct task_t {
  Coroutine* co{nullptr};
  Worker* worker{nullptr};
  int fd{-1};
  FdWatcher watcher;
};

ServerConfig g_config{};
thread_local std::stack<task_t*> g_readwrite;
thread_local int g_listen_fd = -1;

int SetNonBlock(int sock) {
  int flags = fcntl(sock, F_GETFL, 0);
  if (flags < 0) return -1;
  flags |= O_NONBLOCK;
  flags |= O_NDELAY;
  return fcntl(sock, F_SETFL, flags);
}

void CloseTask(task_t* task) {
  if (task->fd < 0) return;
  task->watcher.detach();
  close(task->fd);
  task->fd = -1;
}

bool WriteAllFdWatcher(task_t* task, const char* buf, int len) {
  int written = 0;
  while (written < len) {
    ssize_t ret = write(task->fd, buf + written, static_cast<size_t>(len - written));
    if (ret > 0) {
      written += static_cast<int>(ret);
      continue;
    }
    if (ret == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      short revents = 0;
      int wret = task->watcher.waitWrite(task->fd, 1000, &revents);
      if (wret <= 0 || (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
      continue;
    }
    return false;
  }
  return true;
}

bool WriteAllHookBlocking(int fd, const char* buf, int len) {
  int written = 0;
  while (written < len) {
    ssize_t ret = write(fd, buf + written, static_cast<size_t>(len - written));
    if (ret > 0) {
      written += static_cast<int>(ret);
      continue;
    }
    if (ret == -1 && errno == EINTR) continue;
    return false;
  }
  return true;
}

void readwrite_routine(task_t* task);

class Worker {
 private:
  int worker_id_;
  int notify_fds_[2]{-1, -1};
  std::mutex mutex_;
  std::list<int> pending_fds_;
  std::atomic<bool> has_pending_fds_{false};

 public:
  explicit Worker(int worker_id) : worker_id_(worker_id) {
    if (pipe(notify_fds_) == 0) {
      SetNonBlock(notify_fds_[0]);
      SetNonBlock(notify_fds_[1]);
    }
  }

  ~Worker() {
    if (notify_fds_[0] >= 0) close(notify_fds_[0]);
    if (notify_fds_[1] >= 0) close(notify_fds_[1]);
  }

  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  int take_pending_fd() {
    if (!has_pending_fds_.load(std::memory_order_acquire)) return -1;
    std::lock_guard<std::mutex> lock(mutex_);
    if (pending_fds_.empty()) {
      has_pending_fds_.store(false, std::memory_order_release);
      return -1;
    }
    int fd = pending_fds_.front();
    pending_fds_.pop_front();
    if (pending_fds_.empty()) {
      has_pending_fds_.store(false, std::memory_order_release);
    }
    if (!g_config.quiet) {
      printf("fd %d on work id %d\n", fd, worker_id_);
    }
    return fd;
  }

  void dispatch_fd(int fd) {
    bool need_notify = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      need_notify = pending_fds_.empty();
      pending_fds_.push_back(fd);
      has_pending_fds_.store(true, std::memory_order_release);
    }
    if (need_notify && notify_fds_[1] >= 0) {
      const char byte = 1;
      ssize_t ignored = write(notify_fds_[1], &byte, 1);
      (void)ignored;
    }
  }

  void reap_fds() {
    if (g_readwrite.empty()) return;
    if (!has_pending_fds_.load(std::memory_order_acquire)) return;

    std::list<int> pending_fds;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_fds.swap(pending_fds_);
      has_pending_fds_.store(false, std::memory_order_release);
    }
    if (pending_fds.empty()) return;

    while (!pending_fds.empty() && !g_readwrite.empty()) {
      int fd = pending_fds.front();
      if (!g_config.quiet) {
        printf("fd %d on work id %d\n", fd, worker_id_);
      }
      pending_fds.pop_front();
      task_t* task = g_readwrite.top();
      g_readwrite.pop();
      task->fd = fd;
      co_resume(task->co);
    }
    if (!pending_fds.empty()) {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_fds_.splice(pending_fds_.begin(), pending_fds);
      has_pending_fds_.store(true, std::memory_order_release);
    }
  }

  void reap_fds_routine() {
    FdWatcher notify_watcher;
    char drain_buf[64];
    for (;;) {
      reap_fds();
      if (notify_fds_[0] >= 0) {
        while (read(notify_fds_[0], drain_buf, sizeof(drain_buf)) > 0) {
        }
        if (has_pending_fds_.load(std::memory_order_acquire) && !g_readwrite.empty()) {
          continue;
        }
        notify_watcher.waitRead(notify_fds_[0], -1);
      } else {
        co_poll(nullptr, 0, 1);
      }
    }
  }

  void run(int co_cnt) {
    ThreadEnv::Init();
    if (!ThreadEnv::SetEventLoopOptions(g_config.loop_opts)) {
      fprintf(stderr, "invalid event loop options: idle_wait_ms=%d busy_poll_us=%d\n",
              g_config.loop_opts.idle_wait_ms, g_config.loop_opts.busy_poll_us);
      _exit(1);
    }
    CoroutinePoolOptions pool_opts{};
    pool_opts.max_cached = static_cast<size_t>(co_cnt) + 2;
    pool_opts.prewarm_count = static_cast<size_t>(co_cnt) + 1;
    if (!ThreadEnv::ConfigureCoroutinePool(pool_opts)) {
      fprintf(stderr, "failed to configure coroutine pool\n");
      _exit(1);
    }

    std::vector<std::unique_ptr<task_t>> tasks;
    tasks.reserve(static_cast<size_t>(co_cnt));
    for (int i = 0; i < co_cnt; ++i) {
      auto task = std::make_unique<task_t>();
      task_t* raw = task.get();
      raw->worker = this;
      raw->co = co_create([raw]() { readwrite_routine(raw); });
      tasks.push_back(std::move(task));
      co_resume(raw->co);
    }

    Coroutine* reap_co = co_create([this]() { reap_fds_routine(); });
    co_resume(reap_co);

    ThreadWorker tw(worker_id_);
    tw.run_loop();
  }
};

void readwrite_routine(task_t* task) {
  if (g_config.hook_blocking) {
    co_enable_hook_sys();
  }

  char buf[1024 * 16];
  for (;;) {
    if (task->fd < 0) {
      int queued_fd = task->worker ? task->worker->take_pending_fd() : -1;
      if (queued_fd >= 0) {
        task->fd = queued_fd;
      } else {
        g_readwrite.push(task);
        co_yield_ct();
        continue;
      }
    }

    int fd = task->fd;
    if (g_config.hook_blocking) {
      for (;;) {
        ssize_t ret = read(fd, buf, sizeof(buf));
        if (ret > 0) {
          if (WriteAllHookBlocking(fd, buf, static_cast<int>(ret))) continue;
        } else if (ret == -1 && errno == EINTR) {
          continue;
        }
        CloseTask(task);
        break;
      }
    } else {
      for (;;) {
        ssize_t ret = read(fd, buf, sizeof(buf));
        if (ret > 0) {
          if (WriteAllFdWatcher(task, buf, static_cast<int>(ret))) continue;
        } else if (ret == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          short revents = 0;
          if (task->watcher.waitRead(fd, -1, &revents) > 0 &&
              ((revents & POLLIN) != 0 || (revents & (POLLERR | POLLHUP | POLLNVAL)) == 0)) {
            continue;
          }
        }
        CloseTask(task);
        break;
      }
    }
  }
}

std::vector<Worker*> g_workers;

void accept_routine() {
  if (g_config.hook_blocking) {
    co_enable_hook_sys();
  }
  if (!g_config.quiet) {
    printf("accept_routine\n");
    fflush(stdout);
  }
  FdWatcher listen_watcher;
  size_t dispatch_worker_id = 0;
  for (;;) {
    struct sockaddr_in addr{};
    socklen_t len = sizeof(addr);

    int fd = g_config.hook_blocking
                 ? co_accept(g_listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &len)
                 : accept(g_listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &len);
    if (fd < 0) {
      if (errno == EINTR) continue;
      listen_watcher.waitRead(g_listen_fd, 1000);
      continue;
    }
    if (g_config.hook_blocking) {
      // On Darwin/BSD, accept() inherits O_NONBLOCK from a nonblocking listener; clear the user
      // O_NONBLOCK view while hooks are enabled so read()/write() remain coroutine-managed.
      int flags = fcntl(fd, F_GETFL, 0);
      if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
      }
      // Clear timeout so idle persistent connections do not time out at the 1s default.
      struct timeval zero_tv{0, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &zero_tv, sizeof(zero_tv));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &zero_tv, sizeof(zero_tv));
    } else {
      SetNonBlock(fd);
    }
    size_t worker_sz = g_workers.size();
    if (!g_config.quiet) {
      printf("dispatch fd %d to worker_id:%zu\n", fd, dispatch_worker_id);
    }
    g_workers[dispatch_worker_id]->dispatch_fd(fd);
    dispatch_worker_id = (dispatch_worker_id + 1) % worker_sz;
  }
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

int CreateTcpSocket(unsigned short port, const char* ip, bool reuse) {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd >= 0 && port != 0) {
    if (reuse) {
      int reuse_addr = 1;
      setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr));
    }
    struct sockaddr_in addr{};
    SetAddr(ip, port, addr);
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
      close(fd);
      return -1;
    }
  }
  return fd;
}

}  // namespace

int main(int argc, char* argv[]) {
  struct sigaction sa{};
  sa.sa_handler = SIG_IGN;
  sigaction(SIGPIPE, &sa, nullptr);
  if (argc < 5) {
    printf(
        "Usage:\n"
        "example_echosvr [IP] [PORT] [TASK_COUNT] [WORKER_COUNT] "
        "[--busy-poll-us=N] [--idle-wait-ms=N] [--hook-blocking] [--quiet]\n");
    return -1;
  }
  const char* ip = argv[1];
  int port = static_cast<int>(strtol(argv[2], nullptr, 10));
  int cnt = static_cast<int>(strtol(argv[3], nullptr, 10));
  int proccnt = static_cast<int>(strtol(argv[4], nullptr, 10));
  if (cnt <= 0 || proccnt <= 0) {
    fprintf(stderr, "TASK_COUNT and WORKER_COUNT must be positive\n");
    return -1;
  }

  for (int i = 5; i < argc; ++i) {
    if (strncmp(argv[i], "--busy-poll-us=", 15) == 0) {
      g_config.loop_opts.busy_poll_us = static_cast<int>(strtol(argv[i] + 15, nullptr, 10));
    } else if (strncmp(argv[i], "--idle-wait-ms=", 15) == 0) {
      g_config.loop_opts.idle_wait_ms = static_cast<int>(strtol(argv[i] + 15, nullptr, 10));
    } else if (strcmp(argv[i], "--hook-blocking") == 0) {
      g_config.hook_blocking = true;
    } else if (strcmp(argv[i], "--quiet") == 0) {
      g_config.quiet = true;
    }
  }

  g_listen_fd = CreateTcpSocket(static_cast<unsigned short>(port), ip, true);
  if (g_listen_fd < 0) {
    printf("Port %d is in use\n", port);
    return -1;
  }
  if (listen(g_listen_fd, 1024) < 0) {
    printf("listen %d %s:%d failed: %s\n", g_listen_fd, ip, port, strerror(errno));
    close(g_listen_fd);
    return -1;
  }
  if (!g_config.quiet) {
    printf("listen %d %s:%d\n", g_listen_fd, ip, port);
    fflush(stdout);
  }

  SetNonBlock(g_listen_fd);
  g_workers.reserve(static_cast<size_t>(proccnt));

  for (int k = 0; k < proccnt; ++k) {
    auto* w = new Worker(k);
    g_workers.push_back(w);
    std::thread([w, cnt]() { w->run(cnt); }).detach();
  }

  Coroutine* accept_co = co_create([]() { accept_routine(); });
  co_resume(accept_co);

  ThreadWorker main_worker(-1);
  main_worker.run_loop();
  return 0;
}
