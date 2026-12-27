/* ARMv7 A32 read-loop emitter. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "ljit.h"
#if LUA_ARM_JIT
#include "laccess.h"
#include "lbuiltin.h"
#include "ldebug.h"
#include "lscheduler.h"
#include "ljitcall.h"
#include "ltask.h"

#include "ljit_arm_emit.h"

/* AAPCS32: preserve r4-r8, r10-r11 and LR. Leave platform register r9
** untouched. Value operands use the low/high pairs r0:r1 and r2:r3.
** The first eight bytes at sp hold the fifth and sixth arguments. */
enum { THREAD = 4, BASE = 5, CLOSURE = 6, BUDGET = 7, EXIT_PC = 8,
       CACHE = 8, STACK_BYTES = CACHE + sizeof(LuaScanCache) };
_Static_assert(STACK_BYTES < 256 && STACK_BYTES % 8 == 0, "aligned ARM frame");
_Static_assert(sizeof(Value) == 8 && sizeof(lua_Integer) == 8 &&
               offsetof(TValue, value_) == 0, "64-bit Lua payloads");
_Static_assert(sizeof(StackValue) * 255 <= 4096, "ARM slot addressing");

static void immediate (Emitter *e, unsigned reg, uint32_t value) {
  emit(e, 0xe3000000 | (reg << 12) | ((value & 0xf000) << 4) |
          (value & 0xfff));  /* movw */
  if (value >> 16)
    emit(e, 0xe3400000 | (reg << 12) | ((value >> 12) & 0xf0000) |
            ((value >> 16) & 0xfff));  /* movt */
}

static void pair (Emitter *e, unsigned reg, uint64_t value) {
  immediate(e, reg, cast_uint(value));
  immediate(e, reg + 1, cast_uint(value >> 32));
}

static void move (Emitter *e, unsigned dst, unsigned src) {
  emit(e, 0xe1a00000 | (dst << 12) | src);
}

static void addoffset (Emitter *e, unsigned dst, unsigned src, unsigned offset) {
  if (offset <= 255)
    emit(e, 0xe2800000 | (src << 16) | (dst << 12) | offset);
  else {
    immediate(e, dst, offset);
    emit(e, 0xe0800000 | (src << 16) | (dst << 12) | dst);
  }
}

static void memory (Emitter *e, unsigned op, unsigned reg, unsigned base,
                    unsigned offset) {
  if (offset > 4095) { e->failed = 1; return; }
  emit(e, op | (base << 16) | (reg << 12) | offset);
}

static unsigned slot (unsigned reg) { return reg * sizeof(StackValue); }

static void loadvalue (Emitter *e, unsigned dst, unsigned source) {
  memory(e, 0xe5900000, dst, BASE, slot(source));
  memory(e, 0xe5900000, dst + 1, BASE, slot(source) + 4);
}

static void storevalue (Emitter *e, unsigned dst) {
  memory(e, 0xe5800000, 0, BASE, slot(dst));
  memory(e, 0xe5800000, 1, BASE, slot(dst) + 4);
}

static void loadtag (Emitter *e, unsigned reg) {
  memory(e, 0xe5d00000, 12, BASE, slot(reg) + offsetof(TValue, tt_));
}

static void storetag (Emitter *e, unsigned reg) {
  memory(e, 0xe5c00000, 12, BASE, slot(reg) + offsetof(TValue, tt_));
}

static void tag (Emitter *e, unsigned reg, unsigned value) {
  immediate(e, 12, value);
  storetag(e, reg);
}

static void compare (Emitter *e, unsigned reg, unsigned value) {
  lua_assert(value <= 255);
  emit(e, 0xe3500000 | (reg << 16) | value);
}

static void guardtag (Emitter *e, unsigned reg, unsigned value) {
  loadtag(e, reg);
  compare(e, 12, value);
  branch(e, NE, EXIT_LABEL);
}

static void chargesteps (Emitter *e, unsigned count) {
  emit(e, 0xe2477000 | count);  /* sub r7,r7,#count */
}

static void charge (Emitter *e) {
  chargesteps(e, 1);
}

