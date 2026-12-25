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

.globl coctx_swap
#if !defined( __APPLE__ )
.type  coctx_swap, @function
#endif
#if defined(__aarch64__)
.p2align 2
#elif defined(__x86_64__)
.p2align 4
#endif
coctx_swap:

#if defined(__i386__)
    movl 4(%esp), %eax
    movl %esp,  28(%eax)
    movl %ebp, 24(%eax)
    movl %esi, 20(%eax)
    movl %edi, 16(%eax)
    movl %edx, 12(%eax)
    movl %ecx, 8(%eax)
    movl %ebx, 4(%eax)


    movl 8(%esp), %eax
    movl 4(%eax), %ebx
    movl 8(%eax), %ecx
    movl 12(%eax), %edx
    movl 16(%eax), %edi
    movl 20(%eax), %esi
    movl 24(%eax), %ebp
    movl 28(%eax), %esp

	ret

#elif defined(__x86_64__)
    /*
     * System V AMD64 ABI context switch using a 64-byte stack-top frame
     * (matches X86ContextFrame in internal/coctx.cpp):
     *   0x00(%rsp): MXCSR (32-bit)
     *   0x04(%rsp): x87 FCW (16-bit) + 2-byte pad
     *   0x08(%rsp): r12
     *   0x10(%rsp): r13
     *   0x18(%rsp): r14
     *   0x20(%rsp): r15
     *   0x28(%rsp): rbx
     *   0x30(%rsp): rbp
     *   0x38(%rsp): return rip (already pushed by `call coctx_swap`)
     *
     * Note: Intel CET (IBT/SHSTK) is intentionally not supported by this
     * assembly path (`.note.gnu.property` is omitted so linkers disable CET);
     * use `-DUSE_UCONTEXT` on CET-enforced builds.
     */
    leaq    -0x38(%rsp), %rsp
    stmxcsr 0x00(%rsp)
    fnstcw  0x04(%rsp)
    movq    %r12, 0x08(%rsp)
    movq    %r13, 0x10(%rsp)
    movq    %r14, 0x18(%rsp)
    movq    %r15, 0x20(%rsp)
    movq    %rbx, 0x28(%rsp)
    movq    %rbp, 0x30(%rsp)
    movq    %rsp, (%rdi)

    movq    (%rsi), %rsp
    ldmxcsr 0x00(%rsp)
    fldcw   0x04(%rsp)
    movq    0x08(%rsp), %r12
    movq    0x10(%rsp), %r13
    movq    0x18(%rsp), %r14
    movq    0x20(%rsp), %r15
    movq    0x28(%rsp), %rbx
    movq    0x30(%rsp), %rbp
    movq    0x38(%rsp), %r8
    leaq    0x40(%rsp), %rsp
    jmp     *%r8
#if !defined( __APPLE__ )
.size coctx_swap, .-coctx_swap
#endif

.globl coctx_trampoline
#if !defined( __APPLE__ )
.type  coctx_trampoline, @function
#endif
.p2align 4
coctx_trampoline:
    movq    %r13, %rdi
    movq    %r14, %rsi
    call    *%r12
    ud2
#if !defined( __APPLE__ )
.size coctx_trampoline, .-coctx_trampoline
#endif

#elif defined(__aarch64__)
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x9, sp
    str x9, [x0, #96]
    stp d8, d9, [x0, #112]
    stp d10, d11, [x0, #128]
    stp d12, d13, [x0, #144]
    stp d14, d15, [x0, #160]

    ldp x19, x20, [x1, #0]
    ldp x21, x22, [x1, #16]
    ldp x23, x24, [x1, #32]
    ldp x25, x26, [x1, #48]
    ldp x27, x28, [x1, #64]
    ldp x29, x30, [x1, #80]
    ldr x9, [x1, #96]
    mov sp, x9
    ldp d8, d9, [x1, #112]
    ldp d10, d11, [x1, #128]
    ldp d12, d13, [x1, #144]
    ldp d14, d15, [x1, #160]
    ret

.globl coctx_trampoline
#if !defined( __APPLE__ )
.type  coctx_trampoline, @function
#endif
.p2align 2
coctx_trampoline:
    mov x0, x20
    mov x1, x21
    blr x19
    brk #0
#endif

#if defined(__linux__) && defined(__ELF__)
.section .note.GNU-stack,"",@progbits
#endif
