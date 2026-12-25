/*
* Tencent is pleased to support the open source community by making Libco
available.

* Copyright (C) 2014 THL A29 Limited, a Tencent company. All rights reserved.
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
*	http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing,
* software distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/

#include "coctx.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace co {

extern "C" {
extern void coctx_swap(coctx_t*, coctx_t*) asm("coctx_swap");
#if defined(__x86_64__) || defined(__aarch64__)
extern void coctx_trampoline() asm("coctx_trampoline");
#endif
}

int coctx_init(coctx_t* ctx) {
  std::memset(ctx, 0, sizeof(*ctx));
  return 0;
}

#if defined(__i386__)
// 32 bit
// | regs[0]: ret |
// | regs[1]: ebx |
// | regs[2]: ecx |
// | regs[3]: edx |
// | regs[4]: edi |
// | regs[5]: esi |
// | regs[6]: ebp |
// | regs[7]: eax |  = esp
enum : uint8_t {
  kEIP = 0,
  kEBP = 6,
  kESP = 7,
};

int coctx_make(coctx_t* ctx, coctx_func_t func, const void* s, const void* s1) {
  // make room for coctx_param
  char* sp = ctx->ss_sp + ctx->ss_size - sizeof(coctx_param_t);
  sp = (char*)((unsigned long)sp & -16L);

  coctx_param_t* param = (coctx_param_t*)sp;
  void** ret_addr = (void**)(sp - sizeof(void*) * 2);
  *ret_addr = (void*)func;
  param->s1 = s;
  param->s2 = s1;

  std::memset(ctx->regs, 0, sizeof(ctx->regs));

  ctx->regs[kESP] = (char*)(sp) - sizeof(void*) * 2;
  return 0;
}
#elif defined(__x86_64__)
// Matches the 64-byte stack-top frame layout in internal/coctx_swap.S.
struct X86ContextFrame {
  uint32_t mxcsr;
  uint16_t x87_fcw;
  uint16_t pad;
  uintptr_t r12;
  uintptr_t r13;
  uintptr_t r14;
  uintptr_t r15;
  uintptr_t rbx;
  uintptr_t rbp;
  uintptr_t rip;
};

static_assert(sizeof(X86ContextFrame) == 64, "x86_64 context frame must be 64 bytes");
static_assert(offsetof(coctx_t, sp) == 0, "coctx_t::sp must be at offset 0 for coctx_swap.S");
static_assert(offsetof(X86ContextFrame, mxcsr) == 0x00, "mxcsr offset mismatch");
static_assert(offsetof(X86ContextFrame, x87_fcw) == 0x04, "x87_fcw offset mismatch");
static_assert(offsetof(X86ContextFrame, r12) == 0x08, "r12 offset mismatch");
static_assert(offsetof(X86ContextFrame, r13) == 0x10, "r13 offset mismatch");
static_assert(offsetof(X86ContextFrame, r14) == 0x18, "r14 offset mismatch");
static_assert(offsetof(X86ContextFrame, r15) == 0x20, "r15 offset mismatch");
static_assert(offsetof(X86ContextFrame, rbx) == 0x28, "rbx offset mismatch");
static_assert(offsetof(X86ContextFrame, rbp) == 0x30, "rbp offset mismatch");
static_assert(offsetof(X86ContextFrame, rip) == 0x38, "rip offset mismatch");

// System V AMD64 ABI default FP control words: all exceptions masked, round-to-nearest-even.
constexpr uint32_t kDefaultMxcsr = 0x1F80U;
constexpr uint16_t kDefaultX87Fcw = 0x037FU;

int coctx_make(coctx_t* ctx, coctx_func_t func, const void* s, const void* s1) {
  char* top = ctx->ss_sp + ctx->ss_size;
  top -= reinterpret_cast<uintptr_t>(top) & uintptr_t{15};

  X86ContextFrame frame{};
  frame.mxcsr = kDefaultMxcsr;
  frame.x87_fcw = kDefaultX87Fcw;
  frame.r12 = reinterpret_cast<uintptr_t>(func);
  frame.r13 = reinterpret_cast<uintptr_t>(s);
  frame.r14 = reinterpret_cast<uintptr_t>(s1);
  frame.rip = reinterpret_cast<uintptr_t>(&coctx_trampoline);

  char* sp = top - sizeof(X86ContextFrame);
  std::memcpy(sp, &frame, sizeof(frame));
  ctx->sp = sp;
  return 0;
}
#elif defined(__aarch64__)
enum : uint8_t {
  kArmX19 = 0,
  kArmX20 = 1,
  kArmX21 = 2,
  kArmX29 = 10,
  kArmX30 = 11,
  kArmSP = 12,
};

int coctx_make(coctx_t* ctx, coctx_func_t func, const void* s, const void* s1) {
  char* top = ctx->ss_sp + ctx->ss_size;
  top -= reinterpret_cast<uintptr_t>(top) & uintptr_t{15};

  std::memset(static_cast<void*>(ctx->regs), 0, sizeof(ctx->regs));
  ctx->regs[kArmX19] = reinterpret_cast<void*>(func);
  ctx->regs[kArmX20] = const_cast<void*>(s);
  ctx->regs[kArmX21] = const_cast<void*>(s1);
  ctx->regs[kArmX29] = nullptr;
  ctx->regs[kArmX30] = reinterpret_cast<void*>(&coctx_trampoline);
  ctx->regs[kArmSP] = top;
  return 0;
}

#endif

}  // namespace co
