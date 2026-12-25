/*
 * Coroutine lifecycle, nesting, reset, and ABI context preservation tests.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "co_routine.h"

using namespace co;

namespace {

int g_failures = 0;

void expect(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++g_failures;
  }
}

void test_basic_lifecycle() {
  std::vector<int> trace;
  Coroutine* co = co_create([&]() {
    trace.push_back(1);
    co_yield_ct();
    trace.push_back(3);
  });
  expect(co != nullptr, "co_create should succeed");
  if (!co) return;

  trace.push_back(0);
  co_resume(co);
  trace.push_back(2);
  co_resume(co);
  trace.push_back(4);
  co_free(co);

  const std::vector<int> expected = {0, 1, 2, 3, 4};
  expect(trace == expected, "basic resume/yield execution order mismatch");
}

void test_nested_switches_and_reset() {
  std::vector<std::string> trace;
  int b_runs = 0;

  Coroutine* co_b = co_create([&]() {
    ++b_runs;
    trace.push_back("b1");
    co_yield_ct();
    trace.push_back("b2");
  });
  Coroutine* co_a = co_create([&]() {
    trace.push_back("a1");
    co_resume(co_b);
    trace.push_back("a2");
    co_yield_ct();
    trace.push_back("a3");
    co_resume(co_b);
    trace.push_back("a4");
  });
  expect(co_a != nullptr && co_b != nullptr, "nested coroutines should be created");
  if (!co_a || !co_b) return;

  co_resume(co_a);
  trace.push_back("m1");
  co_resume(co_a);

  const std::vector<std::string> expected = {"a1", "b1", "a2", "m1", "a3", "b2", "a4"};
  expect(trace == expected, "nested coroutine switch order mismatch");
  expect(b_runs == 1, "co_b should have run once before Reset");

  co_b->Reset();
  trace.clear();
  co_resume(co_b);
  co_resume(co_b);
  const std::vector<std::string> expected_reset = {"b1", "b2"};
  expect(trace == expected_reset && b_runs == 2, "Reset should allow clean re-execution");

  co_free(co_a);
  co_free(co_b);
}

void test_exception_caught_in_coroutine() {
  bool reached_after_yield = false;
  Coroutine* co = co_create([&]() {
    co_yield_ct();
    reached_after_yield = true;
    throw std::runtime_error("expected coroutine exception");
  });
  expect(co != nullptr, "exception coroutine should be created");
  if (!co) return;

  co_resume(co);
  co_resume(co);
  expect(reached_after_yield, "coroutine should resume and reach throw site");
  // Resuming an ended coroutine is a no-op.
  co_resume(co);
  co_free(co);
}

#if defined(__x86_64__)

void yield_trampoline() { co_yield_ct(); }

__attribute__((noinline)) void yield_with_pinned_gprs(uint64_t seed, uint64_t out[5]) {
  void (*yield_fn)() = &yield_trampoline;
  uint64_t seed_reg = seed;
  uint64_t* out_reg = out;
  void (*fn_reg)() = yield_fn;
  __asm__ __volatile__(
      "movq %%rsp, %%rcx\n\t"
      "subq $128, %%rsp\n\t"
      "andq $-16, %%rsp\n\t"
      "subq $64, %%rsp\n\t"
      "movq %%rcx, 0(%%rsp)\n\t"
      "movq %%rsi, 8(%%rsp)\n\t"
      "movq %%rbx, 16(%%rsp)\n\t"
      "movq %%r12, 24(%%rsp)\n\t"
      "movq %%r13, 32(%%rsp)\n\t"
      "movq %%r14, 40(%%rsp)\n\t"
      "movq %%r15, 48(%%rsp)\n\t"
      "movq %%rdi, %%rbx\n\t"
      "leaq 1(%%rdi), %%r12\n\t"
      "leaq 2(%%rdi), %%r13\n\t"
      "leaq 3(%%rdi), %%r14\n\t"
      "leaq 4(%%rdi), %%r15\n\t"
      "call *%%rdx\n\t"
      "movq 8(%%rsp), %%rcx\n\t"
      "movq %%rbx, 0(%%rcx)\n\t"
      "movq %%r12, 8(%%rcx)\n\t"
      "movq %%r13, 16(%%rcx)\n\t"
      "movq %%r14, 24(%%rcx)\n\t"
      "movq %%r15, 32(%%rcx)\n\t"
      "movq 16(%%rsp), %%rbx\n\t"
      "movq 24(%%rsp), %%r12\n\t"
      "movq 32(%%rsp), %%r13\n\t"
      "movq 40(%%rsp), %%r14\n\t"
      "movq 48(%%rsp), %%r15\n\t"
      "movq 0(%%rsp), %%rsp\n\t"
      : "+D"(seed_reg), "+S"(out_reg), "+d"(fn_reg)
      :
      : "rax", "rcx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
        "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc",
        "memory");
}

void test_x86_64_callee_saved_gprs() {
  constexpr uint64_t kSeedA = 0x1122334455667700ULL;
  constexpr uint64_t kSeedB = 0xAABBCCDDEEFF0010ULL;
  uint64_t out_a[5] = {};
  uint64_t out_b[5] = {};

  Coroutine* co_a = co_create([&]() { yield_with_pinned_gprs(kSeedA, out_a); });
  Coroutine* co_b = co_create([&]() { yield_with_pinned_gprs(kSeedB, out_b); });
  expect(co_a != nullptr && co_b != nullptr, "GPR test coroutines should be created");
  if (!co_a || !co_b) return;

  co_resume(co_a);
  co_resume(co_b);
  co_resume(co_a);
  co_resume(co_b);

  for (uint64_t i = 0; i < 5; ++i) {
    expect(out_a[i] == kSeedA + i, "x86_64 callee-saved GPR corrupted in co_a");
    expect(out_b[i] == kSeedB + i, "x86_64 callee-saved GPR corrupted in co_b");
  }

  co_free(co_a);
  co_free(co_b);
}

__attribute__((noinline)) void check_movaps_alignment(uint8_t fill) {
  alignas(16) uint8_t src[16];
  alignas(16) uint8_t dst[16] = {};
  std::memset(src, fill, sizeof(src));
  expect((reinterpret_cast<uintptr_t>(src) & 15U) == 0, "src buffer must be 16-byte aligned");
  expect((reinterpret_cast<uintptr_t>(dst) & 15U) == 0, "dst buffer must be 16-byte aligned");
  __asm__ __volatile__(
      "movaps %1, %%xmm0\n\t"
      "movaps %%xmm0, %0\n\t"
      : "=m"(dst)
      : "m"(src)
      : "xmm0", "memory");
  expect(std::memcmp(src, dst, sizeof(src)) == 0, "movaps round-trip should match");
}

void test_x86_64_stack_alignment() {
  Coroutine* co = co_create([]() {
    check_movaps_alignment(0x5A);
    co_yield_ct();
    check_movaps_alignment(0xA5);
  });
  expect(co != nullptr, "alignment coroutine should be created");
  if (!co) return;

  co_resume(co);
  co_resume(co);
  co->Reset();
  co_resume(co);
  co_resume(co);
  co_free(co);
}

uint32_t read_mxcsr() {
  uint32_t val = 0;
  __asm__ __volatile__("stmxcsr %0" : "=m"(val));
  return val;
}

void write_mxcsr(uint32_t val) { __asm__ __volatile__("ldmxcsr %0" : : "m"(val) : "memory"); }

uint16_t read_x87_fcw() {
  uint16_t val = 0;
  __asm__ __volatile__("fnstcw %0" : "=m"(val));
  return val;
}

void write_x87_fcw(uint16_t val) { __asm__ __volatile__("fldcw %0" : : "m"(val) : "memory"); }

template <typename Word, typename ReadFn, typename WriteFn>
void verify_fp_control_isolation(ReadFn read_ctrl, WriteFn write_ctrl, Word mask, Word default_val,
                                 Word round_up, Word round_down, Word round_zero) {
  const Word saved_main = read_ctrl();
  Word a_init = 0;
  Word a_after_resume = 0;
  Word b_init = 0;
  Word b_after_resume = 0;
  Word b_after_reset = 0;
  int b_run = 0;

  Coroutine* co_a = co_create([&]() {
    a_init = static_cast<Word>(read_ctrl() & mask);
    write_ctrl(round_up);
    co_yield_ct();
    a_after_resume = static_cast<Word>(read_ctrl() & mask);
  });
  Coroutine* co_b = co_create([&]() {
    ++b_run;
    if (b_run == 1) {
      b_init = static_cast<Word>(read_ctrl() & mask);
      write_ctrl(round_down);
      co_yield_ct();
      b_after_resume = static_cast<Word>(read_ctrl() & mask);
    } else {
      b_after_reset = static_cast<Word>(read_ctrl() & mask);
    }
  });
  expect(co_a != nullptr && co_b != nullptr, "FP control test coroutines should be created");
  if (!co_a || !co_b) return;

  co_resume(co_a);
  expect((read_ctrl() & mask) == (saved_main & mask),
         "co_a FP control change must not leak to caller");

  // Mutate caller rounding mode before starting co_b: fresh co_b must still start clean,
  // and caller's mutated control word must survive co_a/co_b switches and Reset.
  write_ctrl(round_zero);
  co_resume(co_b);
  expect((read_ctrl() & mask) == (round_zero & mask),
         "co_b FP control change must not leak to caller");

  co_resume(co_a);
  expect((read_ctrl() & mask) == (round_zero & mask),
         "co_a completion must not clobber caller FP control");
  co_resume(co_b);
  expect((read_ctrl() & mask) == (round_zero & mask),
         "co_b completion must not clobber caller FP control");

  co_b->Reset();
  co_resume(co_b);
  expect((read_ctrl() & mask) == (round_zero & mask),
         "reset co_b must not clobber caller FP control");

  write_ctrl(saved_main);

  expect(a_init == (default_val & mask), "fresh co_a should start with default FP control");
  expect(a_after_resume == (round_up & mask), "co_a FP control must survive switch");
  expect(b_init == (default_val & mask), "fresh co_b should start with default FP control");
  expect(b_after_resume == (round_down & mask), "co_b FP control must survive switch");
#if defined(USE_UCONTEXT)
  // Reset() calls getcontext() while caller holds round_zero, so ucontext snapshots it.
  expect(b_after_reset == (round_zero & mask),
         "Reset co_b under ucontext should inherit caller FP control at Reset time");
#else
  expect(b_after_reset == (default_val & mask),
         "Reset co_b should restart with default FP control");
#endif

  co_free(co_a);
  co_free(co_b);
}

void test_x86_64_mxcsr_isolation() {
  // Exception masks (7..12) + rounding mode (13..14).
  constexpr uint32_t kMask = 0x7F80U;
  constexpr uint32_t kDefault = 0x1F80U;
  verify_fp_control_isolation<uint32_t>(read_mxcsr, write_mxcsr, kMask, kDefault,
                                        kDefault | 0x4000U, kDefault | 0x2000U, kDefault | 0x6000U);
}

void test_x86_64_x87_fcw_isolation() {
  // Exception masks (0..5), precision (8..9), rounding (10..11).
  constexpr uint16_t kMask = 0x0F3FU;
  verify_fp_control_isolation<uint16_t>(read_x87_fcw, write_x87_fcw, kMask, 0x037FU, 0x0B7FU,
                                        0x077FU, 0x0F7FU);
}

#endif  // defined(__x86_64__)

}  // namespace

int main() {
  test_basic_lifecycle();
  test_nested_switches_and_reset();
  test_exception_caught_in_coroutine();
#if defined(__x86_64__)
  test_x86_64_callee_saved_gprs();
  test_x86_64_stack_alignment();
  test_x86_64_mxcsr_isolation();
  test_x86_64_x87_fcw_isolation();
#endif
  if (g_failures != 0) {
    std::fprintf(stderr, "test_co_routine failed with %d error(s)\n", g_failures);
    return 1;
  }
  std::printf("PASS: test_co_routine\n");
  return 0;
}