static void checkhooks (Emitter *e) {
  _Static_assert(sizeof(l_signalT) == 4, "hook mask loads a word");
  memory(e, 0xe5900000, 12, THREAD, offsetof(lua_State, hookmask));
  emit(e, 0xf57ff05b);  /* dmb ish */
  compare(e, 12, 0);
  branch(e, NE, EXIT_LABEL);
}

static void call (Emitter *e, uintptr_t target) {
  immediate(e, 12, target);
  emit(e, 0xe12fff3c);  /* blx r12, including Thumb helpers */
}

static void capture (Emitter *e, uintptr_t target, unsigned reg,
                     unsigned operand) {
  move(e, 0, THREAD);
  move(e, 1, CLOSURE);
  addoffset(e, 2, BASE, slot(reg));
  immediate(e, 3, operand);
  call(e, target);
  compare(e, 0, 0);
  branch(e, EQ, EXIT_LABEL);
}

static void captureload (Emitter *e, unsigned reg, unsigned index) {
  capture(e, cast(uintptr_t, readcapture), reg, index);
}

/* The callback prologue saved LR, so it can retain the current UpVal.
** LDREXD reads each aligned 64-bit word atomically on ARMv7. */
static void cellword (Emitter *e, unsigned pairreg, unsigned offset) {
  addoffset(e, 2, 14, offset);
  emit(e, 0xe1b20f9f | (pairreg << 12));  /* ldrexd pair,[r2] */
  emit(e, 0xf57ff01f);  /* clrex */
  emit(e, 0xf57ff05b);  /* dmb ish */
}

/* Mirror luaF_tryloadshared. Keep r0:r1 and ip live until the second
** integer and sequence reads have validated the wide value. */
static void sharedcapture (Emitter *e) {
  unsigned packed, done;
  cellword(e, 0, offsetof(UpVal, integer));
  emit(e, 0xe1902001);  /* orrs r2,r0,r1 */
  packed = jump(e, NE);
  cellword(e, 10, offsetof(UpVal, sequence));
  emit(e, 0xe31a0001);  /* tst r10,#LUA_CELL_WRITING */
  branch(e, NE, EXIT_LABEL);
  cellword(e, 0, offsetof(UpVal, value.value_));
  memory(e, 0xe5d00000, 12, 14, offsetof(UpVal, value.tt_));
  emit(e, 0xf57ff05b);  /* dmb ish */
  cellword(e, 2, offsetof(UpVal, integer));
  emit(e, 0xe1922003);  /* orrs r2,r2,r3 */
  branch(e, NE, EXIT_LABEL);
  cellword(e, 2, offsetof(UpVal, sequence));
  emit(e, 0xe15a0002);  /* cmp r10,r2 */
  emit(e, 0x015b0003);  /* cmpeq r11,r3 */
  branch(e, NE, EXIT_LABEL);
  done = jump(e, ALWAYS);
  if (!linkbranch(e, packed, e->count)) return;
  emit(e, 0xe2211102);  /* eor r1,r1,#0x80000000 */
  immediate(e, 12, LUA_VNUMINT);
  (void)linkbranch(e, done, e->count);
}

