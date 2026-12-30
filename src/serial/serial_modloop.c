#define LUA_CORE

#include "lprefix.h"

#include <limits.h>

#include "serial_integer.h"

typedef struct AffineValue {
  lua_Integer state;
  lua_Integer index;
  lua_Integer offset;
  lua_Integer low;
  lua_Integer high;
} AffineValue;

static int affineoperand(const IntegerStep *steps, const AffineValue *values,
                         int at, int count, const TValue *operand,
                         const TValue *index, const TValue *remaining,
                         AffineValue state_range, AffineValue index_range,
                         AffineValue *value) {
  for (int i = at - 1; i >= 0; --i) {
    if (steps[i].target == operand) {
      *value = values[i];
      return 1;
    }
  }
  if (operand == steps[count - 1].target)
    *value = state_range;
  else if (operand == index)
    *value = index_range;
  else {
    if (operand == remaining || !ttisinteger(operand))
      return 0;
    for (int i = at; i < count - 1; ++i)
      if (steps[i].target == operand)
        return 0; /* another value is carried across iterations */
    lua_Integer literal = ivalue(operand);
    *value = (AffineValue){0, 0, literal, literal, literal};
  }
  return 1;
}

/* In addition to constructing x*A + i*B + C, prove that each Lua
 * intermediate stays in the signed integer range throughout the batch.
 * Reducing an operation modulo M would otherwise hide Lua's wraparound. */
static int affinestep(OpCode op, AffineValue left, AffineValue right,
                      AffineValue *out) {
  switch (op) {
  case OP_ADD:
    return !__builtin_add_overflow(left.state, right.state, &out->state) &&
           !__builtin_add_overflow(left.index, right.index, &out->index) &&
           !__builtin_add_overflow(left.offset, right.offset, &out->offset) &&
           !__builtin_add_overflow(left.low, right.low, &out->low) &&
           !__builtin_add_overflow(left.high, right.high, &out->high);
  case OP_SUB:
    return !__builtin_sub_overflow(left.state, right.state, &out->state) &&
           !__builtin_sub_overflow(left.index, right.index, &out->index) &&
           !__builtin_sub_overflow(left.offset, right.offset, &out->offset) &&
           !__builtin_sub_overflow(left.low, right.high, &out->low) &&
           !__builtin_sub_overflow(left.high, right.low, &out->high);
  case OP_MUL: {
    if (right.state != 0 || right.index != 0) {
      AffineValue other = right;
      right = left;
      left = other;
    }
    if (right.state != 0 || right.index != 0)
      return 0;
    lua_Integer factor = right.offset;
    lua_Integer low = factor >= 0 ? left.low : left.high;
    lua_Integer high = factor >= 0 ? left.high : left.low;
    return !__builtin_mul_overflow(left.state, factor, &out->state) &&
           !__builtin_mul_overflow(left.index, factor, &out->index) &&
           !__builtin_mul_overflow(left.offset, factor, &out->offset) &&
           !__builtin_mul_overflow(low, factor, &out->low) &&
           !__builtin_mul_overflow(high, factor, &out->high);
  }
  default:
    return 0;
  }
}

static lua_Unsigned residue(lua_Integer value, lua_Integer modulus) {
  lua_Integer r = value % modulus;
  return l_castS2U(r < 0 ? r + modulus : r);
}

/* Compose (x, i) -> (A*x + B*i + C, i + D) by repeated squaring.
 * Moduli up to INT_MAX keep even the sum of two products in 64 bits. */
static lua_Integer advanceaffine(AffineValue form, lua_Integer initial,
                                 lua_Integer first, lua_Integer stride,
                                 lua_Integer modulus, lua_Unsigned count) {
  lua_Unsigned mod = l_castS2U(modulus);
  lua_Unsigned a = residue(form.state, modulus);
  lua_Unsigned b = residue(form.index, modulus);
  lua_Unsigned c = residue(form.offset, modulus);
  lua_Unsigned d = residue(stride, modulus);
  lua_Unsigned x = residue(initial, modulus);
  lua_Unsigned i = residue(first, modulus);
  while (count != 0) {
    if (count & 1) {
      x = (a * x + b * i + c) % mod;
      i = (i + d) % mod;
    }
    count >>= 1;
    if (count != 0) {
      c = (a * c + b * d + c) % mod;
      b = ((a + 1) * b) % mod;
      a = (a * a) % mod;
      d = (d + d) % mod;
    }
  }
  return l_castU2S(x);
}

