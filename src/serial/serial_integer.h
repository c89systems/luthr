#ifndef serial_integer_h
#define serial_integer_h

#include "lopcodes.h"
#include "lvm.h"
#include "serial_read.h"

enum { MAX_INTEGER_STEPS = SERIAL_INSTRUCTIONS / 2 };

typedef struct IntegerStep {
  TValue *target;
  const TValue *left;
  const TValue *right;
  TValue literal;
  OpCode op;
} IntegerStep;

LUAI_FUNC int serialintegersteps(const Proto *p, const Instruction *first,
                                 StkId base, IntegerStep *steps);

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

#endif
