#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cmath>

#include "co_routine.h"

using namespace co;

static bool done = false;
static int failures = 0;

static void expect(bool condition, const char* message) {
  if (!condition) {
    fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
  }
}

static void test_hooked_poll_duplicate_entries() {
  int pipefd[2];
  expect(pipe(pipefd) == 0, "pipe should succeed");
  if (failures) {
    return;
  }

  const char byte = 'x';
  expect(write(pipefd[1], &byte, 1) == 1, "write should make pipe readable");

  struct pollfd fds[2] = {{pipefd[0], POLLIN, 0}, {pipefd[0], POLLIN, 0}};
  co_enable_hook_sys();
  int ret = poll(fds, 2, 1000);

  expect(ret == 2, "poll should count each ready duplicate entry");
  expect((fds[0].revents & POLLIN) != 0, "first duplicate should be readable");
  expect((fds[1].revents & POLLIN) != 0, "second duplicate should be readable");

  close(pipefd[0]);
  close(pipefd[1]);
}

static void test_hooked_poll_duplicate_timeout_clears_revents() {
  int pipefd[2];
  expect(pipe(pipefd) == 0, "pipe should succeed");
  if (failures) {
    return;
  }

  struct pollfd fds[2] = {
      {pipefd[0], POLLIN, POLLIN},
      {pipefd[0], POLLIN, POLLIN},
  };
  co_enable_hook_sys();
  int ret = poll(fds, 2, 1);

  expect(ret == 0, "poll should timeout with no ready duplicate entries");
  expect(fds[0].revents == 0, "first duplicate revents should be cleared");
  expect(fds[1].revents == 0, "second duplicate revents should be cleared");

  close(pipefd[0]);
  close(pipefd[1]);
}

static void test_direct_co_poll_duplicate_entries() {
  int pipefd[2];
  expect(pipe(pipefd) == 0, "pipe should succeed");
  if (failures) {
    return;
  }

  const char byte = 'x';
  expect(write(pipefd[1], &byte, 1) == 1, "write should make pipe readable");

  struct pollfd fds[2] = {{pipefd[0], POLLIN, 0}, {pipefd[0], POLLIN, 0}};
  int ret = co_poll(fds, 2, 1000);

  expect(ret == 2, "co_poll should count each ready duplicate entry");
  expect((fds[0].revents & POLLIN) != 0, "first duplicate should be readable");
  expect((fds[1].revents & POLLIN) != 0, "second duplicate should be readable");

  close(pipefd[0]);
  close(pipefd[1]);
}

