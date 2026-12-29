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

static int initialized(unsigned regs, unsigned index) {
  return index < SERIAL_REGISTERS && (regs & (1u << index)) != 0;
}

static int arithmetic(OpCode op) { return (op >= OP_ADDI && op <= OP_SHR); }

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

static int readlength(const Proto *p, lu_byte *steps, int *uses_numeric) {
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
      *uses_numeric = 1;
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
      *uses_numeric = 1;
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

void serialreadprepare(lua_State *L, Proto *p) {
  SerialProto *proto = cast(SerialProto *, p);
  proto->hook_steps = 0;
  int uses_numeric = 0;
  int length = readlength(p, &proto->hook_steps, &uses_numeric);
  proto->native = uses_numeric ? serialcompile(L, p, length, 0) : NULL;
  proto->read_length =
      cast(ls_byte, (!uses_numeric || proto->native != NULL) ? length : -1);
  proto->result_register = length == 1 && GET_OPCODE(p->code[0]) == OP_RETURN1
                               ? GETARG_A(p->code[0]) + 1
                               : 0;
  if (length < 0) {
    proto->integer_body = serialintegerprepare(p);
    unsigned reachable = effectspan(p);
    if (reachable != 0) {
      proto->native = serialcompile(L, p, p->sizecode, reachable);
      if (proto->native != NULL)
        proto->read_length = SERIAL_WRITES_CAPTURES;
    }
    if (proto->native == NULL)
      proto->native = serialcompileloop(L, p, &proto->loop_body);
  }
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
      return -1;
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
  int i = 0;
  for (; i < count && i < wanted; ++i)
    setobj2s(L, func + i, values + i);
  for (; i < wanted; ++i)
    setnilvalue2s(func + i);
  L->top.p = func + wanted;
  return 1;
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
  int length = proto->read_length;
  if (mask != 0 && L->hookcount <= proto->hook_steps)
    return 0;
  if (proto->native != NULL) {
    TValue value;
    return proto->native(func + 1, &value) &&
           commitresults(L, func, mask, proto->hook_steps, wanted, 1, &value);
  }
  if (proto->result_register != 0)
    return commitresults(L, func, mask, proto->hook_steps, wanted, 1,
                         s2v(func + proto->result_register));
  TValue regs[SERIAL_REGISTERS];
  unsigned first;
  int count = evalreads(closure, func + 1, length, regs, &first);
  return count >= 0 && commitresults(L, func, mask, proto->hook_steps, wanted,
                                     count, regs + first);
}

int serialwrite(lua_State *L, LClosure *closure, StkId func, int nargs,
                int wanted) {
  const SerialProto *proto = cast(const SerialProto *, closure->p);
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
