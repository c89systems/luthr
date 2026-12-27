/* AAPCS64 emitter for bounded Lua callbacks and loops. See lua.h. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "laccess.h"
#include "lbuiltin.h"
#include "ldebug.h"
#include "lscheduler.h"
#include "ljit.h"
#include "ljitcall.h"
#include "ltask.h"

#if LUA_ARM_JIT
/* Preserve the thread, register base and closure across C helpers. The
** remaining budget and the side-exit instruction live in w22 and w23. */
enum { THREAD = 19, BASE = 20, CLOSURE = 21, BUDGET = 22, EXIT_PC = 23, FRAME = 24 };
#include "ljit_arm_emit.h"

static void immediate (Emitter *e, unsigned reg, uint64_t value) {
  unsigned half;
  emit(e, UINT32_C(0xd2800000) | (cast_uint(value & 0xffff) << 5) | reg);
  for (half = 1; half < 4; half++) {
    unsigned part = cast_uint((value >> (16 * half)) & 0xffff);
    if (part != 0)
      emit(e, UINT32_C(0xf2800000) | (half << 21) | (part << 5) | reg);
  }
}

static void move (Emitter *e, unsigned dst, unsigned src) {
  emit(e, UINT32_C(0xaa0003e0) | (src << 16) | dst);  /* mov xd,xs */
}

static void addoffset (Emitter *e, unsigned dst, unsigned base,
                       unsigned offset) {
  lua_assert(offset <= 4095);
  emit(e, UINT32_C(0x91000000) | (offset << 10) | (base << 5) | dst);
}

static void memory (Emitter *e, uint32_t op, unsigned reg, unsigned base,
                    unsigned offset, unsigned size) {
  lua_assert(offset % size == 0 && offset / size <= 4095);
  emit(e, op | ((offset / size) << 10) | (base << 5) | reg);
}

static unsigned slot (unsigned reg) {
  return reg * sizeof(StackValue);
}

static void loadvalue (Emitter *e, unsigned dst, unsigned source) {
  memory(e, 0xf9400000, dst, BASE, slot(source), 8);  /* ldr x */
}

static void storevalue (Emitter *e, unsigned dst, unsigned source) {
  memory(e, 0xf9000000, source, BASE, slot(dst), 8);  /* str x */
}

static void loadtag (Emitter *e, unsigned reg) {
  memory(e, 0x39400000, 9, BASE, slot(reg) + offsetof(TValue, tt_), 1);
}

static void storetag (Emitter *e, unsigned reg, unsigned source) {
  memory(e, 0x39000000, source, BASE, slot(reg) + offsetof(TValue, tt_), 1);
}

static void tag (Emitter *e, unsigned reg, unsigned value) {
  immediate(e, 9, value);
  storetag(e, reg, 9);
}

static void compare (Emitter *e, unsigned reg, unsigned value) {
  lua_assert(value <= 4095);
  emit(e, UINT32_C(0x7100001f) | (value << 10) | (reg << 5));  /* cmp w */
}

static void guardtag (Emitter *e, unsigned reg, unsigned value) {
  loadtag(e, reg);
  compare(e, 9, value);
  branch(e, NE, EXIT_LABEL);
}

static void chargesteps (Emitter *e, unsigned count) {
  emit(e, UINT32_C(0x51000000) | (count << 10) | (BUDGET << 5) | BUDGET);
}

static void charge (Emitter *e) {
  chargesteps(e, 1);
}

static void checkhooks (Emitter *e) {
  _Static_assert(sizeof(l_signalT) == 4, "hook mask loads a word");
  addoffset(e, 9, THREAD, offsetof(lua_State, hookmask));
  emit(e, UINT32_C(0x88dffc00) | (9 << 5) | 9);  /* ldar w9,[x9] */
  compare(e, 9, 0);
  branch(e, NE, EXIT_LABEL);
}

