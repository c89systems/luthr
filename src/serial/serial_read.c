#define LUA_CORE

#include "lprefix.h"

#include "ldebug.h"
#include "ldo.h"
#include "lgc.h"
#include "lopcodes.h"
#include "lstate.h"
#include "ltable.h"
#include "lvm.h"
#include "serial_read.h"

enum {
  READ_NUMERIC = 1,
  READ_NATIVE_ONLY = 2,
  SCALAR_RESULT = SERIAL_REGISTERS + 1
};

static int initialized(unsigned regs, unsigned index) {
  return index < SERIAL_REGISTERS && (regs & (1u << index)) != 0;
}

static int arithmetic(OpCode op) { return (op >= OP_ADDI && op <= OP_SHR); }

static int guardedbinary(OpCode op) {
  return op == OP_ADDI || (op >= OP_ADDK && op <= OP_MODK) ||
         (op >= OP_ADD && op <= OP_MOD);
}

static int portablebinary(OpCode op) {
  return guardedbinary(op) || (op >= OP_BANDK && op <= OP_BXORK) ||
         (op >= OP_BAND && op <= OP_BXOR);
}

static int numericoperands(const Proto *p, Instruction i, unsigned regs) {
  OpCode op = GET_OPCODE(i);
  unsigned c = GETARG_C(i);
  if (!initialized(regs, GETARG_B(i)))
    return 0;
  if (op >= OP_ADD)
    return initialized(regs, c) ? OP_MMBIN : 0;
  if (op >= OP_ADDK && op <= OP_BXORK)
    return c < cast_uint(p->sizek) && ttisnumber(&p->k[c]) ? OP_MMBINK : 0;
  return OP_MMBINI;
}

static int readlength(const Proto *p, lu_byte *steps, int *numeric) {
  if (isvararg(p) || p->maxstacksize > SERIAL_REGISTERS ||
      p->numparams > p->maxstacksize)
    return -1;
  unsigned regs = (1u << p->numparams) - 1;
  for (int pc = 0; pc < p->sizecode && pc < SERIAL_INSTRUCTIONS; ++pc) {
    Instruction i = p->code[pc];
    unsigned a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i);
    OpCode op = GET_OPCODE(i);
    ++*steps;
    if (op == OP_RETURN0)
      return pc + 1;
    if (a >= p->maxstacksize)
      return -1;
    if (arithmetic(op)) {
      *numeric |= READ_NUMERIC;
      if (!portablebinary(op))
        *numeric |= READ_NATIVE_ONLY;
      int companion = numericoperands(p, i, regs);
      if (companion == 0 || pc + 1 >= p->sizecode ||
          cast_int(GET_OPCODE(p->code[pc + 1])) != companion)
        return -1;
      ++pc; /* successful arithmetic skips its metamethod instruction */
      regs |= 1u << a;
      continue;
    }
    switch (op) {
    case OP_UNM:
    case OP_BNOT:
      *numeric |= READ_NUMERIC;
      /* fall through */
    case OP_MOVE:
      if (!initialized(regs, b))
        return -1;
      break;
    case OP_GETUPVAL:
      if (b >= cast_uint(p->sizeupvalues))
        return -1;
      break;
    case OP_GETTABUP:
      if (b >= cast_uint(p->sizeupvalues) || c >= cast_uint(p->sizek) ||
          !ttisshrstring(&p->k[c]))
        return -1;
      break;
    case OP_GETFIELD:
      if (!initialized(regs, b) || c >= cast_uint(p->sizek) ||
          !ttisshrstring(&p->k[c]))
        return -1;
      break;
    case OP_GETTABLE:
      if (!initialized(regs, b) || !initialized(regs, c))
        return -1;
      break;
    case OP_GETI:
      if (!initialized(regs, b))
        return -1;
      break;
    case OP_LOADK:
      if (GETARG_Bx(i) >= p->sizek)
        return -1;
      break;
    case OP_LOADI:
    case OP_LOADF:
    case OP_LOADTRUE:
    case OP_LOADFALSE:
      break;
    case OP_RETURN:
      if (b == 0 || c != 0 || TESTARG_k(i) || a + b - 1 > p->maxstacksize)
        return -1;
      for (unsigned j = 0; j + 1 < b; ++j)
        if (!initialized(regs, a + j))
          return -1;
      return pc + 1;
    case OP_RETURN1:
      return initialized(regs, a) ? pc + 1 : -1;
    default:
      return -1;
    }
    regs |= 1u << a;
  }
  return -1;
}

