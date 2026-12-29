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

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include "co_routine.h"
#include "internal/hook_state.h"
#include "internal/poll.h"
#include "internal/util.h"

using namespace co;

static constexpr int kMaxHookFdCount = 102400;
static constexpr size_t kHookLockStripes = 64;
static constexpr int32_t kDefaultHookTimeoutMs = 1000;

static constexpr uint64_t kTimeoutMask = 0xFFFFFFFFULL;
static constexpr uint64_t kFlagActive = 1ULL << 32;
static constexpr uint64_t kFlagUserNonblock = 1ULL << 33;
static constexpr uint64_t kFlagIsStream = 1ULL << 34;
static constexpr uint64_t kFlagRcvlowatGt1 = 1ULL << 35;

// Flat lock-free-read per-fd metadata table.
// read_word packs: bits 0..31 read_timeout_ms (int32_t), active, user_nonblock, is_stream,
// rcvlowat_gt1.
// write_word packs: bits 0..31 write_timeout_ms (int32_t), active, user_nonblock.
struct FdHookSlot {
  std::atomic<uint64_t> read_word{0};
  std::atomic<uint64_t> write_word{0};
};

struct alignas(64) HookLockStripe {
  std::mutex mu;
};

static FdHookSlot g_hook_fds[kMaxHookFdCount];
static HookLockStripe g_hook_fd_locks[kHookLockStripes];

static inline std::mutex& lock_for_fd(int fd) {
  return g_hook_fd_locks[static_cast<size_t>(fd) & (kHookLockStripes - 1)].mu;
}

static inline uint64_t pack_read_word(int32_t read_timeout_ms, bool active, bool user_nonblock,
                                      bool is_stream, bool rcvlowat_gt1) {
  uint64_t w = static_cast<uint64_t>(static_cast<uint32_t>(read_timeout_ms));
  if (active) w |= kFlagActive;
  if (user_nonblock) w |= kFlagUserNonblock;
  if (is_stream) w |= kFlagIsStream;
  if (rcvlowat_gt1) w |= kFlagRcvlowatGt1;
  return w;
}

static inline uint64_t pack_write_word(int32_t write_timeout_ms, bool active, bool user_nonblock) {
  uint64_t w = static_cast<uint64_t>(static_cast<uint32_t>(write_timeout_ms));
  if (active) w |= kFlagActive;
  if (user_nonblock) w |= kFlagUserNonblock;
  return w;
}

static inline int32_t unpack_timeout_ms(uint64_t word) {
  return static_cast<int32_t>(static_cast<uint32_t>(word & kTimeoutMask));
}