static void selfcapture (Emitter *e, unsigned reg, unsigned index) {
  unsigned shared, closed, copy, done;
  memory(e, 0xe5900000, 2, CLOSURE, offsetof(LuaRecursiveFrame, closure));
  memory(e, 0xe5900000, 14, 2, offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  emit(e, 0xf57ff05b);  /* dmb ish */
  memory(e, 0xe5900000, 2, 14, offsetof(UpVal, sharing));
  emit(e, 0xf57ff05b);  /* dmb ish */
  emit(e, 0xe1520000 | THREAD);
  shared = jump(e, NE);
  memory(e, 0xe5900000, 2, 14, offsetof(UpVal, owner));
  compare(e, 2, 0);
  closed = jump(e, EQ);
  memory(e, 0xe5900000, 2, 14, offsetof(UpVal, level));
  memory(e, 0xe5900000, 3, THREAD, offsetof(lua_State, stack.p));
  emit(e, 0xe0822003);  /* add r2,r2,r3 */
  copy = jump(e, ALWAYS);
  if (!linkbranch(e, closed, e->count)) return;
  addoffset(e, 2, 14, offsetof(UpVal, value));
  if (!linkbranch(e, copy, e->count)) return;
  memory(e, 0xe5900000, 0, 2, 0);
  memory(e, 0xe5900000, 1, 2, 4);
  memory(e, 0xe5d00000, 12, 2, offsetof(TValue, tt_));
  done = jump(e, ALWAYS);
  if (!linkbranch(e, shared, e->count)) return;
  sharedcapture(e);
  if (!linkbranch(e, done, e->count)) return;
  storevalue(e, reg);
  storetag(e, reg);
}

static void moveorload (Emitter *e, const Proto *p, Instruction ins, OpCode op) {
  unsigned a = GETARG_A(ins);
  if (op == OP_MOVE) {
    loadvalue(e, 0, GETARG_B(ins));
    loadtag(e, GETARG_B(ins));
    storevalue(e, a);
    storetag(e, a);
  }
  else {
    TValue value;
    if (op == OP_LOADI) { setivalue(&value, GETARG_sBx(ins)); }
    else if (op == OP_LOADF) { setfltvalue(&value, cast_num(GETARG_sBx(ins))); }
    else value = p->k[GETARG_Bx(ins)];
    if (!ttisnil(&value) && !ttisboolean(&value)) {
      pair(e, 0, val_(&value).bits);
      storevalue(e, a);
    }
    tag(e, a, rawtt(&value));
  }
}

/* The zero guard is in the caller, so Lua's floor division cannot raise. */
static lua_Integer quotient (lua_Integer x, lua_Integer y) {
  return luaV_idiv(NULL, x, y);
}

static lua_Integer remainderfloor (lua_Integer x, lua_Integer y) {
  return luaV_mod(NULL, x, y);
}

static void addpair (Emitter *e) {
  emit(e, 0xe0900002);  /* adds r0,r0,r2 */
  emit(e, 0xe0a11003);  /* adc r1,r1,r3 */
}

/* d1..d4 retain raw 64-bit integers across operations on r0:r1 and
** r2:r3. No floating-point conversion or call occurs inside the block. */
static void blockload (Emitter *e, unsigned source, unsigned reg) {
  if (reg) emit(e, 0xec510b10 | reg);  /* vmov r0,r1,dm */
  else loadvalue(e, 0, source);
}

static void blocksave (Emitter *e, unsigned reg) {
  emit(e, 0xec410b10 | reg);  /* vmov dm,r0,r1 */
}

/* Shift r0:r1, merging the crossing bits before overwriting their source.
** An encoded LSR #0 shifts by 32, so use MOV for a whole-word transfer. */
static void shiftpair (Emitter *e, int shift) {
  unsigned to = shift < 0, from = to ^ 1;
  unsigned distance = cast_uint(shift < 0 ? -shift : shift);
  unsigned mode = shift > 0 ? 0x20 : 0;  /* LSR or LSL */
  if (distance == 0) return;
  if (distance >= 64) pair(e, 0, 0);
  else if (distance >= 32) {
    if (distance == 32) move(e, to, from);
    else emit(e, 0xe1a00000 | (to << 12) | from | mode | ((distance - 32) << 7));
    immediate(e, from, 0);
  }
  else {
    emit(e, 0xe1a00000 | (to << 12) | to | mode | (distance << 7));
    emit(e, 0xe1800000 | (to << 16) | (to << 12) | from |
            (mode ^ 0x20) | ((32 - distance) << 7));  /* orr */
    emit(e, 0xe1a00000 | (from << 12) | from | mode | (distance << 7));
  }
}

static void integerstep (Emitter *e, const Proto *p, Instruction ins,
                         OpCode op, int checked, const lu_byte *regs) {
  if (op == OP_SHRI) {
    shiftpair(e, GETARG_sC(ins));
    return;
  }
  if (op == OP_ADDI) pair(e, 2, l_castS2U(GETARG_sC(ins)));
  else {
    unsigned c = GETARG_C(ins);
    if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK || op == OP_IDIVK || op == OP_MODK ||
        op == OP_BANDK || op == OP_BORK || op == OP_BXORK) {
      const TValue *value = &p->k[c];
      if (!ttisinteger(value)) { branch(e, ALWAYS, EXIT_LABEL); return; }
      pair(e, 2, l_castS2U(ivalue(value)));
    }
    else {
      if (!checked) guardtag(e, c, LUA_VNUMINT);
      if (regs && regs[c]) emit(e, 0xec532b10 | regs[c]);  /* vmov r2,r3,dm */
      else loadvalue(e, 2, c);
    }
  }
  switch (op) {
    case OP_ADDI: case OP_ADD: case OP_ADDK: addpair(e); break;
    case OP_SUB: case OP_SUBK:
      emit(e, 0xe0500002);  /* subs r0,r0,r2 */
      emit(e, 0xe0c11003);  /* sbc r1,r1,r3 */
      break;
    case OP_MUL: case OP_MULK:
      emit(e, 0xe08ba290);  /* umull r10,r11,r0,r2 */
      emit(e, 0xe02bb390);  /* mla r11,r0,r3,r11 */
      emit(e, 0xe021b291);  /* mla r1,r1,r2,r11 */
      move(e, 0, 10);
      break;
    case OP_IDIV: case OP_IDIVK: case OP_MODK:
      emit(e, 0xe192c003);  /* orrs r12,r2,r3 */
      branch(e, EQ, EXIT_LABEL);
      call(e, op == OP_MODK ? cast(uintptr_t, remainderfloor) : cast(uintptr_t, quotient));
      break;
    default: {
      unsigned bits = (op == OP_BAND || op == OP_BANDK) ? 0xe0000000 :
                      (op == OP_BOR || op == OP_BORK) ? 0xe1800000 : 0xe0200000;
      emit(e, bits | 0x00002);
      emit(e, bits | 0x11003);
    }
  }
}