static int target(const Proto *p, int jump) {
  if (jump >= p->sizecode || GET_OPCODE(p->code[jump]) != OP_JMP)
    return -1;
  int next = jump + 1 + GETARG_sJ(p->code[jump]);
  return next > jump && next < p->sizecode ? next : -1;
}

static void edge(unsigned *reachable, unsigned *inputs, int pc, unsigned regs) {
  unsigned bit = 1u << pc;
  if (*reachable & bit)
    inputs[pc] &= regs;
  else {
    *reachable |= bit;
    inputs[pc] = regs;
  }
}

/* Mark the forward paths that can complete without a call, stack growth,
 * or a change to Lua state. Unsupported successors remain interpreter exits. */
static unsigned guardedspan(const Proto *p) {
  if (isvararg(p) || p->maxstacksize > SERIAL_REGISTERS ||
      p->numparams > p->maxstacksize || p->sizecode < 2 ||
      p->sizecode > SERIAL_INSTRUCTIONS)
    return 0;
  unsigned inputs[SERIAL_INSTRUCTIONS];
  unsigned reachable = 1, safe = 0;
  int returns = 0;
  inputs[0] = (1u << p->numparams) - 1;
  for (int pc = 0; pc < p->sizecode; ++pc) {
    unsigned bit = 1u << pc;
    if (!(reachable & bit))
      continue;
    unsigned regs = inputs[pc];
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins);
    int next = pc + 1;
    if (op == OP_RETURN0 || (op == OP_RETURN1 && initialized(regs, a))) {
      safe |= bit;
      returns = 1;
      continue;
    }
    if (op == OP_JMP) {
      next = target(p, pc);
    } else if (op == OP_EQI || op == OP_TEST) {
      int taken = target(p, next);
      if (taken < 0 || !initialized(regs, a))
        continue;
      edge(&reachable, inputs, taken, regs);
      ++next;
    } else {
      if (a >= p->maxstacksize)
        continue;
      if (guardedbinary(op)) {
        int companion = numericoperands(p, ins, regs);
        if (companion == 0 || next >= p->sizecode ||
            cast_int(GET_OPCODE(p->code[next])) != companion)
          continue;
        ++next;
      } else if (op != OP_LOADI && op != OP_LOADTRUE && op != OP_LOADFALSE &&
                 !(op == OP_MOVE && initialized(regs, b)) &&
                 !(op == OP_LOADK && GETARG_Bx(ins) < p->sizek))
        continue;
      regs |= 1u << a;
    }
    if (next < 0 || next >= p->sizecode)
      continue;
    safe |= bit;
    edge(&reachable, inputs, next, regs);
  }
  return returns ? safe : 0;
}

/* A compiled callback may write captures and branch forward. Require
** initialized operands on every incoming edge. Reads of a modified capture
** use the interpreter, as do reads through aliased captures at runtime. */
static unsigned effectspan(const Proto *p) {
  if (isvararg(p) || p->maxstacksize > SERIAL_EFFECT_REGISTERS ||
      p->numparams > p->maxstacksize || p->sizeupvalues == 0 ||
      p->sizeupvalues > SERIAL_EFFECT_CAPTURES || p->sizecode == 0 ||
      p->sizecode > SERIAL_INSTRUCTIONS)
    return 0;
  unsigned inputs[SERIAL_INSTRUCTIONS];
  unsigned reachable = 1, written = 0, companion_bits = 0;
  inputs[0] = (1u << p->numparams) - 1;
  for (int pc = 0; pc < p->sizecode; ++pc) {
    unsigned bit = 1u << pc;
    if (!(reachable & bit))
      continue;
    unsigned regs = inputs[pc];
    Instruction i = p->code[pc];
    OpCode op = GET_OPCODE(i);
    unsigned a = GETARG_A(i), b = GETARG_B(i);
    int next = pc + 1;
    if (companion_bits & bit)
      return 0;
    if (op == OP_RETURN0)
      continue;
    if (op == OP_JMP) {
      next = target(p, pc);
      if (next < 0)
        return 0;
    } else if (a >= p->maxstacksize) {
      return 0;
    } else if (arithmetic(op)) {
      int companion = numericoperands(p, i, regs);
      if (companion == 0 || next >= p->sizecode ||
          cast_int(GET_OPCODE(p->code[next])) != companion)
        return 0;
      companion_bits |= 1u << next;
      ++next;
      regs |= 1u << a;
    } else {
      switch (op) {
      case OP_GETUPVAL:
        if (b >= cast_uint(p->sizeupvalues) || (written & (1u << b)))
          return 0;
        regs |= 1u << a;
        break;
      case OP_SETUPVAL:
        if (b >= cast_uint(p->sizeupvalues) || !initialized(regs, a))
          return 0;
        written |= 1u << b;
        break;
      case OP_EQK: {
        int branch = target(p, next);
        if (!initialized(regs, a) || b >= cast_uint(p->sizek) ||
            (!ttisnil(p->k + b) && !ttisboolean(p->k + b)) || branch < 0)
          return 0;
        companion_bits |= 1u << next;
        edge(&reachable, inputs, branch, regs);
        ++next;
        break;
      }
      case OP_MOVE:
      case OP_LEN:
      case OP_UNM:
      case OP_BNOT:
        if (!initialized(regs, b))
          return 0;
        /* fall through */
      case OP_LOADI:
      case OP_LOADTRUE:
      case OP_LOADFALSE:
        regs |= 1u << a;
        break;
      default:
        return 0;
      }
    }
    if (next >= p->sizecode)
      return 0;
    edge(&reachable, inputs, next, regs);
  }
  return written != 0 ? reachable : 0;
}