static void call (Emitter *e, uintptr_t target) {
  immediate(e, 16, target);
  emit(e, UINT32_C(0xd63f0200));  /* blr x16 */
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

static void loadacquire (Emitter *e, unsigned dst, unsigned address) {
  emit(e, UINT32_C(0xc8dffc00) | (address << 5) | dst);  /* ldar x */
}

static void comparex (Emitter *e, unsigned left, unsigned right) {
  emit(e, UINT32_C(0xeb00001f) | (right << 16) | (left << 5));  /* cmp x */
}

/* x9 is the current cell. A bounded call owns both private slot forms. */
static void privatecapture (Emitter *e, unsigned reg) {
  unsigned closed, copy;
  memory(e, 0xf9400000, 10, 9, offsetof(UpVal, owner), 8);
  comparex(e, 10, 31);
  closed = jump(e, EQ);
  memory(e, 0xf9400000, 10, 9, offsetof(UpVal, level), 8);
  memory(e, 0xf9400000, 11, THREAD, offsetof(lua_State, stack.p), 8);
  emit(e, UINT32_C(0x8b0b014a));  /* add x10,x10,x11 */
  copy = jump(e, ALWAYS);
  if (!linkbranch(e, closed, e->count)) return;
  addoffset(e, 10, 9, offsetof(UpVal, value));
  if (!linkbranch(e, copy, e->count)) return;
  memory(e, 0xf9400000, 11, 10, 0, 8);
  memory(e, 0x39400000, 13, 10, offsetof(TValue, tt_), 1);
  storevalue(e, reg, 11);
  storetag(e, reg, 13);
}

static void cellword (Emitter *e, unsigned dst, unsigned offset) {
  addoffset(e, 2, 9, offset);
  loadacquire(e, dst, 2);
}

/* Mirror luaF_tryloadshared. Keep the wide payload and tag in registers
** until both the integer mode and the sequence have been validated. */
static void sharedcapture (Emitter *e, unsigned reg) {
  unsigned packed, done;
  cellword(e, 11, offsetof(UpVal, integer));
  comparex(e, 11, 31);
  packed = jump(e, NE);
  cellword(e, 10, offsetof(UpVal, sequence));
  emit(e, 0xf240015f);  /* tst x10,#LUA_CELL_WRITING */
  branch(e, NE, EXIT_LABEL);
  cellword(e, 11, offsetof(UpVal, value.value_));
  addoffset(e, 2, 9, offsetof(UpVal, value.tt_));
  emit(e, 0x08dffc4d);  /* ldarb w13,[x2] */
  cellword(e, 12, offsetof(UpVal, integer));
  comparex(e, 12, 31);
  branch(e, NE, EXIT_LABEL);
  cellword(e, 12, offsetof(UpVal, sequence));
  comparex(e, 12, 10);
  branch(e, NE, EXIT_LABEL);
  done = jump(e, ALWAYS);
  if (!linkbranch(e, packed, e->count)) return;
  emit(e, 0xd241016b);  /* eor x11,x11,#LUA_MININTEGER */
  immediate(e, 13, LUA_VNUMINT);
  if (!linkbranch(e, done, e->count)) return;
  storevalue(e, reg, 11);
  storetag(e, reg, 13);
}

static void loadbinding (Emitter *e, unsigned reg, unsigned index, int recursive) {
  unsigned binding = offsetof(LClosure, upvals) + index * sizeof(UpVal *);
  unsigned shared, done;
  if (recursive)
    memory(e, 0xf9400000, 9, CLOSURE, offsetof(LuaRecursiveFrame, closure), 8);
  addoffset(e, 9, recursive ? 9 : CLOSURE, binding);
  loadacquire(e, 9, 9);
  cellword(e, 12, offsetof(UpVal, sharing));
  comparex(e, 12, THREAD);
  shared = jump(e, NE);
  privatecapture(e, reg);
  done = jump(e, ALWAYS);
  if (!linkbranch(e, shared, e->count)) return;
  if (recursive) sharedcapture(e, reg);
  else capture(e, cast(uintptr_t, readcapture), reg, index);
  (void)linkbranch(e, done, e->count);
}

static void captureload (Emitter *e, unsigned reg, unsigned index) {
  loadbinding(e, reg, index, 0);
}

static void selfcapture (Emitter *e, unsigned reg, unsigned index) {
  loadbinding(e, reg, index, 1);
}

static void addimmediate (Emitter *e, unsigned reg, int value) {
  uint32_t operation = value < 0 ? 0xd1000000 : 0x91000000;
  lua_assert(value >= -4095 && value <= 4095);
  emit(e, operation | (cast_uint(value < 0 ? -value : value) << 10) |
          (reg << 5) | reg);
}

/* A bounded claim keeps the private slot and the selected cell live.
** Re-read the live binding before any write, including a packed store. */
static void captureadd (Emitter *e, const Proto *p, unsigned pc) {
  const Instruction *code = p->code + pc;
  unsigned dst = GETARG_A(code[0]), index = GETARG_B(code[0]);
  unsigned binding = offsetof(LClosure, upvals) + index * sizeof(UpVal *);
  unsigned shared, add, private_store, result;
  unsigned misses[6], count = 0;
  if (captureaddwords(p, pc, 0) != 4) return;
  addoffset(e, 15, CLOSURE, binding);
  loadacquire(e, 9, 15);
  addoffset(e, 12, 9, offsetof(UpVal, sharing));
  loadacquire(e, 12, 12);
  comparex(e, 12, THREAD);
  shared = jump(e, NE);
  memory(e, 0xf9400000, 13, 9, offsetof(UpVal, owner), 8);
  comparex(e, 13, THREAD);
  misses[count++] = jump(e, NE);  /* a closed private cell needs its barrier */
  memory(e, 0xf9400000, 10, 9, offsetof(UpVal, level), 8);
  memory(e, 0xf9400000, 13, THREAD, offsetof(lua_State, stack.p), 8);
  emit(e, UINT32_C(0x8b0d014a));  /* add x10,x10,x13 */
  memory(e, 0x39400000, 13, 10, offsetof(TValue, tt_), 1);
  compare(e, 13, LUA_VNUMINT);
  misses[count++] = jump(e, NE);
  memory(e, 0xf9400000, 11, 10, 0, 8);
  add = jump(e, ALWAYS);
  if (!linkbranch(e, shared, e->count)) return;
  emit(e, UINT32_C(0xf100019f) | (LUA_OBJECT_SHARED << 10));  /* cmp x12,#1 */
  misses[count++] = jump(e, NE);
  addoffset(e, 10, 9, offsetof(UpVal, integer));
  loadacquire(e, 11, 10);
  comparex(e, 11, 31);
  misses[count++] = jump(e, EQ);
  if (!linkbranch(e, add, e->count)) return;
  addimmediate(e, 11, GETARG_sC(code[1]));
  loadacquire(e, 13, 15);
  comparex(e, 13, 9);
  misses[count++] = jump(e, NE);
  comparex(e, 12, THREAD);
  private_store = jump(e, EQ);
  comparex(e, 11, 31);
  misses[count++] = jump(e, EQ);  /* minimum integer uses the wide slot */
  emit(e, UINT32_C(0xc89ffd4b));  /* stlr x11,[x10] */
  emit(e, UINT32_C(0xd241016b));  /* eor x11,x11,#0x8000000000000000 */
  result = jump(e, ALWAYS);
  if (!linkbranch(e, private_store, e->count)) return;
  memory(e, 0xf9000000, 11, 10, 0, 8);
  if (!linkbranch(e, result, e->count)) return;
  storevalue(e, dst, 11);
  tag(e, dst, LUA_VNUMINT);
  emit(e, UINT32_C(0x51000c00) | (BUDGET << 5) | BUDGET);  /* sub w22,#3 */
  branch(e, ALWAYS, pc + 4);
  while (count != 0)
    if (!linkbranch(e, misses[--count], e->count)) return;
}

/* The read block keeps its four destinations in x1..x4. */
static void blockload (Emitter *e, unsigned source, unsigned reg) {
  if (reg) move(e, 10, reg);
  else loadvalue(e, 10, source);
}

static void blocksave (Emitter *e, unsigned reg) {
  move(e, reg, 10);
}

static void integerstep (Emitter *e, const Proto *p, Instruction ins,
                         OpCode op, int checked, const lu_byte *regs) {
  if (op == OP_ADDI) addimmediate(e, 10, GETARG_sC(ins));
  else if (op == OP_SHRI) {
    int shift = GETARG_sC(ins);
    if (shift <= -64 || shift >= 64) immediate(e, 10, 0);
    else {
      /* UBFM encodes both LSR and (for negative counts) LSL. */
      unsigned last = shift < 0 ? cast_uint(63 + shift) : 63;
      emit(e, 0xd340014a | ((cast_uint(shift) & 63) << 16) | (last << 10));
    }
  }
  else {
    unsigned c = GETARG_C(ins);
    if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK || op == OP_IDIVK || op == OP_MODK ||
        op == OP_BANDK || op == OP_BORK || op == OP_BXORK) {
      const TValue *constant = p->k + c;
      if (!ttisinteger(constant)) {
        branch(e, ALWAYS, EXIT_LABEL);
        return;
      }
      immediate(e, 11, l_castS2U(ivalue(constant)));
    }
    else {
      if (!checked) guardtag(e, c, LUA_VNUMINT);
      if (regs && regs[c]) move(e, 11, regs[c]);
      else loadvalue(e, 11, c);
    }
    if (op == OP_SUB || op == OP_SUBK)
      emit(e, UINT32_C(0xcb0b014a));  /* sub x10,x10,x11 */
    else if (op == OP_MUL || op == OP_MULK)
      emit(e, UINT32_C(0x9b0b7d4a));  /* mul x10,x10,x11 */
    else if (op == OP_BAND || op == OP_BANDK)
      emit(e, 0x8a0b014a);  /* and x10,x10,x11 */
    else if (op == OP_BOR || op == OP_BORK)
      emit(e, 0xaa0b014a);  /* orr x10,x10,x11 */
    else if (op == OP_BXOR || op == OP_BXORK)
      emit(e, 0xca0b014a);  /* eor x10,x10,x11 */
    else if (op == OP_IDIV || op == OP_IDIVK || op == OP_MODK) {
      comparex(e, 11, 31);
      branch(e, EQ, EXIT_LABEL);
      /* SDIV truncates toward zero. Subtract one for a negative,
      ** nonintegral quotient. MININTEGER / -1 already wraps in SDIV. */
      emit(e, 0x9acb0d4c);  /* sdiv x12,x10,x11 */
      emit(e, 0x9b0ba98d);  /* msub x13,x12,x11,x10 */
      emit(e, 0xca0b014e);  /* eor x14,x10,x11 */
      comparex(e, 13, 31);
      emit(e, 0x9a8e03ee);  /* csel x14,xzr,x14,eq */
      if (op == OP_MODK) {
        /* The verifier requires a positive constant divisor. */
        comparex(e, 13, 31);
        emit(e, 0x8b0b01aa);  /* add x10,x13,x11 */
        emit(e, 0x9a8d414a);  /* csel x10,x10,x13,mi */
      }
      else emit(e, 0x8b8efd8a);  /* add x10,x12,x14,asr #63 */
    }
    else
      emit(e, UINT32_C(0x8b0b014a));  /* add x10,x10,x11 */
  }
}