static void integerresult (Emitter *e, unsigned a) {
  storevalue(e, a);
  tag(e, a, LUA_VNUMINT);
}

static unsigned readcompare (Emitter *e, unsigned a, unsigned b, OpCode op) {
  /* Implement a <= b as !(b < a), so no combined zero flag is needed. */
  loadvalue(e, 0, op == OP_LE ? b : a);
  loadvalue(e, 2, op == OP_LE ? a : b);
  emit(e, 0xe1500002);  /* cmp r0,r2 */
  if (op == OP_EQ) {
    emit(e, 0x01510003);  /* cmpeq r1,r3 */
    return EQ;
  }
  emit(e, 0xe0d1c003);  /* sbcs r12,r1,r3 */
  return op == OP_LE ? GE : LT;
}

static void loopedge (Emitter *e, unsigned control, unsigned words) {
  unsigned done;
  guardtag(e, control, LUA_VNUMINT);
  guardtag(e, control + 1, LUA_VNUMINT);
  guardtag(e, control + 2, LUA_VNUMINT);
  charge(e);
  loadvalue(e, 0, control);
  emit(e, 0xe190c001);  /* orrs r12,r0,r1 */
  done = jump(e, EQ);
  emit(e, 0xe2500001);  /* subs r0,r0,#1 */
  emit(e, 0xe2c11000);  /* sbc r1,r1,#0 */
  storevalue(e, control);
  loadvalue(e, 0, control + 2);
  loadvalue(e, 2, control + 1);
  addpair(e);
  storevalue(e, control + 2);
  branch(e, ALWAYS, 0);
  if (!linkbranch(e, done, e->count)) return;
  immediate(e, EXIT_PC, words);
}

enum { TAGREG = 12 };

static void framearg (Emitter *e) {
  memory(e, 0xe5900000, 0, 13, 4);
}

static void budget (Emitter *e, int save) {
  memory(e, save ? 0xe5800000 : 0xe5900000, BUDGET, THREAD,
         offsetof(lua_State, poll_remaining));
}

static void callbackframe (Emitter *e) {
  emit(e, 0xe92d4df0);
  move(e, THREAD, 0);
  move(e, BASE, 1);
  move(e, CLOSURE, 2);
}

static void callbackexit (Emitter *e) {
  emit(e, 0xe8bd8df0);
}

