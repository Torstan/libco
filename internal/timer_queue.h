#pragma once

#include "co_link.h"
#include "util.h"

namespace co {

struct TimerItem : LinkItemBase<TimerItem> {
  unsigned long long expire_time_ms{0};
};
using TimerList = LinkedList<TimerItem>;

class Timeout {
  static constexpr int item_size = 60 * 1000;
  TimerList items[item_size];
  unsigned long long start_time_ms{GetTickMS()};
  long long start_idx{0};

 public:
  int AddItem(TimerItem *item, unsigned long long now_ms) {
    if (now_ms < start_time_ms || item->expire_time_ms < now_ms) {
      return __LINE__;
    }
    unsigned long long diff = item->expire_time_ms - start_time_ms;
    if (diff >= static_cast<unsigned long long>(item_size)) {
      diff = item_size - 1;
    }
    items[(start_idx + diff) % item_size].add_tail(item);
    return 0;
  }

  static void Remove(TimerItem *item) noexcept { TimerList::remove(item); }

  // Append only items whose deadline is <= now_ms; retain later deadlines.
  void TakeAll(unsigned long long now_ms, TimerList *result) {
    if (now_ms < start_time_ms) return;
    unsigned long long diff = now_ms - start_time_ms;
    int cnt = diff >= static_cast<unsigned long long>(item_size)
                  ? item_size
                  : static_cast<int>(diff) + 1;
    TimerList pending;
    for (int i = 0; i < cnt; ++i) {
      pending.join(items[(start_idx + i) % item_size]);
    }
    start_time_ms = now_ms;
    start_idx += cnt - 1;
    // Reinsert only after scanning and advancing, so no item is scanned twice.
    while (auto *item = pending.pop_head()) {
      if (item->expire_time_ms <= now_ms) {
        result->add_tail(item);
      } else {
        AddItem(item, now_ms);
      }
    }
  }
};

} // namespace co
