#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "co_cond.h"
#include "co_future.h"
#include "co_routine.h"
#include "internal/event.h"
#include "internal/io_backend.h"
#include "internal/poll.h"
#include "internal/util.h"
#include "task.h"
#include "thread_worker.h"

// Observe actual Coroutine deletion, not destruction of the task capture.
static void* watched = nullptr;
static int deletions = 0;
static bool reject_allocations = false;
void* operator new(std::size_t size) {
  if (reject_allocations) throw std::bad_alloc();
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  if (reject_allocations) return nullptr;
  return std::malloc(size ? size : 1);
}
void operator delete(void* p) noexcept {
  if (p && p == watched) {
    if (p == co::co_self()) _exit(77);
    ++deletions;
  }
  std::free(p);
}
#if defined(__cpp_sized_deallocation)
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
#endif
static void require(bool ok) {
  if (!ok) std::exit(1);
}
static int stop_when_done(void* arg);
static void ready_main() {
  require(co::ThreadEnv::Init());
  auto f = co::make_ready_future<int>(42);
  f.wait();
  require(f.get() == 42);
}
static void pending_main() {
  require(co::ThreadEnv::Init());
  co::Promise<int> p;
  auto f = p.get_future();
  bool caught = false;
  try {
    f.wait();
  } catch (const std::logic_error&) {
    caught = true;
  }
  require(caught);
  caught = false;
  try {
    (void)f.get();
  } catch (const std::logic_error&) {
    caught = true;
  }
  require(caught);
  p.set_value(7);
  require(f.get() == 7);
}
static void ready_coroutine() {
  bool returned = false;
  auto* c = co::co_create([&] {
    auto f = co::make_ready_future<int>(42);
    f.wait();
    returned = f.get() == 42;
  });
  require(c != nullptr);
  co::co_resume(c);
  require(returned);
  co::co_free(c);
}
static void require_invalid_future(co::Future<int>& f) {
  bool done = false;
  auto* c = co::co_create([&] {
    int rejected = 0;
    try {
      (void)f.get();
    } catch (const std::logic_error&) {
      ++rejected;
    }
    try {
      f.wait();
    } catch (const std::logic_error&) {
      ++rejected;
    }
    try {
      (void)f.get_exception();
    } catch (const std::logic_error&) {
      ++rejected;
    }
    require(rejected == 3);
    done = true;
  });
  co::co_resume(c);
  require(done);  // Invalid Futures must reject the call without suspending.
  co::co_free(c);
}
static void consumed_ready_future() {
  auto f = co::make_ready_future<int>(42);
  require(f.get() == 42);
  require_invalid_future(f);
}
static void consumed_promise_future() {
  co::Promise<int> p;
  auto f = p.get_future();
  p.set_value(42);
  require(f.get() == 42);
  require_invalid_future(f);
}
static void moved_future() {
  co::Promise<int> p;
  auto f = p.get_future();
  auto moved = std::move(f);
  require_invalid_future(f);
  p.set_value(42);
  require(moved.get() == 42);
}
static void future_get_exception_contract() {
  require(co::ThreadEnv::Init());
  // 1. Value-holding ready future rejects get_exception() without consuming value.
  {
    auto f = co::make_ready_future<int>(42);
    bool caught = false;
    try {
      (void)f.get_exception();
    } catch (const std::logic_error&) {
      caught = true;
    }
    require(caught);
    require(f.get() == 42);
  }
  // 2. Pending future on main throws logic_error without detaching Promise.
  {
    co::Promise<int> p;
    auto f = p.get_future();
    bool caught = false;
    try {
      (void)f.get_exception();
    } catch (const std::logic_error&) {
      caught = true;
    }
    require(caught);
    p.set_exception(std::runtime_error("boom"));
    auto ex = f.get_exception();
    require(bool(ex));
    bool rethrown = false;
    try {
      std::rethrow_exception(ex);
    } catch (const std::runtime_error& e) {
      rethrown = std::strcmp(e.what(), "boom") == 0;
    }
    require(rethrown);
  }
  // 3. Pending future in coroutine suspends and returns exception when Promise fails.
  {
    co::Promise<int> p;
    auto f = p.get_future();
    bool done = false;
    bool rethrown = false;
    auto* c = co::co_create([&] {
      auto ex = f.get_exception();
      try {
        std::rethrow_exception(ex);
      } catch (const std::runtime_error& e) {
        rethrown = std::strcmp(e.what(), "async_err") == 0;
      }
      done = true;
    });
    co::co_resume(c);
    require(!done);
    p.set_exception(std::runtime_error("async_err"));
    co::co_eventloop(stop_when_done, &done);
    require(done && rethrown);
    co::co_free(c);
  }
  // 4. Pending future in coroutine suspends, throws logic_error if Promise sets value,
  //    and leaves value intact for get().
  {
    co::Promise<int> p;
    auto f = p.get_future();
    bool done = false;
    bool caught = false;
    auto* c = co::co_create([&] {
      try {
        (void)f.get_exception();
      } catch (const std::logic_error&) {
        caught = true;
      }
      require(caught);
      require(f.get() == 77);
      done = true;
    });
    co::co_resume(c);
    require(!done);
    p.set_value(77);
    co::co_eventloop(stop_when_done, &done);
    require(done && caught);
    co::co_free(c);
  }
}
static void backend_instances() {
  int fds[2];
  require(pipe(fds) == 0);
  co::EpollCtx a;
  co::IoEvent ev{};
  ev.events = POLLIN;
  int first = 11, second = 22;
  ev.data = &first;
  require(a.add(fds[0], &ev) == 0);
  {
    co::EpollCtx b;
    ev.data = &second;
    require(b.add(fds[0], &ev) == 0);
    require(write(fds[1], "x", 1) == 1);
    require(b.wait(100) == 1);
    require(b.event(0).data == &second);
  }
  require(a.wait(100) == 1);
  require(a.event(0).data == &first);
  require(a.del(fds[0]) == 0);
  close(fds[0]);
  close(fds[1]);
}
static void task_reaping() {
  co::schedule(co::make_task([] { watched = co::co_self(); }));
  co::ThreadWorker w(0);
  w.run_loop(false);
  require(deletions == 1);
}
static void suspended_lifetime() {
  int runs = 0;
  auto* c = co::co_create([&] {
    ++runs;
    co::co_yield_ct();
    ++runs;
  });
  co::co_resume(c);
  bool reset_rejected = false, free_rejected = false;
  try {
    c->Reset();
  } catch (const std::logic_error&) {
    reset_rejected = true;
  }
  require(reset_rejected);
  try {
    co::co_free(c);
  } catch (const std::logic_error&) {
    free_rejected = true;
  }
  require(free_rejected);
  co::co_resume(c);
  require(runs == 2);
  c->Reset();
  co::co_resume(c);
  co::co_resume(c);
  require(runs == 4);
  co::co_free(c);
}
static void running_lifetime() {
  bool rejected = false;
  auto* c = co::co_create([&] {
    try {
      co::co_self()->Reset();
    } catch (const std::logic_error&) {
      rejected = true;
    }
  });
  co::co_resume(c);
  require(rejected);
  co::co_free(c);
}
static int stop_when_done(void* arg) { return *static_cast<bool*>(arg) ? -1 : 0; }
static void pending_future_eventloop() {
  co::Promise<int> p;
  auto f = p.get_future();
  bool done = false;
  auto* c = co::co_create([&] {
    require(f.get() == 42);
    done = true;
  });
  co::co_resume(c);
  require(!done);
  co::Promise<int> moved(std::move(p));
  moved.set_value(42);
  co::co_eventloop(stop_when_done, &done);
  require(done);
  co::co_free(c);
}
static void abandoned_waiting_future() {
  auto p = std::make_unique<co::Promise<int>>();
  auto f = p->get_future();
  bool caught = false;
  auto* c = co::co_create([&] {
    try {
      (void)f.get();
    } catch (const std::runtime_error&) {
      caught = true;
    }
  });
  co::co_resume(c);
  p.reset();
  co::co_eventloop(stop_when_done, &caught);
  require(caught);
  co::co_free(c);
}
static void condition_completion() {
  co::CoCond cond;
  int resumed = 0;
  bool done = false;
  auto body = [&] {
    require(cond.Timedwait(10) == 0);
    done = ++resumed == 2;
  };
  auto *a = co::co_create(body), *b = co::co_create(body);
  co::co_resume(a);
  co::co_resume(b);
  cond.Signal();
  cond.Broadcast();
  cond.Signal();
  co::co_eventloop(stop_when_done, &done);
  require(resumed == 2);
  co::co_free(a);
  co::co_free(b);
  done = false;
  auto* timer = co::co_create([&] {
    require(co::co_poll(nullptr, 0, 20) == 0);
    done = true;
  });
  co::co_resume(timer);
  co::co_eventloop(stop_when_done, &done);
  require(resumed == 2);
  co::co_free(timer);
}
static void run_one_event_batch() {
  co::co_eventloop([](void*) { return -1; }, nullptr);
}

