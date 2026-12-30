#define LUA_CORE

#include "lprefix.h"

#include "lfunc.h"
#include "lgc.h"
#include "lopcodes.h"
#include "ltable.h"
#include "ltm.h"
#include "lvm.h"
#include "serial_read.h"

#if SERIAL_FIELD_STEPS > 0

#define FIELD_OPERATIONS(OP)                                                   \
  OP(FIELD_COPY) OP(FIELD_READ) OP(FIELD_WRITE) OP(FIELD_NONNULL)                \
  OP(FIELD_TABLE) OP(FIELD_CLOSURE) OP(FIELD_ASSERT) OP(FIELD_EQUAL)             \
  OP(FIELD_TRUTH) OP(FIELD_INDEX) OP(FIELD_INDEXFIELD) OP(FIELD_DYNAMIC_READ)    \
  OP(FIELD_ADD) OP(FIELD_SUB) OP(FIELD_MUL)

#define FIELD_ENUM(op) op,
typedef enum FieldOp {
  FIELD_OPERATIONS(FIELD_ENUM)
} FieldOp;
#undef FIELD_ENUM

typedef struct FieldStep {
  const TValue *left;
  const TValue *right;
  TValue *out;
  union {
    Table *table;
    const LClosure *closure;
    TString *key;
    int condition;
  } guard;
  union {
    FieldOp op;
    int dispatch;
  } action;
  unsigned pc;
} FieldStep;

typedef struct FieldPlan {
  FieldStep steps[SERIAL_FIELD_STEPS + 1];  /* includes the loop terminator */
  TValue values[SERIAL_FIELD_STEPS];
  TValue nil;
  TValue yes;
  TValue no;
  unsigned count;
  unsigned used;
} FieldPlan;

typedef struct FieldValue {
  const TValue *value;
  int ready;     /* the slot can be read while preparing the plan */
  int invariant; /* the value is fixed for this invocation */
} FieldValue;

static int addfieldstep(FieldPlan *plan, FieldStep step) {
  if (plan->count == SERIAL_FIELD_STEPS)
    return 0;
  plan->steps[plan->count++] = step;
  return 1;
}

static TValue *fieldtemp(FieldPlan *plan) {
  return plan->used == SERIAL_FIELD_STEPS ? NULL : plan->values + plan->used++;
}

static TString *shortkey(const Proto *p, unsigned key) {
  return key < cast_uint(p->sizek) && ttisshrstring(p->k + key)
             ? tsvalue(p->k + key)
             : NULL;
}

/* Both Lua's main loop and the inlined handler use the original integer
 * arithmetic and leave other operand types to the VM at the same opcode. */
static int fieldarith(const Proto *p, const Instruction *at,
                      const Instruction *end, FieldPlan *plan, FieldStep *step) {
  if (end - at < 2)
    return 0;
  Instruction ins = *at;
  OpCode op = GET_OPCODE(ins), companion = GET_OPCODE(at[1]);
  if (op == OP_ADDI) {
    if (companion != OP_MMBINI)
      return 0;
    TValue *literal = fieldtemp(plan);
    if (literal == NULL)
      return 0;
    setivalue(literal, GETARG_sC(ins));
    step->right = literal;
    op = OP_ADD;
  }
  else if (op >= OP_ADDK && op <= OP_MULK) {
    if (companion != OP_MMBINK || GETARG_C(ins) >= cast_uint(p->sizek))
      return 0;
    step->right = p->k + GETARG_C(ins);
    op = cast(OpCode, OP_ADD + op - OP_ADDK);
  }
  else if (companion != OP_MMBIN)
    return 0;
  if (op < OP_ADD || op > OP_MUL)
    return 0;
  step->action.op = cast(FieldOp, FIELD_ADD + op - OP_ADD);
  return 1;
}