static void loopframe (Emitter *e, unsigned bytes) {
  emit(e, 0xe92d4df0);
  immediate(e, 12, bytes + 8);
  emit(e, 0xe04dd00c);  /* sub sp,sp,ip */
  memory(e, 0xe5800000, 0, 13, 4);
  memory(e, 0xe5900000, THREAD, 0, offsetof(LuaLoopFrame, thread));
  memory(e, 0xe5900000, BASE, 0, offsetof(LuaLoopFrame, base));
  memory(e, 0xe5900000, CLOSURE, 0, offsetof(LuaLoopFrame, closure));
  budget(e, 0);
}

static void returnloop (Emitter *e, unsigned bytes) {
  budget(e, 1);
  move(e, 0, EXIT_PC);
  immediate(e, 12, bytes + 8);
  emit(e, 0xe08dd00c);  /* add sp,sp,ip */
  callbackexit(e);
}

static void reloadframe (Emitter *e) {
  framearg(e);
  memory(e, 0xe5900000, BASE, 0, offsetof(LuaLoopFrame, base));
  memory(e, 0xe5900000, 0, 0, offsetof(LuaLoopFrame, call));
  memory(e, 0xe5900000, 1, 0, offsetof(CallInfo, u.l.captures));
  memory(e, 0xe5900000, 2, 0, offsetof(CallInfo, u.l.captures) + 4);
  emit(e, 0xe1911002);  /* orrs r1,r1,r2 */
  branch(e, NE, EXIT_LABEL);
}

static unsigned immediatecompare (Emitter *e, unsigned a, int b, OpCode op) {
  int reverse = op == OP_GTI || op == OP_LEI;
  loadvalue(e, reverse ? 2 : 0, a);
  pair(e, reverse ? 0 : 2, l_castS2U(b));
  emit(e, 0xe1500002);  /* cmp r0,r2 */
  if (op == OP_EQI) {
    emit(e, 0x01510003);  /* cmpeq r1,r3 */
    return EQ;
  }
  emit(e, 0xe0d1c003);  /* sbcs r12,r1,r3 */
  return op == OP_GEI || op == OP_LEI ? GE : LT;
}

static void compareequal (Emitter *e, unsigned a, unsigned b) {
  addoffset(e, 0, BASE, slot(a));
  addoffset(e, 1, BASE, slot(b));
  call(e, cast(uintptr_t, comparevalues));
  compare(e, 0, 0);
  branch(e, MI, EXIT_LABEL);
}

static void negate (Emitter *e, unsigned a, unsigned b) {
  loadvalue(e, 0, b);
  loadtag(e, b);
  compare(e, TAGREG, LUA_VNUMINT);
  unsigned floating = jump(e, NE);
  emit(e, 0xe2700000);  /* rsbs r0,r0,#0 */
  emit(e, 0xe2e11000);  /* rsc r1,r1,#0 */
  unsigned done = jump(e, ALWAYS);
  if (!linkbranch(e, floating, e->count)) return;
  guardtag(e, b, LUA_VNUMFLT);
  emit(e, 0xe2211102);  /* eor r1,r1,#0x80000000 */
  if (!linkbranch(e, done, e->count)) return;
  storevalue(e, a);
  storetag(e, a);
}

/* VFPv3 has no signed 64-bit conversion. The hard-float ABI returns
** the converted integer in d0. Load the right operand last, keeping
** the left in a private spill slot across this helper. */
static lua_Number tofloat64 (lua_Integer n) { return cast_num(n); }

static void floatoperand (Emitter *e, unsigned dst, unsigned source) {
  if (dst) emit(e, 0xed2d0b02);  /* vpush {d0} */
  loadvalue(e, 0, source);
  loadtag(e, source);
  compare(e, TAGREG, LUA_VNUMFLT);
  unsigned integer = jump(e, NE);
  emit(e, 0xec410b10);  /* vmov d0,r0,r1 */
  unsigned done = jump(e, ALWAYS);
  if (!linkbranch(e, integer, e->count)) return;
  if (dst) {
    compare(e, TAGREG, LUA_VNUMINT);
    emit(e, 0x128dd008);  /* addne sp,sp,#8 on guard failure */
    branch(e, NE, EXIT_LABEL);
  }
  else guardtag(e, source, LUA_VNUMINT);
  call(e, cast(uintptr_t, tofloat64));
  if (!linkbranch(e, done, e->count)) return;
  if (dst) {
    emit(e, 0xeeb01b40);  /* vmov.f64 d1,d0 */
    emit(e, 0xecbd0b02);  /* vpop {d0} */
  }
}