template <typename Operation, typename Trigger>
static void run_suspended(Operation operation, Trigger after_suspend) {
  bool done = false;
  auto* c = co::co_create([&] {
    operation();
    done = true;
  });
  co::co_resume(c);
  require(!done);
  after_suspend();
  co::co_eventloop(stop_when_done, &done);
  require(done);
  co::co_free(c);
}

template <typename Operation>
static void run_hooked_without_yield(Operation operation) {
  bool done = false;
  auto* c = co::co_create([&] {
    co::co_enable_hook_sys();
    operation();
    done = true;
  });
  co::co_resume(c);
  require(done);
  co::co_free(c);
}

static void cond_signal_skips_expired_head() {
  int p[2];
  require(pipe(p) == 0);
  co::CoCond cond;
  bool expired = false, signaled = false;
  auto* first = co::co_create([&] {
    require(cond.Timedwait(10) == 0);
    expired = true;
  });
  auto* second = co::co_create([&] {
    require(cond.Timedwait(0) == 0);
    signaled = true;
  });
  auto* sender = co::co_create([&] {
    pollfd pf{p[0], POLLIN, 0};
    require(co::co_poll(&pf, 1, -1) == 1);
    cond.Signal();
  });
  co::co_resume(first);
  co::co_resume(second);
  co::co_resume(sender);
  require(write(p[1], "x", 1) == 1);
  usleep(30 * 1000);  // Deliver the pipe event and the expired timer in the same batch.
  co::co_eventloop(stop_when_done, &signaled);
  require(expired && signaled);
  co::co_free(first);
  co::co_free(second);
  co::co_free(sender);
  close(p[0]);
  close(p[1]);
}