static void integerresult (Emitter *e, unsigned a) {
  storevalue(e, a, 10);
  tag(e, a, LUA_VNUMINT);
}

static void moveorload (Emitter *e, const Proto *p, Instruction ins, OpCode op) {
  unsigned a = GETARG_A(ins);
  if (op == OP_MOVE) {
    unsigned b = GETARG_B(ins);
    loadvalue(e, 10, b);
    loadtag(e, b);
    storevalue(e, a, 10);
    storetag(e, a, 9);
  }
  else {
    TValue value;
    if (op == OP_LOADI) { setivalue(&value, GETARG_sBx(ins)); }
    else if (op == OP_LOADF) { setfltvalue(&value, cast_num(GETARG_sBx(ins))); }
    else value = p->k[GETARG_Bx(ins)];
    if (!ttisnil(&value) && !ttisboolean(&value)) {
      immediate(e, 10, val_(&value).bits);
      storevalue(e, a, 10);
    }
    tag(e, a, rawtt(&value));
  }
}

/* Integers and equal object identities need no numeric conversion, string
** comparison or metamethod. Keep other equalities on the existing path. */
static void compareequal (Emitter *e, unsigned a, unsigned b) {
  unsigned different, integer, scalar, other, identity_done, integer_done;
  loadtag(e, a);
  move(e, 12, 9);
  loadtag(e, b);
  comparex(e, 9, 12);
  different = jump(e, NE);
  compare(e, 9, LUA_VNUMINT);
  integer = jump(e, EQ);
  compare(e, 9, BIT_ISCOLLECTABLE);
  scalar = jump(e, LO);
  loadvalue(e, 10, a);
  loadvalue(e, 11, b);
  comparex(e, 10, 11);
  other = jump(e, NE);
  immediate(e, 0, 1);
  identity_done = jump(e, ALWAYS);
  if (!linkbranch(e, integer, e->count)) return;
  loadvalue(e, 10, a);
  loadvalue(e, 11, b);
  comparex(e, 10, 11);
  emit(e, UINT32_C(0x1a9f17e0));  /* cset w0, eq */
  integer_done = jump(e, ALWAYS);
  if (!linkbranch(e, different, e->count) || !linkbranch(e, scalar, e->count) ||
      !linkbranch(e, other, e->count)) return;
  addoffset(e, 0, BASE, slot(a));
  addoffset(e, 1, BASE, slot(b));
  call(e, cast(uintptr_t, comparevalues));
  compare(e, 0, 0);
  branch(e, MI, EXIT_LABEL);
  if (!linkbranch(e, identity_done, e->count)) return;
  (void)linkbranch(e, integer_done, e->count);
}