#define DEFINE_SYS_FN(name)                                                                     \
  static decltype(&::name) g_sys_##name = /* NOLINT(bugprone-throwing-static-initialization) */ \
      (decltype(&::name))dlsym(RTLD_NEXT, #name);                                               \
  static inline decltype(&::name) sys_##name() {                                                \
    if (!g_sys_##name) g_sys_##name = (decltype(&::name))dlsym(RTLD_NEXT, #name);               \
    return g_sys_##name;                                                                        \
  }

DEFINE_SYS_FN(socket)
DEFINE_SYS_FN(connect)
DEFINE_SYS_FN(close)
DEFINE_SYS_FN(read)
DEFINE_SYS_FN(write)
DEFINE_SYS_FN(sendto)
DEFINE_SYS_FN(recvfrom)
DEFINE_SYS_FN(send)
DEFINE_SYS_FN(recv)
DEFINE_SYS_FN(poll)
DEFINE_SYS_FN(setsockopt)
DEFINE_SYS_FN(fcntl)
DEFINE_SYS_FN(setenv)
DEFINE_SYS_FN(unsetenv)
DEFINE_SYS_FN(getenv)

static inline bool load_read_word(int fd, uint64_t* out) {
  if (fd < 0 || fd >= kMaxHookFdCount) return false;
  uint64_t w = g_hook_fds[fd].read_word.load(std::memory_order_acquire);
  if ((w & kFlagActive) == 0) return false;
  *out = w;
  return true;
}

static inline bool load_write_word(int fd, uint64_t* out) {
  if (fd < 0 || fd >= kMaxHookFdCount) return false;
  uint64_t w = g_hook_fds[fd].write_word.load(std::memory_order_acquire);
  if ((w & kFlagActive) == 0) return false;
  *out = w;
  return true;
}

static int get_sock_int(int fd, int opt, int fallback) {
  int val = fallback;
  socklen_t len = sizeof(val);
  return getsockopt(fd, SOL_SOCKET, opt, &val, &len) == 0 ? val : fallback;
}

static int register_hooked_fd(int fd, int parent_fd = -1, int known_sock_type = -1) {
  if (fd < 0 || fd >= kMaxHookFdCount) {
    sys_close()(fd);
    errno = ENOMEM;
    return -1;
  }

  int32_t read_timeout_ms = kDefaultHookTimeoutMs;
  int32_t write_timeout_ms = kDefaultHookTimeoutMs;
  bool is_stream = false;
  bool rcvlowat_gt1 = false;

  if (known_sock_type >= 0) {
    int base_type = known_sock_type;
#ifdef SOCK_NONBLOCK
    base_type &= ~SOCK_NONBLOCK;
#endif
#ifdef SOCK_CLOEXEC
    base_type &= ~SOCK_CLOEXEC;
#endif
    is_stream = (base_type == SOCK_STREAM);
    rcvlowat_gt1 = false;
  } else {
    uint64_t parent_read = 0;
    uint64_t parent_write = 0;
    if (parent_fd >= 0 && load_read_word(parent_fd, &parent_read) &&
        load_write_word(parent_fd, &parent_write)) {
      read_timeout_ms = unpack_timeout_ms(parent_read);
      write_timeout_ms = unpack_timeout_ms(parent_write);
      is_stream = (parent_read & kFlagIsStream) != 0;
      rcvlowat_gt1 = (parent_read & kFlagRcvlowatGt1) != 0;
    } else {
      is_stream = (get_sock_int(fd, SO_TYPE, 0) == SOCK_STREAM);
      rcvlowat_gt1 = is_stream && (get_sock_int(fd, SO_RCVLOWAT, 1) > 1);
    }
  }

  {
    std::lock_guard<std::mutex> lock(lock_for_fd(fd));
    int orig_fl = sys_fcntl()(fd, F_GETFL, 0);
    bool user_nonblock = (orig_fl >= 0) && ((orig_fl & O_NONBLOCK) != 0);
    if (orig_fl >= 0) {
      int target_fl = co_is_enable_sys_hook() ? (orig_fl | O_NONBLOCK) : orig_fl;
      if (target_fl != orig_fl) {
        (void)sys_fcntl()(fd, F_SETFL, target_fl);
      }
    }
    g_hook_fds[fd].write_word.store(pack_write_word(write_timeout_ms, true, user_nonblock),
                                    std::memory_order_release);
    g_hook_fds[fd].read_word.store(
        pack_read_word(read_timeout_ms, true, user_nonblock, is_stream, rcvlowat_gt1),
        std::memory_order_release);
  }
  return fd;
}

static inline int timeval_to_ms(const struct timeval& timeout) {
  if ((timeout.tv_sec == 0 && timeout.tv_usec == 0) || timeout.tv_sec < 0 || timeout.tv_usec < 0) {
    return -1;
  }
  long long sec_ms = static_cast<long long>(timeout.tv_sec);
  if (sec_ms > INT_MAX / 1000) return INT_MAX;
  long long total = sec_ms * 1000 + (static_cast<long long>(timeout.tv_usec) + 999) / 1000;
  return total > INT_MAX ? INT_MAX : static_cast<int>(total);
}

static inline bool should_bypass_read(int fd, uint64_t* read_word) {
  return !co_is_enable_sys_hook() || !load_read_word(fd, read_word) ||
         ((*read_word & kFlagUserNonblock) != 0);
}

static inline bool should_bypass_write(int fd, uint64_t* write_word) {
  return !co_is_enable_sys_hook() || !load_write_word(fd, write_word) ||
         ((*write_word & kFlagUserNonblock) != 0);
}

static inline bool should_bypass_recv_flags(int flags) {
  if (flags & MSG_DONTWAIT) return true;
#ifdef MSG_ERRQUEUE
  if (flags & MSG_ERRQUEUE) return true;
#endif
  return false;
}

static int wait_for_fd(int fd, short events, int timeout_ms) {
  struct pollfd pf{fd, events, 0};
  return poll(&pf, 1, timeout_ms);
}

static int already_eagain_probe(struct pollfd* /*fds*/, nfds_t /*nfds*/, int /*timeout*/) {
  return 0;
}

static int wait_for_fd_after_eagain(int fd, short events, int timeout_ms) {
  struct pollfd pf{fd, events, 0};
  if (timeout_ms == 0) return sys_poll()(&pf, 1, 0);
  return co::detail::PollWait(&pf, 1, timeout_ms, already_eagain_probe);
}

static bool remaining_timeout_ms(unsigned long long deadline, int* wait_ms) {
  unsigned long long now = GetTickMS();
  if (now >= deadline) return false;
  unsigned long long remaining = deadline - now;
  *wait_ms =
      remaining > static_cast<unsigned long long>(INT_MAX) ? INT_MAX : static_cast<int>(remaining);
  return true;
}

template <typename ReadOnce>
static ssize_t read_with_retry(int fd, int timeout_ms, bool nonblocking_read_once,
                               ReadOnce read_once) {
  unsigned long long deadline = 0;
  bool has_deadline = false;
  int wait_ms = timeout_ms;
  bool need_wait = !nonblocking_read_once;
  bool tried_once = false;
  for (;;) {
    bool timed_out = false;
    if (need_wait) {
      if (timeout_ms > 0 && !has_deadline) {
        deadline = GetTickMS() + static_cast<unsigned long long>(timeout_ms);
        has_deadline = true;
      }
      int poll_ret = tried_once ? wait_for_fd_after_eagain(fd, POLLIN | POLLERR | POLLHUP, wait_ms)
                                : wait_for_fd(fd, POLLIN | POLLERR | POLLHUP, wait_ms);
      if (poll_ret < 0) return -1;
      timed_out = (poll_ret == 0);
      if (timed_out && !nonblocking_read_once) {
        errno = EAGAIN;
        return -1;
      }
    }
    tried_once = true;
    ssize_t ret = read_once();
    if (ret >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return ret;
    if (timed_out || (has_deadline && !remaining_timeout_ms(deadline, &wait_ms))) {
      errno = EAGAIN;
      return -1;
    }
    need_wait = true;
  }
}

template <typename RecvOnce>
static ssize_t recv_with_hook(int fd, size_t length, int flags, uint64_t read_word,
                              RecvOnce recv_once) {
  if ((flags & (MSG_WAITALL | MSG_OOB)) ||
      (length != 0 && (read_word & kFlagIsStream) != 0 && (read_word & kFlagRcvlowatGt1) != 0)) {
    errno = EOPNOTSUPP;
    return -1;
  }
  return read_with_retry(fd, unpack_timeout_ms(read_word), true,
                         [&] { return recv_once(flags | MSG_DONTWAIT); });
}

template <typename WriteOnce>
static ssize_t write_with_retry(int fd, const void* buffer, size_t length, int timeout_ms,
                                WriteOnce write_once) {
  size_t written = 0;
  ssize_t ret = write_once((const char*)buffer, length);
  if (ret == 0 || (ret < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
    return ret;
  }
  if (ret > 0) written += ret;
  while (written < length) {
    int poll_ret = wait_for_fd_after_eagain(fd, POLLOUT | POLLERR | POLLHUP, timeout_ms);
    if (poll_ret <= 0) {
      if (poll_ret == 0) errno = EAGAIN;
      return written > 0 ? static_cast<ssize_t>(written) : -1;
    }
    ret = write_once((const char*)buffer + written, length - written);
    if (ret <= 0) break;
    written += ret;
  }
  return (ret <= 0 && written == 0) ? ret : static_cast<ssize_t>(written);
}

int socket(int domain, int type, int protocol) {
  if (!co_is_enable_sys_hook()) return sys_socket()(domain, type, protocol);
  int fd = sys_socket()(domain, type, protocol);
  return fd < 0 ? fd : register_hooked_fd(fd, -1, type);
}

namespace co {
int co_accept(int fd, struct sockaddr* addr, socklen_t* len) {
  int cli = accept(fd, addr, len);
  return cli < 0 ? cli : register_hooked_fd(cli, fd);
}
}  // namespace co

int connect(int fd, const struct sockaddr* address, socklen_t address_len) {
  if (!co_is_enable_sys_hook()) return sys_connect()(fd, address, address_len);
  int ret = sys_connect()(fd, address, address_len);
  uint64_t read_word = 0;
  if (!load_read_word(fd, &read_word) || (read_word & kFlagUserNonblock) != 0 ||
      !(ret < 0 && errno == EINPROGRESS)) {
    return ret;
  }

  int pollret = 0;
  for (int i = 0; i < 3; ++i) {  // 25s * 3 = 75s
    pollret = wait_for_fd(fd, POLLOUT | POLLERR | POLLHUP, 25000);
    if (pollret == 1) break;
    if (pollret < 0 && errno != EINTR) return -1;
  }
  if (pollret <= 0) {
    if (pollret == 0) errno = ETIMEDOUT;
    return -1;
  }
  // Error/hangup readiness also carries the connection result in SO_ERROR.
  int err = 0;
  socklen_t errlen = sizeof(err);
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen) < 0) return -1;
  if (err != 0) {
    errno = err;
    return -1;
  }
  errno = 0;
  return 0;
}

int close(int fd) {
  // Descriptor metadata must be retired even when coroutine hooks are disabled.
  if (fd >= 0 && fd < kMaxHookFdCount) {
    std::lock_guard<std::mutex> lock(lock_for_fd(fd));
    g_hook_fds[fd].read_word.store(0, std::memory_order_release);
    g_hook_fds[fd].write_word.store(0, std::memory_order_release);
  }
  return sys_close()(fd);
}

ssize_t read(int fd, void* buf, size_t nbyte) {
  uint64_t read_word = 0;
  if (should_bypass_read(fd, &read_word) || nbyte == 0) {
    return sys_read()(fd, buf, nbyte);
  }
  if ((read_word & kFlagIsStream) != 0) {
    return recv_with_hook(fd, nbyte, 0, read_word,
                          [&](int flags) { return sys_recv()(fd, buf, nbyte, flags); });
  }
  return read_with_retry(fd, unpack_timeout_ms(read_word), false,
                         [&] { return sys_read()(fd, buf, nbyte); });
}

ssize_t write(int fd, const void* buf, size_t nbyte) {
  uint64_t write_word = 0;
  if (should_bypass_write(fd, &write_word)) return sys_write()(fd, buf, nbyte);
  return write_with_retry(fd, buf, nbyte, unpack_timeout_ms(write_word),
                          [&](const char* p, size_t n) { return sys_write()(fd, p, n); });
}

ssize_t sendto(int socket, const void* message, size_t length, int flags,
               const struct sockaddr* dest_addr, socklen_t dest_len) {
  uint64_t write_word = 0;
  if ((flags & MSG_DONTWAIT) || should_bypass_write(socket, &write_word)) {
    return sys_sendto()(socket, message, length, flags, dest_addr, dest_len);
  }
  ssize_t ret = sys_sendto()(socket, message, length, flags, dest_addr, dest_len);
  if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
    wait_for_fd_after_eagain(socket, POLLOUT | POLLERR | POLLHUP, unpack_timeout_ms(write_word));
    ret = sys_sendto()(socket, message, length, flags, dest_addr, dest_len);
  }
  return ret;
}