static void floatconstant (Emitter *e, uint64_t bits) {
  pair(e, 0, bits);
  emit(e, 0xec410b11);  /* vmov d1,r0,r1 */
}

static void floatstep (Emitter *e, OpCode op) {
  emit(e, op == OP_SUB || op == OP_SUBK ? 0xee300b41 :  /* vsub.f64 d0,d0,d1 */
          op == OP_MUL || op == OP_MULK ? 0xee200b01 :  /* vmul.f64 d0,d0,d1 */
                                          0xee300b01); /* vadd.f64 d0,d0,d1 */
}

static void floatresult (Emitter *e, unsigned a) {
  emit(e, 0xec510b10);  /* vmov r0,r1,d0 */
  storevalue(e, a);
  tag(e, a, LUA_VNUMFLT);
}

/* Both record and captured reads reach this point with a validated
** payload and tag. Redirect this probe's guards to the C lookup.
** Packed values other than integers also take that path. */
static unsigned finishfield (Emitter *e, unsigned dst, unsigned guards) {
  unsigned plain, done;
  compare(e, 12, LUA_RECORD_FLOAT);
  branch(e, EQ, EXIT_LABEL);
  compare(e, 12, LUA_RECORD_PACKED);
  plain = jump(e, NE);
  emit(e, 0xe200c0ff);  /* and r12,r0,#255 */
  compare(e, 12, LUA_VNUMINT);
  branch(e, NE, EXIT_LABEL);
  emit(e, 0xe2211102);  /* eor r1,r1,#(1<<31) */
  emit(e, 0xe1a00420);  /* lsr r0,r0,#8 */
  emit(e, 0xe1800c01);  /* orr r0,r0,r1,lsl #24 */
  emit(e, 0xe1a01441);  /* asr r1,r1,#8 */
  if (!linkbranch(e, plain, e->count)) e->failed = 1;
  storevalue(e, dst);
  storetag(e, dst);
  done = jump(e, ALWAYS);
  while (e->nbranches > guards) {
    unsigned at = e->branches[--e->nbranches].position;
    if (!linkbranch(e, at, e->count)) e->failed = 1;
  }
  return done;
}

static void readhint (Emitter *e, unsigned offset) {
  addoffset(e, 12, 13, CACHE + offset);
  memory(e, 0xe5800000, 12, 13, 0);
}

/* Compare the live word at lr + offset with a 64-bit cached version. */
static void guardversion (Emitter *e, unsigned offset) {
  cellword(e, 2, offset);
  emit(e, 0xe15a0002);  /* cmp r10,r2 */
  emit(e, 0x015b0003);  /* cmpeq r11,r3 */
  branch(e, NE, EXIT_LABEL);
}