static int scalarresult(const Proto *p, int length) {
  if (length != 2 && length != 3)
    return 0;
  Instruction last = p->code[length - 1];
  if (GET_OPCODE(last) != OP_RETURN1 || GETARG_A(last) != GETARG_A(p->code[0]))
    return 0;
  OpCode op = GET_OPCODE(p->code[0]);
  return length == 2 ? op == OP_UNM || op == OP_BNOT : portablebinary(op);
}

void serialreadprepare(lua_State *L, Proto *p) {
  SerialProto *proto = cast(SerialProto *, p);
  proto->hook_steps = 0;
  int numeric = 0;
  int length = readlength(p, &proto->hook_steps, &numeric);
  int scalar = scalarresult(p, length);
  proto->native =
      length > 0 && numeric && !scalar ? serialcompile(L, p, length, 0) : NULL;
  proto->read_length =
      cast(ls_byte,
           (numeric & READ_NATIVE_ONLY) && proto->native == NULL ? -1 : length);
  proto->result_register = scalar ? SCALAR_RESULT : 0;
  if (length == 1 && GET_OPCODE(p->code[0]) == OP_RETURN1)
    proto->result_register = GETARG_A(p->code[0]) + 1;
  proto->native_lookup = 0;
  if (length > 1 && numeric == 0) {
    proto->native = serialcompilelookup(L, p, length);
    proto->native_lookup = proto->native != NULL;
  }
  if (length < 0) {
    proto->guarded_reads = guardedspan(p);
    proto->arithmetic_body = serialarithmeticprepare(p, &proto->record_body);
    unsigned reachable = effectspan(p);
    if (reachable != 0) {
      proto->native = serialcompile(L, p, p->sizecode, reachable);
      if (proto->native != NULL)
        proto->read_length = SERIAL_WRITES_CAPTURES;
    }
    if (proto->native == NULL) {
      SerialCallback *callback = serialcallbackprepare(L, p);
      if (callback != NULL) {
        proto->callback = callback;
        proto->callback_size =
            cast(unsigned short, serialcallbacksize(callback));
        proto->read_length = SERIAL_WRITES_CAPTURES;
        return;
      }
      proto->native = serialcompileloop(L, p, &proto->loop_body);
    }
  }
}

/* A failed guard leaves the operands intact for coercion, metamethods and
 * ordinary VM error handling. Scratch results are local to the call. */
