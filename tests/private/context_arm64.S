/* Verify the ends of both callee-saved register banks across a pause. */
#if defined(__APPLE__)
#define test_register_pause _test_register_pause
#define luaCT_pause _luaCT_pause
#endif
.text
.p2align 2
.globl test_register_pause
#if !defined(__APPLE__)
.hidden test_register_pause
.type test_register_pause,%function
#endif
test_register_pause:
  stp x29, x30, [sp, #-48]!
  mov x29, sp
  stp x19, x28, [sp, #16]
  stp d8, d15, [sp, #32]
  mov x19, #101
  mov x28, #110
  mov x1, #111
  fmov d8, x1
  mov x1, #118
  fmov d15, x1
  bl luaCT_pause
  mov w0, #1
  cmp x19, #101
  b.ne 1f
  cmp x28, #110
  b.ne 1f
  fmov x1, d8
  cmp x1, #111
  b.ne 1f
  fmov x1, d15
  cmp x1, #118
  cset w0, ne
1:
  ldp d8, d15, [sp, #32]
  ldp x19, x28, [sp, #16]
  ldp x29, x30, [sp], #48
  ret
#if !defined(__APPLE__)
.size test_register_pause,.-test_register_pause
.section .note.GNU-stack,"",%progbits
#endif