/* The caller saved lr. Use it for the upvalue and then its table.
** Keep the cached layout in r10:r11 across the payload load. */
static unsigned scancapture (Emitter *e, unsigned hint, unsigned index,
                             unsigned dst) {
  unsigned guards = e->nbranches, record, payload, unsplit, compact, plain;
  unsigned offset = CACHE + hint;
  memory(e, 0xe5900000, 14, CLOSURE,
         offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  emit(e, 0xf57ff05b);  /* dmb ish */
  memory(e, 0xe5900000, 12, 13, offset + offsetof(LuaCapturedField, cell));
  emit(e, 0xe15e000c);  /* cmp lr,r12 */
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xe5900000, 10, 13, offset + offsetof(LuaCapturedField, binding));
  memory(e, 0xe5900000, 11, 13, offset + offsetof(LuaCapturedField, binding) + 4);
  guardversion(e, offsetof(UpVal, sequence));
  memory(e, 0xe5900000, 14, 13, offset + offsetof(LuaCapturedField, table));
  memory(e, 0xe5900000, 10, 13, offset + offsetof(LuaCapturedField, field.layout));
  memory(e, 0xe5900000, 11, 13, offset + offsetof(LuaCapturedField, field.layout) + 4);
  memory(e, 0xe5900000, 2, 13, offset + offsetof(LuaCapturedField, field.nodes));
  emit(e, 0xe31a0002);  /* tst r10,#LUA_TABLE_SPLIT_VALUES */
  unsplit = jump(e, EQ);
  compare(e, 2, 0);  /* r2 = compact cell or NULL */
  branch(e, EQ, EXIT_LABEL);
  compact = jump(e, ALWAYS);
  if (!linkbranch(e, unsplit, e->count)) e->failed = 1;
  emit(e, 0xe3120002);  /* tst r2,#LUA_RECORD_TAG */
  record = jump(e, NE);
  guardversion(e, offsetof(Table, sequence));
  memory(e, 0xe5900000, 2, 13, offset + offsetof(LuaCapturedField, field.node));
  memory(e, 0xe5d00000, 12, 2, offsetof(Node, u.tt_));
  emit(e, 0xf57ff05b);  /* dmb ish */
  emit(e, 0xe31c000f);  /* tst r12,#15 */
  branch(e, EQ, EXIT_LABEL);
  payload = jump(e, ALWAYS);
  if (!linkbranch(e, record, e->count)) e->failed = 1;
  memory(e, 0xe5d00000, 12, 13, offset + offsetof(LuaCapturedField, field.record.index));
  emit(e, 0xe08e218c);  /* add r2,lr,r12,lsl #3 */
  addoffset(e, 2, 2, sizeof(Table));
  memory(e, 0xe5d00000, 12, 13, offset + offsetof(LuaCapturedField, field.record.kind));
  if (!linkbranch(e, payload, e->count)) e->failed = 1;
  if (!linkbranch(e, compact, e->count)) e->failed = 1;
  emit(e, 0xe1b20f9f);  /* ldrexd r0,r1,[r2] */
  emit(e, 0xf57ff01f);  /* clrex */
  emit(e, 0xf57ff05b);  /* dmb ish */
  guardversion(e, offsetof(Table, sequence));
  emit(e, 0xe31a0002);  /* tst r10,#LUA_TABLE_SPLIT_VALUES */
  plain = jump(e, EQ);
  emit(e, 0xe200c07f);  /* and r12,r0,#127 */
  compare(e, 12, LUA_VNUMINT);
  branch(e, NE, EXIT_LABEL);
  emit(e, 0xe2211702);  /* eor r1,r1,#(1<<19) */
  emit(e, 0xe1a003a0);  /* lsr r0,r0,#7 */
  emit(e, 0xe1800c81);  /* orr r0,r0,r1,lsl #25 */
  emit(e, 0xe7ac13d1);  /* sbfx r1,r1,#7,#13 */
  if (!linkbranch(e, plain, e->count)) e->failed = 1;
  return finishfield(e, dst, guards);
}

/* The read frame saves LR. Use it for the receiver and r10:r11 for
** the opening version. The barrier after the atomic payload load orders
** the shape, tags and payload before the closing version. */
static unsigned scanrecord (Emitter *e, unsigned hint, unsigned src, unsigned dst) {
  unsigned guards;
  unsigned offset = CACHE + hint * sizeof(LuaRecordBorrow);
  guardtag(e, src, ctb(LUA_VTABLE));
  guards = e->nbranches;
  memory(e, 0xe5900000, 14, BASE, slot(src));
  memory(e, 0xe5900000, 12, 14, offsetof(Table, sharing));
  emit(e, 0xf57ff05b);  /* dmb ish */
  compare(e, 12, LUA_OBJECT_SHARED);
  branch(e, NE, EXIT_LABEL);
  cellword(e, 10, offsetof(Table, sequence));
  emit(e, 0xe31a0003);  /* tst r10,#3 */
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xe5900000, 12, 13, offset + offsetof(LuaRecordBorrow, shape));
  compare(e, 12, 0);
  branch(e, EQ, EXIT_LABEL);
  memory(e, 0xe5900000, 3, 14, offsetof(Table, node));
  emit(e, 0xe15c0003);  /* cmp r12,r3 */
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xe5900000, 12, 13, offset + offsetof(LuaRecordBorrow, image));
  memory(e, 0xe5900000, 3, 14, offsetof(Table, arraydata));
  emit(e, 0xe15c0003);  /* cmp r12,r3 */
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xe5900000, 12, 13, offset + offsetof(LuaRecordBorrow, index));
  emit(e, 0xe08e218c);  /* add r2,lr,r12,lsl #3 */
  addoffset(e, 2, 2, sizeof(Table));
  emit(e, 0xe1b20f9f);  /* ldrexd r0,r1,[r2] */
  emit(e, 0xf57ff01f);  /* clrex */
  emit(e, 0xf57ff05b);  /* dmb ish */
  guardversion(e, offsetof(Table, sequence));
  memory(e, 0xe5d00000, 12, 13, offset + offsetof(LuaRecordBorrow, kind));
  return finishfield(e, dst, guards);
}