l_sinline int integerresult(Instruction ins, const TValue *left,
                            const TValue *right, TValue *result) {
  OpCode op = GET_OPCODE(ins);
  if (!ttisinteger(left))
    return 0;
  lua_Integer a = ivalue(left), b, value;
  if (op == OP_ADDI) {
    setivalue(result, intop(+, a, GETARG_sC(ins)));
    return 1;
  }
  if (op == OP_UNM || op == OP_BNOT) {
    setivalue(result, op == OP_UNM ? intop(-, 0, a) : intop(^, a, -1));
    return 1;
  }
  if (!ttisinteger(right))
    return 0;
  b = ivalue(right);
  switch (op) {
  case OP_ADD:
  case OP_ADDK:
    value = intop(+, a, b);
    break;
  case OP_SUB:
  case OP_SUBK:
    value = intop(-, a, b);
    break;
  case OP_MUL:
  case OP_MULK:
    value = intop(*, a, b);
    break;
  case OP_MOD:
  case OP_MODK:
    if (b == 0)
      return 0;
    if (b > 0 && (b & (b - 1)) == 0)
      value = intop(&, a, b - 1);
    else
      value = b == -1 ? 0 : a % b;
    if (value != 0 && (value ^ b) < 0)
      value += b;
    break;
  case OP_BAND:
  case OP_BANDK:
    value = intop(&, a, b);
    break;
  case OP_BOR:
  case OP_BORK:
    value = intop(|, a, b);
    break;
  case OP_BXOR:
  case OP_BXORK:
    value = intop(^, a, b);
    break;
  default:
    return 0;
  }
  setivalue(result, value);
  return 1;
}

static int guardedarith(const Proto *p, Instruction ins, TValue *regs) {
  OpCode op = GET_OPCODE(ins);
  unsigned c = GETARG_C(ins);
  const TValue *right = op >= OP_ADD && op <= OP_SHR      ? regs + c
                        : op >= OP_ADDK && op <= OP_BXORK ? p->k + c
                                                          : NULL;
  return integerresult(ins, regs + GETARG_B(ins), right, regs + GETARG_A(ins));
}

static __attribute__((noinline)) int scalarread(const Proto *p, StkId args,
                                                TValue *result) {
  Instruction ins = p->code[0];
  OpCode op = GET_OPCODE(ins);
  unsigned c = GETARG_C(ins);
  const TValue *right = op >= OP_ADD && op <= OP_SHR      ? s2v(args + c)
                        : op >= OP_ADDK && op <= OP_BXORK ? p->k + c
                                                          : NULL;
  return integerresult(ins, s2v(args + GETARG_B(ins)), right, result);
}

static int guardedread(const SerialProto *proto, StkId args, TValue *result) {
  const Proto *p = &proto->base;
  TValue regs[SERIAL_REGISTERS];
  for (unsigned i = 0; i < p->numparams; ++i)
    regs[i] = *s2v(args + i);
  for (int pc = 0; proto->guarded_reads & (1u << pc);) {
    Instruction ins = p->code[pc++];
    unsigned a = GETARG_A(ins);
    OpCode op = GET_OPCODE(ins);
    switch (op) {
    case OP_RETURN0:
      return 0;
    case OP_RETURN1:
      *result = regs[a];
      return 1;
    case OP_MOVE:
      regs[a] = regs[GETARG_B(ins)];
      break;
    case OP_LOADK:
      regs[a] = p->k[GETARG_Bx(ins)];
      break;
    case OP_LOADI:
      setivalue(regs + a, GETARG_sBx(ins));
      break;
    case OP_LOADTRUE:
      setbtvalue(regs + a);
      break;
    case OP_LOADFALSE:
      setbfvalue(regs + a);
      break;
    case OP_JMP:
      pc += GETARG_sJ(ins);
      break;
    case OP_EQI:
    case OP_TEST: {
      int cond = op == OP_TEST ? !l_isfalse(regs + a)
                               : ttisinteger(regs + a) &&
                                     ivalue(regs + a) == GETARG_sB(ins);
      if (op == OP_EQI && ttisfloat(regs + a))
        cond = luai_numeq(fltvalue(regs + a), cast_num(GETARG_sB(ins)));
      if (cond == GETARG_k(ins))
        pc += GETARG_sJ(p->code[pc]);
      ++pc;
      break;
    }
    default:
      if (!guardedarith(p, ins, regs))
        return -1;
      ++pc;
      break;
    }
  }
  return -1;
}

