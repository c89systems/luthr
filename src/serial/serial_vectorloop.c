#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#define LUA_CORE

#include "lprefix.h"

#include <fenv.h>
#include <float.h>
#include <math.h>
#include <xmmintrin.h>

#include "lopcodes.h"
#include "lvm.h"
#include "serial_read.h"

#if LUA_FLOAT_TYPE == LUA_FLOAT_DOUBLE && FLT_RADIX == 2 && DBL_MANT_DIG == 53 && \
    LUA_MAXINTEGER > 9007199254740992LL

typedef lua_Number Pair __attribute__((vector_size(16)));
enum {
  PAIRS = SERIAL_VECTOR_WIDTH / 2,
  MAX_MAP_STEPS = SERIAL_INSTRUCTIONS / 2 - 1
};

typedef struct VectorStep {
  Pair *out;
  const Pair *left;
  const Pair *right;
  OpCode op;
} VectorStep;

typedef struct VectorLoop {
  Pair values[SERIAL_REGISTERS + MAX_MAP_STEPS][PAIRS];
  TValue literals[MAX_MAP_STEPS];
  const TValue *inputs[SERIAL_REGISTERS + MAX_MAP_STEPS];
  VectorStep steps[MAX_MAP_STEPS];
  unsigned written;
  unsigned live;
} VectorLoop;

typedef enum NumberKind {
  NONNUMERIC,
  INTEGER,
  FLOAT
} NumberKind;

l_sinline int floatop(OpCode op) {
  return op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV;
}

l_sinline NumberKind valuekind(const TValue *value) {
  if (ttisfloat(value))
    return FLOAT;
  return ttisinteger(value) ? INTEGER : NONNUMERIC;
}

/* The map may read the index, live numeric invariants or earlier map
 * outputs. A value written later in the map is a loop-carried dependency. */
static NumberKind inputkind(VectorLoop *loop, StkId base, unsigned reg,
                            unsigned index, unsigned written) {
  if (reg == index)
    return INTEGER;
  if (written & (1u << reg))
    return FLOAT;
  if (loop->written & (1u << reg))
    return NONNUMERIC;
  const TValue *input = s2v(base + reg);
  loop->inputs[reg] = input;
  loop->live |= 1u << reg;
  return valuekind(input);
}

/* Each map operation must have floating semantics in Lua. Integer
 * operands can participate, but wrapping integer operations cannot. */
static int buildmap(VectorLoop *loop, const Proto *p, StkId base,
                    const Instruction *first, int count, unsigned control,
                    unsigned accumulator) {
  unsigned written = 0;
  unsigned index = control + 2;
  for (int step = 0; step < count; ++step) {
    Instruction ins = first[2 * step];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    if (b >= p->maxstacksize || b == accumulator ||
        b == control || b == control + 1)
      return 0;
    NumberKind left = inputkind(loop, base, b, index, written), right;
    const TValue *literal = NULL;
    OpCode companion = GET_OPCODE(first[2 * step + 1]);
    if (op == OP_ADDI) {
      if (companion != OP_MMBINI)
        return 0;
      op = OP_ADD;
      c = SERIAL_REGISTERS + step;
      setivalue(&loop->literals[step], GETARG_sC(ins));
      literal = &loop->literals[step];
      right = INTEGER;
    }
    else if (op >= OP_ADDK && op <= OP_DIVK) {
      if (companion != OP_MMBINK || c >= cast_uint(p->sizek))
        return 0;
      literal = p->k + c;
      right = valuekind(literal);
      c = SERIAL_REGISTERS + step;
      op = cast(OpCode, OP_ADD + op - OP_ADDK);
    }
    else {
      if (companion != OP_MMBIN || c >= p->maxstacksize ||
          c == accumulator || c == control || c == control + 1)
        return 0;
      right = inputkind(loop, base, c, index, written);
    }
    if (!floatop(op) || left == NONNUMERIC || right == NONNUMERIC ||
        (op != OP_DIV && left == INTEGER && right == INTEGER))
      return 0;
    if (literal != NULL) {
      loop->inputs[c] = literal;
      loop->live |= 1u << c;
    }
    loop->steps[step] = (VectorStep){loop->values[a], loop->values[b],
                                     loop->values[c], op};
    written |= 1u << a;
  }
  return 1;
}