ssize_t recvfrom(int socket, void* buffer, size_t length, int flags, struct sockaddr* address,
                 socklen_t* address_len) {
  uint64_t read_word = 0;
  if (should_bypass_recv_flags(flags) || should_bypass_read(socket, &read_word)) {
    return sys_recvfrom()(socket, buffer, length, flags, address, address_len);
  }
  return recv_with_hook(socket, length, flags, read_word, [&](int f) {
    return sys_recvfrom()(socket, buffer, length, f, address, address_len);
  });
}

ssize_t send(int socket, const void* buffer, size_t length, int flags) {
  uint64_t write_word = 0;
  if ((flags & MSG_DONTWAIT) || should_bypass_write(socket, &write_word)) {
    return sys_send()(socket, buffer, length, flags);
  }
  return write_with_retry(socket, buffer, length, unpack_timeout_ms(write_word),
                          [&](const char* p, size_t n) { return sys_send()(socket, p, n, flags); });
}

ssize_t recv(int socket, void* buffer, size_t length, int flags) {
  uint64_t read_word = 0;
  if (should_bypass_recv_flags(flags) || should_bypass_read(socket, &read_word)) {
    return sys_recv()(socket, buffer, length, flags);
  }
  return recv_with_hook(socket, length, flags, read_word,
                        [&](int f) { return sys_recv()(socket, buffer, length, f); });
}