int serialprotected(lua_State *L, StkId callee, StkId dest, int wanted) {
  if (L->top.p == callee || !ttisLclosure(s2v(callee)) || L->hookmask != 0 ||
      L->tbclist.p >= dest || getCcalls(L) >= LUAI_MAXCCALLS - 2)
    return -1;
  LClosure *closure = clLvalue(s2v(callee));
  const SerialProto *proto = cast(const SerialProto *, closure->p);
  int nargs = cast_int(L->top.p - (callee + 1));
  if (nargs != proto->base.numparams)
    return -1;

  TValue result;
  int count;
  if (proto->guarded_reads != 0)
    count = guardedread(proto, callee + 1, &result);
  else if (proto->result_register == SCALAR_RESULT) {
    if (!scalarread(&proto->base, callee + 1, &result))
      return -1;
    count = 1;
  } else if (proto->result_register != 0) {
    result = *s2v(callee + proto->result_register);
    count = 1;
  } else
    return -1;
  if (count < 0 || L->hookmask != 0)
    return -1;
  ++count; /* the success flag precedes the closure's results */
  if (wanted == LUA_MULTRET)
    wanted = count;
  if (L->stack_last.p - dest < wanted)
    return -1;
  if (wanted > 0) {
    setbtvalue(s2v(dest));
    int i = 1;
    if (count == 2 && wanted >= 2) {
      setobj2s(L, dest + i, &result);
      ++i;
    }
    for (; i < wanted; ++i)
      setnilvalue2s(dest + i);
  }
  L->top.p = dest + wanted;
  return wanted;
}

/* Probe raw table storage. A miss can call __index on the ordinary path. */
l_sinline int finishread(Table *table, lu_byte tag, TValue *target) {
  if (!tagisempty(tag))
    return 1;
  if (table->metatable != NULL)
    return 0;
  setnilvalue(target);
  return 1;
}

static int evalreads(LClosure *closure, StkId args, int length, TValue *regs,
                     unsigned *first) {
  const Proto *p = closure->p;
  for (unsigned i = 0; i < p->numparams; ++i)
    regs[i] = *s2v(args + i);
  for (int pc = 0; pc < length; ++pc) {
    Instruction i = p->code[pc];
    unsigned a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i);
    const TValue *receiver, *key;
    Table *table;
    lu_byte tag;
    OpCode op = GET_OPCODE(i);
    switch (op) {
    case OP_MOVE:
      regs[a] = regs[b];
      break;
    case OP_LOADK:
      regs[a] = p->k[GETARG_Bx(i)];
      break;
    case OP_LOADI:
      setivalue(regs + a, GETARG_sBx(i));
      break;
    case OP_LOADF:
      setfltvalue(regs + a, cast_num(GETARG_sBx(i)));
      break;
    case OP_LOADTRUE:
      setbtvalue(regs + a);
      break;
    case OP_LOADFALSE:
      setbfvalue(regs + a);
      break;
    case OP_GETUPVAL:
      regs[a] = *closure->upvals[b]->v.p;
      break;
    case OP_GETTABUP:
    case OP_GETFIELD:
      receiver = op == OP_GETTABUP ? closure->upvals[b]->v.p : regs + b;
      if (!ttistable(receiver))
        return -1;
      table = hvalue(receiver);
      tag = luaH_getshortstr(table, tsvalue(&p->k[c]), regs + a);
      if (!finishread(table, tag, regs + a))
        return -1;
      break;
    case OP_GETTABLE:
    case OP_GETI:
      receiver = regs + b;
      if (!ttistable(receiver))
        return -1;
      table = hvalue(receiver);
      key = op == OP_GETTABLE ? regs + c : NULL;
      if (key == NULL || ttisinteger(key)) {
        lua_Integer index = key == NULL ? c : ivalue(key);
        luaH_fastgeti(table, index, regs + a, tag);
      } else
        tag = luaH_get(table, key, regs + a);
      if (!finishread(table, tag, regs + a))
        return -1;
      break;
    case OP_RETURN0:
      *first = 0;
      return 0;
    case OP_RETURN1:
      *first = a;
      return 1;
    case OP_RETURN:
      *first = a;
      return cast_int(b) - 1;
    default:
      if (!guardedarith(p, i, regs))
        return -1;
      pc += arithmetic(op); /* successful binary operations skip MMBIN* */
      break;
    }
  }
  return -1;
}

