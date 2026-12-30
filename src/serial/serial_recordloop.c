#define LUA_CORE

#include "lprefix.h"

#include <limits.h>

#include "lgc.h"
#include "lopcodes.h"
#include "ltable.h"
#include "serial_read.h"
#include "serial_table.h"

enum { NO_TEMP = UCHAR_MAX };

typedef struct RowValue {
  lua_Unsigned slope;
  lua_Unsigned offset;
  unsigned temp;
} RowValue;

typedef struct RowFill {
  TString *keys[SERIAL_ROW_FIELDS];
  RowValue values[SERIAL_ROW_FIELDS];
  const Instruction *after;
  unsigned count;
  unsigned logsize;
  unsigned parent;
  unsigned control;
  unsigned row;
} RowFill;

/* A pure expression can read the current index and create an integer temp.
 * Leave all other bytecode on the ordinary path, including coercions. */
static int affine(const Proto *p, const Instruction *at, unsigned index,
                  unsigned row, RowValue *value) {
  Instruction ins = at[0];
  OpCode op = GET_OPCODE(ins);
  unsigned dest = GETARG_A(ins);
  if (GETARG_B(ins) != index || dest <= row || dest >= p->maxstacksize)
    return 0;
  if (op == OP_ADDI && GET_OPCODE(at[1]) == OP_MMBINI) {
    *value = (RowValue){1, l_castS2U(GETARG_sC(ins)), dest};
    return 1;
  }
  unsigned k = GETARG_C(ins);
  if (op < OP_ADDK || op > OP_MULK || GET_OPCODE(at[1]) != OP_MMBINK ||
      k >= cast_uint(p->sizek) || !ttisinteger(p->k + k))
    return 0;
  lua_Unsigned constant = l_castS2U(ivalue(p->k + k));
  switch (op) {
  case OP_ADDK: *value = (RowValue){1, constant, dest}; break;
  case OP_SUBK: *value = (RowValue){1, 0u - constant, dest}; break;
  case OP_MULK: *value = (RowValue){constant, 0, dest}; break;
  default: return 0;
  }
  return 1;
}

static int decode(const Proto *p, const Instruction *first, RowFill *plan) {
  Instruction create = first[0];
  if (GET_OPCODE(create) != OP_NEWTABLE || GETARG_vC(create) != 0 ||
      TESTARG_k(create))
    return 0;
  unsigned span = GETARG_Bx(first[-1]);
  unsigned hash = GETARG_vB(create);
  unsigned row = GETARG_A(create);
  unsigned control = GETARG_A(first[-1]);
  unsigned index = control + 2;
  if (span < 4 || span > 3 + SERIAL_ROW_FIELDS * 3 || hash < 1 || hash > 4 ||
      row <= index || row >= p->maxstacksize || span >= p->code + p->sizecode - first)
    return 0;
  const Instruction *store = first + span - 1;
  Instruction loop = store[1];
  if (GET_OPCODE(first[1]) != OP_EXTRAARG || GETARG_Ax(first[1]) != 0 ||
      GET_OPCODE(*store) != OP_SETTABLE || TESTARG_k(*store) ||
      GETARG_A(*store) >= control || GETARG_B(*store) != index ||
      GETARG_C(*store) != row || GET_OPCODE(loop) != OP_FORLOOP ||
      GETARG_A(loop) != control || GETARG_Bx(loop) != span + 1)
    return 0;

  unsigned count = 0;
  const Instruction *at = first + 2;
  while (at < store) {
    RowValue value = {1, 0, NO_TEMP};
    if (GET_OPCODE(*at) != OP_SETFIELD) {
      if (store - at < 3 || !affine(p, at, index, row, &value))
        return 0;
      at += 2;
    }
    Instruction field = *at++;
    unsigned key = GETARG_B(field), arg = GETARG_C(field);
    if (GET_OPCODE(field) != OP_SETFIELD || GETARG_A(field) != row ||
        key >= cast_uint(p->sizek) || !ttisshrstring(p->k + key) ||
        count == twoto(hash - 1))
      return 0;
    if (TESTARG_k(field)) {
      if (value.temp != NO_TEMP || arg >= cast_uint(p->sizek) ||
          !ttisinteger(p->k + arg))
        return 0;
      value = (RowValue){0, l_castS2U(ivalue(p->k + arg)), NO_TEMP};
    }
    else if (arg != (value.temp == NO_TEMP ? index : value.temp))
      return 0;
    TString *name = tsvalue(p->k + key);
    for (unsigned i = 0; i < count; ++i)
      if (plan->keys[i] == name)
        return 0;
    plan->keys[count] = name;
    plan->values[count++] = value;
  }
  plan->count = count;
  plan->logsize = hash - 1;
  plan->after = store + 2;
  plan->parent = GETARG_A(*store);
  plan->control = control;
  plan->row = row;
  return count != 0;
}

