#include "thread_worker.h"

#include <cerrno>
#include <system_error>

#include "co_routine.h"

namespace co {
ThreadWorker::ThreadWorker(int) {}
void ThreadWorker::run_loop(bool forever) {
  if (!ThreadEnv::Init()) {
    throw std::system_error(errno, std::generic_category(), "ThreadEnv::Init");
  }
  ThreadEnv::Current()->RunLoop(forever);
}
}  // namespace co
