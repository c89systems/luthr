/* Nonparking operations for stackless self calls. See lua.h. */

#include "lworld.h"

/* Each GETUPVAL must observe the live cell, even for the self reference. */
static int selfcapture (lua_State *L, LuaRecursiveFrame *frame, TValue *dst,
                        unsigned index) {
  return readcapture(L, frame->closure, dst, index);
}

/* Reserve space without publishing a partial frame. All helpers in this
** body are nonparking. A miss leaves the original CALL for the VM. */
static int pushself (lua_State *L, StkId func, LuaRecursiveFrame *frame,
                     unsigned continuation) {
  CallInfo *child = frame->cursor->next;
  if (!ttisLclosure(s2v(func)) || clLvalue(s2v(func)) != frame->closure ||
      child == NULL || L->stack_last.p - func <= frame->reserve ||
      gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L))
    return 0;
  child->u.continuation = continuation;
  frame->cursor = child;
  return 1;
}

static unsigned popself (lua_State *L, StkId base, LuaRecursiveFrame *frame,
                         StkId result) {
  CallInfo *child = frame->cursor;
  if (child == L->ci || gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L))
    return 0;
  setobjs2s(L, base - 1, result);
  frame->cursor = child->previous;
  return child->u.continuation;
}

/* The constant slot fixes the key. A private layout fixes its position
** while this activation is admitted. Tags and values always come from
** the live receiver, even when it aliases the destination. */
static int readlocalfield (LuaRecursiveFrame *frame, TValue *dst,
                           const TValue *receiver, unsigned k) {
  lua_State *L = frame->thread;
  Table *table;
  if (!ttistable(receiver)) return 0;
  table = hvalue(receiver);
  if (luaA_localtable(L, table)) {
    Node *layout = table->node;
    unsigned index;
    lu_byte tag;
    if (layout == frame->layout[k]) index = frame->index[k];
    else {
      LuaRecordShape keys = luaH_recordshape(layout);
      if (!keys) goto general;
      index = luaH_recordindex(keys, tsvalue(frame->closure->p->k + k));
      if (index >= luaH_recordcount(keys))
        return !luaV_needsindex(luaH_privatevalue(L, table, dst, LUA_VABSTKEY));
      frame->layout[k] = layout;
      frame->index[k] = cast_byte(index);
    }
    tag = luaH_recordtag(table->arraydata, index);
    luaH_recordlocalvalue(luaH_inlinerecordvalues(table) + index, tag, dst);
    return !luaV_needsindex(luaH_privatevalue(L, table, dst, tag));
  }
 general:
  return getfield(L, dst, receiver, frame->closure->p->k + k);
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