int poll(struct pollfd fds[], nfds_t nfds, int timeout) {
  if (!co_is_enable_sys_hook() || timeout == 0) {
    return sys_poll()(fds, nfds, timeout);
  }
  return co::detail::PollWait(fds, nfds, timeout, sys_poll());
}

int setsockopt(int fd, int level, int option_name, const void* option_value, socklen_t option_len) {
  const bool hook_enabled = co_is_enable_sys_hook();
  const bool track_lowat = (level == SOL_SOCKET && option_name == SO_RCVLOWAT);
  const bool track_timeo = hook_enabled && level == SOL_SOCKET &&
                           (option_name == SO_RCVTIMEO || option_name == SO_SNDTIMEO);
  if ((!track_lowat && !track_timeo) || fd < 0 || fd >= kMaxHookFdCount) {
    return sys_setsockopt()(fd, level, option_name, option_value, option_len);
  }
  // Serialize the native update with its cached value and metadata retirement.
  std::lock_guard<std::mutex> lock(lock_for_fd(fd));
  int ret = sys_setsockopt()(fd, level, option_name, option_value, option_len);
  if (ret != 0) return ret;
  uint64_t rw = g_hook_fds[fd].read_word.load(std::memory_order_relaxed);
  if ((rw & kFlagActive) == 0 || !option_value) return ret;
  if (track_lowat && option_len >= sizeof(int)) {
    int lowat = 0;
    std::memcpy(&lowat, option_value, sizeof(int));
    if (lowat > 1) {
      rw |= kFlagRcvlowatGt1;
    } else {
      rw &= ~kFlagRcvlowatGt1;
    }
    g_hook_fds[fd].read_word.store(rw, std::memory_order_release);
  } else if (track_timeo && option_len >= sizeof(struct timeval)) {
    struct timeval tv{};
    std::memcpy(&tv, option_value, sizeof(struct timeval));
    const int32_t ms = timeval_to_ms(tv);
    if (option_name == SO_RCVTIMEO) {
      rw = (rw & ~kTimeoutMask) | static_cast<uint64_t>(static_cast<uint32_t>(ms));
      g_hook_fds[fd].read_word.store(rw, std::memory_order_release);
    } else {
      uint64_t ww = g_hook_fds[fd].write_word.load(std::memory_order_relaxed);
      ww = (ww & ~kTimeoutMask) | static_cast<uint64_t>(static_cast<uint32_t>(ms));
      g_hook_fds[fd].write_word.store(ww, std::memory_order_release);
    }
  }
  return ret;
}

