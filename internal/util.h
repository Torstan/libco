#pragma once

#include <sys/time.h>

namespace co {

inline unsigned long long GetTickUS() {
  struct timeval now{};
  gettimeofday(&now, nullptr);
  return static_cast<unsigned long long>(now.tv_sec) * 1000000ULL + now.tv_usec;
}

inline unsigned long long GetTickMS() { return GetTickUS() / 1000; }

}  // namespace co