static void make_hooked_connected_pair(int& cfd, int& sfd) {
  cfd = socket(AF_UNIX, SOCK_STREAM, 0);
  require(cfd >= 0);
  int sv[2];
  require(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  require(dup2(sv[0], cfd) == cfd);
  close(sv[0]);
  int fl = fcntl(cfd, F_GETFL, 0);
  require(fl >= 0 && fcntl(cfd, F_SETFL, fl) == 0);
  sfd = sv[1];
}

static bool would_block(ssize_t result) {
  return result == -1 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

// Fill a kernel-nonblocking descriptor outside the coroutine under test.
static void fill_write_buffer(int fd) {
  ssize_t n;
  do {
    n = write(fd, "x", 1);
  } while (n == 1);
  require(would_block(n));
}

static void hook_msg_dontwait_and_write_errors() {
  run_hooked_without_yield([] {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    require(fd >= 0);
    char ch;
    require(would_block(recv(fd, &ch, 1, MSG_DONTWAIT)));
    require(would_block(recvfrom(fd, &ch, 1, MSG_DONTWAIT, nullptr, nullptr)));
    close(fd);

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    require(fd >= 0);
    require(send(fd, "x", 1, 0) == -1 && errno == ENOTCONN);
    require(write(fd, "x", 1) == -1 && errno == ENOTCONN);
    close(fd);
  });

  int fd, peer;
  run_hooked_without_yield([&] { make_hooked_connected_pair(fd, peer); });
  fill_write_buffer(fd);
  run_hooked_without_yield([&] {
    require(would_block(send(fd, "x", 1, MSG_DONTWAIT)));
    require(would_block(sendto(fd, "x", 1, MSG_DONTWAIT, nullptr, 0)));
  });
  close(fd);
  close(peer);
}
static void hook_setenv_null_and_env_list() {
  const char* other = "LIBCO_TEST_ENV_Z";
  const char* names[] = {other, "LIBCO_TEST_ENV", other};
  co::co_set_env_list(names, 0);
  co::co_set_env_list(names, 3);
  require(setenv(other, "process", 1) == 0);
  bool done = false;
  auto* c = co::co_create([&] {
    co::co_enable_hook_sys();
    const char* volatile null_str = nullptr;
    errno = 0;
    require(setenv(null_str, "v", 1) == -1 && errno == EINVAL);
    errno = 0;
    require(unsetenv(null_str) == -1 && errno == EINVAL);
    require(getenv(null_str) == nullptr);  // NOLINT(clang-analyzer-unix.StdCLibraryFunctions):
                                           // intentionally tests null-safe hooked getenv
    require(getenv(other) == nullptr);
    require(unsetenv(other) == 0);
    require(setenv("LIBCO_TEST_ENV", "orig", 1) == 0);
    require(setenv(other, "local", 1) == 0);
    const char* got = getenv("LIBCO_TEST_ENV");
    require(got && std::strcmp(got, "orig") == 0);
    got = getenv(other);
    require(got && std::strcmp(got, "local") == 0);
    errno = 0;
    require(setenv("LIBCO_TEST_ENV", null_str, 1) == -1 && errno == EINVAL);
    got = getenv("LIBCO_TEST_ENV");
    require(got && std::strcmp(got, "orig") == 0);
    done = true;
  });
  co::co_resume(c);
  require(done);
  co::co_free(c);
  const char* got = getenv(other);
  require(got && std::strcmp(got, "process") == 0);
}
static void create_empty_and_yield_uninit() {
  {
    errno = 0;
    auto* c = co::co_create({});
    require(c == nullptr && errno == EINVAL);
    bool ran = false;
    auto* ok = co::co_create([&] { ran = true; });
    require(ok != nullptr);
    co::co_resume(ok);
    require(ran);
    co::co_free(ok);
  }
  {
    bool caught = false;
    std::thread([&] {
      try {
        co::co_yield_ct();
      } catch (const std::logic_error&) {
        caught = true;
      }
    }).join();
    require(caught);
  }
}
using AcceptFunction = int (*)(int, sockaddr*, socklen_t*);

static void make_tcp_pair(int& client, int& server, AcceptFunction accept_connection = ::accept,
                          bool nonblocking_listener = false) {
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  require(listener >= 0);
  if (nonblocking_listener) {
    require(fcntl(listener, F_SETFL, O_NONBLOCK) == 0);
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof(addr);
  require(bind(listener, reinterpret_cast<sockaddr*>(&addr), len) == 0);
  require(listen(listener, 1) == 0);
  require(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
  client = socket(AF_INET, SOCK_STREAM, 0);
  require(client >= 0);
  require(connect(client, reinterpret_cast<sockaddr*>(&addr), len) == 0);
  server = accept_connection(listener, nullptr, nullptr);
  require(server >= 0);
  close(listener);
}

static void owned_socket_read_wait() {
  int peer, fd;
  make_tcp_pair(peer, fd);
  require(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
  bool ready_for_eof = false;
  bool done = false;
  auto* reader = co::co_create([&] {
    char byte;
    require(read(fd, &byte, 1) == -1 && errno == EAGAIN);
    require(write(peer, "A", 1) == 1);
    pollfd ready{fd, POLLIN, 0};
    require(::poll(&ready, 1, 500) == 1 && (ready.revents & POLLIN));
    require(co::detail::WaitForReadableSocket(fd));
    require(read(fd, &byte, 1) == 1 && byte == 'A');

    require(read(fd, &byte, 1) == -1 && errno == EAGAIN);
    ready_for_eof = true;
    require(co::detail::WaitForReadableSocket(fd));
    require(read(fd, &byte, 1) == 0);
    done = true;
  });
  require(reader != nullptr);
  co::co_resume(reader);
  co::co_eventloop(stop_when_done, &ready_for_eof);
  require(!done);
  require(shutdown(peer, SHUT_WR) == 0);
  co::co_eventloop(stop_when_done, &done);
  co::co_free(reader);
  close(fd);
  close(peer);
}

static short native_poll_events(int fd, short events) {
  pollfd p{fd, events, 0};
  int n = ::poll(&p, 1, 0);
  require(n == (p.revents != 0));
  return p.revents;
}

template <typename Trigger>
static short poll_after(int fd, short events, int timeout_ms, Trigger trigger) {
  pollfd p{fd, events, 0};
  run_suspended(
      [&] {
        int n = co::co_poll(&p, 1, timeout_ms);
        require(n == (p.revents != 0));
      },
      trigger);
  return p.revents;
}

static void poll_kqueue_events_and_hup() {
  {
    int p[2];
    require(pipe(p) == 0);
    short seen =
        poll_after(p[0], POLLIN | POLLRDNORM, -1, [&] { require(write(p[1], "x", 1) == 1); });
    require((seen & POLLIN) != 0 && seen == native_poll_events(p[0], POLLIN | POLLRDNORM));
    close(p[0]);
    close(p[1]);
  }

  for (short events : {short(POLLIN), short(POLLHUP | POLLERR), short(POLLERR)}) {
    int sv[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    // A clean close need not wake a waiter asking only for POLLERR.
    short seen = poll_after(sv[0], events, events == POLLERR ? 50 : -1, [&] { close(sv[1]); });
    if (events == POLLIN) {
      require((seen & (POLLHUP | POLLERR)) != 0);
    } else if (events == (POLLHUP | POLLERR)) {
      require((seen & POLLHUP) != 0 && (seen & (POLLIN | POLLOUT)) == 0);
    } else {
      require(seen == native_poll_events(sv[0], events));
    }
    close(sv[0]);
  }

  {
    int p[2];
    require(pipe(p) == 0);
    require(fcntl(p[1], F_SETFL, O_NONBLOCK) == 0);
    fill_write_buffer(p[1]);
    short seen = poll_after(p[1], POLLOUT, -1, [&] { close(p[0]); });
    require(seen != 0 && seen == native_poll_events(p[1], POLLOUT));
    close(p[1]);
  }

  for (short events : {short(POLLIN), short(POLLHUP | POLLERR)}) {
    int client, peer;
    make_tcp_pair(client, peer);
    short seen = poll_after(client, events, 300, [&] {
      linger reset{1, 0};
      require(setsockopt(peer, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
      close(peer);
    });
    require(seen == native_poll_events(client, events));
    close(client);
  }

  for (short events : {short(POLLIN), short(POLLHUP)}) {
    int client, peer;
    make_tcp_pair(client, peer);
    short seen = poll_after(client, events, 100, [&] { require(shutdown(peer, SHUT_WR) == 0); });
    require(seen == native_poll_events(client, events));
    require(send(client, "ok", 2, MSG_DONTWAIT) == 2);
    close(client);
    close(peer);
  }

  for (short events : {short(POLLOUT | POLLHUP), short(POLLOUT | POLLERR | POLLHUP)}) {
    int sv[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    require(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
    fill_write_buffer(sv[0]);
    require(native_poll_events(sv[0], events) == 0);
    pollfd p{sv[0], events, 0};
    bool half_closed = false;
#if defined(__APPLE__)
    const int timeout_ms = -1;  // kqueue reports HUP on the peer's write half-close.
#else
    const int timeout_ms = 100;
#endif
    run_suspended(
        [&] {
          int n = co::co_poll(&p, 1, timeout_ms);
          require(half_closed && n == (p.revents != 0));
        },
        [&] {
          require(write(sv[1], "x", 1) == 1);
          run_one_event_batch();  // Ordinary input must leave the waiter suspended.
          require(shutdown(sv[1], SHUT_WR) == 0);
          half_closed = true;
        });
    require(p.revents == native_poll_events(sv[0], events));
#if defined(__APPLE__)
    require((p.revents & POLLHUP) != 0);
#endif
    close(sv[0]);
    close(sv[1]);
  }
}

static void set_read_timeout(int fd, timeval timeout) {
  require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
}
static void hook_timeval_timeouts() {
  // A zero timeout disables the deadline. The large timeout overflows a 32-bit ms count.
  for (timeval timeout : {timeval{0, 0}, timeval{4294967, 296000}}) {
    int fd, peer;
    run_suspended(
        [&] {
          co::co_enable_hook_sys();
          make_hooked_connected_pair(fd, peer);
          set_read_timeout(fd, timeout);
          char ch;
          require(recv(fd, &ch, 1, 0) == 1 && ch == 'x');
        },
        [&] {
          usleep(50 * 1000);
          run_one_event_batch();
          require(write(peer, "x", 1) == 1);
        });
    close(fd);
    close(peer);
  }

  // A positive sub-millisecond timeout rounds up and expires after suspension.
  run_suspended(
      [] {
        co::co_enable_hook_sys();
        int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
        require(fd >= 0);
        set_read_timeout(fd, {0, 500});
        char ch;
        require(would_block(recv(fd, &ch, 1, 0)));
        close(fd);
      },
      [] {});
}

static void hook_zero_length_reads() {
  run_hooked_without_yield([] {
    int fd, peer;
    make_hooked_connected_pair(fd, peer);
    set_read_timeout(fd, {0, 0});
    char ch;
    require(read(fd, &ch, 0) == 0);
    close(fd);
    close(peer);
  });

  for (bool use_recvfrom : {false, true}) {
    auto receive_zero = [use_recvfrom](int fd) {
      char ch;
      return use_recvfrom ? recvfrom(fd, &ch, 0, 0, nullptr, nullptr) : recv(fd, &ch, 0, 0);
    };
    int sv[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    timeval timeout{0, 50 * 1000};
    set_read_timeout(sv[0], timeout);
    ssize_t native = receive_zero(sv[0]);
    require(native == 0 || would_block(native));
    close(sv[0]);
    close(sv[1]);

    int fd, peer;
    run_hooked_without_yield([&] {
      make_hooked_connected_pair(fd, peer);
      set_read_timeout(fd, {0, 0});
    });
    if (native == 0) {
      run_hooked_without_yield([&] { require(receive_zero(fd) == 0); });
    } else {
      run_suspended(
          [&] {
            co::co_enable_hook_sys();
            set_read_timeout(fd, timeout);
            require(would_block(receive_zero(fd)));
          },
          [] {});
      run_suspended(
          [&] {
            co::co_enable_hook_sys();
            set_read_timeout(fd, {0, 0});
            require(receive_zero(fd) == 0);
          },
          [&] { require(write(peer, "x", 1) == 1); });
    }
    close(fd);
    close(peer);
  }
}

static void check_competing_readers(int fd, int peer, bool second_uses_recv) {
  int completed = 0;
  auto receive = [&](bool use_recv) {
    co::co_enable_hook_sys();
    char ch;
    ssize_t n = use_recv ? recv(fd, &ch, 1, 0) : read(fd, &ch, 1);
    require(n == 1 && ch == (completed == 0 ? 'A' : 'B'));
    if (++completed == 1) {
      // The other reader must yield so this timer can deliver the second byte.
      require(co::co_poll(nullptr, 0, 20) == 0);
      require(write(peer, "B", 1) == 1);
    }
  };
  auto* first = co::co_create([&] { receive(false); });
  auto* second = co::co_create([&] { receive(second_uses_recv); });
  co::co_resume(first);
  co::co_resume(second);
  require(completed == 0);

  require(write(peer, "A", 1) == 1);
  co::co_eventloop([](void* arg) { return *static_cast<int*>(arg) == 2 ? -1 : 0; }, &completed);
  require(completed == 2);
  co::co_free(first);
  co::co_free(second);
}

static void hook_multi_reader_retry() {
  for (timeval timeout : {timeval{0, 0}, timeval{0, 300 * 1000}}) {
    int fd, peer;
    run_hooked_without_yield([&] {
      make_hooked_connected_pair(fd, peer);
      set_read_timeout(fd, timeout);
    });
    check_competing_readers(fd, peer, true);
    close(fd);
    close(peer);
  }
}

static void hook_co_accept_nonblocking_first_read() {
  auto check_timeout = [](bool use_recv, bool nonblocking_listener) {
    int peer, fd;
    make_tcp_pair(peer, fd, co::co_accept, nonblocking_listener);
    const auto start = co::GetTickMS();
    run_suspended(
        [&] {
          co::co_enable_hook_sys();
          set_read_timeout(fd, {0, 120 * 1000});
          char ch;
          require(would_block(use_recv ? recv(fd, &ch, 1, 0) : read(fd, &ch, 1)));
        },
        [] {});
    require(co::GetTickMS() - start < 200);
    close(fd);
    close(peer);
  };
  check_timeout(false, false);
  check_timeout(true, false);
#if defined(__linux__)
  check_timeout(false, true);
#endif

  int peer, fd;
  make_tcp_pair(peer, fd, co::co_accept);
  run_suspended(
      [&] {
        co::co_enable_hook_sys();
        char ch;
        require(read(fd, &ch, 1) == 1 && ch == 'Z');
      },
      [&] { require(write(peer, "Z", 1) == 1); });
  close(fd);
  close(peer);
}

static void hook_co_accept_concurrent_read_no_block() {
  int peer, fd;
  make_tcp_pair(peer, fd, co::co_accept);
  run_hooked_without_yield([&] { set_read_timeout(fd, {0, 0}); });
  check_competing_readers(fd, peer, false);
  close(fd);
  close(peer);
}

static int bind_loopback_udp(sockaddr_in& addr) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  require(fd >= 0);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof(addr);
  require(bind(fd, reinterpret_cast<sockaddr*>(&addr), len) == 0);
  require(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
  return fd;
}

static void hook_datagram_read_boundaries() {
  int fd;
  sockaddr_in addr{};
  run_suspended(
      [&] {
        co::co_enable_hook_sys();
        fd = bind_loopback_udp(addr);
        char buf[8];
        require(read(fd, buf, sizeof(buf)) == 2 && std::memcmp(buf, "AB", 2) == 0);
        require(read(fd, buf, sizeof(buf)) == 2 && std::memcmp(buf, "CD", 2) == 0);
      },
      [&] {
        for (const char* data : {"AB", "CD"}) {
          require(sendto(fd, data, 2, 0, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 2);
        }
      });
  close(fd);
}

#ifdef MSG_ERRQUEUE
static void hook_recv_msg_errqueue() {
  int fd;
  sockaddr_in addr{};
  char buf[8];
  run_hooked_without_yield([&] {
    fd = bind_loopback_udp(addr);
    set_read_timeout(fd, {0, 150 * 1000});
    require(would_block(recv(fd, buf, sizeof(buf), MSG_ERRQUEUE)));
  });

  require(sendto(fd, "hello", 5, 0, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 5);
  pollfd normal{fd, POLLIN, 0};
  require(::poll(&normal, 1, 1000) == 1 && (normal.revents & POLLIN) != 0);
  run_hooked_without_yield([&] {
    set_read_timeout(fd, {0, 0});
    require(would_block(recv(fd, buf, sizeof(buf), MSG_ERRQUEUE)));
    require(would_block(recvfrom(fd, buf, sizeof(buf), MSG_ERRQUEUE, nullptr, nullptr)));
    require(recv(fd, buf, sizeof(buf), 0) == 5 && std::memcmp(buf, "hello", 5) == 0);
  });
  close(fd);
}
#endif
static void hook_rejects_waitall() {
  run_hooked_without_yield([] {
    int fd, peer;
    make_hooked_connected_pair(fd, peer);
    require(write(peer, "A", 1) == 1);
    char ch;
    require(recv(fd, &ch, 1, MSG_WAITALL) == -1 && errno == EOPNOTSUPP);
    require(recvfrom(fd, &ch, 1, MSG_PEEK | MSG_WAITALL, nullptr, nullptr) == -1 &&
            errno == EOPNOTSUPP);
    require(recv(fd, &ch, 1, MSG_PEEK) == 1 && ch == 'A');
    require(recv(fd, &ch, 1, MSG_WAITALL | MSG_DONTWAIT) == 1 && ch == 'A');
    close(fd);
    close(peer);

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    require(fd >= 0);
    require(recvfrom(fd, &ch, 0, MSG_WAITALL, nullptr, nullptr) == -1 && errno == EOPNOTSUPP);
    close(fd);
  });
}

static void hook_rejects_msg_oob() {
  int peer, fd;
  make_tcp_pair(peer, fd, co::co_accept);
  require(send(peer, "!", 1, MSG_OOB) == 1);
  require(write(peer, "x", 1) == 1);
  // The following ordinary byte confirms that the urgent byte has arrived.
  pollfd readable{fd, POLLIN, 0};
  require(poll(&readable, 1, 1000) == 1 && (readable.revents & POLLIN));
  run_hooked_without_yield([&] {
    char ch;
    require(recv(fd, &ch, 1, MSG_OOB) == -1 && errno == EOPNOTSUPP);
    require(recvfrom(fd, &ch, 1, MSG_OOB, nullptr, nullptr) == -1 && errno == EOPNOTSUPP);
    require(recv(fd, &ch, 1, MSG_OOB | MSG_DONTWAIT) == 1 && ch == '!');
  });
  close(fd);
  close(peer);
}

static void poll_rejects_priority_wait() {
  int p[2];
  require(pipe(p) == 0);
  pollfd fds[] = {{p[1], POLLOUT, 0}, {p[0], POLLPRI, 0}};
  run_hooked_without_yield(
      [&] { require(co::co_poll(&fds[1], 1, -1) == -1 && errno == EOPNOTSUPP); });
  require(write(p[1], "x", 1) == 1);
  fds[1].events |= POLLIN;
  const short native = native_poll_events(p[0], fds[1].events);
  run_hooked_without_yield([&] {
    require(poll(fds, 2, 100) == -1 && errno == EOPNOTSUPP);
    require(co::co_poll(&fds[1], 1, 0) == 1 && fds[1].revents == native);
    require(poll(&fds[1], 1, 0) == 1 && fds[1].revents == native);
    fds[1].fd = -1;
    require(co::co_poll(fds, 2, 100) == 1 && fds[1].revents == 0);
  });
  close(p[0]);
  close(p[1]);
}

static void poll_multi_fd_zero_alloc() {
  int p1[2];
  int p2[2];
  require(pipe(p1) == 0);
  require(pipe(p2) == 0);
  require(co::ThreadEnv::Init());
  run_one_event_batch();  // Warm up EpollCtx's one-time event buffer before rejecting allocs.

  // 1. Immediate-ready distinct and duplicate multi-fd co_poll (<= 16 fds) allocate 0 bytes.
  require(write(p1[1], "a", 1) == 1);
  run_hooked_without_yield([&] {
    pollfd distinct[3] = {{p1[0], POLLIN, 0}, {p2[0], POLLIN, 0}, {-1, POLLIN, POLLIN}};
    reject_allocations = true;
    int n = co::co_poll(distinct, 3, 500);
    reject_allocations = false;
    require(n == 1 && (distinct[0].revents & POLLIN) != 0 && distinct[1].revents == 0 &&
            distinct[2].revents == 0);

    pollfd dup_fds[4] = {
        {p1[0], POLLIN, 0},
        {p1[0], POLLIN, 0},
        {p2[0], POLLIN, 0},
        {-1, POLLIN, POLLIN},
    };
    reject_allocations = true;
    n = co::co_poll(dup_fds, 4, 500);
    reject_allocations = false;
    require(n == 2 && (dup_fds[0].revents & POLLIN) != 0 && (dup_fds[1].revents & POLLIN) != 0 &&
            dup_fds[2].revents == 0 && dup_fds[3].revents == 0);
  });
  char ch = 0;
  require(read(p1[0], &ch, 1) == 1 && ch == 'a');

  // 2. Suspended WaitOnBackend with 4 entries uses stack_items (0 heap allocations in PollState).
  bool neg_timeout_done = false;
  auto* neg_co = co::co_create([&] {
    pollfd disabled[4] = {
        {-1, POLLIN, POLLIN},
        {-1, POLLIN, POLLIN},
        {-1, POLLIN, POLLIN},
        {-1, POLLIN, POLLIN},
    };
    reject_allocations = true;
    int n = co::co_poll(disabled, 4, 5);
    reject_allocations = false;
    require(n == 0 && disabled[0].revents == 0 && disabled[1].revents == 0 &&
            disabled[2].revents == 0 && disabled[3].revents == 0);
    neg_timeout_done = true;
  });
  co::co_resume(neg_co);
  co::co_eventloop(stop_when_done, &neg_timeout_done);
  require(neg_timeout_done);
  co::co_free(neg_co);

  // 3. Suspended distinct & duplicate multi-fd waits preserve wakeup, revents expansion, and
  // timeout clearing (zero-alloc end-to-end on epoll too).
  pollfd dup_fds[4] = {
      {p1[0], POLLIN, POLLIN},
      {p1[0], POLLIN, POLLIN},
      {p2[0], POLLIN, POLLIN},
      {-1, POLLIN, POLLIN},
  };
  bool timeout_done = false;
  auto* tco = co::co_create([&] {
#if !defined(__APPLE__) && !defined(__FreeBSD__)
    reject_allocations = true;
#endif
    int n = co::co_poll(dup_fds, 4, 5);
    reject_allocations = false;
    require(n == 0 && dup_fds[0].revents == 0 && dup_fds[1].revents == 0 &&
            dup_fds[2].revents == 0 && dup_fds[3].revents == 0);
    timeout_done = true;
  });
  co::co_resume(tco);
  co::co_eventloop(stop_when_done, &timeout_done);
  require(timeout_done);
  co::co_free(tco);

  run_suspended(
      [&] {
#if !defined(__APPLE__) && !defined(__FreeBSD__)
        reject_allocations = true;
#endif
        int n = co::co_poll(dup_fds, 4, 500);
        reject_allocations = false;
        require(n == 2 && (dup_fds[0].revents & POLLIN) != 0 &&
                (dup_fds[1].revents & POLLIN) != 0 && dup_fds[2].revents == 0 &&
                dup_fds[3].revents == 0);
      },
      [&] { require(write(p1[1], "b", 1) == 1); });

  // 4. Large-nfds (> 16) heap fallback still merges duplicates and expands revents accurately.
  pollfd large_fds[18];
  for (int i = 0; i < 16; ++i) large_fds[i] = {-1, POLLIN, POLLIN};
  large_fds[16] = {p1[0], POLLIN, 0};
  large_fds[17] = {p1[0], POLLIN, 0};
  run_hooked_without_yield([&] {
    int n = co::co_poll(large_fds, 18, 100);
    require(n == 2 && (large_fds[16].revents & POLLIN) != 0 &&
            (large_fds[17].revents & POLLIN) != 0 && large_fds[0].revents == 0);
  });

  close(p1[0]);
  close(p1[1]);
  close(p2[0]);
  close(p2[1]);
}

static void hook_rejects_stream_rcvlowat() {
  int peer, fd;
  make_tcp_pair(peer, fd, co::co_accept);
  require(write(peer, "A", 1) == 1);
  char buf[4];
  require(recv(fd, buf, 1, MSG_PEEK) == 1 && buf[0] == 'A');
  int lowat = sizeof(buf);
  require(setsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &lowat, sizeof(lowat)) == 0);

  run_hooked_without_yield([&] {
    require(read(fd, buf, 1) == -1 && errno == EOPNOTSUPP);
    require(recv(fd, buf, sizeof(buf), 0) == -1 && errno == EOPNOTSUPP);
    require(recvfrom(fd, buf, 1, 0, nullptr, nullptr) == -1 && errno == EOPNOTSUPP);
    require(read(fd, buf, 0) == 0);
    require(recv(fd, buf, 0, 0) == 0);
    require(recvfrom(fd, buf, 0, 0, nullptr, nullptr) == 0);
    require(recv(fd, buf, 1, MSG_DONTWAIT) == 1 && buf[0] == 'A');
  });

  // Lowering SO_RCVLOWAT back to 1 (even while hooks are disabled) restores managed reads.
  int default_lowat = 1;
  require(setsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &default_lowat, sizeof(default_lowat)) == 0);
  require(write(peer, "B", 1) == 1);
  require(recv(fd, buf, 1, MSG_PEEK) == 1 && buf[0] == 'B');
  run_hooked_without_yield([&] { require(read(fd, buf, 1) == 1 && buf[0] == 'B'); });

  close(fd);
  close(peer);
}

static void hook_flat_fd_table_zero_alloc() {
  run_hooked_without_yield([] {
    reject_allocations = true;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    reject_allocations = false;
    require(fd >= 0);
    require(close(fd) == 0);
  });
}

static void coroutine_pool_zero_alloc_and_isolation() {
  const char* env_names[] = {"LIBCO_POOL_ENV"};
  co::co_set_env_list(env_names, 1);

  errno = 0;
  require(!co::ThreadEnv::ConfigureCoroutinePool({4, 4, 1024}) && errno == EINVAL);
  errno = 0;
  require(!co::ThreadEnv::ConfigureCoroutinePool({4, 4, ~size_t{0}}) && errno == EINVAL);
  require(co::ThreadEnv::ConfigureCoroutinePool({4, 4, 64 * 1024}));

  co::Coroutine* first_co = nullptr;
  {
    auto* c = co::co_create([&] {
      first_co = co::co_self();
      co::co_enable_hook_sys();
      require(setenv("LIBCO_POOL_ENV", "dirty", 1) == 0);
      co::co_yield_ct();
    });
    require(c != nullptr);
    co::co_resume(c);
    // Suspended pooled coroutine must still reject Reset and Free.
    bool rejected = false;
    try {
      c->Reset();
    } catch (const std::logic_error&) {
      rejected = true;
    }
    require(rejected);
    rejected = false;
    try {
      co::co_free(c);
    } catch (const std::logic_error&) {
      rejected = true;
    }
    require(rejected);
    co::co_resume(c);
    c->Reset();
    co::co_resume(c);
    co::co_resume(c);
    co::co_free(c);
  }
  require(first_co != nullptr);

  // Subsequent create/resume/free must reuse pooled coroutine with zero heap allocations and clean
  // state (hook flag and sys_envs reset). Keep lambda capture <= 1 pointer to stay within
  // std::function SBO across standard libraries.
  struct PoolCheckState {
    int runs{0};
    bool hook_leaked{false};
    bool env_leaked{false};
    co::Coroutine* reused_co{nullptr};
  } state;
  for (int i = 0; i < 50; ++i) {
    reject_allocations = true;
    auto* c = co::co_create([&state] {
      if (state.reused_co == nullptr) state.reused_co = co::co_self();
      if (co::co_is_enable_sys_hook()) state.hook_leaked = true;
      co::co_enable_hook_sys();
      if (getenv("LIBCO_POOL_ENV") != nullptr) state.env_leaked = true;
      ++state.runs;
    });
    require(c != nullptr);
    co::co_resume(c);
    co::co_free(c);
    reject_allocations = false;
  }
  require(state.runs == 50 && state.reused_co == first_co && !state.hook_leaked &&
          !state.env_leaked);

  // Scheduled task execution reuses pooled coroutine without allocating in RunTasks/Reap.
  int task_runs = 0;
  auto task = co::make_task([&] {
    watched = co::co_self();
    ++task_runs;
  });
  co::schedule(std::move(task));
  co::ThreadWorker worker(0);
  reject_allocations = true;
  worker.run_loop(false);
  reject_allocations = false;
  require(task_runs == 1 && deletions == 0);

  // Suspending task destructor still keeps its stack alive and recycles cleanly when finished.
  struct PooledSuspendingTask : co::Task {
    bool& destroyed;
    explicit PooledSuspendingTask(bool& d) : destroyed(d) {}
    void run() override {}
    ~PooledSuspendingTask() override {
      require(co::co_poll(nullptr, 0, 5) == 0);
      destroyed = true;
    }
  };
  bool destroyed = false;
  co::schedule(std::make_unique<PooledSuspendingTask>(destroyed));
  worker.run_loop(false);
  require(!destroyed);
  co::co_eventloop(stop_when_done, &destroyed);
  require(destroyed);

  // Shrinking pool capacity to 0 frees cached coroutines cleanly.
  require(co::ThreadEnv::ConfigureCoroutinePool({0, 0, 256 * 1024}));
  require(deletions == 1);
}

static void eventloop_options_and_empty_timer_fastpath() {
  errno = 0;
  require(!co::ThreadEnv::SetEventLoopOptions({-2, 0}) && errno == EINVAL);
  errno = 0;
  require(!co::ThreadEnv::SetEventLoopOptions({1, -1}) && errno == EINVAL);

  const auto ns1 = co::GetTickNS();
  const auto us1 = co::GetTickUS();
  const auto ms1 = co::GetTickMS();
  require(ns1 > 0 && us1 > 0 && ms1 > 0);

  // Pure non-blocking event loop must not sleep 1 ms per idle tick.
  require(co::ThreadEnv::SetEventLoopOptions({0, 0}));
  int ticks = 0;
  const auto start_ms = co::GetTickMS();
  co::co_eventloop(
      [](void* arg) {
        int* count = static_cast<int*>(arg);
        return ++(*count) >= 50 ? -1 : 0;
      },
      &ticks);
  const auto elapsed_ms = co::GetTickMS() - start_ms;
  require(ticks == 50 && elapsed_ms < 30);

  // Infinite idle_wait_ms (-1) must still wake immediately on pre-queued ready waiters,
  // scheduled tasks, and armed timers without deadlocking.
  require(co::ThreadEnv::SetEventLoopOptions({-1, 0}));
  {
    co::Promise<int> p;
    auto f = p.get_future();
    bool future_done = false;
    auto* waiter = co::co_create([&] {
      require(f.get() == 99);
      future_done = true;
    });
    co::co_resume(waiter);
    require(!future_done);
    p.set_value(99);  // Pre-queues waiter into ready_ before co_eventloop enters wait().
    co::co_eventloop(stop_when_done, &future_done);
    require(future_done);
    co::co_free(waiter);

    bool timer_done = false;
    auto* sleeper = co::co_create([&] {
      require(co::co_poll(nullptr, 0, 5) == 0);
      timer_done = true;
    });
    co::co_resume(sleeper);
    require(!timer_done);
    co::co_eventloop(stop_when_done, &timer_done);
    require(timer_done);
    co::co_free(sleeper);
  }

  // Hybrid busy-poll wakes I/O waiters cleanly and falls back to idle_wait_ms when quiet.
  require(co::ThreadEnv::SetEventLoopOptions({1, 200}));
  int p[2];
  require(pipe(p) == 0);
  bool read_ok = false;
  auto* reader = co::co_create([&] {
    pollfd pf{p[0], POLLIN, 0};
    require(co::co_poll(&pf, 1, 500) == 1 && (pf.revents & POLLIN) != 0);
    char ch = 0;
    require(read(p[0], &ch, 1) == 1 && ch == 'k');
    read_ok = true;
  });
  co::co_resume(reader);
  require(!read_ok);
  require(write(p[1], "k", 1) == 1);
  co::co_eventloop(stop_when_done, &read_ok);
  require(read_ok);
  co::co_free(reader);
  close(p[0]);
  close(p[1]);

  // Empty timer wheel tracks emptiness and fast-forwards cursor without scanning stale slots.
  co::Timeout timers;
  co::TimerList expired;
  require(timers.empty());
  const auto now = co::GetTickMS();
  co::TimerItem item;
  const auto later = now + 100000;
  item.expire_time_ms = later + 5;
  require(timers.AddItem(&item, later) == 0);
  require(!timers.empty());
  timers.TakeAll(later + 4, &expired);
  require(expired.empty() && !timers.empty());
  timers.TakeAll(later + 5, &expired);
  require(expired.pop_head() == &item && expired.empty() && timers.empty());

  require(co::GetTickNS() >= ns1);
}

static void hook_atomic_table_concurrent_stress() {
  constexpr int kThreads = 4;
  constexpr int kRounds = 120;
  std::atomic<int> completed{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&completed] {
      for (int r = 0; r < kRounds; ++r) {
        int cfd = -1;
        int sfd = -1;
        bool done = false;
        auto* co = co::co_create([&] {
          co::co_enable_hook_sys();
          make_hooked_connected_pair(cfd, sfd);
          int lowat = 2;
          require(setsockopt(cfd, SOL_SOCKET, SO_RCVLOWAT, &lowat, sizeof(lowat)) == 0);
          char ch = 0;
          require(read(cfd, &ch, 1) == -1 && errno == EOPNOTSUPP);
          lowat = 1;
          require(setsockopt(cfd, SOL_SOCKET, SO_RCVLOWAT, &lowat, sizeof(lowat)) == 0);
          const char out = 'z';
          require(write(sfd, &out, 1) == 1);
          require(read(cfd, &ch, 1) == 1 && ch == 'z');
          require(fcntl(cfd, F_GETFL, 0) >= 0);
          require(close(cfd) == 0);
          require(close(sfd) == 0);
          done = true;
        });
        require(co != nullptr);
        co::co_resume(co);
        require(done);
        co::co_free(co);
      }
      completed.fetch_add(1, std::memory_order_relaxed);
    });
  }
  for (auto& th : threads) th.join();
  require(completed.load(std::memory_order_relaxed) == kThreads);
}
static void future_single_waiter() {
  co::Promise<int> p;
  auto f = p.get_future();
  bool done = false;
  auto* c = co::co_create([&] {
    require(f.get() == 9);
    done = true;
  });
  co::co_resume(c);
  p.set_value(9);
  bool rejected = false;
  try {
    (void)f.get();
  } catch (const std::logic_error&) {
    rejected = true;
  }
  require(rejected);
  co::co_eventloop(stop_when_done, &done);
  co::co_free(c);
}
static void reentrant_task_destruction() {
  struct ReentrantTask : co::Task {
    bool& destroyed;
    explicit ReentrantTask(bool& destroyed) : destroyed(destroyed) {}
    void run() override { watched = co::co_self(); }
    ~ReentrantTask() override {
      co::ThreadWorker nested(0);
      nested.run_loop(false);
      destroyed = true;
    }
  };
  bool destroyed = false;
  co::schedule(std::make_unique<ReentrantTask>(destroyed));
  co::ThreadWorker worker(0);
  worker.run_loop(false);
  require(destroyed && deletions == 1);
}
static void allocation_free_completion() {
  co::schedule(co::make_task([] {
    watched = co::co_self();
    reject_allocations = true;
  }));
  co::ThreadWorker worker(0);
  worker.run_loop(false);
  reject_allocations = false;
  require(deletions == 1);
}
static void suspended_task_destruction() {
  struct SuspendingTask : co::Task {
    bool& destroyed;
    explicit SuspendingTask(bool& destroyed) : destroyed(destroyed) {}
    void run() override { watched = co::co_self(); }
    ~SuspendingTask() override {
      require(co::co_poll(nullptr, 0, 5) == 0);
      destroyed = true;
    }
  };
  bool destroyed = false;
  co::schedule(std::make_unique<SuspendingTask>(destroyed));
  co::ThreadWorker worker(0);
  worker.run_loop(false);
  require(!destroyed && deletions == 0);
  co::co_eventloop(stop_when_done, &destroyed);
  require(destroyed && deletions == 1);
}
static void expired_wait_deadline() {
  bool done = false;
  auto* c = co::co_create([&] {
    co::detail::WaitRecord wait;
    co::detail::WaitTimer timer(wait);
    require(timer.Arm(co::GetTickMS() - 1) == 0);
    wait.Suspend();
    done = true;
  });
  co::co_resume(c);
  require(done);
  co::co_free(c);
}
static void timer_expired_only() {
  co::Timeout timers;
  co::TimerList expired;
  const auto now = co::GetTickMS();
  timers.TakeAll(now, &expired);
  co::TimerItem due, later;
  due.expire_time_ms = now + 59999;
  later.expire_time_ms = now + 90000;
  require(timers.AddItem(&due, now) == 0);
  require(timers.AddItem(&later, now) == 0);
  reject_allocations = true;
  timers.TakeAll(now + 59999, &expired);
  require(expired.pop_head() == &due);
  require(expired.empty());
  timers.TakeAll(now + 89999, &expired);
  require(expired.empty());
  timers.TakeAll(now + 90000, &expired);
  require(expired.pop_head() == &later);
  require(expired.empty());
  timers.TakeAll(now + 90000, &expired);
  require(expired.empty());
  reject_allocations = false;
}
static void timer_multiple_rotations() {
  co::Timeout timers;
  co::TimerList expired;
  const auto now = co::GetTickMS();
  timers.TakeAll(now, &expired);
  co::TimerItem item;
  item.expire_time_ms = now + 180000;
  require(timers.AddItem(&item, now) == 0);
  for (auto elapsed : {59999, 119998, 179997, 179999}) {
    timers.TakeAll(now + elapsed, &expired);
    require(expired.empty());
  }
  timers.TakeAll(now + 180000, &expired);
  require(expired.pop_head() == &item);
  require(expired.empty());
  timers.TakeAll(now + 240000, &expired);
  require(expired.empty());
}
static void timer_cancel_and_rearm() {
  co::Timeout timers;
  co::TimerList expired;
  const auto now = co::GetTickMS();
  timers.TakeAll(now, &expired);
  co::TimerItem item;
  item.expire_time_ms = now + 90000;
  require(timers.AddItem(&item, now) == 0);
  timers.TakeAll(now + 60000, &expired);
  require(expired.empty());
  co::Timeout::Remove(&item);
  co::Timeout::Remove(&item);
  timers.TakeAll(now + 90000, &expired);
  require(expired.empty());
  item.expire_time_ms = now + 90001;
  require(timers.AddItem(&item, now + 90000) == 0);
  timers.TakeAll(now + 90001, &expired);
  require(expired.pop_head() == &item);
  require(expired.empty());
}
static void timer_large_time_jump() {
  co::Timeout timers;
  co::TimerList expired;
  const auto now = co::GetTickMS();
  timers.TakeAll(now, &expired);
  co::TimerItem item;
  item.expire_time_ms = now + 100;
  require(timers.AddItem(&item, now) == 0);
  timers.TakeAll(now + (1ULL << 31), &expired);
  require(expired.pop_head() == &item);
  require(expired.empty());
}
static void concurrent_worker_threads_hook_and_async() {
  constexpr int kThreads = 4;
  constexpr int kIterations = 4;
  std::atomic<int> completed{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([t, &completed] {
      for (int iter = 0; iter < kIterations; ++iter) {
        int client = -1;
        int server = -1;
        make_tcp_pair(client, server, co::co_accept);

        const int payload = t * 100 + iter + 1;
        co::CoCond cond;
        co::Promise<int> promise;
        co::Future<int> future = promise.get_future();
        bool reader_done = false;
        bool writer_done = false;
        bool both_done = false;

        auto* reader = co::co_create([&] {
          co::co_enable_hook_sys();
          require(fcntl(server, F_GETFL) >= 0);
          int got = 0;
          require(read(server, &got, sizeof(got)) == static_cast<ssize_t>(sizeof(got)));
          require(got == payload);
          int reply = got + 1;
          require(write(server, &reply, sizeof(reply)) == static_cast<ssize_t>(sizeof(reply)));
          promise.set_value(reply);
          reader_done = true;
          cond.Signal();
          both_done = reader_done && writer_done;
        });

        auto* writer = co::co_create([&] {
          co::co_enable_hook_sys();
          require(fcntl(client, F_GETFL) >= 0);
          require(write(client, &payload, sizeof(payload)) ==
                  static_cast<ssize_t>(sizeof(payload)));
          if (!reader_done) {
            require(cond.Timedwait(1000) == 0);
          }
          int reply = 0;
          require(read(client, &reply, sizeof(reply)) == static_cast<ssize_t>(sizeof(reply)));
          require(reply == payload + 1);
          require(future.get() == payload + 1);
          writer_done = true;
          both_done = reader_done && writer_done;
        });

        require(reader != nullptr && writer != nullptr);
        co::co_resume(reader);
        co::co_resume(writer);
        if (!both_done) {
          co::co_eventloop(stop_when_done, &both_done);
        }
        require(reader_done && writer_done);
        co::co_free(reader);
        co::co_free(writer);
        require(close(client) == 0);
        require(close(server) == 0);
        completed.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  for (auto& worker : workers) {
    worker.join();
  }
  require(completed.load(std::memory_order_relaxed) == kThreads * kIterations);
}

#if defined(F_FULLFSYNC) || defined(F_NOCACHE) || defined(F_GETPATH) || defined(F_RDADVISE) || \
    defined(F_SETNOSIGPIPE)
static void hook_fcntl_darwin_commands() {
  char path_template[] = "/tmp/libco_fcntl_XXXXXX";
  int fd = mkstemp(path_template);
  require(fd >= 0);
  const char payload[4] = {'a', 'b', 'c', 'd'};
  require(write(fd, payload, sizeof(payload)) == static_cast<ssize_t>(sizeof(payload)));

#ifdef F_FULLFSYNC
  require(fcntl(fd, F_FULLFSYNC) == 0);
#endif
#ifdef F_BARRIERFSYNC
  require(fcntl(fd, F_BARRIERFSYNC) == 0);
#endif
#ifdef F_NOCACHE
  require(fcntl(fd, F_NOCACHE, 1) == 0);
  require(fcntl(fd, F_NOCACHE, 0) == 0);
#endif
#ifdef F_RDADVISE
  struct radvisory adv{};
  adv.ra_offset = 0;
  adv.ra_count = static_cast<int>(sizeof(payload));
  require(fcntl(fd, F_RDADVISE, &adv) == 0);
#endif
#ifdef F_GETPATH
  char resolved[PATH_MAX] = {};
  require(fcntl(fd, F_GETPATH, resolved) == 0);
  require(resolved[0] != '\0');
#endif
  require(close(fd) == 0);
  require(unlink(path_template) == 0);

#if defined(F_SETNOSIGPIPE) && defined(F_GETNOSIGPIPE)
  int fds[2] = {-1, -1};
  require(pipe(fds) == 0);
  require(fcntl(fds[1], F_SETNOSIGPIPE, 1) == 0);
  require(fcntl(fds[1], F_GETNOSIGPIPE) == 1);
  require(fcntl(fds[1], F_SETNOSIGPIPE, 0) == 0);
  require(fcntl(fds[1], F_GETNOSIGPIPE) == 0);
  require(close(fds[0]) == 0);
  require(close(fds[1]) == 0);
#endif
}
#endif

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  rlimit lim{0, 0};
  setrlimit(RLIMIT_CORE, &lim);
  struct Case {
    const char* group;
    const char* name;
    void (*run)();
  } cases[] = {
      {"timer", "timer returns only expired items without allocating", timer_expired_only},
      {"timer", "timer survives multiple rotations and expires once", timer_multiple_rotations},
      {"timer", "reinserted timer can be canceled twice and rearmed", timer_cancel_and_rearm},
      {"timer", "timer survives time jump past INT_MAX ms", timer_large_time_jump},
      {"deadline", "elapsed wait deadline completes without an error", expired_wait_deadline},
      {"oom", "task completion does not allocate", allocation_free_completion},
      {"reentrant", "suspending task destructor keeps its stack alive", suspended_task_destruction},
      {"reentrant", "task destructor may drive scheduling without freeing active stack",
       reentrant_task_destruction},
      {"exclusive", "ready result reserved for existing waiter", future_single_waiter},
      {"condition", "signal/broadcast cancels timers and resumes once", condition_completion},
      {"cond", "signal skips head waiter expired in same tick", cond_signal_skips_expired_head},
      {"hook", "MSG_DONTWAIT and write hard errors do not suspend",
       hook_msg_dontwait_and_write_errors},
      {"hook", "SO_RCVTIMEO zero, sub-ms, and large values preserve wait semantics",
       hook_timeval_timeouts},
      {"hook", "zero-length read/recv/recvfrom preserve native blocking semantics",
       hook_zero_length_reads},
      {"hook", "multi-reader contention retries instead of failing with EAGAIN",
       hook_multi_reader_retry},
      {"hook", "co_accept from hook-disabled thread does not block on first read",
       hook_co_accept_nonblocking_first_read},
      {"hook", "co_accept from hook-disabled thread does not block event loop on concurrent read",
       hook_co_accept_concurrent_read_no_block},
      {"hook", "read preserves UDP datagram boundaries", hook_datagram_read_boundaries},
      {"hook", "coroutine-managed recv/recvfrom reject MSG_WAITALL before reading",
       hook_rejects_waitall},
      {"hook", "managed recv/recvfrom reject MSG_OOB without consuming urgent data",
       hook_rejects_msg_oob},
#ifdef MSG_ERRQUEUE
      {"hook", "recv/recvfrom(MSG_ERRQUEUE) preserves non-blocking error queue semantics",
       hook_recv_msg_errqueue},
#endif
      {"hook", "coroutine-managed stream reads reject SO_RCVLOWAT above one",
       hook_rejects_stream_rcvlowat},
      {"hook", "hooked socket registration and close do not allocate heap memory",
       hook_flat_fd_table_zero_alloc},
      {"pool", "coroutine pool reuses stacks without allocation and isolates state",
       coroutine_pool_zero_alloc_and_isolation},
      {"eventloop", "eventloop options support busy-poll and empty timer fast path",
       eventloop_options_and_empty_timer_fastpath},
      {"concurrency", "atomic hook fd table handles concurrent I/O and option updates",
       hook_atomic_table_concurrent_stress},
      {"hook", "setenv/unsetenv/getenv handle null inputs and empty co_set_env_list",
       hook_setenv_null_and_env_list},
#if defined(F_FULLFSYNC) || defined(F_NOCACHE) || defined(F_GETPATH) || defined(F_RDADVISE) || \
    defined(F_SETNOSIGPIPE)
      {"hook", "fcntl forwards Darwin file sync, cache, advice, path, and nosigpipe commands",
       hook_fcntl_darwin_commands},
#endif
      {"create", "empty co_create returns EINVAL and uninitialized co_yield_ct throws",
       create_empty_and_yield_uninit},
      {"echo-read", "owned TCP read wait handles already queued data and later EOF",
       owned_socket_read_wait},
      {"poll", "kqueue/epoll reports POLLRDNORM, POLLHUP, and HUP/ERR-only waits",
       poll_kqueue_events_and_hup},
      {"poll", "co_poll and hooked poll reject priority waits even with ordinary readiness",
       poll_rejects_priority_wait},
      {"poll", "small multi-fd co_poll avoids heap allocation with and without duplicates",
       poll_multi_fd_zero_alloc},
      {"wait", "Future completed through event loop after Promise move", pending_future_eventloop},
      {"wait", "abandoned Promise wakes existing waiter", abandoned_waiting_future},
      {"future", "ready Future on main", ready_main},
      {"future", "pending Future on main", pending_main},
      {"future", "ready Future does not yield", ready_coroutine},
      {"future", "consumed ready Future rejects access without yielding", consumed_ready_future},
      {"future", "consumed Promise Future rejects access without yielding",
       consumed_promise_future},
      {"future", "moved-from Future rejects access without yielding", moved_future},
      {"future", "get_exception checks state, waits when pending, and preserves value",
       future_get_exception_contract},
      {"backend", "backend registration isolation and destruction", backend_instances},
      {"lifecycle", "suspended Reset/Free rejected without damage", suspended_lifetime},
      {"lifecycle", "running Reset rejected", running_lifetime},
      {"reaping", "task coroutine reclaimed before run_loop returns", task_reaping},
      {"concurrency", "concurrent worker threads run hooked I/O and async primitives",
       concurrent_worker_threads_hook_and_async}};
  int failures = 0;
  for (const auto& c : cases) {
    if (argc > 1 && std::strcmp(argv[1], c.group) != 0) continue;
    pid_t pid = fork();
    require(pid >= 0);
    if (!pid) {
      alarm(5);
      c.run();
      _exit(0);
    }
    int s = 0;
    require(waitpid(pid, &s, 0) == pid);
    bool ok = WIFEXITED(s) && WEXITSTATUS(s) == 0;
    std::printf("%s: %s (status=%d)\n", ok ? "PASS" : "FAIL", c.name, s);
    failures += !ok;
  }
  return failures ? 1 : 0;
}