int fcntl(int fildes, int cmd, ...) {
  if (fildes < 0) {
    errno = EBADF;
    return -1;
  }
  va_list arg_list;
  va_start(arg_list, cmd);
  int ret = -1;
  switch (cmd) {
    case F_GETFL: {
      if (fildes < kMaxHookFdCount) {
        std::lock_guard<std::mutex> lock(lock_for_fd(fildes));
        uint64_t rw = g_hook_fds[fildes].read_word.load(std::memory_order_relaxed);
        ret = sys_fcntl()(fildes, F_GETFL);
        if (ret >= 0 && (rw & kFlagActive) != 0 && (rw & kFlagUserNonblock) == 0) {
          ret &= ~O_NONBLOCK;
        }
      } else {
        ret = sys_fcntl()(fildes, F_GETFL);
      }
      break;
    }
    case F_SETFL: {
      int param = va_arg(arg_list, int);
      if (fildes < kMaxHookFdCount) {
        std::lock_guard<std::mutex> lock(lock_for_fd(fildes));
        uint64_t rw = g_hook_fds[fildes].read_word.load(std::memory_order_relaxed);
        const bool active = (rw & kFlagActive) != 0;
        int flag = (co_is_enable_sys_hook() && active) ? (param | O_NONBLOCK) : param;
        ret = sys_fcntl()(fildes, F_SETFL, flag);
        if (ret == 0 && active) {
          uint64_t ww = g_hook_fds[fildes].write_word.load(std::memory_order_relaxed);
          if (param & O_NONBLOCK) {
            rw |= kFlagUserNonblock;
            ww |= kFlagUserNonblock;
          } else {
            rw &= ~kFlagUserNonblock;
            ww &= ~kFlagUserNonblock;
          }
          g_hook_fds[fildes].write_word.store(ww, std::memory_order_release);
          g_hook_fds[fildes].read_word.store(rw, std::memory_order_release);
        }
      } else {
        ret = sys_fcntl()(fildes, F_SETFL, param);
      }
      break;
    }
    case F_GETFD:
    case F_GETOWN:
#ifdef F_GETSIG
    case F_GETSIG:
#endif
#ifdef F_GETLEASE
    case F_GETLEASE:
#endif
#ifdef F_GETPIPE_SZ
    case F_GETPIPE_SZ:
#endif
#ifdef F_GET_SEALS
    case F_GET_SEALS:
#endif
#ifdef F_FULLFSYNC
    case F_FULLFSYNC:
#endif
#ifdef F_BARRIERFSYNC
    case F_BARRIERFSYNC:
#endif
#ifdef F_FLUSH_DATA
    case F_FLUSH_DATA:
#endif
#ifdef F_CHKCLEAN
    case F_CHKCLEAN:
#endif
#ifdef F_GETNOSIGPIPE
    case F_GETNOSIGPIPE:
#endif
#ifdef F_GETPROTECTIONCLASS
    case F_GETPROTECTIONCLASS:
#endif
#ifdef F_GETPROTECTIONLEVEL
    case F_GETPROTECTIONLEVEL:
#endif
#ifdef F_FREEZE_FS
    case F_FREEZE_FS:
#endif
#ifdef F_THAW_FS
    case F_THAW_FS:
#endif
      ret = sys_fcntl()(fildes, cmd);
      break;
    case F_DUPFD:
#ifdef F_DUPFD_CLOEXEC
    case F_DUPFD_CLOEXEC:
#endif
    case F_SETFD:
    case F_SETOWN:
#ifdef F_SETSIG
    case F_SETSIG:
#endif
#ifdef F_SETLEASE
    case F_SETLEASE:
#endif
#ifdef F_NOTIFY
    case F_NOTIFY:
#endif
#ifdef F_SETPIPE_SZ
    case F_SETPIPE_SZ:
#endif
#ifdef F_ADD_SEALS
    case F_ADD_SEALS:
#endif
#ifdef F_NOCACHE
    case F_NOCACHE:
#endif
#ifdef F_GLOBAL_NOCACHE
    case F_GLOBAL_NOCACHE:
#endif
#ifdef F_RDAHEAD
    case F_RDAHEAD:
#endif
#ifdef F_NODIRECT
    case F_NODIRECT:
#endif
#ifdef F_SINGLE_WRITER
    case F_SINGLE_WRITER:
#endif
#ifdef F_SETNOSIGPIPE
    case F_SETNOSIGPIPE:
#endif
#ifdef F_SETPROTECTIONCLASS
    case F_SETPROTECTIONCLASS:
#endif
#ifdef F_SETBACKINGSTORE
    case F_SETBACKINGSTORE:
#endif
#ifdef F_TRANSFEREXTENTS
    case F_TRANSFEREXTENTS:
#endif
    {
      int arg = va_arg(arg_list, int);
      ret = sys_fcntl()(fildes, cmd, arg);
      break;
    }
#ifdef F_SETSIZE
    case F_SETSIZE: {
      off_t arg = va_arg(arg_list, off_t);
      ret = sys_fcntl()(fildes, cmd, arg);
      break;
    }
#endif
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
#ifdef F_OFD_GETLK
    case F_OFD_GETLK:
#endif
#ifdef F_OFD_SETLK
    case F_OFD_SETLK:
#endif
#ifdef F_OFD_SETLKW
    case F_OFD_SETLKW:
#endif
    {
      struct flock* arg = va_arg(arg_list, struct flock*);
      ret = sys_fcntl()(fildes, cmd, arg);
      break;
    }
#if defined(F_GETPATH) || defined(F_GETPATH_NOFIRMLINK) || defined(F_PREALLOCATE) ||      \
    defined(F_RDADVISE) || defined(F_LOG2PHYS) || defined(F_LOG2PHYS_EXT) ||              \
    defined(F_PUNCHHOLE) || defined(F_TRIM_ACTIVE_FILE) || defined(F_SPECULATIVE_READ) || \
    defined(F_GETLKPID) || defined(F_SETLKWTIMEOUT) || defined(F_OFD_SETLKWTIMEOUT)
#ifdef F_GETPATH
    case F_GETPATH:
#endif
#ifdef F_GETPATH_NOFIRMLINK
    case F_GETPATH_NOFIRMLINK:
#endif
#ifdef F_PREALLOCATE
    case F_PREALLOCATE:
#endif
#ifdef F_RDADVISE
    case F_RDADVISE:
#endif
#ifdef F_LOG2PHYS
    case F_LOG2PHYS:
#endif
#ifdef F_LOG2PHYS_EXT
    case F_LOG2PHYS_EXT:
#endif
#ifdef F_PUNCHHOLE
    case F_PUNCHHOLE:
#endif
#ifdef F_TRIM_ACTIVE_FILE
    case F_TRIM_ACTIVE_FILE:
#endif
#ifdef F_SPECULATIVE_READ
    case F_SPECULATIVE_READ:
#endif
#ifdef F_GETLKPID
    case F_GETLKPID:
#endif
#ifdef F_SETLKWTIMEOUT
    case F_SETLKWTIMEOUT:
#endif
#ifdef F_OFD_SETLKWTIMEOUT
    case F_OFD_SETLKWTIMEOUT:
#endif
      ret = sys_fcntl()(fildes, cmd, va_arg(arg_list, void*));
      break;
#endif
#if defined(F_GETOWN_EX) || defined(F_SETOWN_EX)
#ifdef F_GETOWN_EX
    case F_GETOWN_EX:
#endif
#ifdef F_SETOWN_EX
    case F_SETOWN_EX:
#endif
      ret = sys_fcntl()(fildes, cmd, va_arg(arg_list, struct f_owner_ex*));
      break;
#endif
#if defined(F_GET_RW_HINT) || defined(F_SET_RW_HINT) || defined(F_GET_FILE_RW_HINT) || \
    defined(F_SET_FILE_RW_HINT)
#ifdef F_GET_RW_HINT
    case F_GET_RW_HINT:
#endif
#ifdef F_SET_RW_HINT
    case F_SET_RW_HINT:
#endif
#ifdef F_GET_FILE_RW_HINT
    case F_GET_FILE_RW_HINT:
#endif
#ifdef F_SET_FILE_RW_HINT
    case F_SET_FILE_RW_HINT:
#endif
      ret = sys_fcntl()(fildes, cmd, va_arg(arg_list, uint64_t*));
      break;
#endif
    default:
      errno = EINVAL;
      break;
  }
  va_end(arg_list);
  return ret;
}