int serialrecordcandidate(const Proto *p, const Instruction *first) {
  RowFill plan;
  return decode(p, first, &plan);
}

const Instruction *serialrecordfill(lua_State *L, CallInfo *ci, const Proto *p,
                                     const Instruction *first) {
#if defined(HARDMEMTESTS)
  UNUSED(L); UNUSED(ci); UNUSED(p);
  return first;
#else
  RowFill plan;
  if (!decode(p, first, &plan))
    return first;
  StkId base = ci->func.p + 1;
  StkId control = base + plan.control;
  TValue *receiver = s2v(base + plan.parent);
  if (!ttistable(receiver) || !ttisinteger(s2v(control)) ||
      !ttisinteger(s2v(control + 1)) || ivalue(s2v(control + 1)) != 1 ||
      !ttisinteger(s2v(control + 2)))
    return first;
  Table *parent = hvalue(receiver);
  lua_Integer index = ivalue(s2v(control + 2));
  if (parent->metatable != NULL || index < 1 || l_castS2U(index) > parent->asize)
    return first;

  SerialRowShape shape;
  serialrowshape(L, &shape, plan.keys, plan.count, plan.logsize);
  lua_Unsigned remaining = l_castS2U(ivalue(s2v(control)));
  unsigned end = parent->asize;
  for (; l_castS2U(index) <= end; ++index, --remaining) {
    L->top.p = base + plan.row + 1;
    ci->u.l.savedpc = first + 2;
    Table *row = serialrowtable(L, &shape);
    base = ci->func.p + 1;
    TValue *result = s2v(base + plan.row);
    sethvalue(L, result, row);
    control = base + plan.control;
    receiver = s2v(base + plan.parent);
    if (l_unlikely(G(L)->GCdebt <= 0 || L->hookmask != 0 ||
                   !ttistable(receiver) || hvalue(receiver) != parent ||
                   parent->metatable != NULL || parent->asize != end ||
                   !ttisinteger(s2v(control)) ||
                   l_castS2U(ivalue(s2v(control))) != remaining ||
                   !ttisinteger(s2v(control + 1)) || ivalue(s2v(control + 1)) != 1 ||
                   !ttisinteger(s2v(control + 2)) || ivalue(s2v(control + 2)) != index)) {
      serialclearrow(row);
      luaC_checkGC(L);
      return first + 2;  /* the current NEWTABLE completed normally */
    }
    for (unsigned i = 0; i < plan.count; ++i) {
      const RowValue *value = &plan.values[i];
      lua_Integer n = l_castU2S(value->slope * l_castS2U(index) + value->offset);
      setivalue(gval(gnode(row, shape.slots[i])), n);
      if (value->temp != NO_TEMP)
        setivalue(s2v(base + value->temp), n);
    }
    obj2arr(parent, cast_uint(index - 1), result);
    luaC_barrierback(L, obj2gco(parent), result);
    if (remaining == 0)
      return plan.after;
    chgivalue(s2v(control), l_castU2S(remaining - 1));
    chgivalue(s2v(control + 2), index + 1);
  }
  return first;  /* the next iteration can resize the array in the VM */
#endif
}