l_sinline void mapstep(const VectorStep *step) {
#define MAP(operator)                                                         \
  for (unsigned i = 0; i < PAIRS; ++i)                                         \
    step->out[i] = step->left[i] operator step->right[i];                      \
  break
  switch (step->op) {
  case OP_ADD: MAP(+);
  case OP_SUB: MAP(-);
  case OP_MUL: MAP(*);
  case OP_DIV: MAP(/);
  default: lua_assert(0);
  }
#undef MAP
}

/* Keep the reduction in bytecode order, including for noncommutative
 * operations. Only the independent inputs are calculated in parallel. */
l_sinline lua_Number reduce(const Pair *values, lua_Number result,
                           OpCode op, int reverse) {
#define REDUCE(left, operator, right)                                         \
  do {                                                                        \
    for (unsigned i = 0; i < PAIRS; ++i) {                                     \
      for (unsigned lane = 0; lane < 2; ++lane)                               \
        result = left operator right;                                        \
    }                                                                         \
    return result;                                                            \
  } while (0)
  switch (op) {
  case OP_ADD:
    if (reverse)
      REDUCE(values[i][lane], +, result);
    REDUCE(result, +, values[i][lane]);
  case OP_SUB:
    if (reverse)
      REDUCE(values[i][lane], -, result);
    REDUCE(result, -, values[i][lane]);
  case OP_MUL:
    if (reverse)
      REDUCE(values[i][lane], *, result);
    REDUCE(result, *, values[i][lane]);
  case OP_DIV:
    if (reverse)
      REDUCE(values[i][lane], /, result);
    REDUCE(result, /, values[i][lane]);
  default:
    lua_assert(0);
    return result;
  }
#undef REDUCE
}

static unsigned vectorspan(const Proto *p, const Instruction *first) {
  Instruction prep = first[-1];
  unsigned span = GETARG_Bx(prep), control = GETARG_A(prep);
  if (span < 4 || span > SERIAL_INSTRUCTIONS || span % 2 != 0 ||
      span >= p->code + p->sizecode - first ||
      p->maxstacksize > SERIAL_REGISTERS || control + 2 >= p->maxstacksize)
    return 0;
  Instruction backedge = first[span];
  if (GET_OPCODE(backedge) != OP_FORLOOP || GETARG_A(backedge) != control ||
      GETARG_Bx(backedge) != span + 1)
    return 0;
  Instruction last = first[span - 2];
  unsigned accumulator = GETARG_A(last), b = GETARG_B(last), c = GETARG_C(last);
  unsigned input = accumulator == b ? c : b;
  if (!floatop(GET_OPCODE(last)) || GET_OPCODE(first[span - 1]) != OP_MMBIN ||
      accumulator >= p->maxstacksize || input >= p->maxstacksize ||
      (accumulator != b && accumulator != c) || input == accumulator ||
      (accumulator >= control && accumulator <= control + 2))
    return 0;
  for (unsigned pc = 0; pc < span - 2; pc += 2) {
    OpCode companion = GET_OPCODE(first[pc + 1]);
    if (companion != OP_MMBIN && companion != OP_MMBINI &&
        companion != OP_MMBINK)
      return 0;
  }
  return span;
}

int serialvectorcandidate(const Proto *p, const Instruction *first) {
  return vectorspan(p, first) != 0;
}

