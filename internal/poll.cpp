#include "poll.h"
#include "co_routine.h"
#include "event.h"
#include "io_backend.h"
#include "util.h"
#include <cerrno>
#include <fcntl.h>
#include <new>
#include <stdexcept>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace co {

namespace {

constexpr nfds_t kStackPollItemCount = 2;

int DupFdCloseOnExec(int fd) {
  int dup_fd = -1;
#ifdef F_DUPFD_CLOEXEC
  dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (dup_fd >= 0 || errno != EINVAL) return dup_fd;
#endif
  dup_fd = dup(fd);
  if (dup_fd < 0) return -1;
  int flags = fcntl(dup_fd, F_GETFD);
  if (flags < 0 || fcntl(dup_fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
    int err = errno;
    close(dup_fd);
    errno = err;
    return -1;
  }
  return dup_fd;
}

struct PollState;

struct PollItem : detail::IoSource {
  PollState *state{nullptr};
  int registered_fd{-1};
  bool owns_fd{false};
  short revents{0};
};

struct PollState {
  EpollCtx *ep_ctx;
  struct pollfd *fds;
  nfds_t nfds;
  int raise_cnt{0};
  PollItem stack_items[kStackPollItemCount];
  std::vector<PollItem> heap_items;
  PollItem *items{stack_items};
  detail::WaitRecord wait;
  detail::WaitTimer timer{wait};

  PollState(EpollCtx *ctx, struct pollfd *out_fds, nfds_t count)
      : ep_ctx(ctx), fds(out_fds), nfds(count) {
    if (nfds > kStackPollItemCount) {
      heap_items.resize(nfds);
      items = heap_items.data();
    }
    wait.SetCleanup([](void *arg) noexcept {
      static_cast<PollState *>(arg)->Detach();
    }, this);
  }

  ~PollState() {
    Detach();
    wait.SetCleanup(nullptr, nullptr);
  }

  static void OnIoEvent(detail::IoSource *source, uint32_t events) {
    auto *item = static_cast<PollItem *>(source);
    item->revents |= static_cast<short>(events);
    item->state->raise_cnt++;
    item->state->wait.Complete();
  }

  bool Register() {
    for (nfds_t i = 0; i < nfds; ++i) {
      PollItem &item = items[i];
      item.state = this;
      item.notify = OnIoEvent;
      if (fds[i].fd < 0) continue;

      IoEvent ev{fds[i].events, &item};
      int reg_fd = fds[i].fd;
      bool owns_fd = false;
      int ret = ep_ctx->add(reg_fd, &ev);
      if (ret < 0 && errno == EEXIST) {
        int dup_fd = DupFdCloseOnExec(fds[i].fd);
        if (dup_fd >= 0) {
          ret = ep_ctx->add(dup_fd, &ev);
          if (ret == 0) {
            reg_fd = dup_fd;
            owns_fd = true;
          } else {
            int err = errno;
            close(dup_fd);
            errno = err;
          }
        }
      }
      if (ret < 0) return false;
      item.registered_fd = reg_fd;
      item.owns_fd = owns_fd;
    }
    return true;
  }

  void Detach() noexcept {
    int saved_errno = errno;
    timer.Cancel();
    for (nfds_t i = 0; i < nfds; ++i) {
      PollItem &item = items[i];
      if (item.registered_fd >= 0) {
        ep_ctx->del(item.registered_fd);
        if (item.owns_fd) close(item.registered_fd);
        item.registered_fd = -1;
        item.owns_fd = false;
      }
      fds[i].revents = item.revents;
    }
    errno = saved_errno;
  }
};

int WaitOnBackend(struct pollfd fds[], nfds_t nfds, int timeout) {
  EpollCtx *ep_ctx = co_get_epoll_ct();
  if (!ep_ctx) {
    if (errno == 0) errno = ENOMEM;
    return -1;
  }

  try {
    PollState state(ep_ctx, fds, nfds);
    if (!state.Register()) return -1;
    if (timeout > 0 &&
        state.timer.Arm(GetTickMS() + static_cast<unsigned long long>(timeout)) != 0) {
      errno = EINVAL;
      return -1;
    }
    state.wait.Suspend();
    state.Detach();
    return state.raise_cnt;
  } catch (const std::bad_alloc &) {
    errno = ENOMEM;
    return -1;
  } catch (const std::logic_error &) {
    errno = EINVAL;
    return -1;
  }
}

int PollInner(struct pollfd fds[], nfds_t nfds, int timeout,
              detail::PollFunc poll_func) {
  // Preserve native readiness/error semantics before using the async backend.
  int ready = poll_func ? poll_func(fds, nfds, 0) : ::poll(fds, nfds, 0);
  if (ready < 0 || timeout == 0) return ready;
  for (nfds_t i = 0; i < nfds; ++i) {
    if (fds[i].fd >= 0 && (fds[i].events & POLLPRI)) {
      errno = EOPNOTSUPP;
      return -1;
    }
  }
  if (ready > 0) return ready;
  return WaitOnBackend(fds, nfds, timeout);
}

} // namespace

bool detail::WaitForReadableSocket(int fd) {
  pollfd pfd{fd, POLLIN, 0};
#if defined(__APPLE__)
  return WaitOnBackend(&pfd, 1, -1) > 0;
#else
  return co_poll(&pfd, 1, -1) > 0;
#endif
}

int detail::PollWait(struct pollfd fds[], nfds_t nfds, int timeout_ms,
                     PollFunc poll_func) {
  if (nfds <= 1) return PollInner(fds, nfds, timeout_ms, poll_func);

  std::vector<pollfd> merged;
  std::vector<nfds_t> merged_idx;
  bool has_duplicate = false;
  try {
    std::unordered_map<int, nfds_t> fd_map;
    merged.reserve(nfds);
    merged_idx.resize(nfds);
    for (nfds_t i = 0; i < nfds; ++i) {
      fds[i].revents = 0;
      auto [it, inserted] = fd_map.emplace(fds[i].fd, merged.size());
      if (inserted) {
        merged.push_back({fds[i].fd, fds[i].events, 0});
      } else {
        merged[it->second].events |= fds[i].events;
        has_duplicate = true;
      }
      merged_idx[i] = it->second;
    }
  } catch (const std::bad_alloc &) {
    errno = ENOMEM;
    return -1;
  }

  if (!has_duplicate) return PollInner(fds, nfds, timeout_ms, poll_func);

  int ret = PollInner(merged.data(), merged.size(), timeout_ms, poll_func);
  if (ret <= 0) return ret;

  ret = 0;
  constexpr short kAlways = POLLERR | POLLHUP | POLLNVAL;
  for (nfds_t i = 0; i < nfds; ++i) {
    fds[i].revents = merged[merged_idx[i]].revents & (fds[i].events | kAlways);
    if (fds[i].revents) ++ret;
  }
  return ret;
}

} // namespace co
