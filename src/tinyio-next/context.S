// Stack switching, one version per architecture. forge_stack in context.cpp
// must match the save layout used here.

#if defined(__x86_64__)

// ---------------------------------------------------------------- x86-64 SysV
    .intel_syntax noprefix
    .text

// void switch_stack(void** save_sp /*rdi*/, void* load_sp /*rsi*/)
//
// Only callee-saved registers: the compiler already assumes that a call may
// destroy the others. The floating-point control words (mxcsr, x87) are also
// callee-saved, but we skip them: no fiber may change the rounding mode.
    .globl switch_stack
    .type  switch_stack, @function
    .p2align 4
switch_stack:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov  [rdi], rsp         // remember where I stopped
    mov  rsp, rsi           // now on the other stack
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    pop  rbp
    ret                     // pops the OTHER context's return address
    .size switch_stack, . - switch_stack

// First code to run on a forged stack. forge_stack put arg in r12 and entry
// in r13. rsp == top here, so it is 16-byte aligned, as `call` requires.
    .globl context_entry
    .type  context_entry, @function
    .p2align 4
context_entry:
    .cfi_startproc
    .cfi_undefined rip      // tells gdb that the backtrace ends here
    mov  rdi, r12
    call r13
    ud2                     // entry returned: crash
    .cfi_endproc
    .size context_entry, . - context_entry

#elif defined(__aarch64__)

// ------------------------------------------------------------- AArch64 AAPCS64
    .text

// void switch_stack(void** save_sp /*x0*/, void* load_sp /*x1*/)
//
// Two differences from x86-64:
//   - The return address is in a register (x30, "lr"), not on the stack, so
//     we save and restore it like any other.
//   - The low halves of v8 to v15 (d8 to d15) are callee-saved too.
// sp must stay 16-byte aligned, so we make room once and store in pairs.
// As on x86-64, the floating-point control register (fpcr) is not saved.
    .globl switch_stack
    .type  switch_stack, %function
    .p2align 4
switch_stack:
    sub  sp, sp, #160
    stp  x19, x20, [sp, #0]
    stp  x21, x22, [sp, #16]
    stp  x23, x24, [sp, #32]
    stp  x25, x26, [sp, #48]
    stp  x27, x28, [sp, #64]
    stp  x29, x30, [sp, #80]    // frame pointer, return address
    stp  d8,  d9,  [sp, #96]
    stp  d10, d11, [sp, #112]
    stp  d12, d13, [sp, #128]
    stp  d14, d15, [sp, #144]

    mov  x9, sp                 // sp cannot be stored directly
    str  x9, [x0]               // remember where I stopped
    mov  sp, x1                 // now on the other stack

    ldp  x19, x20, [sp, #0]
    ldp  x21, x22, [sp, #16]
    ldp  x23, x24, [sp, #32]
    ldp  x25, x26, [sp, #48]
    ldp  x27, x28, [sp, #64]
    ldp  x29, x30, [sp, #80]
    ldp  d8,  d9,  [sp, #96]
    ldp  d10, d11, [sp, #112]
    ldp  d12, d13, [sp, #128]
    ldp  d14, d15, [sp, #144]
    add  sp, sp, #160
    ret                         // jumps to the OTHER context's x30
    .size switch_stack, . - switch_stack

// First code to run on a forged stack. forge_stack put arg in x19 and entry
// in x20. sp == top here.
    .globl context_entry
    .type  context_entry, %function
    .p2align 4
context_entry:
    .cfi_startproc
    .cfi_undefined x30          // tells gdb that the backtrace ends here
    mov  x0, x19
    blr  x20
    brk  #1                     // entry returned: crash
    .cfi_endproc
    .size context_entry, . - context_entry

#else
#error "switch_stack is not implemented for this architecture"
#endif

    .section .note.GNU-stack, "", %progbits
