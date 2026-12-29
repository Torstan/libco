#pragma once
#include <cstddef>
#include <cstdlib>
#include <new>

namespace co {

class Coroutine;

class StackMem {
 private:
  char* stack_buffer{nullptr};
  size_t stack_size{0};

 public:
  explicit StackMem(size_t stack_size_) : stack_size(stack_size_) {
    void* ptr = nullptr;
    if (posix_memalign(&ptr, 64, stack_size_) == 0) {
      stack_buffer = static_cast<char*>(ptr);
    } else {
      stack_buffer = static_cast<char*>(std::malloc(stack_size_));
    }
    if (!stack_buffer) {
      throw std::bad_alloc();
    }
  }
  StackMem(const StackMem&) = delete;
  StackMem& operator=(const StackMem&) = delete;
  ~StackMem() {
    std::free(stack_buffer);
    stack_buffer = nullptr;
    stack_size = 0;
  }
  void Prefault() noexcept {
    constexpr size_t kPageSize = 4096;
    if (!stack_buffer || stack_size == 0) return;
    volatile char* p = stack_buffer;
    for (size_t offset = 0; offset < stack_size; offset += kPageSize) {
      p[offset] = 0;
    }
    p[stack_size - 1] = 0;
  }
  char* GetStackBuffer() const noexcept { return stack_buffer; }
  size_t GetStackSize() const noexcept { return stack_size; }
};

}  // namespace co
