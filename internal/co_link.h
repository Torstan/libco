#pragma once

#include <cassert>
#include <type_traits>

namespace co {

template <class T>
class LinkedList;

template <typename T>
struct LinkItemBase {
  T* prev{nullptr};
  T* next{nullptr};
  LinkedList<T>* link{nullptr};

 private:
  LinkItemBase() = default;
  friend T;
};

template <class T>
class LinkedList {
  static_assert(std::is_base_of_v<LinkItemBase<T>, T>, "T must inherit from LinkItemBase<T>");

 public:
  T* head{nullptr};
  T* tail{nullptr};

  bool empty() const { return head == nullptr; }

  void add_tail(T* node) {
    if (node->link) return;
    node->prev = tail;
    node->next = nullptr;
    (tail ? tail->next : head) = node;
    tail = node;
    node->link = this;
  }

  T* pop_head() {
    if (!head) return nullptr;
    T* node = head;
    head = node->next;
    (head ? head->prev : tail) = nullptr;
    node->prev = node->next = nullptr;
    node->link = nullptr;
    return node;
  }

  void join(LinkedList& other) {
    if (!other.head) return;
    for (T* p = other.head; p; p = p->next) p->link = this;
    other.head->prev = tail;
    (tail ? tail->next : head) = other.head;
    tail = other.tail;
    other.head = other.tail = nullptr;
  }

  static void remove(T* node) {
    LinkedList* lst = node->link;
    if (!lst) return;
    assert(lst->head && lst->tail);
    (node->prev ? node->prev->next : lst->head) = node->next;
    (node->next ? node->next->prev : lst->tail) = node->prev;
    node->prev = node->next = nullptr;
    node->link = nullptr;
  }
};

}  // namespace co