static void callbackframe (Emitter *e) {
  emit(e, 0xd503245f);  /* bti c */
  emit(e, 0xa9bd53f3);  /* stp x19,x20,[sp,#-48]! */
  emit(e, 0xa9015bf5);  /* stp x21,x22,[sp,#16] */
  emit(e, 0xa9027bf7);  /* stp x23,x30,[sp,#32] */
  move(e, THREAD, 0);
  move(e, BASE, 1);
  move(e, CLOSURE, 2);
}

static void callbackexit (Emitter *e) {
  emit(e, 0xa9427bf7);  /* ldp x23,x30,[sp,#32] */
  emit(e, 0xa9415bf5);  /* ldp x21,x22,[sp,#16] */
  emit(e, 0xa8c353f3);  /* ldp x19,x20,[sp],#48 */
  emit(e, 0xd65f03c0);  /* ret */
}

static void framearg (Emitter *e) { move(e, 0, FRAME); }

static void reloadframe (Emitter *e) {
  memory(e, 0xf9400000, BASE, FRAME, offsetof(LuaLoopFrame, base), 8);
  memory(e, 0xf9400000, 9, FRAME, offsetof(LuaLoopFrame, call), 8);
  memory(e, 0xf9400000, 9, 9, offsetof(CallInfo, u.l.captures), 8);
  comparex(e, 9, 31);
  branch(e, NE, EXIT_LABEL);
}

