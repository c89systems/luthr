/* ARMv7 A32 read-loop emitter. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "ljit.h"
#if LUA_ARM_READ_JIT
#include "ljitcall.h"
#include "ltask.h"

#include "ljit_arm_emit.h"

/* AAPCS32: preserve r4-r8, r10-r11 and LR. Leave platform register r9
** untouched. Value operands use the low/high pairs r0:r1 and r2:r3.
** The first eight bytes at sp include the outgoing fifth argument. */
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

static void charge (Emitter *e) {
  emit(e, 0xe2477001);  /* sub r7,r7,#1 */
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

static void addpair (Emitter *e) {
  emit(e, 0xe0900002);  /* adds r0,r0,r2 */
  emit(e, 0xe0a11003);  /* adc r1,r1,r3 */
}

static void integerarithmetic (Emitter *e, const Proto *p, Instruction ins, OpCode op) {
  unsigned a = GETARG_A(ins), b = GETARG_B(ins);
  guardtag(e, b, LUA_VNUMINT);
  loadvalue(e, 0, b);
  if (op == OP_ADDI) pair(e, 2, l_castS2U(GETARG_sC(ins)));
  else {
    unsigned c = GETARG_C(ins);
    if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK || op == OP_IDIVK ||
        op == OP_BANDK || op == OP_BORK || op == OP_BXORK) {
      const TValue *value = &p->k[c];
      if (!ttisinteger(value)) { branch(e, ALWAYS, EXIT_LABEL); return; }
      pair(e, 2, l_castS2U(ivalue(value)));
    }
    else {
      guardtag(e, c, LUA_VNUMINT);
      loadvalue(e, 2, c);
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
    case OP_IDIV: case OP_IDIVK:
      emit(e, 0xe192c003);  /* orrs r12,r2,r3 */
      branch(e, EQ, EXIT_LABEL);
      call(e, cast(uintptr_t, quotient));
      break;
    default: {
      unsigned bits = (op == OP_BAND || op == OP_BANDK) ? 0xe0000000 :
                      (op == OP_BOR || op == OP_BORK) ? 0xe1800000 : 0xe0200000;
      emit(e, bits | 0x00002);
      emit(e, bits | 0x11003);
    }
  }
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

static int nativecallready (const LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  return frame->call->u.l.captures == 0 && L->policy == NULL &&
         !luaTK_hasstops(L) && !luaC_tracing(L);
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

static void readhint (Emitter *e, unsigned offset) {
  addoffset(e, 12, 13, CACHE + offset);
  memory(e, 0xe5800000, 12, 13, 0);
}

static void readexit (Emitter *e) {
  memory(e, 0xe5800000, BUDGET, THREAD, offsetof(lua_State, poll_remaining));
  move(e, 0, EXIT_PC);
  emit(e, 0xe28dd000 | STACK_BYTES);
  emit(e, 0xe8bd8df0);  /* pop {r4-r8,r10,r11,pc} */
}

#include "ljit_arm_read.h"
#endif