static int commitresults(lua_State *L, StkId func, int mask, int steps,
                         int wanted, int count, const TValue *values) {
  if (L->hookmask != mask || (mask != 0 && L->hookcount <= steps))
    return 0;
  if (wanted == LUA_MULTRET)
    wanted = count;
  if (L->stack_last.p - func < wanted)
    return 0;
  if (mask != 0) {
    L->hookcount -= steps;
    CallInfo *ci = L->ci;
    L->oldpc = isLua(ci) ? pcRel(ci->u.l.savedpc, ci_func(ci)->p) : 0;
  }
  if (wanted == 1 && count == 1) {
    setobj2s(L, func, values);
    L->top.p = func + 1;
    return 1;
  }
  int i = 0;
  for (; i < count && i < wanted; ++i)
    setobj2s(L, func + i, values + i);
  for (; i < wanted; ++i)
    setnilvalue2s(func + i);
  L->top.p = func + wanted;
  return 1;
}

static __attribute__((noinline)) int
readspan(lua_State *L, LClosure *closure, StkId func, int mask, int wanted) {
  const SerialProto *proto = cast(const SerialProto *, closure->p);
  TValue regs[SERIAL_REGISTERS];
  unsigned first;
  int count = evalreads(closure, func + 1, proto->read_length, regs, &first);
  return count >= 0 && commitresults(L, func, mask, proto->hook_steps, wanted,
                                     count, regs + first);
}

int seriallookupresults(lua_State *L, StkId func, int mask, int wanted,
                        unsigned count_and_steps, const TValue *values) {
  return commitresults(L, func, mask, count_and_steps >> 8, wanted,
                       count_and_steps & 0xff, values);
}

int serialread(lua_State *L, LClosure *closure, StkId func, int nargs,
               int wanted) {
  int mask = L->hookmask;
  if (l_unlikely(
          (mask & ~LUA_MASKCOUNT) || L->tbclist.p >= func ||
          getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
          (wanted != LUA_MULTRET && cast_uint(wanted) > SERIAL_REGISTERS)))
    return 0;
  SerialProto *proto = cast(SerialProto *, closure->p);
  if (nargs != proto->base.numparams)
    return 0;
  if (mask != 0 && L->hookcount <= proto->hook_steps)
    return 0;
  if (proto->result_register == SCALAR_RESULT) {
    TValue value;
    Instruction ins = proto->base.code[0];
    if (GET_OPCODE(ins) == OP_ADDI) {
      if (!integerresult(ins, s2v(func + 1 + GETARG_B(ins)), NULL, &value))
        return 0;
    } else if (!scalarread(&proto->base, func + 1, &value))
      return 0;
    return commitresults(L, func, mask, proto->hook_steps, wanted, 1, &value);
  }
  if (proto->native != NULL) {
    if (proto->native_lookup)
      return cast(SerialLookup, proto->native)(L, closure, func, mask, wanted) ||
             readspan(L, closure, func, mask, wanted);
    TValue value;
    return proto->native(func + 1, &value) &&
           commitresults(L, func, mask, proto->hook_steps, wanted, 1, &value);
  }
  if (proto->result_register != 0)
    return commitresults(L, func, mask, proto->hook_steps, wanted, 1,
                         s2v(func + proto->result_register));
  return readspan(L, closure, func, mask, wanted);
}

int serialwrite(lua_State *L, LClosure *closure, StkId func, int nargs,
                int wanted) {
  const SerialProto *proto = cast(const SerialProto *, closure->p);
  if (proto->callback_size != 0)
    return serialcallbackrun(L, closure, func, nargs, wanted);
  if (L->hookmask != 0 || nargs != proto->base.numparams ||
      L->tbclist.p >= func || getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      (wanted != LUA_MULTRET && cast_uint(wanted) > SERIAL_REGISTERS) ||
      L->stack_last.p - func < wanted)
    return 0;
  TValue pending[SERIAL_EFFECT_CAPTURES];
  unsigned result =
      cast(SerialEffects, proto->native)(func + 1, pending, closure);
  if (result == 0 || L->hookmask != 0)
    return 0;
  unsigned changed = result >> 2;
  while (changed != 0) {
    unsigned index = cast_uint(__builtin_ctz(changed));
    UpVal *capture = closure->upvals[index];
    const TValue *value = &pending[index];
    setobj(L, capture->v.p, value);
    luaC_barrier(L, capture, value);
    changed &= changed - 1;
  }
  if (wanted == LUA_MULTRET)
    wanted = 0;
  for (int i = 0; i < wanted; ++i)
    setnilvalue2s(func + i);
  L->top.p = func + wanted;
  return 1;
}