static void budget (Emitter *e, int save) {
  memory(e, save ? 0xb9000000 : 0xb9400000, BUDGET, THREAD,
         offsetof(lua_State, poll_remaining), 4);
}

static void negate (Emitter *e, unsigned a, unsigned b) {
  loadvalue(e, 10, b);
  loadtag(e, b);
  compare(e, 9, LUA_VNUMINT);
  unsigned floating = jump(e, NE);
  emit(e, 0xcb0a03ea);  /* neg x10,x10 */
  unsigned done = jump(e, ALWAYS);
  if (!linkbranch(e, floating, e->count)) return;
  guardtag(e, b, LUA_VNUMFLT);
  emit(e, 0xd241014a);  /* eor x10,x10,#(1<<63) */
  if (!linkbranch(e, done, e->count)) return;
  storevalue(e, a, 10);
  storetag(e, a, 9);
}

static void floatoperand (Emitter *e, unsigned dst, unsigned source) {
  loadvalue(e, 10, source);
  loadtag(e, source);
  compare(e, 9, LUA_VNUMFLT);
  unsigned integer = jump(e, NE);
  emit(e, 0x9e670140 | dst);  /* fmov dN,x10 */
  unsigned done = jump(e, ALWAYS);
  if (!linkbranch(e, integer, e->count)) return;
  guardtag(e, source, LUA_VNUMINT);
  emit(e, 0x9e620140 | dst);  /* scvtf dN,x10 */
  (void)linkbranch(e, done, e->count);
}

