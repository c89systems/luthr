/* Verify the ends of both callee-saved register banks across a pause. */
.syntax unified
.arm
.text
.globl test_register_pause
.hidden test_register_pause
.type test_register_pause,%function
test_register_pause:
  push {r4, r11, r12, lr}
  vpush {d8}
  vpush {d15}
  mov r4, #101
  mov r11, #108
  mov r1, #111
  mov r2, #112
  vmov d8, r1, r2
  mov r1, #117
  mov r2, #118
  vmov d15, r1, r2
  bl luaCT_pause
  mov r0, #1
  cmp r4, #101
  bne 1f
  cmp r11, #108
  bne 1f
  vmov r1, r2, d8
  cmp r1, #111
  cmpeq r2, #112
  bne 1f
  vmov r1, r2, d15
  cmp r1, #117
  cmpeq r2, #118
  moveq r0, #0
1:
  vpop {d15}
  vpop {d8}
  pop {r4, r11, r12, pc}
.size test_register_pause,.-test_register_pause
.section .note.GNU-stack,"",%progbits
