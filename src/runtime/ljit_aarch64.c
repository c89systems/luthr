/* AAPCS64 emitter for bounded Lua callbacks and loops. See lua.h. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "lbuiltin.h"
#include "ljit.h"
#include "ljitcall.h"
#include "ltask.h"

/* Preserve the thread, register base and closure across C helpers. The
** remaining budget and the side-exit instruction live in w22 and w23. */
enum { THREAD = 19, BASE = 20, CLOSURE = 21, BUDGET = 22, EXIT_PC = 23, FRAME = 24 };
enum { EQ = 0, NE = 1, LO = 3, MI = 4, HI = 8, LS = 9, ALWAYS = 14 };
enum { EXIT_LABEL = LUA_LOOP_MAX_WORDS };

typedef struct Branch {
  unsigned position;
  unsigned label;
} Branch;

typedef struct Emitter {
  unsigned char *code;
  unsigned capacity, count, nbranches;
  unsigned labels[LUA_LOOP_MAX_WORDS + 1];
  Branch branches[4 * LUA_LOOP_MAX_WORDS];
  int failed;
} Emitter;

static void emit (Emitter *e, uint32_t instruction) {
  if (e->count == e->capacity) {
    e->failed = 1;
    return;
  }
  memcpy(e->code + e->count * sizeof(instruction), &instruction,
         sizeof(instruction));
  e->count++;
}

static unsigned jump (Emitter *e, unsigned condition) {
  unsigned position = e->count;
  emit(e, UINT32_C(0x54000000) | condition);  /* b.cond imm19 */
  return position;
}

static void branch (Emitter *e, unsigned condition, unsigned label) {
  if (e->nbranches == sizeof(e->branches) / sizeof(e->branches[0])) {
    e->failed = 1;
    return;
  }
  e->branches[e->nbranches++] = (Branch){jump(e, condition), label};
}

static int linkbranch (const Emitter *e, unsigned position, unsigned label) {
  unsigned char *in;
  uint32_t instruction;
  int displacement = cast_int(label) - cast_int(position);
  if (e->failed || displacement < -(1 << 18) || displacement >= (1 << 18))
    return 0;
  in = e->code + position * sizeof(uint32_t);
  memcpy(&instruction, in, sizeof(instruction));
  instruction |= (cast_uint(displacement) & 0x7ffff) << 5;
  memcpy(in, &instruction, sizeof(instruction));
  return 1;
}

static int finishbranches (const Emitter *e) {
  unsigned i;
  if (e->failed) return 0;
  for (i = 0; i < e->nbranches; i++) {
    const Branch *branch = &e->branches[i];
    if (branch->label > EXIT_LABEL || e->labels[branch->label] == 0 ||
        !linkbranch(e, branch->position, e->labels[branch->label])) return 0;
  }
  return 1;
}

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