static void floatconstant (Emitter *e, uint64_t bits) {
  immediate(e, 10, bits);
  emit(e, 0x9e670141);  /* fmov d1,x10 */
}

static void floatstep (Emitter *e, OpCode op) {
  emit(e, op == OP_SUB || op == OP_SUBK ? 0x1e613800 :  /* fsub d0,d0,d1 */
          op == OP_MUL || op == OP_MULK ? 0x1e610800 :  /* fmul d0,d0,d1 */
                                          0x1e612800); /* fadd d0,d0,d1 */
}

static void floatresult (Emitter *e, unsigned a) {
  memory(e, 0xfd000000, 0, BASE, slot(a), 8);
  tag(e, a, LUA_VNUMFLT);
}

static unsigned immediatecompare (Emitter *e, unsigned a, int b, OpCode op) {
  loadvalue(e, 10, a);
  immediate(e, 11, l_castS2U(b));
  comparex(e, 10, 11);
  return op == OP_EQI ? EQ : op == OP_LTI ? LT : op == OP_LEI ? LE :
         op == OP_GTI ? GT : GE;
}

enum { TAGREG = 9 };

static void loopedge (Emitter *e, unsigned control, unsigned words) {
  unsigned done;
  checkhooks(e);
  guardtag(e, control, LUA_VNUMINT);
  guardtag(e, control + 1, LUA_VNUMINT);
  guardtag(e, control + 2, LUA_VNUMINT);
  loadvalue(e, 10, control);
  charge(e);
  comparex(e, 10, 31);
  done = jump(e, EQ);
  addimmediate(e, 10, -1);
  storevalue(e, control, 10);
  loadvalue(e, 11, control + 2);
  loadvalue(e, 12, control + 1);
  emit(e, UINT32_C(0x8b0c016b));  /* add x11,x11,x12 */
  storevalue(e, control + 2, 11);
  branch(e, ALWAYS, 0);
  if (!linkbranch(e, done, e->count)) return;
  immediate(e, EXIT_PC, words);
}

