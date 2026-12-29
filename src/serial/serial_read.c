#define LUA_CORE

#include "lprefix.h"

#include "ldebug.h"
#include "ldo.h"
#include "lopcodes.h"
#include "lstate.h"
#include "ltable.h"
#include "serial_read.h"

enum { SERIAL_REGISTERS = 16, SERIAL_INSTRUCTIONS = 24 };

static int initialized(unsigned regs, unsigned index) {
  return index < SERIAL_REGISTERS && (regs & (1u << index)) != 0;
}

static int readlength(const Proto *p) {
  if (isvararg(p) || p->maxstacksize > SERIAL_REGISTERS ||
      p->numparams > p->maxstacksize)
    return -1;
  unsigned regs = (1u << p->numparams) - 1;
  for (int pc = 0; pc < p->sizecode && pc < SERIAL_INSTRUCTIONS; ++pc) {
    Instruction i = p->code[pc];
    unsigned a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i);
    OpCode op = GET_OPCODE(i);
    if (op == OP_RETURN0)
      return pc + 1;
    if (a >= p->maxstacksize)
      return -1;
    switch (op) {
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

void serialreadprepare(Proto *p) {
  cast(SerialProto *, p)->read_length = readlength(p);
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

int serialread(lua_State *L, StkId func, int nargs, int wanted) {
  if (!ttisLclosure(s2v(func)))
    return 0;
  int mask = L->hookmask;
  if (l_unlikely(
          (mask & ~LUA_MASKCOUNT) || L->tbclist.p >= func ||
          getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
          (wanted != LUA_MULTRET && cast_uint(wanted) > SERIAL_REGISTERS)))
    return 0;
  LClosure *closure = clLvalue(s2v(func));
  SerialProto *proto = cast(SerialProto *, closure->p);
  if (nargs != proto->base.numparams)
    return 0;
  int length = proto->read_length;
  if (length < 0 || (mask != 0 && L->hookcount <= length))
    return 0;
  TValue regs[SERIAL_REGISTERS];
  unsigned first;
  int count = evalreads(closure, func + 1, length, regs, &first);
  if (count < 0 || L->hookmask != mask || (mask != 0 && L->hookcount <= length))
    return 0;
  if (wanted == LUA_MULTRET)
    wanted = count;
  if (L->stack_last.p - func < wanted)
    return 0;
  if (mask != 0) {
    L->hookcount -= length;
    L->oldpc = 0;
  }
  int i = 0;
  for (; i < count && i < wanted; ++i)
    setobj2s(L, func + i, regs + first + i);
  for (; i < wanted; ++i)
    setnilvalue2s(func + i);
  L->top.p = func + wanted;
  return 1;
}
