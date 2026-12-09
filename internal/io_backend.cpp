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

#include "io_backend.h"
#include <cerrno>
#include <cstdint>
#include <new>
#include <system_error>
#include <unistd.h>
#include <vector>

#if !defined(__APPLE__) && !defined(__FreeBSD__)
#include <sys/epoll.h>
#include <utility>
#else
#include <sys/event.h>
#include <unordered_map>
#endif

namespace co {

#if !defined(__APPLE__) && !defined(__FreeBSD__)

namespace {
constexpr std::pair<short, uint32_t> kEventMap[] = {
    {POLLIN, EPOLLIN},       {POLLOUT, EPOLLOUT},
    {POLLERR, EPOLLERR},     {POLLHUP, EPOLLHUP},
    {POLLRDNORM, EPOLLRDNORM}, {POLLWRNORM, EPOLLWRNORM},
};

uint32_t NativeEvents(short events) {
  uint32_t native = 0;
  for (auto [p, e] : kEventMap) if (events & p) native |= e;
  return native;
}

short PollEvents(uint32_t events) {
  short result = 0;
  for (auto [p, e] : kEventMap) if (events & e) result |= p;
  return result;
}
} // namespace

struct EpollCtx::Impl {
  int fd{-1};
  std::vector<epoll_event> events;
  ~Impl() { if (fd >= 0) close(fd); }
};

int EpollCtx::wait(int timeout_ms) {
  if (impl_->events.empty()) {
    try { impl_->events.resize(MAX_EVENTS); }
    catch (const std::bad_alloc &) { errno = ENOMEM; return -1; }
  }
  return epoll_wait(impl_->fd, impl_->events.data(), MAX_EVENTS, timeout_ms);
}

IoEvent EpollCtx::event(int index) const {
  const auto &ev = impl_->events[index];
  return {PollEvents(ev.events), ev.data.ptr};
}

int EpollCtx::add(int fd, const IoEvent *event) {
  epoll_event native{};
  native.events = NativeEvents(event->events);
  native.data.ptr = event->data;
  return epoll_ctl(impl_->fd, EPOLL_CTL_ADD, fd, &native);
}

int EpollCtx::del(int fd) {
  return epoll_ctl(impl_->fd, EPOLL_CTL_DEL, fd, nullptr);
}

#else

namespace {

constexpr short kSupportedPollMask =
    POLLIN | POLLOUT | POLLERR | POLLHUP | POLLRDNORM | POLLWRNORM;

struct KqueueEntry {
  int fire_idx{0};
  short filters{0};
  short requested{0};
  void *data{nullptr};
  bool active{false}; // Failed cleanup retains storage, but must not dispatch.
};

int SetFilters(int kq, int fd, KqueueEntry &entry, short target,
               bool clear_read) {
  struct timespec zero{};
  for (short bit : {short(POLLIN), short(POLLOUT)}) {
    if (!((entry.filters | target) & bit)) continue;
    bool adding = (target & bit) != 0;
    uint16_t flags = adding ? EV_ADD : EV_DELETE;
    if (adding && bit == POLLIN && clear_read) flags |= EV_CLEAR;
    struct kevent kev{};
    EV_SET(&kev, fd, bit == POLLIN ? EVFILT_READ : EVFILT_WRITE, flags, 0, 0,
           &entry);
    int ret;
    do {
      ret = kevent(kq, &kev, 1, nullptr, 0, &zero);
    } while (ret < 0 && errno == EINTR);
    // Closing an fd already removes its filters from kqueue.
    if (ret < 0 && (adding || (errno != ENOENT && errno != EBADF))) return -1;
    if (adding) entry.filters |= bit;
    else entry.filters &= ~bit;
  }
  return 0;
}

} // namespace

struct EpollCtx::Impl {
  // Node-based map keeps entry pointers stable for kevent.udata.
  std::unordered_map<int, KqueueEntry> entries;
  std::vector<struct kevent> kevents;
  std::vector<IoEvent> ready;
  int fd{-1};
  ~Impl() { if (fd >= 0) close(fd); }
};

int EpollCtx::wait(int timeout_ms) {
  if (impl_->kevents.empty()) {
    try {
      impl_->kevents.resize(MAX_EVENTS);
      impl_->ready.resize(MAX_EVENTS);
    } catch (const std::bad_alloc &) {
      impl_->kevents.clear();
      impl_->ready.clear();
      errno = ENOMEM;
      return -1;
    }
  }
  struct timespec ts{timeout_ms > 0 ? timeout_ms / 1000 : 0,
                     timeout_ms > 0 ? (timeout_ms % 1000) * 1000000L : 0};
  int ret = kevent(impl_->fd, nullptr, 0, impl_->kevents.data(), MAX_EVENTS,
                   timeout_ms == -1 ? nullptr : &ts);
  if (ret <= 0) return ret;

  int count = 0;
  for (int i = 0; i < ret; ++i) {
    const struct kevent &kev = impl_->kevents[i];
    auto *entry = static_cast<KqueueEntry *>(kev.udata);
    if (!entry) {
      for (int k = 0; k < i; ++k) {
        if (auto *p = static_cast<KqueueEntry *>(impl_->kevents[k].udata)) {
          p->fire_idx = 0;
        }
      }
      errno = EINVAL;
      return -1;
    }
    if (!entry->active) continue;

    short mapped = 0;
#if defined(__APPLE__)
    if (kev.filter == EVFILT_READ) {
      mapped |= entry->requested & (POLLIN | POLLRDNORM);
    } else if (kev.filter == EVFILT_WRITE && !(kev.flags & EV_EOF)) {
      mapped |= entry->requested & (POLLOUT | POLLWRNORM);
    }
    if (kev.flags & EV_EOF) mapped |= POLLHUP;
    if (kev.flags & EV_ERROR) mapped |= POLLERR;
#else
    // FreeBSD: query native non-blocking poll() on EOF/error kevents so
    // read-direction half-close matches poll() revents.
    if ((kev.flags & (EV_EOF | EV_ERROR)) || kev.fflags) {
      struct pollfd pfd{static_cast<int>(kev.ident), entry->requested, 0};
      int pr;
      do { pr = ::poll(&pfd, 1, 0); } while (pr < 0 && errno == EINTR);
      if (pr > 0) {
        mapped = pfd.revents & kSupportedPollMask;
        if (pfd.revents & POLLNVAL) mapped |= POLLERR;
      } else if (pr < 0) {
        mapped |= POLLERR;
      }
      if (kev.flags & EV_ERROR) mapped |= POLLERR;
    } else if (kev.filter == EVFILT_READ) {
      mapped |= entry->requested & (POLLIN | POLLRDNORM);
    } else if (kev.filter == EVFILT_WRITE) {
      mapped |= entry->requested & (POLLOUT | POLLWRNORM);
    }
#endif
    if (!mapped) continue;

    if (entry->fire_idx == 0) {
      impl_->ready[count] = {0, entry->data};
      entry->fire_idx = ++count;
    }
    IoEvent &ev = impl_->ready[entry->fire_idx - 1];
    ev.events |= mapped;
#if defined(__APPLE__)
    if (ev.events & POLLHUP) ev.events &= ~(POLLOUT | POLLWRNORM);
#endif
  }
  for (int i = 0; i < ret; ++i) {
    static_cast<KqueueEntry *>(impl_->kevents[i].udata)->fire_idx = 0;
  }
  return count;
}

IoEvent EpollCtx::event(int index) const { return impl_->ready[index]; }

int EpollCtx::del(int fd) {
  auto it = impl_->entries.find(fd);
  if (it == impl_->entries.end()) return 0;
  it->second.active = false;
  if (SetFilters(impl_->fd, fd, it->second, 0, false) < 0) return -1;
  impl_->entries.erase(it);
  return 0;
}

int EpollCtx::add(int fd, const IoEvent *event) {
  if (fd < 0 || (event->events & ~kSupportedPollMask)) {
    errno = EINVAL;
    return -1;
  }
  if (auto it = impl_->entries.find(fd); it != impl_->entries.end()) {
    if (it->second.active) { errno = EEXIST; return -1; }
    if (del(fd) < 0) return -1;
  }

  KqueueEntry *entry = nullptr;
  try { entry = &impl_->entries[fd]; }
  catch (const std::bad_alloc &) { errno = ENOMEM; return -1; }
  entry->requested = event->events;

  bool want_read = (event->events & (POLLIN | POLLRDNORM)) != 0;
  bool want_write = (event->events & (POLLOUT | POLLWRNORM)) != 0;
#if defined(__APPLE__)
  bool watch_read_for_hup = !want_read && (event->events & POLLHUP);
#else
  bool watch_read_for_hup =
      !want_read && !want_write && (event->events & (POLLHUP | POLLERR));
#endif
  short target = (want_read || watch_read_for_hup ? POLLIN : 0) |
                 (want_write ? POLLOUT : 0);

  if (SetFilters(impl_->fd, fd, *entry, target, watch_read_for_hup) < 0) {
    int error = errno;
    del(fd);
    errno = error;
    return -1;
  }
  entry->data = event->data;
  entry->active = true;
  return 0;
}

#endif

EpollCtx::EpollCtx() : impl_(std::make_unique<Impl>()) {
#if !defined(__APPLE__) && !defined(__FreeBSD__)
  impl_->fd = epoll_create(MAX_EVENTS);
#else
  impl_->fd = kqueue();
#endif
  if (impl_->fd < 0) {
    int error = errno;
    if (error == ENOMEM) throw std::bad_alloc();
    throw std::system_error(error, std::generic_category(), "co_epoll_create");
  }
}

EpollCtx::~EpollCtx() = default;
int EpollCtx::fd() const { return impl_->fd; }

} // namespace co
