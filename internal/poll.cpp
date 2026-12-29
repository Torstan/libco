#include "poll.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "co_routine.h"
#include "event.h"
#include "io_backend.h"
#include "util.h"

namespace co {

namespace {

constexpr nfds_t kStackPollItemCount = 16;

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
  PollState* state;
  int registered_fd;
  bool owns_fd;
  short revents;
};

struct PollState {
  EpollCtx* ep_ctx;
  struct pollfd* fds;
  nfds_t nfds;
  int raise_cnt{0};
  PollItem stack_items[kStackPollItemCount];
  std::vector<PollItem> heap_items;
  PollItem* items{stack_items};
  detail::WaitRecord wait;
  detail::WaitTimer timer{wait};

  PollState(EpollCtx* ctx, struct pollfd* out_fds, nfds_t count)
      : ep_ctx(ctx), fds(out_fds), nfds(count) {
    if (nfds > kStackPollItemCount) {
      heap_items.resize(nfds);
      items = heap_items.data();
    }
    for (nfds_t i = 0; i < nfds; ++i) {
      items[i].notify = OnIoEvent;
      items[i].state = this;
      items[i].registered_fd = -1;
      items[i].owns_fd = false;
      items[i].revents = 0;
    }
    wait.SetCleanup([](void* arg) noexcept { static_cast<PollState*>(arg)->Detach(); }, this);
  }

  ~PollState() {
    Detach();
    wait.SetCleanup(nullptr, nullptr);
  }

  static void OnIoEvent(detail::IoSource* source, uint32_t events) {
    auto* item = static_cast<PollItem*>(source);
    item->revents |= static_cast<short>(events);
    item->state->raise_cnt++;
    item->state->wait.Complete();
  }

  bool Register() {
    for (nfds_t i = 0; i < nfds; ++i) {
      PollItem& item = items[i];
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
      PollItem& item = items[i];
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
  EpollCtx* ep_ctx = co_get_epoll_ct();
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
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return -1;
  } catch (const std::logic_error&) {
    errno = EINVAL;
    return -1;
  }
}

int PollInner(struct pollfd fds[], nfds_t nfds, int timeout, detail::PollFunc poll_func) {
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

int ExpandMergedRevents(struct pollfd fds[], nfds_t nfds, const struct pollfd merged[],
                        const nfds_t merged_idx[]) {
  int ret = 0;
  constexpr short kAlways = POLLERR | POLLHUP | POLLNVAL;
  for (nfds_t i = 0; i < nfds; ++i) {
    fds[i].revents = merged[merged_idx[i]].revents & (fds[i].events | kAlways);
    if (fds[i].revents) ++ret;
  }
  return ret;
}

}  // namespace

bool detail::WaitForReadableSocket(int fd) {
  pollfd pfd{fd, POLLIN, 0};
#if defined(__APPLE__)
  return WaitOnBackend(&pfd, 1, -1) > 0;
#else
  return co_poll(&pfd, 1, -1) > 0;
#endif
}

int detail::PollWait(struct pollfd fds[], nfds_t nfds, int timeout_ms, PollFunc poll_func) {
  if (nfds <= 1) return PollInner(fds, nfds, timeout_ms, poll_func);

  if (nfds <= kStackPollItemCount) {
    bool has_duplicate = false;
    for (nfds_t i = 0; i < nfds && !has_duplicate; ++i) {
      if (fds[i].fd < 0) continue;
      for (nfds_t j = i + 1; j < nfds; ++j) {
        if (fds[j].fd == fds[i].fd) {
          has_duplicate = true;
          break;
        }
      }
    }
    if (!has_duplicate) return PollInner(fds, nfds, timeout_ms, poll_func);

    pollfd merged[kStackPollItemCount];
    nfds_t merged_idx[kStackPollItemCount];
    nfds_t merged_cnt = 0;
    for (nfds_t i = 0; i < nfds; ++i) {
      fds[i].revents = 0;
      nfds_t idx = merged_cnt;
      if (fds[i].fd >= 0) {
        for (nfds_t k = 0; k < merged_cnt; ++k) {
          if (merged[k].fd == fds[i].fd) {
            idx = k;
            break;
          }
        }
      }
      if (idx == merged_cnt) {
        merged[merged_cnt++] = {fds[i].fd, fds[i].events, 0};
      } else {
        merged[idx].events |= fds[i].events;
      }
      merged_idx[i] = idx;
    }
    int ret = PollInner(merged, merged_cnt, timeout_ms, poll_func);
    if (ret <= 0) return ret;
    return ExpandMergedRevents(fds, nfds, merged, merged_idx);
  }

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
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return -1;
  }

  if (!has_duplicate) return PollInner(fds, nfds, timeout_ms, poll_func);

  int ret = PollInner(merged.data(), merged.size(), timeout_ms, poll_func);
  if (ret <= 0) return ret;
  return ExpandMergedRevents(fds, nfds, merged.data(), merged_idx.data());
}

struct FdWatcher::Impl : detail::IoSource {
  struct WaitSlot {
    Impl* owner;
    bool is_read;
    short revents{0};
    detail::WaitRecord wait;
    detail::WaitTimer timer{wait};

    WaitSlot(Impl* o, bool r) : owner(o), is_read(r) {
      wait.SetCleanup([](void* arg) noexcept { static_cast<WaitSlot*>(arg)->Detach(); }, this);
    }
    ~WaitSlot() {
      Detach();
      wait.SetCleanup(nullptr, nullptr);
    }
    void Detach() noexcept {
      timer.Cancel();
      if (!owner) return;
      WaitSlot*& slot = is_read ? owner->read_slot : owner->write_slot;
      if (slot == this) slot = nullptr;
      owner = nullptr;
    }
  };

