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

/* A fixed-argument call can lower a closure that updates one integer
 * capture without returning values. Its function and argument are loaded
 * from live slots before the loop starts. */
static int capturecall(const Proto *p, const Instruction *first) {
  if (GETARG_Bx(first[-1]) != SERIAL_CAPTURE_SPAN ||
      p->code + p->sizecode - first <= SERIAL_CAPTURE_SPAN)
    return 0;
  Instruction loadfunc = first[0], loadarg = first[1], call = first[2];
  Instruction backedge = first[SERIAL_CAPTURE_SPAN];
  unsigned control = GETARG_A(first[-1]), func = GETARG_A(loadfunc);
  return GET_OPCODE(loadfunc) == OP_MOVE && GET_OPCODE(loadarg) == OP_MOVE &&
         GET_OPCODE(call) == OP_CALL && GET_OPCODE(backedge) == OP_FORLOOP &&
         GETARG_A(backedge) == control &&
         GETARG_Bx(backedge) == SERIAL_CAPTURE_SPAN + 1 && func > control + 2 &&
         func + 1 < p->maxstacksize && GETARG_B(loadfunc) < func &&
         GETARG_B(loadarg) < func && GETARG_A(loadarg) == func + 1 &&
         GETARG_A(call) == func && GETARG_B(call) == 2 && GETARG_C(call) == 1;
}

/* Check the bytecode before using a live closure. Rebinding the same local
 * to another function therefore selects that function's own behavior. */
static TValue *capturetarget(const LClosure *closure, OpCode *op,
                             int *reverse) {
  const Proto *p = closure->p;
  if (isvararg(p) || p->numparams != 1 || p->sizecode != 5)
    return NULL;
  Instruction get = p->code[0], update = p->code[1], meta = p->code[2];
  Instruction put = p->code[3];
  unsigned temp = GETARG_A(get), capture = GETARG_B(get);
  unsigned left = GETARG_B(update), right = GETARG_C(update);
  if (GET_OPCODE(get) != OP_GETUPVAL || GET_OPCODE(meta) != OP_MMBIN ||
      GET_OPCODE(put) != OP_SETUPVAL || GET_OPCODE(p->code[4]) != OP_RETURN0 ||
      temp == 0 || temp >= p->maxstacksize || capture >= closure->nupvalues ||
      GETARG_B(put) != capture || GETARG_A(put) != GETARG_A(update) ||
      GETARG_A(put) >= p->maxstacksize ||
      !((left == temp && right == 0) || (left == 0 && right == temp)))
    return NULL;
  switch (GET_OPCODE(update)) {
  case OP_ADD:
  case OP_SUB:
  case OP_MUL:
  case OP_BAND:
  case OP_BOR:
  case OP_BXOR:
    *op = GET_OPCODE(update);
    *reverse = left == 0;
    return closure->upvals[capture]->v.p;
  default:
    return NULL;
  }
}

/* Pick the arithmetic before entering each batch. The C compiler can keep
 * the current upvalue and argument in registers across adjacent calls. */
static lua_Integer capturebatch(OpCode op, int reverse, lua_Integer value,
                                lua_Integer argument, lua_Integer stride,
                                unsigned iterations) {
  lua_Unsigned n = iterations;
  lua_Unsigned start = l_castS2U(argument);
  lua_Unsigned delta = l_castS2U(stride);
  lua_Unsigned initial = l_castS2U(value);
#define COMPUTE(left, oper, right)                                             \
  do {                                                                         \
    for (unsigned i = 0; i < iterations; ++i) {                                \
      value = intop(oper, left, right);                                        \
      argument = intop(+, argument, stride);                                   \
    }                                                                          \
    return value;                                                              \
  } while (0)
  switch (op) {
  case OP_ADD: {
    /* Lua integer updates wrap. Sum the affine arguments in the same ring. */
    lua_Unsigned total = n * start + ((n * (n - 1)) / 2) * delta;
    return l_castU2S(initial + total);
  }
  case OP_SUB:
    if (reverse) {
      /* Each pair of reversed subtractions adds one stride. */
      lua_Unsigned pairs = (n / 2) * delta;
      return l_castU2S((n & 1) != 0 ? start + pairs - initial : initial + pairs);
    }
    return l_castU2S(initial - n * start - ((n * (n - 1)) / 2) * delta);
  case OP_MUL:
    COMPUTE(value, *, argument);
  case OP_BAND:
    COMPUTE(value, &, argument);
  case OP_BOR:
    COMPUTE(value, |, argument);
  case OP_BXOR:
    COMPUTE(value, ^, argument);
  default:
    lua_assert(0);
    return value;
  }
#undef COMPUTE
}

