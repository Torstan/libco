#pragma once

#include <time.h>

namespace co {

inline unsigned long long GetTickNS() {
  struct timespec now{};
#if defined(__APPLE__)
  clock_gettime(CLOCK_UPTIME_RAW, &now);
#else
  clock_gettime(CLOCK_MONOTONIC, &now);
#endif
  return static_cast<unsigned long long>(now.tv_sec) * 1000000000ULL +
         static_cast<unsigned long long>(now.tv_nsec);
}

inline unsigned long long GetTickUS() { return GetTickNS() / 1000ULL; }

inline unsigned long long GetTickMS() { return GetTickNS() / 1000000ULL; }

}  // namespace co