using CoSysEnvs = std::vector<std::optional<std::string>>;
static std::vector<std::string>* g_co_env_names = nullptr;

namespace co {
void co_cleanup_sys_envs(void* envs) { delete static_cast<CoSysEnvs*>(envs); }

void co_set_env_list(const char* name[], size_t cnt) {
  if (g_co_env_names || !name || cnt == 0) return;
  try {
    std::vector<std::string> names;
    names.reserve(cnt);
    for (size_t i = 0; i < cnt; ++i) {
      if (name[i] && name[i][0]) names.emplace_back(name[i]);
    }
    if (names.empty()) return;
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    g_co_env_names = new std::vector<std::string>(std::move(names));
  } catch (const std::bad_alloc&) {
    return;
  }
}
}  // namespace co

static inline bool is_null_ptr(const char* p) {
  const char* volatile v = p;
  return v == nullptr;
}

static std::ptrdiff_t managed_env_index(const char* name, Coroutine** self_out) {
  if (!co_is_enable_sys_hook() || !g_co_env_names || is_null_ptr(name) || !name[0]) {
    return -1;
  }
  auto it = std::lower_bound(g_co_env_names->begin(), g_co_env_names->end(), name);
  if (it == g_co_env_names->end() || *it != name) return -1;
  *self_out = co_self();
  return *self_out ? (it - g_co_env_names->begin()) : -1;
}