const Instruction *serialvectorloop(lua_State *L, CallInfo *ci, const Proto *p,
                                    StkId base, const Instruction *first) {
  unsigned span = vectorspan(p, first);
  if (span == 0 || L->hookmask != 0)
    return first;
  unsigned control = GETARG_A(first[-1]);
  TValue *remaining = s2v(base + control), *index = s2v(base + control + 2);
  const TValue *increment = s2v(base + control + 1);
  if (!ttisinteger(remaining) || !ttisinteger(index) || !ttisinteger(increment))
    return first;
  lua_Unsigned extra = l_castS2U(ivalue(remaining));
  if (extra < SERIAL_VECTOR_WIDTH - 1)
    return first;

  Instruction last = first[span - 2];
  OpCode op = GET_OPCODE(last);
  unsigned accumulator = GETARG_A(last), b = GETARG_B(last);
  unsigned input = accumulator == b ? GETARG_C(last) : b;
  TValue *result = s2v(base + accumulator);
  if (!ttisnumber(result))
    return first;

  VectorLoop loop;
  loop.written = loop.live = 0;
  for (unsigned pc = 0; pc < span - 2; pc += 2) {
    unsigned out = GETARG_A(first[pc]);
    if (out >= p->maxstacksize || out == accumulator ||
        (out >= control && out <= control + 2))
      return first;
    loop.written |= 1u << out;
  }
  int map_count = cast_int(span / 2) - 1;
  if (!(loop.written & (1u << input)) ||
      !buildmap(&loop, p, base, first, map_count, control, accumulator))
    return first;

  lua_Integer start = ivalue(index), step = ivalue(increment);
  const lua_Integer exact = cast(lua_Integer, 1) << DBL_MANT_DIG;
  if (start < -exact || start > exact ||
      step == 0 || step < -exact || step > exact || fegetexcept() != 0 ||
      (_mm_getcsr() & _MM_MASK_MASK) != _MM_MASK_MASK)
    return first;
  lua_Integer room = step > 0 ? (exact - start) / step : (start + exact) / -step;
  /* The vector induction also advances once beyond the last used index. */
  if (extra >= l_castS2U(room))
    return first;

  /* Let Lua's scalar operations handle nonfinite input values, including
   * platform-specific NaN payload propagation. */
  if (ttisfloat(result) && !isfinite(fltvalue(result)))
    return first;
  for (unsigned live = loop.live; live != 0; live &= live - 1) {
    const TValue *value = loop.inputs[__builtin_ctz(live)];
    if (ttisfloat(value) && !isfinite(fltvalue(value)))
      return first;
  }
  for (unsigned live = loop.live; live != 0; live &= live - 1) {
    unsigned slot = cast_uint(__builtin_ctz(live));
    const TValue *value = loop.inputs[slot];
    lua_Number n = ttisfloat(value) ? fltvalue(value) : cast_num(ivalue(value));
    for (unsigned i = 0; i < PAIRS; ++i)
      loop.values[slot][i] = (Pair){n, n};
  }
  lua_Number number = ttisfloat(result) ? fltvalue(result) : cast_num(ivalue(result));
  lua_Unsigned left = extra + 1;
  lua_Number delta = cast_num(step);
  lua_Number offset = cast_num(start);
  Pair *sequence = loop.values[control + 2];
  while (left >= SERIAL_VECTOR_WIDTH && L->hookmask == 0) {
    for (unsigned i = 0; i < PAIRS; ++i) {
      sequence[i] = (Pair){offset, offset + delta};
      offset += delta + delta;
    }
    for (int i = 0; i < map_count; ++i)
      mapstep(&loop.steps[i]);
    number = reduce(loop.values[input], number, op, accumulator != b);
    left -= SERIAL_VECTOR_WIDTH;
  }
  if (left == extra + 1)
    return first;
  for (unsigned written = loop.written; written != 0; written &= written - 1) {
    unsigned slot = cast_uint(__builtin_ctz(written));
    setfltvalue(s2v(base + slot), loop.values[slot][PAIRS - 1][1]);
  }
  setfltvalue(result, number);
  lua_Unsigned next = extra + 1 - left - (left == 0);
  chgivalue(index, intop(+, start, intop(*, step, next)));
  chgivalue(remaining, left == 0 ? 0 : l_castU2S(left - 1));
  const Instruction *resume = left == 0 ? first + span + 1 : first;
  ci->u.l.savedpc = resume;
  return resume;
}

#else

int serialvectorcandidate(const Proto *p, const Instruction *first) {
  (void)p;
  (void)first;
  return 0;
}

const Instruction *serialvectorloop(lua_State *L, CallInfo *ci, const Proto *p,
                                    StkId base, const Instruction *first) {
  (void)L;
  (void)ci;
  (void)p;
  (void)base;
  return first;
}

#endif
