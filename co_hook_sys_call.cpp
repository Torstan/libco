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
#include <climits>
#include <cstddef>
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

struct rpchook_t {
  int user_flag;
  struct timeval read_timeout;
  struct timeval write_timeout;
};

static constexpr int kMaxHookFdCount = 102400;
static rpchook_t* g_rpchook_socket_fd[kMaxHookFdCount] = {};
static std::mutex g_hook_fd_mutex;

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

// Only use a borrowed entry while holding g_hook_fd_mutex.
static rpchook_t* get_by_fd_locked(int fd) {
  return fd >= 0 && fd < kMaxHookFdCount ? g_rpchook_socket_fd[fd] : nullptr;
}

static bool snapshot_by_fd(int fd, rpchook_t* snapshot) {
  std::lock_guard<std::mutex> lock(g_hook_fd_mutex);
  rpchook_t* entry = get_by_fd_locked(fd);
  if (!entry) return false;
  *snapshot = *entry;
  return true;
}

static int register_hooked_fd(int fd, int parent_fd = -1) {
  rpchook_t state{};
  state.read_timeout.tv_sec = state.write_timeout.tv_sec = 1;
  rpchook_t parent{};
  if (parent_fd >= 0 && snapshot_by_fd(parent_fd, &parent)) {
    state.read_timeout = parent.read_timeout;
    state.write_timeout = parent.write_timeout;
  }
  rpchook_t* entry =
      (fd >= 0 && fd < kMaxHookFdCount) ? new (std::nothrow) rpchook_t(state) : nullptr;
  if (!entry) {
    sys_close()(fd);
    errno = ENOMEM;
    return -1;
  }
  {
    std::lock_guard<std::mutex> lock(g_hook_fd_mutex);
    delete g_rpchook_socket_fd[fd];
    g_rpchook_socket_fd[fd] = entry;
  }
  fcntl(fd, F_SETFL, sys_fcntl()(fd, F_GETFL, 0));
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

static inline bool should_bypass_hook(int fd, rpchook_t* snapshot) {
  return !co_is_enable_sys_hook() || !snapshot_by_fd(fd, snapshot) ||
         (snapshot->user_flag & O_NONBLOCK);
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

static int get_sock_int(int fd, int opt, int fallback) {
  int val = fallback;
  socklen_t len = sizeof(val);
  return getsockopt(fd, SOL_SOCKET, opt, &val, &len) == 0 ? val : fallback;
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
  for (;;) {
    bool timed_out = false;
    if (need_wait) {
      if (timeout_ms > 0 && !has_deadline) {
        deadline = GetTickMS() + static_cast<unsigned long long>(timeout_ms);
        has_deadline = true;
      }
      int poll_ret = wait_for_fd(fd, POLLIN | POLLERR | POLLHUP, wait_ms);
      if (poll_ret < 0) return -1;
      timed_out = (poll_ret == 0);
      if (timed_out && !nonblocking_read_once) {
        errno = EAGAIN;
        return -1;
      }
    }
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
static ssize_t recv_with_hook(int fd, size_t length, int flags, int timeout_ms,
                              RecvOnce recv_once) {
  if ((flags & (MSG_WAITALL | MSG_OOB)) || (length != 0 && get_sock_int(fd, SO_RCVLOWAT, 1) > 1 &&
                                            get_sock_int(fd, SO_TYPE, 0) == SOCK_STREAM)) {
    errno = EOPNOTSUPP;
    return -1;
  }
  return read_with_retry(fd, timeout_ms, true, [&] { return recv_once(flags | MSG_DONTWAIT); });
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
    int poll_ret = wait_for_fd(fd, POLLOUT | POLLERR | POLLHUP, timeout_ms);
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
  return fd < 0 ? fd : register_hooked_fd(fd);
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
  rpchook_t state{};
  if (!snapshot_by_fd(fd, &state) || (state.user_flag & O_NONBLOCK) ||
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
  {
    std::lock_guard<std::mutex> lock(g_hook_fd_mutex);
    if (fd >= 0 && fd < kMaxHookFdCount) {
      delete g_rpchook_socket_fd[fd];
      g_rpchook_socket_fd[fd] = nullptr;
    }
  }
  return sys_close()(fd);
}

ssize_t read(int fd, void* buf, size_t nbyte) {
  rpchook_t snapshot{};
  if (should_bypass_hook(fd, &snapshot) || nbyte == 0) {
    return sys_read()(fd, buf, nbyte);
  }
  int timeout = timeval_to_ms(snapshot.read_timeout);
  if (get_sock_int(fd, SO_TYPE, 0) == SOCK_STREAM) {
    return recv_with_hook(fd, nbyte, 0, timeout,
                          [&](int flags) { return sys_recv()(fd, buf, nbyte, flags); });
  }
  return read_with_retry(fd, timeout, false, [&] { return sys_read()(fd, buf, nbyte); });
}

ssize_t write(int fd, const void* buf, size_t nbyte) {
  rpchook_t snapshot{};
  if (should_bypass_hook(fd, &snapshot)) return sys_write()(fd, buf, nbyte);
  return write_with_retry(fd, buf, nbyte, timeval_to_ms(snapshot.write_timeout),
                          [&](const char* p, size_t n) { return sys_write()(fd, p, n); });
}

ssize_t sendto(int socket, const void* message, size_t length, int flags,
               const struct sockaddr* dest_addr, socklen_t dest_len) {
  rpchook_t snapshot{};
  if ((flags & MSG_DONTWAIT) || should_bypass_hook(socket, &snapshot)) {
    return sys_sendto()(socket, message, length, flags, dest_addr, dest_len);
  }
  ssize_t ret = sys_sendto()(socket, message, length, flags, dest_addr, dest_len);
  if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
    wait_for_fd(socket, POLLOUT | POLLERR | POLLHUP, timeval_to_ms(snapshot.write_timeout));
    ret = sys_sendto()(socket, message, length, flags, dest_addr, dest_len);
  }
  return ret;
}

ssize_t recvfrom(int socket, void* buffer, size_t length, int flags, struct sockaddr* address,
                 socklen_t* address_len) {
  rpchook_t snapshot{};
  if (should_bypass_recv_flags(flags) || should_bypass_hook(socket, &snapshot)) {
    return sys_recvfrom()(socket, buffer, length, flags, address, address_len);
  }
  return recv_with_hook(socket, length, flags, timeval_to_ms(snapshot.read_timeout), [&](int f) {
    return sys_recvfrom()(socket, buffer, length, f, address, address_len);
  });
}

ssize_t send(int socket, const void* buffer, size_t length, int flags) {
  rpchook_t snapshot{};
  if ((flags & MSG_DONTWAIT) || should_bypass_hook(socket, &snapshot)) {
    return sys_send()(socket, buffer, length, flags);
  }
  return write_with_retry(socket, buffer, length, timeval_to_ms(snapshot.write_timeout),
                          [&](const char* p, size_t n) { return sys_send()(socket, p, n, flags); });
}

ssize_t recv(int socket, void* buffer, size_t length, int flags) {
  rpchook_t snapshot{};
  if (should_bypass_recv_flags(flags) || should_bypass_hook(socket, &snapshot)) {
    return sys_recv()(socket, buffer, length, flags);
  }
  return recv_with_hook(socket, length, flags, timeval_to_ms(snapshot.read_timeout),
                        [&](int f) { return sys_recv()(socket, buffer, length, f); });
}

int poll(struct pollfd fds[], nfds_t nfds, int timeout) {
  if (!co_is_enable_sys_hook() || timeout == 0) {
    return sys_poll()(fds, nfds, timeout);
  }
  return co::detail::PollWait(fds, nfds, timeout, sys_poll());
}

int setsockopt(int fd, int level, int option_name, const void* option_value, socklen_t option_len) {
  if (!co_is_enable_sys_hook()) {
    return sys_setsockopt()(fd, level, option_name, option_value, option_len);
  }
  // Serialize the native update with its cached value and metadata retirement.
  std::lock_guard<std::mutex> lock(g_hook_fd_mutex);
  int ret = sys_setsockopt()(fd, level, option_name, option_value, option_len);
  if (ret != 0) return ret;
  rpchook_t* lp = get_by_fd_locked(fd);
  if (lp && level == SOL_SOCKET && option_value && option_len >= sizeof(struct timeval) &&
      (option_name == SO_RCVTIMEO || option_name == SO_SNDTIMEO)) {
    std::memcpy(option_name == SO_RCVTIMEO ? &lp->read_timeout : &lp->write_timeout, option_value,
                sizeof(struct timeval));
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
      std::lock_guard<std::mutex> lock(g_hook_fd_mutex);
      rpchook_t* hook = get_by_fd_locked(fildes);
      ret = sys_fcntl()(fildes, F_GETFL);
      if (ret >= 0 && hook && !(hook->user_flag & O_NONBLOCK)) ret &= ~O_NONBLOCK;
      break;
    }
    case F_SETFL: {
      int param = va_arg(arg_list, int);
      std::lock_guard<std::mutex> lock(g_hook_fd_mutex);
      rpchook_t* hook = get_by_fd_locked(fildes);
      int flag = (co_is_enable_sys_hook() && hook) ? (param | O_NONBLOCK) : param;
      ret = sys_fcntl()(fildes, F_SETFL, flag);
      if (ret == 0 && hook) hook->user_flag = param;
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
