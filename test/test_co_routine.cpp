/*
 * Minimal libco test - just create and resume a coroutine
 */

#include <iostream>

#include "co_routine.h"

using namespace co;

void* test_routine() {
  std::cout << "Coroutine started!\n";
  co_yield_ct();
  std::cout << "Coroutine resumed!\n";
  return nullptr;
}

int main() {
  std::cout << "Creating coroutine...\n";

  Coroutine* co = co_create([]() { test_routine(); });

  std::cout << "Resuming coroutine...\n";
  co_resume(co);

  std::cout << "Back to main!\n";

  co_resume(co);
  co_free(co);

  std::cout << "Test completed!\n";
  return 0;
}
