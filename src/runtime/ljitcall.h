/* Bounded callback operations shared by native emitters. See lua.h. */
#ifndef ljitcall_h
#define ljitcall_h

#include "lexec.h"
#include "lfunc.h"
#include "lopcodes.h"
#include "ltableaccess.h"
#include "lvm.h"

static int getfield (lua_State *L, TValue *dst, const TValue *table,
                     const TValue *key) {
  TValue result;
  lu_byte tag;
  if (!ttistable(table) ||
      !luaH_trygetshortstr(L, hvalue(table), tsvalue(key), &result, &tag) ||
      luaV_needsindex(tag))
    return 0;
  setobj(L, dst, &result);
  return 1;
}

static int readcapture (lua_State *L, LClosure *closure,
                        TValue *result, unsigned index) {
  UpVal *cell = luaF_capturecell(closure, index);
  if (!luaF_localupval(L, cell))
    return luaF_tryloadshared(cell, result);
  setobj(L, result, luaF_privateslot(L, cell));
  return 1;
}

static int readcapturedfield (lua_State *L, LClosure *closure,
                              TValue *result, Instruction ins) {
  TValue receiver;
  return readcapture(L, closure, &receiver, GETARG_B(ins)) &&
         getfield(L, result, &receiver, &closure->p->k[GETARG_C(ins)]);
}

/* Preserve the original EQ for metamethods and long string comparisons. */
static int comparevalues (const TValue *left, const TValue *right) {
  if ((ttistable(left) && ttistable(right)) ||
      (ttisfulluserdata(left) && ttisfulluserdata(right)))
    return gcvalue(left) == gcvalue(right) ? 1 : -1;
  if (ttisstring(left) && ttisstring(right)) {
    TString *a = tsvalue(left), *b = tsvalue(right);
    size_t len = tsslen(a);
    if (a == b) return 1;
    if (len > LUA_NATIVE_WORK_SLICE / 4 && len == tsslen(b)) return -1;
  }
  return luaV_rawequalobj(left, right);
}

static int writecapture (lua_State *L, LClosure *closure,
                         const TValue *value, unsigned index) {
  UpVal *cell = luaF_capturecell(closure, index);
  uintptr_t sharing = __atomic_load_n(&cell->sharing, __ATOMIC_ACQUIRE);
  lua_Unsigned integer;
  if (sharing == cast(uintptr_t, L)) {
    if (!upisopen(cell) || iscollectable(value)) return 0;
    setobj(L, luaF_privateslot(L, cell), value);
    return 1;
  }
  if (sharing != LUA_OBJECT_SHARED) return luaF_trystoreinteger(cell, value);
  integer = luaF_packinteger(value);
  if (integer == 0) return 0;
  /* The bounded body excludes trace arming and publishes only scalars. */
  __atomic_store_n(&cell->integer, integer, __ATOMIC_RELEASE);
  return 1;
}

#endif