int setenv(const char* n, const char* value, int overwrite) {
  Coroutine* self = nullptr;
  std::ptrdiff_t idx = managed_env_index(n, &self);
  if (idx < 0) return sys_setenv()(n, value, overwrite);
  if (is_null_ptr(value)) {
    errno = EINVAL;
    return -1;
  }
  void*& envs = co::detail::CoroutineEnvs(*self);
  try {
    if (!envs) envs = new CoSysEnvs(g_co_env_names->size());
    auto& slot = (*static_cast<CoSysEnvs*>(envs))[idx];
    if (overwrite || !slot.has_value()) slot = value;
    return 0;
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return -1;
  }
}

int unsetenv(const char* n) {
  Coroutine* self = nullptr;
  std::ptrdiff_t idx = managed_env_index(n, &self);
  if (idx < 0) return sys_unsetenv()(n);
  if (void* envs = co::detail::CoroutineEnvs(*self)) {
    (*static_cast<CoSysEnvs*>(envs))[idx].reset();
  }
  return 0;
}

char* getenv(const char* n) {
  if (is_null_ptr(n)) return nullptr;
  Coroutine* self = nullptr;
  std::ptrdiff_t idx = managed_env_index(n, &self);
  if (idx < 0) return sys_getenv()(n);
  void* envs = co::detail::CoroutineEnvs(*self);
  if (!envs) return nullptr;
  auto& slot = (*static_cast<CoSysEnvs*>(envs))[idx];
  return slot.has_value() ? slot->data() : nullptr;
}

extern "C" {
int __poll(struct pollfd fds[], nfds_t nfds, int timeout) {  // NOLINT(bugprone-reserved-identifier)
  return poll(fds, nfds, timeout);
}
}

namespace co {
void co_enable_hook_sys()  // 这函数必须在这里,否则本文件会被忽略！！！
{
  if (Coroutine* co = co_self()) co->EnableHook();
}
}  // namespace co