static void loopframe (Emitter *e, unsigned bytes) {
  emit(e, 0xd503245f);  /* bti c */
  emit(e, 0xa9bc53f3);  /* stp x19,x20,[sp,#-64]! */
  emit(e, 0xa9015bf5);  /* stp x21,x22,[sp,#16] */
  emit(e, 0xa90263f7);  /* stp x23,x24,[sp,#32] */
  emit(e, 0xf9001bfe);  /* str x30,[sp,#48] */
  addimmediate(e, 31, -cast_int(bytes));
  move(e, FRAME, 0);
  memory(e, 0xf9400000, THREAD, FRAME, offsetof(LuaLoopFrame, thread), 8);
  memory(e, 0xf9400000, BASE, FRAME, offsetof(LuaLoopFrame, base), 8);
  memory(e, 0xf9400000, CLOSURE, FRAME, offsetof(LuaLoopFrame, closure), 8);
  memory(e, 0xb9400000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
}

static void returnloop (Emitter *e, unsigned bytes) {
  addimmediate(e, 31, cast_int(bytes));
  memory(e, 0xb9000000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  move(e, 0, EXIT_PC);
  emit(e, 0xf9401bfe);  /* ldr x30,[sp,#48] */
  emit(e, 0xa94263f7);  /* ldp x23,x24,[sp,#32] */
  emit(e, 0xa9415bf5);  /* ldp x21,x22,[sp,#16] */
  emit(e, 0xa8c453f3);  /* ldp x19,x20,[sp],#64 */
  emit(e, 0xd65f03c0);  /* ret */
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
  emit(e, 0x12001dac);  /* and w12,w13,#255 */
  compare(e, 12, LUA_VNUMINT);
  branch(e, NE, EXIT_LABEL);
  emit(e, 0xd24101ad);  /* eor x13,x13,#(1<<63) */
  emit(e, 0x9348fdad);  /* asr x13,x13,#8 */
  if (!linkbranch(e, plain, e->count)) e->failed = 1;
  storevalue(e, dst, 13);
  storetag(e, dst, 12);
  done = jump(e, ALWAYS);
  while (e->nbranches > guards) {
    unsigned at = e->branches[--e->nbranches].position;
    if (!linkbranch(e, at, e->count)) e->failed = 1;
  }
  return done;
}

/* x4 is the stack-local hint and remains the fifth helper argument.
** Acquire the closure binding before following the retained location. */
static unsigned scancapture (Emitter *e, unsigned hint, unsigned index,
                             unsigned dst) {
  unsigned guards = e->nbranches, record, validate, unsplit, integer;
  addoffset(e, 4, 31, hint);
  addoffset(e, 9, CLOSURE, offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  loadacquire(e, 9, 9);
  memory(e, 0xf9400000, 10, 4, offsetof(LuaCapturedField, cell), 8);
  comparex(e, 9, 10);
  branch(e, NE, EXIT_LABEL);
  cellword(e, 12, offsetof(UpVal, sequence));
  memory(e, 0xf9400000, 10, 4, offsetof(LuaCapturedField, binding), 8);
  comparex(e, 12, 10);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xf9400000, 9, 4, offsetof(LuaCapturedField, table), 8);
  memory(e, 0xf9400000, 11, 4, offsetof(LuaCapturedField, field.layout), 8);
  addoffset(e, 15, 9, offsetof(Table, sequence));
  memory(e, 0xf9400000, 10, 4, offsetof(LuaCapturedField, field.nodes), 8);
  emit(e, 0xf27f017f);  /* tst x11,#LUA_TABLE_SPLIT_VALUES */
  unsplit = jump(e, EQ);
  comparex(e, 10, 31);  /* x10 = compact cell or NULL */
  branch(e, EQ, EXIT_LABEL);
  loadacquire(e, 13, 10);
  emit(e, 0x120019ac);  /* and w12,w13,#127 */
  compare(e, 12, LUA_VNUMINT);
  branch(e, NE, EXIT_LABEL);
  emit(e, 0xd24d01ad);  /* eor x13,x13,#(1<<51) */
  emit(e, 0x9347cdad);  /* sbfx x13,x13,#7,#45 */
  integer = jump(e, ALWAYS);
  if (!linkbranch(e, unsplit, e->count)) e->failed = 1;
  emit(e, 0xf27f015f);  /* tst x10,#LUA_RECORD_TAG */
  record = jump(e, NE);
  loadacquire(e, 10, 15);
  comparex(e, 11, 10);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xf9400000, 13, 4, offsetof(LuaCapturedField, field.node), 8);
  addoffset(e, 12, 13, offsetof(Node, u.tt_));
  emit(e, 0x08dffd8c);  /* ldarb w12,[x12] */
  emit(e, 0x72000d9f);  /* tst w12,#15 */
  branch(e, EQ, EXIT_LABEL);
  loadacquire(e, 13, 13);
  validate = jump(e, ALWAYS);
  if (!linkbranch(e, record, e->count)) e->failed = 1;
  memory(e, 0x39400000, 12, 4, offsetof(LuaCapturedField, field.record.index), 1);
  emit(e, 0x8b0c0d2d);  /* add x13,x9,x12,lsl #3 */
  addoffset(e, 13, 13, sizeof(Table));
  loadacquire(e, 13, 13);
  memory(e, 0x39400000, 12, 4, offsetof(LuaCapturedField, field.record.kind), 1);
  if (!linkbranch(e, validate, e->count)) e->failed = 1;
  if (!linkbranch(e, integer, e->count)) e->failed = 1;
  loadacquire(e, 10, 15);
  comparex(e, 11, 10);
  branch(e, NE, EXIT_LABEL);
  return finishfield(e, dst, guards);
}

/* x9 is the shared record, x10 its stack hint and x11 the opening
** version. Acquire the payload before checking the closing version. */
static unsigned scanrecord (Emitter *e, unsigned hint, unsigned src, unsigned dst) {
  unsigned guards;
  guardtag(e, src, ctb(LUA_VTABLE));
  guards = e->nbranches;
  loadvalue(e, 9, src);
  addoffset(e, 10, 31, hint * sizeof(LuaRecordBorrow));
  addoffset(e, 12, 9, offsetof(Table, sharing));
  loadacquire(e, 12, 12);
  immediate(e, 13, LUA_OBJECT_SHARED);
  comparex(e, 12, 13);
  branch(e, NE, EXIT_LABEL);
  addoffset(e, 15, 9, offsetof(Table, sequence));
  loadacquire(e, 11, 15);
  emit(e, 0xf240057f);  /* tst x11,#3 */
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xf9400000, 12, 10, offsetof(LuaRecordBorrow, shape), 8);
  comparex(e, 12, 31);
  branch(e, EQ, EXIT_LABEL);
  addoffset(e, 13, 9, offsetof(Table, node));
  loadacquire(e, 13, 13);
  comparex(e, 12, 13);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xf9400000, 12, 10, offsetof(LuaRecordBorrow, image), 8);
  addoffset(e, 13, 9, offsetof(Table, arraydata));
  loadacquire(e, 13, 13);
  comparex(e, 12, 13);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xb9400000, 12, 10, offsetof(LuaRecordBorrow, index), 4);
  emit(e, 0x8b0c0d2d);  /* add x13,x9,x12,lsl #3 */
  addoffset(e, 13, 13, sizeof(Table));
  loadacquire(e, 13, 13);
  loadacquire(e, 12, 15);
  comparex(e, 11, 12);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0x39400000, 12, 10, offsetof(LuaRecordBorrow, kind), 1);
  return finishfield(e, dst, guards);
}

