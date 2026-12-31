/* Private nursery root directory. See Copyright Notice in lua.h. */
#ifndef lnursery_h
#define lnursery_h

#include "lgc.h"
#include "ltask.h"

l_sinline unsigned luaC_taskroothash (uintptr_t root) {
  return cast_uint((root >> 3) ^ (root >> 17));
}

/* Interned names are shared leaves. A hit in the first bucket already
** retains the key unless the local trace needs to mark it live again. */
l_sinline int luaC_retainedname (lua_State *L, GCObject *name) {
  unsigned mask = L->task_owner->heap.root_capacity * 2 - 1;
  unsigned bucket = luaC_taskroothash(cast(uintptr_t, name)) & mask;
  unsigned index = L->task_owner->heap.root_index[bucket];
  lua_assert(name->tt == LUA_VSHRSTR);
  return index && luaC_taskrootat(L, index - 1) == name && !L->task_mark_scan;
}

#endif
