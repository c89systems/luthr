#define LUA_CORE

#include "lprefix.h"

#include <limits.h>

#include "lopcodes.h"
#include "lvm.h"
#include "serial_read.h"

enum { MAX_INTEGER_STEPS = SERIAL_INSTRUCTIONS / 2, LOOP_BATCH = 32 };

typedef struct IntegerStep {
  TValue *target;
  const TValue *left;
  const TValue *right;
  TValue literal;
  OpCode op;
} IntegerStep;

/* Find a straight-line body of integer operations. Every instruction has
 * its ordinary, adjacent metamethod instruction. Installed hooks and
 * unsupported values can always return to this original bytecode. */
static int integersteps(const Proto *p, const Instruction *first, StkId base,
                        IntegerStep *steps) {
  Instruction prep = first[-1];
  int span = GETARG_Bx(prep);
  if (span == 0 || span % 2 != 0 || span > SERIAL_INSTRUCTIONS ||
      span >= p->code + p->sizecode - first)
    return 0;
  Instruction backedge = first[span];
  unsigned control = GETARG_A(prep);
  if (GET_OPCODE(backedge) != OP_FORLOOP || GETARG_A(backedge) != control ||
      GETARG_Bx(backedge) != span + 1 || control + 2 >= p->maxstacksize)
    return 0;

  unsigned char written[UCHAR_MAX + 1] = {0};
  for (int i = 0; i < span; i += 2) {
    Instruction ins = first[i];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    if (a >= p->maxstacksize || b >= p->maxstacksize ||
        (a >= control && a <= control + 2))
      return 0;
    OpCode companion = GET_OPCODE(first[i + 1]);
    const TValue *right = NULL;
    if (op == OP_ADDI) {
      if (companion != OP_MMBINI)
        return 0;
      op = OP_ADD;
    } else if (op >= OP_ADDK && op <= OP_BXORK) {
      if (companion != OP_MMBINK || c >= cast_uint(p->sizek) ||
          !ttisinteger(p->k + c))
        return 0;
      right = p->k + c;
      op = cast(OpCode, OP_ADD + op - OP_ADDK);
    } else {
      if (companion != OP_MMBIN || c >= p->maxstacksize)
        return 0;
      if (base != NULL) {
        right = s2v(base + c);
        if (!written[c] && !ttisinteger(right))
          return 0;
      }
    }

    switch (op) {
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_BAND:
    case OP_BOR:
    case OP_BXOR:
      break;
    case OP_MOD:
      /* With a nonzero constant, the operation cannot throw. */
      if (GET_OPCODE(ins) != OP_MODK || ivalue(right) == 0)
        return 0;
      break;
    default:
      return 0;
    }

    if (base != NULL) {
      IntegerStep *step = &steps[i / 2];
      step->op = op;
      step->target = s2v(base + a);
      step->left = s2v(base + b);
      if (!written[b] && !ttisinteger(step->left))
        return 0;
      if (GET_OPCODE(ins) == OP_ADDI) {
        setivalue(&step->literal, GETARG_sC(ins));
        right = &step->literal;
      }
      step->right = right;
      written[a] = 1;
    }
  }
  return span / 2;
}

unsigned short serialintegerprepare(const Proto *p) {
  for (int i = 0; i < p->sizecode && i < USHRT_MAX; ++i) {
    if (GET_OPCODE(p->code[i]) == OP_FORPREP &&
        integersteps(p, p->code + i + 1, NULL, NULL) != 0)
      return cast(unsigned short, i + 1);
  }
  return 0;
}

l_sinline lua_Integer computestep(const IntegerStep *step) {
  lua_Integer left = ivalue(step->left), right = ivalue(step->right);
  switch (step->op) {
  case OP_ADD:
    return intop(+, left, right);
  case OP_SUB:
    return intop(-, left, right);
  case OP_MUL:
    return intop(*, left, right);
  case OP_BAND:
    return intop(&, left, right);
  case OP_BOR:
    return intop(|, left, right);
  case OP_BXOR:
    return intop(^, left, right);
  case OP_MOD: {
    if (right == -1)
      return 0; /* Avoid overflowing the platform's signed division. */
    lua_Integer result = left % right;
    if (result != 0 && (result ^ right) < 0)
      result += right;
    return result;
  }
  default:
    lua_assert(0);
    return 0;
  }
}

const Instruction *serialintegerloop(lua_State *L, CallInfo *ci, const Proto *p,
                                     StkId base, const Instruction *first) {
  int mask = L->hookmask;
  StkId counter = base + GETARG_A(first[-1]);
  TValue *remaining = s2v(counter);
  const TValue *increment = s2v(counter + 1);
  TValue *index = s2v(counter + 2);
  if ((mask != 0 && mask != LUA_MASKCOUNT) || !ttisinteger(remaining) ||
      !ttisinteger(increment) || !ttisinteger(index))
    return first;
  IntegerStep steps[MAX_INTEGER_STEPS];
  int count = integersteps(p, first, base, steps);
  if (count == 0)
    return first;

  /* The arithmetic and FORLOOP count as one instruction each. Stop before
   * the instruction that would invoke the hook, even after a resumed hook.
   * No allocations, calls or GC occur while values are in this loop. */
  int cost = count + 1;
  const Instruction *next = first + 2 * count + 1;
  lua_Unsigned extra = l_castS2U(ivalue(remaining));
  lua_Integer delta = ivalue(increment);
  while (L->hookmask == mask) {
    int observed = L->hookcount;
    lua_Hook hook = L->hook;
    if (mask != 0 && observed <= cost)
      break;
    unsigned budget = mask == 0 ? LOOP_BATCH : cast_uint((observed - 1) / cost);
    if (budget > LOOP_BATCH)
      budget = LOOP_BATCH;
    int finished = extra < budget;
    unsigned iterations = finished ? cast_uint(extra) + 1 : budget;
    for (unsigned i = 0; i < iterations; ++i) {
      for (int j = 0; j < count; ++j) {
        lua_Integer result = computestep(&steps[j]);
        setivalue(steps[j].target, result);
      }
      chgivalue(index, intop(+, ivalue(index), delta));
    }
    ci->u.l.savedpc = next;
    if (mask != 0 && L->hookmask == mask && L->hook == hook &&
        L->hookcount == observed)
      L->hookcount = observed - cast_int(iterations) * cost;
    if (finished) {
      chgivalue(index, intop(-, ivalue(index), delta));
      chgivalue(remaining, 0);
      return next;
    }
    extra -= iterations;
    chgivalue(remaining, l_castU2S(extra));
  }
  return first;
}
