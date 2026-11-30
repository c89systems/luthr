/* AAPCS32 hard-float retained stack context. */
.syntax unified
.arm
.text
.globl luaCT_switch
.hidden luaCT_switch
.type luaCT_switch,%function
luaCT_switch:
  stmia r0, {r4-r11}
  str sp, [r0, #32]
  str lr, [r0, #36]
  add r2, r0, #40
  vstmia r2, {d8-d15}
  vmrs r2, fpscr
  str r2, [r0, #104]

  ldr r2, [r1, #104]
  vmsr fpscr, r2
  add r2, r1, #40
  vldmia r2, {d8-d15}
  ldmia r1, {r4-r11}
  ldr sp, [r1, #32]
  ldr lr, [r1, #36]
  bx lr
.size luaCT_switch,.-luaCT_switch

.globl luaCT_boot
.hidden luaCT_boot
.hidden luaCT_entry
.type luaCT_boot,%function
luaCT_boot:
  mov r0, r4
  bl luaCT_entry
  udf #0
.size luaCT_boot,.-luaCT_boot
.section .note.GNU-stack,"",%progbits
