#pragma once
#include <poll.h>
namespace co {
namespace detail {
using PollFunc = int (*)(pollfd*, nfds_t, int);
int PollWait(pollfd* fds, nfds_t nfds, int timeout, PollFunc native_poll);

// Call after read returns EAGAIN on a nonblocking TCP socket owned by this
// coroutine. Use a single reader and the default SO_RCVLOWAT. Keep the fd open
// until the wait finishes.
bool WaitForReadableSocket(int fd);
}  // namespace detail
}  // namespace co