static void charge (Emitter *e) {
  emit(e, UINT32_C(0x51000400) | (BUDGET << 5) | BUDGET);  /* sub w22,#1 */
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

/* A bounded call owns private stack slots and closed private cells. Shared
** captures still use the common versioned reader. */
static void captureload (Emitter *e, unsigned reg, unsigned index) {
  unsigned binding = offsetof(LClosure, upvals) + index * sizeof(UpVal *);
  unsigned shared, closed, copy, done;
  addoffset(e, 9, CLOSURE, binding);
  loadacquire(e, 9, 9);
  addoffset(e, 12, 9, offsetof(UpVal, sharing));
  loadacquire(e, 12, 12);
  comparex(e, 12, THREAD);
  shared = jump(e, NE);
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
  done = jump(e, ALWAYS);
  if (!linkbranch(e, shared, e->count)) return;
  capture(e, cast(uintptr_t, readcapture), reg, index);
  (void)linkbranch(e, done, e->count);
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

static int stringlength (lua_State *L, TValue *dst, const TValue *value) {
  if (!ttisstring(value)) return 0;
  setivalue(dst, cast(lua_Integer, tsslen(tsvalue(value))));
  UNUSED(L);
  return 1;
}

static void integerarithmetic (Emitter *e, const Proto *p, Instruction ins, OpCode op) {
  unsigned a = GETARG_A(ins), b = GETARG_B(ins);
  guardtag(e, b, LUA_VNUMINT);
  loadvalue(e, 10, b);
  if (op == OP_ADDI) addimmediate(e, 10, GETARG_sC(ins));
  else {
    unsigned c = GETARG_C(ins);
    if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK) {
      const TValue *constant = p->k + c;
      if (!ttisinteger(constant)) {
        branch(e, ALWAYS, EXIT_LABEL);
        return;
      }
      immediate(e, 11, l_castS2U(ivalue(constant)));
    }
    else {
      guardtag(e, c, LUA_VNUMINT);
      loadvalue(e, 11, c);
    }
    if (op == OP_SUB || op == OP_SUBK)
      emit(e, UINT32_C(0xcb0b014a));  /* sub x10,x10,x11 */
    else if (op == OP_MUL || op == OP_MULK)
      emit(e, UINT32_C(0x9b0b7d4a));  /* mul x10,x10,x11 */
    else
      emit(e, UINT32_C(0x8b0b014a));  /* add x10,x10,x11 */
  }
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

static void comparebranch (Emitter *e, const Proto *p, Instruction ins,
                            OpCode op, unsigned pc) {
  unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
  unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
  unsigned condition;
  checkhooks(e);
  if (op == OP_EQ) {
    compareequal(e, a, b);
    compare(e, 0, GETARG_k(ins));
    condition = EQ;
  }
  else {
    _Static_assert(LUA_VNIL == 0 && LUA_VFALSE == 1, "falsy Lua tags");
    loadtag(e, a);
    compare(e, 9, op == OP_TEST ? LUA_VFALSE : LUA_VNIL);
    if (op == OP_TEST) condition = GETARG_k(ins) ? HI : LS;
    else condition = GETARG_k(ins) ? EQ : NE;
  }
  /* SUB without flag updates preserves the result of the comparison. */
  charge(e);
  branch(e, condition, target);
}

__attribute__((cold)) int luaJ_emitcall (const Proto *p, unsigned char *code,
                                         size_t capacity) {
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  unsigned pc;
  _Static_assert(offsetof(TValue, value_) == 0, "payload at slot start");
  _Static_assert(sizeof(Value) == 8 && sizeof(lua_Integer) == 8,
                 "AArch64 callback integer and payload width");
  _Static_assert(offsetof(lua_State, hookmask) <= 4095, "hook mask offset");
  if (p->sizecode > LUA_NATIVE_CALL_WORDS) return 0;
  emit(&e, 0xd503245f);  /* bti c, a hint on cores without BTI */
  emit(&e, 0xa9bd53f3);  /* stp x19,x20,[sp,#-48]! */
  emit(&e, 0xa9015bf5);  /* stp x21,x22,[sp,#16] */
  emit(&e, 0xa9027bf7);  /* stp x23,x30,[sp,#32] */
  move(&e, THREAD, 0);
  move(&e, BASE, 1);
  move(&e, CLOSURE, 2);
  memory(&e, 0xb9400000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  for (pc = 0; pc < cast_uint(p->sizecode); pc++) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    e.labels[pc] = e.count;
    immediate(&e, EXIT_PC, pc);
    switch (op) {
      case OP_RETURN0: case OP_RETURN1:
        branch(&e, ALWAYS, EXIT_LABEL);
        continue;
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
        moveorload(&e, p, ins, op);
        break;
      case OP_LOADNIL:
        for (; b != 0; b--) storetag(&e, a + b, 31);  /* wzr */
        storetag(&e, a, 31);
        break;
      case OP_LOADFALSE: case OP_LOADTRUE:
        tag(&e, a, op == OP_LOADFALSE ? LUA_VFALSE : LUA_VTRUE);
        break;
      case OP_LFALSESKIP:
        checkhooks(&e);
        tag(&e, a, LUA_VFALSE);
        charge(&e);
        branch(&e, ALWAYS, pc + 2);
        continue;
      case OP_GETUPVAL:
        captureadd(&e, p, pc);
        captureload(&e, a, b);
        break;
      case OP_SETUPVAL:
        capture(&e, cast(uintptr_t, writecapture), a, b);
        break;
      case OP_GETTABUP:
        capture(&e, cast(uintptr_t, readcapturedfield), a, ins);
        break;
      case OP_CALL:
        checkhooks(&e);
        guardtag(&e, a, LUA_VBCF);
        loadvalue(&e, 9, a);
        /* Compare all bits of the builtin selector. */
        emit(&e, UINT32_C(0xf100001f) | (LUA_LEAF_ASSERT << 10) | (9 << 5));
        branch(&e, NE, EXIT_LABEL);
        loadtag(&e, a + 1);
        compare(&e, 9, LUA_VFALSE);
        branch(&e, LS, EXIT_LABEL);
        break;
      case OP_LEN:
        move(&e, 0, THREAD);
        addoffset(&e, 1, BASE, slot(a));
        addoffset(&e, 2, BASE, slot(b));
        call(&e, cast(uintptr_t, stringlength));
        compare(&e, 0, 0);
        branch(&e, EQ, EXIT_LABEL);
        break;
      case OP_ADD: case OP_ADDI:
        integerarithmetic(&e, p, ins, op);
        pc++;  /* leave a failing guard at the original arithmetic */
        break;
      case OP_JMP:
        checkhooks(&e);
        charge(&e);
        branch(&e, ALWAYS, cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins)));
        continue;
      case OP_EQ: case OP_EQK: case OP_TEST:
        if (op == OP_EQK && !ttisnil(&p->k[b])) return 0;
        comparebranch(&e, p, ins, op, pc);
        pc++;
        continue;
      default:
        return 0;
    }
    charge(&e);
  }
  e.labels[EXIT_LABEL] = e.count;
  memory(&e, 0xb9000000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  move(&e, 0, EXIT_PC);
  emit(&e, 0xa9427bf7);  /* ldp x23,x30,[sp,#32] */
  emit(&e, 0xa9415bf5);  /* ldp x21,x22,[sp,#16] */
  emit(&e, 0xa8c353f3);  /* ldp x19,x20,[sp],#48 */
  emit(&e, 0xd65f03c0);  /* ret */
  return finishbranches(&e);
}

#if LUA_AARCH64_NATIVE_LOOPS
static int nativecallready (const LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  return frame->call->u.l.captures == 0 && L->policy == NULL &&
         !luaTK_hasstops(L) && !luaC_tracing(L);
}

/* The common helper publishes the C frame before anything can park. Its
** return can move the Lua stack, change the budget or enter a new frame. */
static void loopcall (Emitter *e, Instruction ins, unsigned offset, unsigned words) {
  int noresults = GETARG_B(ins) != 0 && GETARG_C(ins) == 1;
  checkhooks(e);
  memory(e, 0xb9000000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  move(e, 0, FRAME);
  addoffset(e, 1, BASE, slot(GETARG_A(ins)));
  immediate(e, 2, offset);
  immediate(e, 3, 0);
  call(e, cast(uintptr_t, noresults ? luaD_tryloopcall : luaD_tryloopresults));
  memory(e, 0xb9400000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  compare(e, 0, 0);
  branch(e, EQ, EXIT_LABEL);
  immediate(e, EXIT_PC, offset + 1);
  branch(e, MI, EXIT_LABEL);
  compare(e, BUDGET, words - offset - 1);
  branch(e, LS, EXIT_LABEL);
  checkhooks(e);
  memory(e, 0xf9400000, 9, FRAME, offsetof(LuaLoopFrame, call), 8);
  memory(e, 0xf9400000, 9, 9, offsetof(CallInfo, u.l.captures), 8);
  comparex(e, 9, 31);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xf9400000, BASE, FRAME, offsetof(LuaLoopFrame, base), 8);
}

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

__attribute__((cold)) int luaJ_emit (const Proto *p, const LuaLoopSite *site,
                                     unsigned char *code, size_t capacity) {
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  const Instruction *body = p->code + site->pc;
  unsigned pc;
  _Static_assert(sizeof(((CallInfo *)0)->u.l.captures) == 8,
                 "captured register mask loads a doubleword");
  if (!(site->flags & LUA_LOOP_NATIVE_CALLS) || site->words > LUA_LOOP_MAX_WORDS)
    return 0;
  emit(&e, 0xd503245f);  /* bti c */
  emit(&e, 0xa9bc53f3);  /* stp x19,x20,[sp,#-64]! */
  emit(&e, 0xa9015bf5);  /* stp x21,x22,[sp,#16] */
  emit(&e, 0xa90263f7);  /* stp x23,x24,[sp,#32] */
  emit(&e, 0xf9001bfe);  /* str x30,[sp,#48] */
  move(&e, FRAME, 0);
  memory(&e, 0xf9400000, THREAD, FRAME, offsetof(LuaLoopFrame, thread), 8);
  memory(&e, 0xf9400000, BASE, FRAME, offsetof(LuaLoopFrame, base), 8);
  memory(&e, 0xf9400000, CLOSURE, FRAME, offsetof(LuaLoopFrame, closure), 8);
  memory(&e, 0xb9400000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  immediate(&e, EXIT_PC, 0);
  call(&e, cast(uintptr_t, nativecallready));
  compare(&e, 0, 0);
  branch(&e, EQ, EXIT_LABEL);
  for (pc = 0; pc < site->words; pc++) {
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    e.labels[pc] = e.count;
    immediate(&e, EXIT_PC, pc);
    if (pc == 0) {
      compare(&e, BUDGET, site->words);
      branch(&e, LS, EXIT_LABEL);
    }
    switch (op) {
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
        moveorload(&e, p, ins, op);
        break;
      case OP_LOADFALSE: case OP_LOADTRUE:
        tag(&e, a, op == OP_LOADFALSE ? LUA_VFALSE : LUA_VTRUE);
        break;
      case OP_GETUPVAL:
        captureload(&e, a, GETARG_B(ins));
        break;
      case OP_GETTABUP:
        capture(&e, cast(uintptr_t, readcapturedfield), a, ins);
        break;
      case OP_GETFIELD: case OP_SELF:
        move(&e, 0, THREAD);
        addoffset(&e, 1, BASE, slot(a));
        addoffset(&e, 2, BASE, slot(GETARG_B(ins)));
        immediate(&e, 3, cast(uintptr_t, p->k + GETARG_C(ins)));
        call(&e, op == OP_SELF ? cast(uintptr_t, luaJ_readloopmethod)
                               : cast(uintptr_t, getfield));
        compare(&e, 0, 0);
        branch(&e, EQ, EXIT_LABEL);
        break;
      case OP_CLOSURE:
        move(&e, 0, THREAD);
        immediate(&e, 1, cast(uintptr_t, p->p[GETARG_Bx(ins)]));
        addoffset(&e, 2, BASE, slot(a));
        call(&e, cast(uintptr_t, luaV_loopclosure));
        compare(&e, 0, 0);
        branch(&e, EQ, EXIT_LABEL);
        break;
      case OP_CALL:
        loopcall(&e, ins, pc, site->words);
        continue;
      case OP_ADD: case OP_ADDI: case OP_SUB: case OP_MUL:
      case OP_ADDK: case OP_SUBK: case OP_MULK:
        integerarithmetic(&e, p, ins, op);
        pc++;
        break;
      case OP_FORLOOP:
        loopedge(&e, a, site->words);
        continue;
      default: return 0;
    }
    charge(&e);
  }
  e.labels[EXIT_LABEL] = e.count;
  memory(&e, 0xb9000000, BUDGET, THREAD, offsetof(lua_State, poll_remaining), 4);
  move(&e, 0, EXIT_PC);
  emit(&e, 0xf9401bfe);  /* ldr x30,[sp,#48] */
  emit(&e, 0xa94263f7);  /* ldp x23,x24,[sp,#32] */
  emit(&e, 0xa9415bf5);  /* ldp x21,x22,[sp,#16] */
  emit(&e, 0xa8c453f3);  /* ldp x19,x20,[sp],#64 */
  emit(&e, 0xd65f03c0);  /* ret */
  return finishbranches(&e);
}
#endif
