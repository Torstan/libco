#pragma once

#include <cstddef>

#include "co_link.h"
#include "util.h"

namespace co {

struct TimerItem : LinkItemBase<TimerItem> {
  unsigned long long expire_time_ms{0};
  size_t* owner_count{nullptr};
};
using TimerList = LinkedList<TimerItem>;

class Timeout {
  static constexpr int item_size = 60 * 1000;
  TimerList items[item_size];
  unsigned long long start_time_ms{GetTickMS()};
  long long start_idx{0};
  size_t active_count_{0};

 public:
  bool empty() const noexcept { return active_count_ == 0; }

  int AddItem(TimerItem* item, unsigned long long now_ms) {
    if (now_ms < start_time_ms || item->expire_time_ms < now_ms) {
      return __LINE__;
    }
    if (active_count_ == 0 && now_ms > start_time_ms) {
      start_time_ms = now_ms;
      start_idx = 0;
    }
    unsigned long long diff = item->expire_time_ms - start_time_ms;
    if (diff >= static_cast<unsigned long long>(item_size)) {
      diff = item_size - 1;
    }
    if (!item->link) {
      items[(start_idx + diff) % item_size].add_tail(item);
      item->owner_count = &active_count_;
      ++active_count_;
    }
    return 0;
  }

  static void Remove(TimerItem* item) noexcept {
    if (item->link) {
      TimerList::remove(item);
      if (item->owner_count) {
        --(*item->owner_count);
        item->owner_count = nullptr;
      }
    }
  }

  // Append only items whose deadline is <= now_ms; retain later deadlines.
  void TakeAll(unsigned long long now_ms, TimerList* result) {
    if (now_ms < start_time_ms) return;
    if (active_count_ == 0) {
      start_time_ms = now_ms;
      start_idx = 0;
      return;
    }
    unsigned long long diff = now_ms - start_time_ms;
    int cnt =
        diff >= static_cast<unsigned long long>(item_size) ? item_size : static_cast<int>(diff) + 1;
    TimerList pending;
    for (int i = 0; i < cnt; ++i) {
      pending.join(items[(start_idx + i) % item_size]);
    }
    start_time_ms = now_ms;
    start_idx += cnt - 1;
    // Reinsert only after scanning and advancing, so no item is scanned twice.
    while (auto* item = pending.pop_head()) {
      if (item->owner_count) {
        --(*item->owner_count);
        item->owner_count = nullptr;
      }
      if (item->expire_time_ms <= now_ms) {
        result->add_tail(item);
      } else {
        AddItem(item, now_ms);
      }
    }
  }
};

}  // namespace co