  EpollCtx* ep_ctx{nullptr};
  void* handle{nullptr};
  int fd{-1};
  WaitSlot* read_slot{nullptr};
  WaitSlot* write_slot{nullptr};
  short active_mask{0};

  static void OnIoEvent(detail::IoSource* source, uint32_t events) {
    auto* self = static_cast<Impl*>(source);
    const short ev = static_cast<short>(events);
    bool handled_read = false;
    bool handled_write = false;
    if (self->read_slot && (ev & (POLLIN | POLLERR | POLLHUP))) {
      WaitSlot* slot = self->read_slot;
      self->read_slot = nullptr;
      slot->owner = nullptr;
      slot->revents |= ev;
      slot->wait.Complete();
      handled_read = true;
    }
    if (self->write_slot && (ev & (POLLOUT | POLLERR | POLLHUP))) {
      WaitSlot* slot = self->write_slot;
      self->write_slot = nullptr;
      slot->owner = nullptr;
      slot->revents |= ev;
      slot->wait.Complete();
      handled_write = true;
    }
    short new_mask = self->active_mask;
    if ((ev & (POLLIN | POLLERR | POLLHUP)) && !handled_read && !self->read_slot) {
      new_mask &= ~POLLIN;
    }
    if (handled_write || ((ev & (POLLOUT | POLLERR | POLLHUP)) && !self->write_slot)) {
      new_mask &= ~POLLOUT;
    }
    if (new_mask != self->active_mask && self->handle) {
      if (self->ep_ctx->watchUpdate(self->handle, new_mask) == 0) {
        self->active_mask = new_mask;
      }
    }
  }

  void cancelRead() noexcept {
    if (read_slot) {
      WaitSlot* slot = read_slot;
      read_slot = nullptr;
      slot->owner = nullptr;
      slot->revents |= POLLHUP;
      slot->wait.Complete();
    }
  }

  void cancelWrite() noexcept {
    if (write_slot) {
      WaitSlot* slot = write_slot;
      write_slot = nullptr;
      slot->owner = nullptr;
      slot->revents |= POLLHUP;
      slot->wait.Complete();
    }
  }

  void detach() noexcept {
    cancelRead();
    cancelWrite();
    if (handle) {
      ep_ctx->watchDetach(handle);
      handle = nullptr;
    }
    ep_ctx = nullptr;
    fd = -1;
    active_mask = 0;
  }

  int waitEvent(int target_fd, bool is_read, int timeout_ms, short* revents) {
    if (revents) *revents = 0;
    if (target_fd < 0) {
      errno = EBADF;
      return -1;
    }
    if (timeout_ms == 0) {
      pollfd pfd{target_fd,
                 is_read ? short(POLLIN | POLLERR | POLLHUP) : short(POLLOUT | POLLERR | POLLHUP),
                 0};
      int ready = ::poll(&pfd, 1, 0);
      if (ready > 0 && revents) *revents = pfd.revents;
      return ready;
    }
    EpollCtx* ctx = co_get_epoll_ct();
    if (!ctx) {
      if (errno == 0) errno = ENOMEM;
      return -1;
    }
    if (handle && (fd != target_fd || ep_ctx != ctx)) {
      detach();
    }
    if (!handle) {
      notify = OnIoEvent;
      handle = ctx->watchAttach(target_fd, static_cast<detail::IoSource*>(this));
      if (!handle) return -1;
      ep_ctx = ctx;
      fd = target_fd;
      active_mask = 0;
    }
    WaitSlot*& active_slot = is_read ? read_slot : write_slot;
    if (active_slot != nullptr) {
      errno = EBUSY;
      return -1;
    }
    const short bit = is_read ? POLLIN : POLLOUT;
    if (!(active_mask & bit)) {
      const short next_mask = static_cast<short>(active_mask | bit);
      if (ep_ctx->watchUpdate(handle, next_mask) < 0) return -1;
      active_mask = next_mask;
    }

    try {
      WaitSlot slot(this, is_read);
      if (timeout_ms > 0 && slot.timer.ArmAfter(timeout_ms) != 0) {
        errno = EINVAL;
        return -1;
      }
      active_slot = &slot;
      slot.wait.Suspend();
      slot.Detach();
      if (revents) *revents = slot.revents;
      return slot.revents != 0 ? 1 : 0;
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return -1;
    } catch (const std::logic_error&) {
      errno = EINVAL;
      return -1;
    }
  }
};

FdWatcher::FdWatcher() = default;
FdWatcher::~FdWatcher() { detach(); }
FdWatcher::FdWatcher(FdWatcher&&) noexcept = default;
FdWatcher& FdWatcher::operator=(FdWatcher&& other) noexcept {
  if (this != &other) {
    detach();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

int FdWatcher::waitRead(int fd, int timeout_ms, short* revents) {
  if (!impl_) {
    try {
      impl_ = std::make_unique<Impl>();
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return -1;
    }
  }
  return impl_->waitEvent(fd, true, timeout_ms, revents);
}

int FdWatcher::waitWrite(int fd, int timeout_ms, short* revents) {
  if (!impl_) {
    try {
      impl_ = std::make_unique<Impl>();
    } catch (const std::bad_alloc&) {
      errno = ENOMEM;
      return -1;
    }
  }
  return impl_->waitEvent(fd, false, timeout_ms, revents);
}

void FdWatcher::cancel() noexcept {
  if (impl_) {
    impl_->cancelRead();
    impl_->cancelWrite();
  }
}

void FdWatcher::cancelRead() noexcept {
  if (impl_) impl_->cancelRead();
}

void FdWatcher::detach() noexcept {
  if (impl_) impl_->detach();
}

}  // namespace co
