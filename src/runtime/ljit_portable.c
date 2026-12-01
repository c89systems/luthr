/* Bounded callback execution using ordinary executable text. See lua.h. */
#define LUA_CORE
#include "lprefix.h"

#include "lbuiltin.h"
#include "ldebug.h"
#include "ljit.h"
#include "ljitcall.h"
#include "ltask.h"

#if LUA_PORTABLE_INTEGER_LOOPS
enum { INTEGER_LOOP_REGISTERS = 32, INTEGER_LOOP_OPS = 8,
       INTEGER_LOOP_BATCH = 128 };

typedef struct IntegerLoopOp {
  OpCode code;
  unsigned dst, left, right;
  lua_Unsigned constant;
} IntegerLoopOp;

typedef struct IntegerLoop {
  uint32_t live, writes;
  unsigned count;
  IntegerLoopOp ops[INTEGER_LOOP_OPS];
} IntegerLoop;

/* The loop verifier already checked the control flow and operands. Every
** write here produces an integer once all live inputs have that tag. */
static int integerloopplan (const Proto *p, const Instruction *body,
                            unsigned words, IntegerLoop *plan) {
  const Instruction *end = body + words - 1;
  unsigned index = GETARG_A(*end) + 2;
  if (p->maxstacksize > INTEGER_LOOP_REGISTERS) return 0;
  plan->count = plan->live = plan->writes = 0;
  while (body < end && plan->count < INTEGER_LOOP_OPS) {
    Instruction ins = *body++;
    OpCode code = GET_OPCODE(ins);
    unsigned dst = GETARG_A(ins), left = getarg(ins, POS_B, SIZE_B);
    unsigned right = INTEGER_LOOP_REGISTERS;
    uint32_t uses = 0;
    lua_Unsigned constant = 0;
    switch (code) {
      case OP_LOADI:
        constant = l_castS2U(GETARG_sBx(ins));
        break;
      case OP_LOADK:
        if (!ttisinteger(p->k + GETARG_Bx(ins))) return 0;
        constant = l_castS2U(ivalue(p->k + GETARG_Bx(ins)));
        code = OP_LOADI;
        break;
      case OP_MOVE:
        uses = UINT32_C(1) << left;
        break;
      case OP_ADDI:
        constant = l_castS2U(GETARG_sC(ins));
        uses = UINT32_C(1) << left;
        code = OP_ADD;
        body++;  /* skip the metamethod instruction */
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK: {
        const TValue *value = p->k + GETARG_C(ins);
        if (!ttisinteger(value)) return 0;
        constant = l_castS2U(ivalue(value));
        uses = UINT32_C(1) << left;
        code = code == OP_ADDK ? OP_ADD : code == OP_SUBK ? OP_SUB : OP_MUL;
        body++;
        break;
      }
      case OP_ADD: case OP_SUB: case OP_MUL:
        right = GETARG_C(ins);
        uses = (UINT32_C(1) << left) | (UINT32_C(1) << right);
        body++;
        break;
      default: return 0;
    }
    /* The language cannot reference the hidden remaining count or step. */
    if (uses & (UINT32_C(3) << (index - 2))) return 0;
    plan->live |= uses & ~plan->writes;
    plan->writes |= UINT32_C(1) << dst;
    plan->ops[plan->count++] = (IntegerLoopOp){code, dst, left, right, constant};
  }
  plan->live &= ~(UINT32_C(1) << index);
  return body == end && plan->count != 0;
}

int luaJ_integerloopvalid (const Proto *p, const Instruction *body,
                           unsigned words) {
  IntegerLoop plan;
  return integerloopplan(p, body, words, &plan);
}

unsigned luaJ_integerloop (LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  const Proto *p = frame->closure->p;
  const LuaLoopSite *site = luaJ_loopat(p, cast_int(frame->entry - p->code));
  unsigned control = GETARG_A(frame->entry[site->words - 1]);
  StkId base = frame->base, loop = base + control;
  lua_Unsigned remaining, step, index, registers[INTEGER_LOOP_REGISTERS];
  unsigned count, i, j;
  uint32_t slots;
  IntegerLoop plan;
  if (frame->call->u.l.captures != 0 || L->policy != NULL ||
      luaTK_hasstops(L) || !ttisinteger(s2v(loop)) ||
      !ttisinteger(s2v(loop + 2)) ||
      !integerloopplan(p, frame->entry, site->words, &plan)) return 0;
  remaining = l_castS2U(ivalue(s2v(loop)));
  step = l_castS2U(ivalue(s2v(loop + 1)));
  index = l_castS2U(ivalue(s2v(loop + 2)));
  count = (L->poll_remaining - 1) / (plan.count + 1);
  if (count > INTEGER_LOOP_BATCH) count = INTEGER_LOOP_BATCH;
  if (remaining < count) count = cast_uint(remaining) + 1;
  if (count < 4) return 0;
  for (slots = plan.live; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    const TValue *value = s2v(base + reg);
    if (!ttisinteger(value)) return 0;
    registers[reg] = l_castS2U(ivalue(value));
  }
  /* The unboxed registers are stack-local. Commit every written slot before
  ** the next poll can inspect roots, run a hook, or move the stack. */
  for (i = 0; i < count; i++, index += step) {
    registers[control + 2] = index;
    for (j = 0; j < plan.count; j++) {
      const IntegerLoopOp *op = &plan.ops[j];
      lua_Unsigned right = op->right == INTEGER_LOOP_REGISTERS
                         ? op->constant : registers[op->right];
      lua_Unsigned value;
      switch (op->code) {
        case OP_LOADI: value = op->constant; break;
        case OP_MOVE: value = registers[op->left]; break;
        case OP_ADD: value = registers[op->left] + right; break;
        case OP_SUB: value = registers[op->left] - right; break;
        default: value = registers[op->left] * right; break;
      }
      registers[op->dst] = value;
    }
  }
  for (slots = plan.writes; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    setivalue(s2v(base + reg), l_castU2S(registers[reg]));
  }
  L->poll_remaining -= count * (plan.count + 1);
  if (remaining < count) {
    chgivalue(s2v(loop), 0);
    chgivalue(s2v(loop + 2), l_castU2S(index - step));
    return site->words;
  }
  chgivalue(s2v(loop), l_castU2S(remaining - count));
  chgivalue(s2v(loop + 2), l_castU2S(index));
  return 0;
}
#endif