const Instruction *serialcaptureloop(lua_State *L, CallInfo *ci, const Proto *p,
                                     StkId base, const Instruction *first) {
  if (!capturecall(p, first))
    return first;
  StkId counter = base + GETARG_A(first[-1]);
  StkId func = base + GETARG_A(first[0]);
  StkId source = base + GETARG_B(first[0]);
  TValue *input = s2v(base + GETARG_B(first[1]));
  if (!ttisLclosure(s2v(source)) || !ttisinteger(input))
    return first;
  LClosure *closure = clLvalue(s2v(source));
  OpCode op;
  int reverse;
  TValue *capture = capturetarget(closure, &op, &reverse);
  TValue *remaining = s2v(counter), *step = s2v(counter + 1);
  TValue *index = s2v(counter + 2);
  if (capture == NULL || !ttisinteger(capture) || !ttisinteger(remaining) ||
      !ttisinteger(step) || !ttisinteger(index) || capture == input ||
      capture == remaining || capture == step || capture == index ||
      capture == s2v(func) || capture == s2v(func + 1) ||
      L->tbclist.p >= func ||
      L->stack_last.p - (func + 1) <= closure->p->maxstacksize)
    return first;

  lua_Unsigned extra = l_castS2U(ivalue(remaining));
  lua_Integer delta = ivalue(step), current = ivalue(index);
  lua_Integer argument = ivalue(input);
  lua_Integer stride = 0;
  if (input == index)
    stride = delta;
  else if (input == remaining)
    stride = -1;
  const Instruction *next = first + SERIAL_CAPTURE_SPAN + 1;
  while (L->hookmask == 0) {
    int finished = extra < LOOP_BATCH;
    unsigned iterations = finished ? cast_uint(extra) + 1 : LOOP_BATCH;
    lua_Integer result = capturebatch(op, reverse, ivalue(capture), argument,
                                      stride, iterations);
    chgivalue(capture, result);

    /* Restore the caller's slots after the last call in this batch. The
     * capture contains an integer, so storing it requires no GC barrier. */
    setobjs2s(L, func, source);
    setivalue(s2v(func + 1),
              intop(+, argument, intop(*, stride, iterations - 1)));
    L->top.p = func;
    ci->u.l.savedpc = next;
    if (finished) {
      chgivalue(index, intop(+, current, intop(*, delta, iterations - 1)));
      chgivalue(remaining, 0);
      return next;
    }
    extra -= iterations;
    current = intop(+, current, intop(*, delta, iterations));
    argument = intop(+, argument, intop(*, stride, iterations));
    chgivalue(index, current);
    chgivalue(remaining, l_castU2S(extra));
  }
  return first;
}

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

unsigned short serialarithmeticprepare(const Proto *p, unsigned short *record_body) {
  unsigned short integer_body = 0;
  unsigned short vector_body = 0;
  unsigned short field_body = 0;
  for (int i = 0; i < p->sizecode && i < USHRT_MAX; ++i) {
    if (GET_OPCODE(p->code[i]) == OP_FORPREP) {
      const Instruction *first = p->code + i + 1;
      unsigned short offset = cast(unsigned short, i + 1);
      if (*record_body == 0 && first < p->code + p->sizecode &&
          GET_OPCODE(*first) == OP_NEWTABLE && serialrecordcandidate(p, first))
        *record_body = offset;
      if (integer_body == 0 && integersteps(p, first, NULL, NULL) != 0)
        integer_body = offset;
      if (integer_body != 0) {
        if (*record_body != 0)
          break;
        continue;
      }
      if (vector_body == 0 && serialvectorcandidate(p, first))
        vector_body = offset;
      if (field_body == 0 && serialfieldcandidate(p, first))
        field_body = offset;
    }
  }
  if (integer_body != 0)
    return integer_body;
  return vector_body != 0 ? vector_body : field_body;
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

const Instruction *serialarithmeticloop(lua_State *L, CallInfo *ci, const Proto *p,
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
  if (count == 0) {
    if (mask != 0)
      return first;
    if (serialvectorcandidate(p, first))
      return serialvectorloop(L, ci, p, base, first);
    return serialfieldloop(L, ci, p, base, first);
  }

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