static void test_fd_watcher_and_fp_context() {
  int fds[2];
  expect(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair should succeed");
  if (failures) return;
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
  fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);

  FdWatcher watcher;
  int read_rounds = 0;
  bool writer_woke = false;
  bool reader_done = false;
  bool writer_done = false;

  // Verify callee-saved FP registers survive context switches too.
  double fp1 = 1.25, fp2 = 2.5, fp3 = 3.75, fp4 = 4.125;

  Coroutine* reader = co_create([&]() {
    char buf[16];
    for (int i = 0; i < 3; ++i) {
      short rev = 0;
      int r = watcher.waitRead(fds[0], 1000, &rev);
      expect(r == 1 && (rev & POLLIN) != 0, "FdWatcher waitRead should wake on data");
      ssize_t n = ::read(fds[0], buf, sizeof(buf));
      expect(n == 1 && buf[0] == static_cast<char>('a' + i), "FdWatcher read payload mismatch");
      ++read_rounds;
    }
    // Timeout when idle.
    short rev = POLLIN;
    int t = watcher.waitRead(fds[0], 10, &rev);
    expect(t == 0 && rev == 0, "FdWatcher waitRead timeout should return 0 and clear revents");

    // Cancel wakes suspended reader immediately.
    int c = watcher.waitRead(fds[0], 5000, &rev);
    expect(c == 1 && (rev & POLLHUP) != 0, "FdWatcher cancelRead should wake reader");
    reader_done = true;
  });

  Coroutine* driver = co_create([&]() {
    double local_fp = fp1 * fp2 + fp3 * fp4;
    for (int i = 0; i < 3; ++i) {
      char ch = static_cast<char>('a' + i);
      expect(::write(fds[1], &ch, 1) == 1, "peer write should succeed");
      co_poll(nullptr, 0, 5);
    }
    // Wait until reader finishes its 3 rounds and timeout, then test concurrent waitWrite +
    // cancelRead.
    co_poll(nullptr, 0, 25);
    short wrev = 0;
    int wr = watcher.waitWrite(fds[0], 1000, &wrev);
    expect(wr == 1 && (wrev & POLLOUT) != 0, "FdWatcher concurrent waitWrite should wake");
    writer_woke = true;
    watcher.cancelRead();
    expect(std::fabs(local_fp - (1.25 * 2.5 + 3.75 * 4.125)) < 1e-12,
           "FP state must survive coroutine switches");
    writer_done = true;
  });

  co_resume(reader);
  co_resume(driver);
  while (!reader_done || !writer_done) {
    co_poll(nullptr, 0, 2);
  }
  expect(read_rounds == 3 && writer_woke, "FdWatcher rounds and concurrent write should complete");

  // Lazy-disable check: data arrives while no reader is waiting, then later waitRead wakes.
  expect(::write(fds[1], "z", 1) == 1, "write while no reader waiting");
  co_poll(nullptr, 0, 5);
  short rev = 0;
  int r = watcher.waitRead(fds[0], 1000, &rev);
  expect(r == 1 && (rev & POLLIN) != 0, "FdWatcher should re-enable POLLIN after lazy disable");
  char z = 0;
  expect(::read(fds[0], &z, 1) == 1 && z == 'z', "lazy-disable read should retrieve data");

  // Detach before closing and reusing the watcher on a new socketpair.
  watcher.detach();
  close(fds[0]);
  close(fds[1]);

  int fds2[2];
  expect(socketpair(AF_UNIX, SOCK_STREAM, 0, fds2) == 0, "second socketpair should succeed");
  fcntl(fds2[0], F_SETFL, fcntl(fds2[0], F_GETFL, 0) | O_NONBLOCK);
  expect(::write(fds2[1], "q", 1) == 1, "write to reused fd");
  r = watcher.waitRead(fds2[0], 1000, &rev);
  expect(r == 1 && (rev & POLLIN) != 0, "FdWatcher should work after detach and fd reuse");
  watcher.detach();
  close(fds2[0]);
  close(fds2[1]);

  // Destroying a FdWatcher while a coroutine is suspended in waitRead must be memory-safe.
  int fds3[2];
  expect(socketpair(AF_UNIX, SOCK_STREAM, 0, fds3) == 0, "third socketpair should succeed");
  fcntl(fds3[0], F_SETFL, fcntl(fds3[0], F_GETFL, 0) | O_NONBLOCK);
  auto ephemeral = std::make_unique<FdWatcher>();
  bool destroyed_waiter_done = false;
  Coroutine* destroyed_waiter = co_create([&]() {
    short drev = 0;
    int dr = ephemeral->waitRead(fds3[0], 5000, &drev);
    expect(dr == 1 && (drev & POLLHUP) != 0,
           "destroying FdWatcher should wake suspended waiter cleanly");
    destroyed_waiter_done = true;
  });
  co_resume(destroyed_waiter);
  ephemeral.reset();
  while (!destroyed_waiter_done) {
    co_poll(nullptr, 0, 2);
  }
  co_free(destroyed_waiter);
  close(fds3[0]);
  close(fds3[1]);

  co_free(reader);
  co_free(driver);
}

static void test_duplicate_poll_entries() {
  test_hooked_poll_duplicate_entries();
  test_hooked_poll_duplicate_timeout_clears_revents();
  test_direct_co_poll_duplicate_entries();
  test_fd_watcher_and_fp_context();
  done = true;
}

static int loop(void*) { return done ? -1 : 0; }

int main() {
  Coroutine* co = co_create(test_duplicate_poll_entries);
  co_resume(co);
  co_eventloop(loop, nullptr);
  co_free(co);
  return failures == 0 ? 0 : 1;
}