uint32_t luaJ_portableincrements (const Proto *p) {
  uint32_t increments = 0;
  unsigned pc;
  for (pc = 0; pc < cast_uint(p->sizecode); pc++) {
    if (GET_OPCODE(p->code[pc]) == OP_GETUPVAL && captureaddwords(p, pc))
      increments |= UINT32_C(1) << pc;
  }
  return increments;
}

/* Check the operands and the live binding before changing the capture or
** its intermediate registers. A failed check restarts at GETUPVAL. */
l_sinline unsigned addcapture (lua_State *L, StkId base, LClosure *closure,
                                 const Instruction *pc) {
  int index = GETARG_B(pc[0]);
  UpVal *cell = luaF_capturecell(closure, index);
  uintptr_t sharing = __atomic_load_n(&cell->sharing, __ATOMIC_ACQUIRE);
  TValue *slot = NULL, *lengthslot = NULL;
  lua_Integer value, operand;
  if (sharing == cast(uintptr_t, L)) {
    if (!upisopen(cell)) return 0;
    slot = luaF_privateslot(L, cell);
    if (!ttisinteger(slot)) return 0;
    value = ivalue(slot);
  }
  else {
    lua_Unsigned packed;
    if (sharing != LUA_OBJECT_SHARED) return 0;
    packed = __atomic_load_n(&cell->integer, __ATOMIC_ACQUIRE);
    if (packed == 0) return 0;
    value = luaF_unpackinteger(packed);
  }
  if (GET_OPCODE(pc[1]) == OP_LEN) {
    const TValue *input = s2v(base + GETARG_B(pc[1]));
    if (!ttisstring(input)) return 0;
    operand = cast(lua_Integer, tsslen(tsvalue(input)));
    lengthslot = s2v(base + GETARG_A(pc[1]));
  }
  else operand = GETARG_sC(pc[1]);
  value = intop(+, value, operand);
  if (luaF_capturecell(closure, index) != cell) return 0;
  if (slot != NULL) { setivalue(slot, value); }
  else {
    if (value == LUA_MININTEGER) return 0;
    __atomic_store_n(&cell->integer, l_castS2U(value) ^ l_castS2U(LUA_MININTEGER),
                     __ATOMIC_RELEASE);
  }
  setivalue(s2v(base + GETARG_A(pc[0])), value);
  if (lengthslot != NULL) { setivalue(lengthslot, operand); return 5; }
  return 4;
}