static int modularbatch(lua_State *L, IntegerStep *steps, int count,
                        TValue *remaining, TValue *index, lua_Integer stride,
                        lua_Unsigned iterations, int mask, int observed,
                        lua_Hook hook) {
  IntegerStep *mod = &steps[count - 1];
  if (iterations < 64 || mod->op != OP_MOD || !ttisinteger(mod->target))
    return 0;
  lua_Integer modulus = ivalue(mod->right);
  if (modulus <= 0 || modulus > INT_MAX)
    return 0;
  lua_Integer initial = ivalue(mod->target), first = ivalue(index);
  __int128 last = (__int128)first + (__int128)stride * (iterations - 1);
  if (last < LUA_MININTEGER || last > LUA_MAXINTEGER)
    return 0;
  lua_Integer end = cast(lua_Integer, last);
  AffineValue state_range = {1, 0, 0, initial < 0 ? initial : 0,
                             initial >= modulus ? initial : modulus - 1};
  AffineValue index_range = {0, 1, 0, first < end ? first : end,
                             first < end ? end : first};
  AffineValue values[MAX_INTEGER_STEPS];
  AffineValue left, right;
  for (int i = 0; i < count - 1; ++i) {
    if (!affineoperand(steps, values, i, count, steps[i].left, index, remaining,
                       state_range, index_range, &left) ||
        !affineoperand(steps, values, i, count, steps[i].right, index,
                       remaining, state_range, index_range, &right) ||
        !affinestep(steps[i].op, left, right, &values[i]))
      return 0;
  }
  if (!affineoperand(steps, values, count - 1, count, mod->left, index,
                     remaining, state_range, index_range, &left))
    return 0;
  lua_Integer prior =
      advanceaffine(left, initial, first, stride, modulus, iterations - 1);
  if (L->hookmask != mask ||
      (mask != 0 && (L->hook != hook || L->hookcount != observed)))
    return 0;
  /* Execute the final iteration normally to leave all the live slots,
   * including intermediate registers, in their original representation. */
  chgivalue(mod->target, prior);
  chgivalue(index, end);
  for (int i = 0; i < count; ++i) {
    lua_Integer result = computestep(&steps[i]);
    setivalue(steps[i].target, result);
  }
  return 1;
}

const Instruction *serialmodularloop(lua_State *L, CallInfo *ci, const Proto *p,
                                     StkId base, const Instruction *first) {
  int span = GETARG_Bx(first[-1]);
  int mask = L->hookmask;
  if ((mask != 0 && mask != LUA_MASKCOUNT) || span < 2 ||
      span >= p->code + p->sizecode - first ||
      GET_OPCODE(first[span - 2]) != OP_MODK)
    return serialarithmeticloop(L, ci, p, base, first);

  StkId counter = base + GETARG_A(first[-1]);
  TValue *remaining = s2v(counter), *step = s2v(counter + 1);
  TValue *index = s2v(counter + 2);
  if (!ttisinteger(remaining) || !ttisinteger(step) || !ttisinteger(index))
    return serialarithmeticloop(L, ci, p, base, first);

  int observed = L->hookcount;
  lua_Hook hook = L->hook;
  int cost = span / 2 + 1;
  lua_Unsigned extra = l_castS2U(ivalue(remaining));
  lua_Unsigned budget = mask == 0         ? l_castS2U(-1)
                        : observed > cost ? cast_uint((observed - 1) / cost)
                                          : 0;
  int finished = extra < budget;
  lua_Unsigned iterations = finished ? extra + 1 : budget;
  if (iterations < 64)
    return serialarithmeticloop(L, ci, p, base, first);

  IntegerStep steps[MAX_INTEGER_STEPS];
  int count = serialintegersteps(p, first, base, steps);
  lua_Integer stride = ivalue(step);
  if (count != 0 && modularbatch(L, steps, count, remaining, index, stride,
                                 iterations, mask, observed, hook)) {
    const Instruction *next = first + span + 1;
    ci->u.l.savedpc = next;
    if (mask != 0 && L->hookmask == mask && L->hook == hook &&
        L->hookcount == observed)
      L->hookcount = observed - cast_int(iterations) * cost;
    if (finished) {
      chgivalue(remaining, 0);
      return next;
    }
    chgivalue(remaining, l_castU2S(extra - iterations));
    chgivalue(index, intop(+, ivalue(index), stride));
  }
  return serialarithmeticloop(L, ci, p, base, first);
}