static unsigned fieldspan(const Proto *p, const Instruction *first,
                          unsigned *dynamic) {
  unsigned span = GETARG_Bx(first[-1]), control = GETARG_A(first[-1]);
  if (span < 2 || span > SERIAL_INSTRUCTIONS ||
      span >= p->code + p->sizecode - first ||
      p->maxstacksize > SERIAL_REGISTERS || control + 2 >= p->maxstacksize)
    return 0;
  Instruction backedge = first[span];
  if (GET_OPCODE(backedge) != OP_FORLOOP || GETARG_A(backedge) != control ||
      GETARG_Bx(backedge) != span + 1)
    return 0;
  unsigned written = 0, receivers = 0;
  int reads = 0;
  for (unsigned pc = 0; pc < span; ++pc) {
    Instruction ins = first[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    if (a >= p->maxstacksize)
      return 0;
    if (op == OP_SETFIELD) {
      if (shortkey(p, b) == NULL ||
          c >= (TESTARG_k(ins) ? cast_uint(p->sizek) : p->maxstacksize))
        return 0;
      receivers |= 1u << a;
      continue;
    }
    if (a >= control && a <= control + 2)
      return 0;
    written |= 1u << a;
    if (op == OP_GETUPVAL || op == OP_GETTABUP) {
      if (b >= cast_uint(p->sizeupvalues) ||
          (op == OP_GETTABUP && shortkey(p, c) == NULL))
        return 0;
      reads = 1;
      continue;
    }
    if (b >= p->maxstacksize)
      return 0;
    if (op == OP_GETFIELD) {
      if (shortkey(p, c) == NULL)
        return 0;
      reads = 1;
    }
    else if (op == OP_GETTABLE) {
      if (c >= p->maxstacksize)
        return 0;
      reads = 1;
    }
    else if (op != OP_MOVE) {
      if (pc + 1 >= span)
        return 0;
      OpCode companion = GET_OPCODE(first[++pc]);
      if (!((op == OP_ADDI && companion == OP_MMBINI) ||
            (op >= OP_ADDK && op <= OP_MULK && companion == OP_MMBINK &&
             c < cast_uint(p->sizek)) ||
            (op >= OP_ADD && op <= OP_MUL && companion == OP_MMBIN &&
             c < p->maxstacksize)))
        return 0;
    }
  }
  /* Stores borrow slots from fixed receivers. Reads from changing receivers
   * resolve the live layout on each operation. */
  *dynamic = written | (7u << control);
  if (!reads || (receivers & *dynamic))
    return 0;
  return span;
}

int serialfieldcandidate(const Proto *p, const Instruction *first) {
  unsigned dynamic;
  return fieldspan(p, first, &dynamic) != 0;
}

static int jumpdest(const Proto *p, int pc) {
  if (pc >= p->sizecode || GET_OPCODE(p->code[pc]) != OP_JMP)
    return -1;
  int next = pc + 1 + GETARG_sJ(p->code[pc]);
  return next > pc && next < p->sizecode ? next : -1;
}

l_sinline int fieldequal(const TValue *a, const TValue *b) {
  if (ttisshrstring(a) && ttisshrstring(b))
    return tsvalue(a) == tsvalue(b);
  return luaV_rawequalobj(a, b);
}

/* Lower the allocation-free path through a Lua handler. Runtime guards
 * precede its only outward effect, the final copy of the return value.
 * Register aliases in this plan refer to the current invocation's values. */
static int inlinefield(FieldPlan *plan, const LClosure *closure,
                       const TValue *receiver, const TValue *key, TValue *out,
                       unsigned parent) {
  const Proto *p = closure->p;
  if (isvararg(p) || p->maxstacksize > SERIAL_REGISTERS ||
      p->numparams > p->maxstacksize || p->sizecode > SERIAL_INSTRUCTIONS)
    return 0;

  FieldValue regs[SERIAL_REGISTERS] = {{0}};
  for (unsigned i = 0; i < p->numparams; ++i)
    regs[i] = (FieldValue){i == 0 ? receiver : i == 1 ? key : &plan->nil, 1, 1};
  for (int pc = 0; pc < p->sizecode;) {
    Instruction ins = p->code[pc++];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    FieldStep step = {.pc = parent};
    if (op == OP_JMP) {
      pc = jumpdest(p, pc - 1);
      if (pc < 0)
        return 0;
      continue;
    }
    if (op == OP_RETURN0)
      return addfieldstep(plan, (FieldStep){.left = &plan->nil, .out = out,
                                           .action.op = FIELD_COPY, .pc = parent});
    if (a >= p->maxstacksize)
      return 0;
    FieldValue value;
    switch (op) {
    case OP_RETURN:
    case OP_RETURN1:
      if (op == OP_RETURN) {
        if (b == 0 || c != 0 || TESTARG_k(ins) || a + b - 1 > p->maxstacksize)
          return 0;
        for (unsigned i = 0; i + 1 < b; ++i)
          if (regs[a + i].value == NULL)
            return 0;
      }
      step.action.op = FIELD_COPY;
      step.left = op == OP_RETURN && b == 1 ? &plan->nil : regs[a].value;
      step.out = out;
      return step.left != NULL && addfieldstep(plan, step);
    case OP_MOVE:
      if (b >= p->maxstacksize || regs[b].value == NULL)
        return 0;
      value = regs[b];
      break;
    case OP_LOADK:
      if (GETARG_Bx(ins) >= p->sizek)
        return 0;
      value = (FieldValue){p->k + GETARG_Bx(ins), 1, 1};
      break;
    case OP_LOADI: {
      TValue *literal = fieldtemp(plan);
      if (literal == NULL)
        return 0;
      setivalue(literal, GETARG_sBx(ins));
      value = (FieldValue){literal, 1, 1};
      break;
    }
    case OP_GETUPVAL:
      if (b >= closure->nupvalues)
        return 0;
      value = (FieldValue){closure->upvals[b]->v.p, 1, 0};
      break;
    case OP_LOADTRUE:
    case OP_LOADFALSE:
    case OP_LFALSESKIP:
      value = (FieldValue){op == OP_LOADTRUE ? &plan->yes : &plan->no, 1, 1};
      pc += op == OP_LFALSESKIP;
      break;
    case OP_GETTABUP:
    case OP_GETFIELD: {
      if (op == OP_GETTABUP) {
        if (b >= closure->nupvalues)
          return 0;
        value = (FieldValue){closure->upvals[b]->v.p, 1, 0};
      }
      else {
        if (b >= p->maxstacksize)
          return 0;
        value = regs[b];
      }
      TString *name = shortkey(p, c);
      if (name == NULL || !value.ready || !ttistable(value.value))
        return 0;
      Table *table = hvalue(value.value);
      const TValue *slot = luaH_Hgetshortstr(table, name);
      if (ttisnil(slot))
        return 0;
      if (!value.invariant) {
        step.action.op = FIELD_TABLE;
        step.left = value.value;
        step.guard.table = table;
        if (!addfieldstep(plan, step))
          return 0;
      }
      step.action.op = FIELD_NONNULL;
      step.left = slot;
      if (!addfieldstep(plan, step))
        return 0;
      value = (FieldValue){slot, 1, 0};
      break;
    }
    case OP_EQK:
    case OP_EQI:
    case OP_TEST: {
      int taken = jumpdest(p, pc);
      if (taken < 0 || !regs[a].ready)
        return 0;
      step.left = regs[a].value;
      step.action.op = op == OP_TEST ? FIELD_TRUTH : FIELD_EQUAL;
      if (op == OP_EQK) {
        if (b >= cast_uint(p->sizek))
          return 0;
        step.right = p->k + b;
      }
      else if (op == OP_EQI) {
        TValue *literal = fieldtemp(plan);
        if (literal == NULL)
          return 0;
        setivalue(literal, GETARG_sB(ins));
        step.right = literal;
      }
      int cond = op == OP_TEST ? !l_isfalse(step.left)
                               : fieldequal(step.left, step.right);
      step.guard.condition = cond;
      if (!regs[a].invariant && !addfieldstep(plan, step))
        return 0;
      pc = cond == GETARG_k(ins) ? taken : pc + 1;
      continue;
    }
    case OP_CALL:
      if (b < 2 || c == 0 || a + b > p->maxstacksize ||
          a + c - 1 > p->maxstacksize || !regs[a].ready ||
          !ttislcf(regs[a].value) || fvalue(regs[a].value) != luaB_assert)
        return 0;
      for (unsigned i = 1; i < b; ++i)
        if (regs[a + i].value == NULL)
          return 0;
      step.action.op = FIELD_ASSERT;
      step.left = regs[a].value;
      step.right = regs[a + 1].value;
      if (!addfieldstep(plan, step))
        return 0;
      for (unsigned i = 0; i + 1 < c; ++i)
        regs[a + i] = i + 1 < b ? regs[a + i + 1]
                                : (FieldValue){&plan->nil, 1, 1};
      for (unsigned i = a + c - 1; i < p->maxstacksize; ++i)
        regs[i] = (FieldValue){0};
      continue;
    default:
      if (b >= p->maxstacksize || regs[b].value == NULL)
        return 0;
      step.left = regs[b].value;
      if (op >= OP_ADD) {
        if (c >= p->maxstacksize || regs[c].value == NULL)
          return 0;
        step.right = regs[c].value;
      }
      if (!fieldarith(p, p->code + pc - 1, p->code + p->sizecode, plan, &step))
        return 0;
      step.out = fieldtemp(plan);
      if (step.out == NULL || !addfieldstep(plan, step))
        return 0;
      value = (FieldValue){step.out, 0, 0};
      ++pc;
      break;
    }
    regs[a] = value;
  }
  return 0;
}

static int preparefields(lua_State *L, const LClosure *closure, StkId base,
                         const Instruction *first, unsigned span,
                         unsigned dynamic, FieldPlan *plan) {
  const Proto *p = closure->p;
  for (unsigned pc = 0; pc < span; ++pc) {
    Instruction ins = first[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    FieldStep step = {.pc = pc, .out = s2v(base + a)};
    if (op == OP_SETFIELD || op == OP_GETFIELD || op == OP_GETTABUP) {
      const TValue *receiver = op == OP_GETTABUP ? closure->upvals[b]->v.p
                              : s2v(base + (op == OP_SETFIELD ? a : b));
      int changing = op == OP_GETFIELD && (dynamic & (1u << b));
      if (op == OP_GETTABUP && upisopen(closure->upvals[b])) {
        for (unsigned reg = 0; reg < p->maxstacksize; ++reg)
          if (receiver == s2v(base + reg) && (dynamic & (1u << reg)))
            changing = 1;
      }
      if (changing) {
        step.action.op = FIELD_DYNAMIC_READ;
        step.left = receiver;
        step.right = p->k + c;
        if (!addfieldstep(plan, step))
          return 0;
        continue;
      }
      if (!ttistable(receiver))
        return 0;
      Table *table = hvalue(receiver);
      const TValue *key = p->k + (op == OP_SETFIELD ? b : c);
      const TValue *slot = luaH_Hgetshortstr(table, tsvalue(key));
      if (op == OP_SETFIELD) {
        if (ttisnil(slot))
          return 0;
        step.action.op = FIELD_WRITE;
        step.out = cast(TValue *, slot);
        step.left = TESTARG_k(ins) ? p->k + c : s2v(base + c);
        step.guard.table = table;
      }
      else if (!ttisnil(slot)) {
        step.action.op = FIELD_READ;
        step.left = slot;
      }
      else if (table->metatable == NULL) {
        step.action.op = FIELD_COPY;
        step.left = &plan->nil;
      }
      else {
        const TValue *method =
            luaH_Hgetshortstr(table->metatable, G(L)->tmname[TM_INDEX]);
        if (!ttisLclosure(method))
          return 0;
        const LClosure *handler = clLvalue(method);
        step.action.op = FIELD_CLOSURE;
        step.left = method;
        step.guard.closure = handler;
        if (!addfieldstep(plan, step) ||
            !inlinefield(plan, handler, receiver, key, step.out, pc))
          return 0;
        continue;
      }
    }
    else if (op == OP_GETTABLE) {
      step.action.op = FIELD_INDEX;
      step.left = s2v(base + b);
      step.right = s2v(base + c);
      if (pc + 1 < span) {
        Instruction field = first[pc + 1];
        if (GET_OPCODE(field) == OP_GETFIELD && GETARG_A(field) == a &&
            GETARG_B(field) == a) {
          step.action.op = FIELD_INDEXFIELD;
          step.guard.key = tsvalue(p->k + GETARG_C(field));
          ++pc;
        }
      }
    }
    else if (op == OP_MOVE || op == OP_GETUPVAL) {
      step.action.op = FIELD_COPY;
      step.left = op == OP_GETUPVAL ? closure->upvals[b]->v.p : s2v(base + b);
    }
    else {
      step.left = s2v(base + b);
      if (op >= OP_ADD)
        step.right = s2v(base + c);
      if (!fieldarith(p, first + pc, first + span, plan, &step))
        return 0;
      ++pc;
    }
    if (!addfieldstep(plan, step))
      return 0;
  }
  return 1;
}

/* No allocations or callbacks happen during a prepared region, and writes
 * can only update existing table entries. Every borrowed node is valid
 * until the interpreter resumes, even when a write clears its value. */
l_sinline const TValue *rawshortfield(Table *table, TString *name) {
  if (!isdummy(table)) {
    Node *node = gnode(table, name->hash & (sizenode(table) - 1));
    if (keyisshrstr(node) && keystrval(node) == name)
      return gval(node);
  }
  return luaH_Hgetshortstr(table, name);
}

l_sinline int runfieldstep(lua_State *L, const FieldStep *step, FieldOp op) {
  const TValue *left = step->left, *right = step->right;
  TValue *out = step->out;
  switch (op) {
  case FIELD_READ:
    if (ttisnil(left))
      return 0;
    /* fall through */
  case FIELD_COPY:
    setobj(L, out, left);
    return 1;
  case FIELD_WRITE:
    if (ttisnil(out))
      return 0;
    setobj(L, out, left);
    luaC_barrierback(L, obj2gco(step->guard.table), left);
    return 1;
  case FIELD_INDEX: {
    if (!ttistable(left) || !ttisinteger(right))
      return 0;
    Table *table = hvalue(left);
    lua_Unsigned index = l_castS2U(ivalue(right)) - 1;
    if (index >= table->asize || tagisempty(*getArrTag(table, index)))
      return 0;
    arr2obj(table, index, out);
    return 1;
  }
  case FIELD_INDEXFIELD: {
    if (!ttistable(left) || !ttisinteger(right))
      return 0;
    Table *table = hvalue(left);
    lua_Unsigned index = l_castS2U(ivalue(right)) - 1;
    if (index >= table->asize || *getArrTag(table, index) != ctb(LUA_VTABLE))
      return 0;
    Table *row = gco2t(getArrVal(table, index)->gc);
    const TValue *slot = rawshortfield(row, step->guard.key);
    if (ttisnil(slot))
      return 0;
    setobj(L, out, slot);
    return 1;
  }
  case FIELD_DYNAMIC_READ: {
    if (!ttistable(left))
      return 0;
    const TValue *slot = luaH_Hgetshortstr(hvalue(left), tsvalue(right));
    if (ttisnil(slot))
      return 0;
    setobj(L, out, slot);
    return 1;
  }
  case FIELD_NONNULL:
    return !ttisnil(left);
  case FIELD_TABLE:
    return ttistable(left) && hvalue(left) == step->guard.table;
  case FIELD_CLOSURE:
    return ttisLclosure(left) && clLvalue(left) == step->guard.closure;
  case FIELD_ASSERT:
    return ttislcf(left) && fvalue(left) == luaB_assert && !l_isfalse(right);
  case FIELD_EQUAL:
    return fieldequal(left, right) == step->guard.condition;
  case FIELD_TRUTH:
    return (!l_isfalse(left)) == step->guard.condition;
  default:
    if (!ttisinteger(left) || !ttisinteger(right))
      return 0;
    switch (op) {
    case FIELD_ADD:
      setivalue(out, intop(+, ivalue(left), ivalue(right)));
      return 1;
    case FIELD_SUB:
      setivalue(out, intop(-, ivalue(left), ivalue(right)));
      return 1;
    case FIELD_MUL:
      setivalue(out, intop(*, ivalue(left), ivalue(right)));
      return 1;
    default:
      lua_assert(0);
      return 0;
    }
  }
}

typedef struct FieldAffine {
  lua_Unsigned state, index, offset;
  const TValue *object;
} FieldAffine;

/* A value read before any write to its slot crosses the backedge. The plan
 * can eliminate a loop with one such dependency, plus its numeric index. */
static int fieldoperand(const FieldPlan *plan, const FieldAffine *values,
                        unsigned at, const TValue *slot, const TValue *index,
                        const TValue *remaining, TValue **carried,
                        FieldAffine *out) {
  for (unsigned j = at; j > 0; --j) {
    if (slot == plan->steps[j - 1].out) {
      *out = values[j - 1];
      return 1;
    }
  }
  if (slot == remaining)
    return 0;
  if (slot == index) {
    *out = (FieldAffine){.index = 1};
    return 1;
  }
  for (unsigned j = at; j < plan->count; ++j) {
    if (slot == plan->steps[j].out) {
      if (!ttisinteger(slot) || (*carried != NULL && *carried != slot))
        return 0;
      *carried = plan->steps[j].out;
      *out = (FieldAffine){.state = 1};
      return 1;
    }
  }
  *out = ttisinteger(slot) ? (FieldAffine){.offset = l_castS2U(ivalue(slot))}
                         : (FieldAffine){.object = slot};
  return 1;
}

/* Compose (x, i) -> (a*x + b*i + c, i + stride) in Lua's wrapping integer
 * ring. At most one iteration per bit of the trip count is needed. */
static lua_Unsigned advancefield(FieldAffine form, lua_Unsigned x,
                                 lua_Unsigned i, lua_Unsigned stride,
                                 lua_Unsigned count) {
  lua_Unsigned a = form.state, b = form.index, c = form.offset;
  if (a == 1) {
    lua_Unsigned pairs = (count & 1) ? count * (count / 2)
                                     : (count / 2) * (count - 1);
    return x + count * (b * i + c) + pairs * b * stride;
  }
  while (count != 0) {
    if (count & 1) {
      x = a * x + b * i + c;
      i += stride;
    }
    count >>= 1;
    c += a * c + b * stride;
    b += a * b;
    a *= a;
    stride += stride;
  }
  return x;
}

static int foldfields(lua_State *L, const FieldPlan *plan, TValue *remaining,
                      TValue *index, lua_Integer delta, lua_Unsigned extra) {
  FieldAffine values[SERIAL_FIELD_STEPS];
  FieldAffine recurrence = {0};
  TValue *carried = NULL;
  for (unsigned j = 0; j < plan->count; ++j) {
    const FieldStep *step = plan->steps + j;
    FieldOp op = step->action.op;
    if (op != FIELD_COPY && op != FIELD_READ && op != FIELD_DYNAMIC_READ &&
        op != FIELD_ADD && op != FIELD_SUB && op != FIELD_MUL)
      return 0;
    FieldAffine left, right;
    if (!fieldoperand(plan, values, j, step->left, index, remaining, &carried,
                      &left))
      return 0;
    if (op == FIELD_DYNAMIC_READ) {
      if (left.object == NULL || !ttistable(left.object))
        return 0;
      const TValue *slot = rawshortfield(hvalue(left.object), tsvalue(step->right));
      if (ttisnil(slot))
        return 0;
      left = ttisinteger(slot) ? (FieldAffine){.offset = l_castS2U(ivalue(slot))}
                              : (FieldAffine){.object = slot};
    }
    else if (op == FIELD_READ && ttisnil(step->left))
      return 0;
    else if (op >= FIELD_ADD) {
      if (!fieldoperand(plan, values, j, step->right, index, remaining, &carried,
                        &right) || left.object != NULL || right.object != NULL)
        return 0;
      if (op == FIELD_MUL) {
        if (right.state != 0 || right.index != 0) {
          FieldAffine swap = right;
          right = left;
          left = swap;
        }
        if (right.state != 0 || right.index != 0)
          return 0;
        left.state *= right.offset;
        left.index *= right.offset;
        left.offset *= right.offset;
      }
      else if (op == FIELD_ADD) {
        left.state += right.state;
        left.index += right.index;
        left.offset += right.offset;
      }
      else {
        left.state -= right.state;
        left.index -= right.index;
        left.offset -= right.offset;
      }
    }
    values[j] = left;
  }
  if (carried != NULL) {
    for (unsigned j = plan->count; j > 0; --j) {
      if (plan->steps[j - 1].out == carried) {
        recurrence = values[j - 1];
        break;
      }
    }
    if (recurrence.object != NULL)
      return 0;
  }
  lua_Unsigned first = l_castS2U(ivalue(index));
  lua_Unsigned stride = l_castS2U(delta);
  lua_Unsigned last = first + stride * extra;
  lua_Unsigned prior = carried == NULL ? 0 :
      advancefield(recurrence, l_castS2U(ivalue(carried)), first, stride, extra);
  if (L->hookmask != 0)
    return 0;
  /* Reconstruct every written slot at the last iteration. The fixed values
   * point to inputs unmodified by the region, never to its local outputs. */
  for (unsigned j = 0; j < plan->count; ++j) {
    const FieldAffine *value = values + j;
    TValue *out = plan->steps[j].out;
    if (value->object != NULL) {
      setobj(L, out, value->object);
    }
    else {
      setivalue(out, l_castU2S(value->state * prior + value->index * last +
                              value->offset));
    }
  }
  chgivalue(index, l_castU2S(last));
  chgivalue(remaining, 0);
  return 1;
}

const Instruction *serialfieldloop(lua_State *L, CallInfo *ci, const Proto *p,
                                   StkId base, const Instruction *first) {
  unsigned dynamic;
  unsigned span = fieldspan(p, first, &dynamic);
  if (span == 0 || L->hookmask != 0 || getCcalls(L) >= LUAI_MAXCCALLS - 2)
    return first;
  StkId counter = base + GETARG_A(first[-1]);
  TValue *remaining = s2v(counter), *index = s2v(counter + 2);
  lua_Unsigned extra = l_castS2U(ivalue(remaining));
  if (extra < 3)
    return first;
  lua_Integer delta = ivalue(s2v(counter + 1));

  FieldPlan plan;
  plan.count = plan.used = 0;
  setnilvalue(&plan.nil);
  setbtvalue(&plan.yes);
  setbfvalue(&plan.no);
  if (!preparefields(L, clLvalue(s2v(ci->func.p)), base, first, span, dynamic,
                     &plan))
    return first;
  if (extra >= 63 && foldfields(L, &plan, remaining, index, delta, extra)) {
    const Instruction *after = first + span + 1;
    ci->u.l.savedpc = after;
    return after;
  }

  /* Replace each opcode with its handler offset in the current plan.
   * A terminating descriptor dispatches to the loop backedge. */
#define FIELD_LABEL(op) [op] = &&op##_entry - &&iteration,
  static const int offsets[] = { FIELD_OPERATIONS(FIELD_LABEL) };
#undef FIELD_LABEL
  for (unsigned i = 0; i < plan.count; ++i) {
    FieldStep *step = plan.steps + i;
    step->action.dispatch = offsets[step->action.op];
  }
  plan.steps[plan.count].action.dispatch = &&backedge - &&iteration;

  const Instruction *next = first;
  const FieldStep *step;
iteration:
  if (L->hookmask != 0)
    goto exit;
  step = plan.steps;
#define DISPATCH_FIELD() goto *(&&iteration + step->action.dispatch)
  DISPATCH_FIELD();
#define FIELD_HANDLER(op)                                                      \
  op##_entry:                                                                  \
    if (!runfieldstep(L, step, op))                                             \
      goto failed;                                                             \
    ++step;                                                                    \
    DISPATCH_FIELD();
  FIELD_OPERATIONS(FIELD_HANDLER)
#undef FIELD_HANDLER
#undef DISPATCH_FIELD
backedge:
  if (extra != 0) {
    --extra;
    chgivalue(index, intop(+, ivalue(index), delta));
    chgivalue(remaining, l_castU2S(extra));
    goto iteration;
  }
  next = first + span + 1;
  goto exit;
failed:
  next = first + step->pc;
exit:
  ci->u.l.savedpc = next;
  return next;
}

#undef FIELD_OPERATIONS

#else

int serialfieldcandidate(const Proto *p, const Instruction *first) {
  (void)p;
  (void)first;
  return 0;
}

const Instruction *serialfieldloop(lua_State *L, CallInfo *ci, const Proto *p,
                                   StkId base, const Instruction *first) {
  (void)L;
  (void)ci;
  (void)p;
  (void)base;
  return first;
}

#endif
