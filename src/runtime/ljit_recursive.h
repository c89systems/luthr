/* Nonparking operations for stackless self calls. See lua.h. */

#include "lworld.h"

/* The emitter keeps the entry base in its closure register. All descendants
** use this exact closure, but each GETUPVAL must observe the live cell. */
static int selfcapture (lua_State *L, StkId root, TValue *dst, unsigned index) {
  return readcapture(L, clLvalue(s2v(root - 1)), dst, index);
}

/* Never extend either stack here. At a miss the VM still owns the CALL,
** with its original function and arguments. Only the VM can park. */
static int pushself (lua_State *L, StkId func, StkId root,
                     const Instruction *continuation) {
  CallInfo *ci = L->ci;
  LClosure *closure = clLvalue(s2v(root - 1));
  const Proto *p = closure->p;
  StkId base = func + 1, slot;
  if (!ttisLclosure(s2v(func)) || clLvalue(s2v(func)) != closure ||
      ci->next == NULL || L->stack_last.p - (base + p->numparams) <= p->maxstacksize ||
      gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L))
    return 0;
  ci->u.l.savedpc = continuation;
  ci->u.l.rootpc = continuation - 1;
  ci = luaD_initframe(L, ci->next, func, 2, base + p->maxstacksize);
  luaD_initluaframe(ci, p->code);
  for (slot = base + p->numparams; slot < ci->top.p; slot++)
    setnilvalue2s(slot);
  return 1;
}

/* Return zero before consuming the outermost RETURN1. Otherwise savedpc
** names one of the statically enumerated continuations in this body. */
static unsigned popself (lua_State *L, StkId base, StkId root, StkId result) {
  if (base == root || gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L))
    return 0;
  setobjs2s(L, base - 1, result);
  L->ci = L->ci->previous;
  return cast_uint(L->ci->u.l.savedpc - clLvalue(s2v(root - 1))->p->code);
}

/* Use existing task pages or, outside tasks, the ordinary allocation
** cache. Refills and shape retention failures resume at NEWTABLE. */
static int newlocalrecord (lua_State *L, StkId dst, LuaRecordShape keys) {
  Table *table;
  if (luaW_iscollector(L)) return 0;
  table = luaH_trynewrecord(L, keys, NULL, 0);
  if (!table) return 0;
  sethvalue2s(L, dst, table);
  return 1;
}

/* The prototype keeps this interned key alive. Pack its predicted slot
** into the alignment bits so even A32 can pass the whole store in four
** registers. The live table must still confirm the key at that slot. */
enum { RECORD_SLOT_MASK = LUA_RECORD_MAX_FIELDS - 1 };
_Static_assert(LUA_RECORD_MAX_FIELDS == 4 && _Alignof(TString) >= 4,
               "two low bits available in a record name");

static uintptr_t recordoperand (const Proto *p, int pc) {
  unsigned field = cast_uint(luaV_recordfield(p, pc));
  TString *key = tsvalue(p->k + GETARG_B(p->code[pc]));
  lua_assert(field <= RECORD_SLOT_MASK);
  return cast(uintptr_t, key) | field;
}

static int storelocalfield (lua_State *L, TValue *receiver, uintptr_t operand,
                            TValue *value) {
  TString *key = cast(TString *, operand & ~cast(uintptr_t, RECORD_SLOT_MASK));
  if (!ttistable(receiver)) return 0;
  return luaH_trysetrecord(L, hvalue(receiver), key, operand & RECORD_SLOT_MASK,
                           value);
}