static void readframe (Emitter *e) {
  emit(e, 0xe92d4df0);  /* push {r4-r8,r10,r11,lr} */
  emit(e, 0xe24dd000 | STACK_BYTES);
  memory(e, 0xe5900000, THREAD, 0, offsetof(LuaLoopFrame, thread));
  memory(e, 0xe5900000, BASE, 0, offsetof(LuaLoopFrame, base));
  memory(e, 0xe5900000, CLOSURE, 0, offsetof(LuaLoopFrame, closure));
  memory(e, 0xe5900000, BUDGET, THREAD, offsetof(lua_State, poll_remaining));
  addoffset(e, 1, 13, CACHE);
}

static void readpairargs (Emitter *e, Instruction second) {
  addoffset(e, 12, BASE, slot(GETARG_A(second)));
  memory(e, 0xe5800000, 12, 13, 0);
  addoffset(e, 12, BASE, slot(GETARG_B(second)));
  memory(e, 0xe5800000, 12, 13, 4);
}

static void readexit (Emitter *e) {
  memory(e, 0xe5800000, BUDGET, THREAD, offsetof(lua_State, poll_remaining));
  move(e, 0, EXIT_PC);
  emit(e, 0xe28dd000 | STACK_BYTES);
  emit(e, 0xe8bd8df0);  /* pop {r4-r8,r10,r11,pc} */
}

static void scratch (Emitter *e, unsigned dst, unsigned offset) {
  addoffset(e, dst, 13, offset + 8);
}

#include "ljit_arguments.h"

static void publisher (Emitter *e, uint64_t *values, unsigned mask, unsigned n) {
  _Static_assert(offsetof(LuaStackGate, arguments) % 8 == 0, "aligned observations");
  emit(e, 0xe92d0030);  /* push {r4,r5} */
  for (unsigned i = 0; i < n; ++i) {
    if (mask & (1u << i)) continue;
    addoffset(e, 12, 0, offsetof(LuaStackGate, arguments) + i * sizeof(uint64_t));
    if (values[i] == ARGUMENT_LIVE_TAG) {
      immediate(e, 2, 0);
      memory(e, 0xe5d00000, 3, 1, slot(i) + offsetof(TValue, tt_));
      addoffset(e, 3, 3, 1);
      emit(e, 0xe1a03003 | ((LUA_ARGUMENT_TAG_SHIFT - 32) << 7));  /* lsl r3,r3 */
    }
    else pair(e, 2, values[i]);
    emit(e, 0xf57ff05b);  /* dmb ish */
    emit(e, 0xe1bc4f9f);  /* ldrexd r4,r5,[ip] */
    emit(e, 0xe1ac4f92);  /* strexd r4,r2,r3,[ip] */
    compare(e, 4, 0);
    emit(e, 0x1afffffb);  /* bne retry */
  }
  emit(e, 0xe8bd0030);  /* pop {r4,r5} */
  if (mask) {
    immediate(e, 2, mask);
    immediate(e, 12, cast(uintptr_t, luaW_publishdynamicarguments));
    emit(e, 0xe12fff1c);  /* bx ip */
  }
  else emit(e, 0xe12fff1e);  /* bx lr */
}

#include "ljit_arm.h"
#endif