/* The preceding lowering validates register bounds and forward targets.
** Return the first unexecuted instruction, including the final return.
** Guards precede each write so the VM can resume after earlier effects. */
unsigned luaJ_portablecall (lua_State *L, StkId base, LClosure *closure) {
  static const void *const handlers[NUM_OPCODES] = {
    [OP_MOVE] = &&move, [OP_LOADI] = &&loadi, [OP_LOADF] = &&loadf,
    [OP_LOADK] = &&loadk, [OP_LOADNIL] = &&loadnil,
    [OP_LOADTRUE] = &&loadtrue, [OP_LOADFALSE] = &&loadfalse,
    [OP_LFALSESKIP] = &&lfalseskip, [OP_GETUPVAL] = &&getupval,
    [OP_SETUPVAL] = &&setupval, [OP_GETTABUP] = &&gettabup, [OP_GETFIELD] = &&getfield,
    [OP_CALL] = &&call, [OP_LEN] = &&len, [OP_ADD] = &&add,
    [OP_ADDI] = &&addi, [OP_ADDK] = &&addk, [OP_SUBK] = &&subk, [OP_MULK] = &&mulk,
    [OP_EQ] = &&equal, [OP_EQK] = &&equalconstant,
    [OP_TEST] = &&test, [OP_JMP] = &&jump,
    [OP_RETURN0] = &&exit, [OP_RETURN1] = &&exit
  };
  const Proto *p = closure->p;
  const LuaLoopSite *site = p->nativecall != NULL ? p->nativecall : p->loops;
  const uint32_t increments = site->captureadds;
  const Instruction *pc = p->code;
  unsigned budget = L->poll_remaining;
  Instruction ins;
  TValue *ra;
  int condition;

#define DISPATCH()  { ins = *pc; goto *handlers[GET_OPCODE(ins)]; }
#define ADVANCE(words)  { pc += (words); --budget; DISPATCH(); }
#define RA  s2v(base + GETARG_A(ins))
#define RB  s2v(base + GETARG_B(ins))
  DISPATCH();
 move:
  setobj(L, RA, RB);
  ADVANCE(1);
 loadi:
  setivalue(RA, GETARG_sBx(ins));
  ADVANCE(1);
 loadf:
  setfltvalue(RA, cast_num(GETARG_sBx(ins)));
  ADVANCE(1);
 loadk:
  setobj(L, RA, &p->k[GETARG_Bx(ins)]);
  ADVANCE(1);
 loadnil: {
  StkId first = base + GETARG_A(ins);
  unsigned n = GETARG_B(ins);
  do { setnilvalue(s2v(first + n)); } while (n-- != 0);
  ADVANCE(1);
 }
 loadtrue:
  setbtvalue(RA);
  ADVANCE(1);
 lfalseskip:
  if (gethookmask(L)) goto exit;
  setbfvalue(RA);
  ADVANCE(2);
 loadfalse:
  setbfvalue(RA);
  ADVANCE(1);
 getupval: {
  unsigned index = cast_uint(pc - p->code);
  if (increments & (UINT32_C(1) << index)) {
    unsigned words = addcapture(L, base, closure, pc);
    if (words != 0) {
      pc += words;
      budget -= words - 1;
      DISPATCH();
    }
  }
  if (!readcapture(L, closure, RA, GETARG_B(ins))) goto exit;
  ADVANCE(1);
 }
 setupval:
  if (!writecapture(L, closure, RA, GETARG_B(ins))) goto exit;
  ADVANCE(1);
 gettabup:
  if (!readcapturedfield(L, closure, RA, ins)) goto exit;
  ADVANCE(1);
 getfield:
  if (!getfield(L, RA, RB, &p->k[GETARG_C(ins)])) goto exit;
  ADVANCE(1);
 call:
  ra = RA;
  if (gethookmask(L) || !checktag(ra, LUA_VBCF) ||
      bcfindex(ra) != LUA_LEAF_ASSERT || l_isfalse(s2v(base + GETARG_A(ins) + 1)))
    goto exit;
  ADVANCE(1);
 len: {
  const TValue *value = RB;
  if (!ttisstring(value)) goto exit;
  setivalue(RA, cast(lua_Integer, tsslen(tsvalue(value))));
  ADVANCE(1);
 }
 add: {
  const TValue *left = RB, *right = s2v(base + GETARG_C(ins));
  if (!ttisinteger(left) || !ttisinteger(right)) goto exit;
  setivalue(RA, intop(+, ivalue(left), ivalue(right)));
  ADVANCE(2);
 }
 addi: {
  const TValue *left = RB;
  if (!ttisinteger(left)) goto exit;
  setivalue(RA, intop(+, ivalue(left), GETARG_sC(ins)));
  ADVANCE(2);
 }
#define ARITHMETIC_K(label, intarith, numarith) \
 label: { \
  const TValue *left = RB, *right = &p->k[GETARG_C(ins)]; \
  lua_Number a, b; \
  if (ttisinteger(left) && ttisinteger(right)) { \
    setivalue(RA, intop(intarith, ivalue(left), ivalue(right))); \
  } \
  else if (tonumberns(left, a) && tonumberns(right, b)) { \
    setfltvalue(RA, numarith(L, a, b)); \
  } \
  else goto exit; \
  ADVANCE(2); \
 }
 ARITHMETIC_K(addk, +, luai_numadd)
 ARITHMETIC_K(subk, -, luai_numsub)
 ARITHMETIC_K(mulk, *, luai_nummul)
#undef ARITHMETIC_K
 equal:
  if (gethookmask(L)) goto exit;
  condition = comparevalues(RA, RB);
  if (condition < 0) goto exit;
  goto conditional;
 equalconstant:
  if (gethookmask(L)) goto exit;
  condition = comparevalues(RA, &p->k[GETARG_B(ins)]);
  if (condition < 0) goto exit;
  goto conditional;
 test:
  if (gethookmask(L)) goto exit;
  condition = !l_isfalse(RA);
 conditional:
  if (condition == GETARG_k(ins)) ADVANCE(2 + GETARG_sJ(pc[1]));
  ADVANCE(2);
 jump:
  if (gethookmask(L)) goto exit;
  ADVANCE(1 + GETARG_sJ(ins));
 exit:
  L->poll_remaining = budget;
  return cast_uint(pc - p->code);
#undef RA
#undef RB
#undef DISPATCH
#undef ADVANCE
}
