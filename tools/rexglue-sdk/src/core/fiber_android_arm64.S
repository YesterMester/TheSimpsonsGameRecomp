.text
.p2align 2
#ifdef __APPLE__
.globl _rex_android_fiber_switch
.private_extern _rex_android_fiber_switch
_rex_android_fiber_switch:
#else
.global rex_android_fiber_switch
.hidden rex_android_fiber_switch
.type rex_android_fiber_switch, %function
rex_android_fiber_switch:
#endif
  stp x19, x20, [x0, #0]
  stp x21, x22, [x0, #16]
  stp x23, x24, [x0, #32]
  stp x25, x26, [x0, #48]
  stp x27, x28, [x0, #64]
  stp x29, x30, [x0, #80]
  mov x2, sp
  mrs x3, fpcr
  stp x2, x3, [x0, #96]
  mrs x2, fpsr
  str x2, [x0, #112]
  stp d8, d9, [x0, #128]
  stp d10, d11, [x0, #144]
  stp d12, d13, [x0, #160]
  stp d14, d15, [x0, #176]
  ldp x19, x20, [x1, #0]
  ldp x21, x22, [x1, #16]
  ldp x23, x24, [x1, #32]
  ldp x25, x26, [x1, #48]
  ldp x27, x28, [x1, #64]
  ldp x29, x30, [x1, #80]
  ldp x2, x3, [x1, #96]
  mov sp, x2
  msr fpcr, x3
  ldr x2, [x1, #112]
  msr fpsr, x2
  ldp d8, d9, [x1, #128]
  ldp d10, d11, [x1, #144]
  ldp d12, d13, [x1, #160]
  ldp d14, d15, [x1, #176]
  ret
#ifndef __APPLE__
.size rex_android_fiber_switch, .-rex_android_fiber_switch
.section .note.GNU-stack,"",%progbits
#endif