static void readframe (Emitter *e) {
  _Static_assert(sizeof(LuaScanCache) % 16 == 0, "aligned scan stack");
  loopframe(e, sizeof(LuaScanCache));
  addoffset(e, 1, 31, 0);  /* x1 = sp */
}

static void readhint (Emitter *e, unsigned offset) {
  addoffset(e, 4, 31, offset);
}

static void readpairargs (Emitter *e, Instruction second) {
  addoffset(e, 4, BASE, slot(GETARG_A(second)));
  addoffset(e, 5, BASE, slot(GETARG_B(second)));
}

static unsigned readcompare (Emitter *e, unsigned a, unsigned b, OpCode op) {
  loadvalue(e, 10, a);
  loadvalue(e, 11, b);
  comparex(e, 10, 11);
  return op == OP_EQ ? EQ : op == OP_LT ? LT : LE;
}

static void readexit (Emitter *e) {
  returnloop(e, sizeof(LuaScanCache));
}

static void scratch (Emitter *e, unsigned dst, unsigned offset) {
  addoffset(e, dst, 31, offset);
}

#include "ljit_arguments.h"

static void publisher (Emitter *e, uint64_t *values, unsigned mask, unsigned n) {
  emit(e, 0xd503245f);  /* bti c */
  for (unsigned i = 0; i < n; ++i) {
    if (mask & (1u << i)) continue;
    addoffset(e, 9, 0, offsetof(LuaStackGate, arguments) + i * sizeof(uint64_t));
    if (values[i] == ARGUMENT_LIVE_TAG) {
      unsigned shift = LUA_ARGUMENT_TAG_SHIFT;
      memory(e, 0x39400000, 10, 1, slot(i) + offsetof(TValue, tt_), 1);
      addoffset(e, 10, 10, 1);
      emit(e, 0xd340014a | ((64 - shift) << 16) | ((63 - shift) << 10));  /* lsl x10,x10 */
    }
    else immediate(e, 10, values[i]);
    emit(e, 0xc89ffd2a);  /* stlr x10,[x9] */
  }
  if (mask) {
    immediate(e, 2, mask);
    immediate(e, 16, cast(uintptr_t, luaW_publishdynamicarguments));
    emit(e, 0xd61f0200);  /* br x16 */
  }
  else emit(e, 0xd65f03c0);
}

#include "ljit_arm.h"
#endif
