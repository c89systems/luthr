/* AAPCS64 retained stack context. Preserve the ABI's low SIMD halves. */
#if defined(__APPLE__)
#define luaCT_switch _luaCT_switch
#define luaCT_boot _luaCT_boot
#define luaCT_entry _luaCT_entry
#define luaCT_saveerror _luaCT_saveerror
#define luaCT_throwerror _luaCT_throwerror
#define LOCAL .private_extern
#else
#define LOCAL .hidden
#endif

.text
.macro save_registers fp=0
  stp x19, x20, [x0, #0]
  stp x21, x22, [x0, #16]
  stp x23, x24, [x0, #32]
  stp x25, x26, [x0, #48]
  stp x27, x28, [x0, #64]
  stp x29, x30, [x0, #80]
  mov x2, sp
.if \fp
  mrs x3, fpcr
  stp x2, x3, [x0, #96]
.else
  str x2, [x0, #96]
.endif
  stp d8, d9, [x0, #112]
  stp d10, d11, [x0, #128]
  stp d12, d13, [x0, #144]
  stp d14, d15, [x0, #160]
.if \fp
  mrs x2, fpsr
  str x2, [x0, #176]
.endif
.endm

.macro load_registers fp=0
  ldp x19, x20, [x1, #0]
  ldp x21, x22, [x1, #16]
  ldp x23, x24, [x1, #32]
  ldp x25, x26, [x1, #48]
  ldp x27, x28, [x1, #64]
  ldp d8, d9, [x1, #112]
  ldp d10, d11, [x1, #128]
  ldp d12, d13, [x1, #144]
  ldp d14, d15, [x1, #160]
.if \fp
  ldr x2, [x1, #176]
  msr fpsr, x2
  ldp x2, x3, [x1, #96]
  msr fpcr, x3
.else
  ldr x2, [x1, #96]
.endif
  ldp x29, x30, [x1, #80]
  mov sp, x2
.endm

.p2align 2
.globl luaCT_switch
LOCAL luaCT_switch
#if !defined(__APPLE__)
.type luaCT_switch,%function
#endif
luaCT_switch:
  save_registers 1
  load_registers 1
  ret
#if !defined(__APPLE__)
.size luaCT_switch,.-luaCT_switch
#else
/* Errors rewind the logical stack without replacing the FP environment. */
.globl luaCT_saveerror
LOCAL luaCT_saveerror
luaCT_saveerror:
  save_registers
  mov w0, #0
  ret

.globl luaCT_throwerror
LOCAL luaCT_throwerror
luaCT_throwerror:
  mov x1, x0
  load_registers
  mov w0, #1
  ret
#endif

.globl luaCT_boot
LOCAL luaCT_boot
LOCAL luaCT_entry
#if !defined(__APPLE__)
.type luaCT_boot,%function
#endif
luaCT_boot:
  mov x0, x19
  bl luaCT_entry
  brk #0
#if !defined(__APPLE__)
.size luaCT_boot,.-luaCT_boot
.section .note.GNU-stack,"",%progbits
#endif
