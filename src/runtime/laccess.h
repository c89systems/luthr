/*
** Scoped access to shared Lua objects.
** See Copyright Notice in lua.h
*/
#ifndef laccess_h
#define laccess_h

#include "lstate.h"
#include "lgc.h"

typedef struct LuaObjectScope {
  struct LuaObjectScope *previous;
  LuaObjectLock *lock;
  LuaNativeRoot root;
  ptrdiff_t saved_top;
  int held;
} LuaObjectScope;

/* A private graph belongs to a Lua state, independent of its current carrier.
** The shared bit is permanent. Its remaining bits temporarily link a graph
** that is being promoted, before any new cross-state reference is exposed. */
#define luaA_initsharing(L,o) ((o)->sharing = cast(uintptr_t, (L)))

/* Only untouched batch-born rows point at their allocation page. Its owner
** becomes NULL when a row escapes. A private row may initialize its inline
** array with a scalar. Other writes give the row its own owner word before
** it can acquire backing storage or outgoing edges. */
#define LUA_OBJECT_PAGE cast(uintptr_t, 2)
_Static_assert(_Alignof(LuaAllocPage) >= 4 && _Alignof(GCObject) >= 4 &&
               _Alignof(lua_State) >= 4, "object owner pointer tags");

l_sinline LuaAllocPage *luaA_ownerpage (uintptr_t sharing) {
  return (sharing & LUA_OBJECT_PAGE)
    ? cast(LuaAllocPage *, sharing & ~LUA_OBJECT_PAGE) : NULL;
}

l_sinline uintptr_t luaA_resolveowner (uintptr_t sharing) {
  LuaAllocPage *page = luaA_ownerpage(sharing);
  if (l_unlikely(page != NULL)) {
    lua_State *owner = luaMP_rowowner(page);
    sharing = owner == NULL ? LUA_OBJECT_SHARED : cast(uintptr_t, owner);
  }
  return sharing;
}

l_sinline uintptr_t luaA_tableowner (const Table *table) {
  return luaA_resolveowner(__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE));
}

LUAI_FUNC uintptr_t luaA_untagtable (lua_State *, Table *, uintptr_t);

l_sinline uintptr_t luaA_mutabletable (lua_State *L, Table *table) {
  uintptr_t sharing = __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE);
  if (l_unlikely(luaA_ownerpage(sharing) != NULL))
    sharing = luaA_untagtable(L, table, sharing);
  return sharing;
}

l_sinline uintptr_t *luaA_sharing (GCObject *object) {
  switch (object->tt) {
    case LUA_VTABLE: return &gco2t(object)->sharing;
    case LUA_VLCL: return &gco2lcl(object)->sharing;
    case LUA_VCCL: return &gco2ccl(object)->sharing;
    case LUA_VUSERDATA: return &gco2u(object)->sharing;
    case LUA_VUPVAL: return &gco2upv(object)->sharing;
    default: return NULL;
  }
}
l_sinline uint64_t *luaA_sequence (GCObject *object) {
  switch (object->tt) {
    case LUA_VTABLE: return &gco2t(object)->sequence;
    case LUA_VUPVAL: return &gco2upv(object)->sequence;
    case LUA_VCCL: return &gco2ccl(object)->sequence;
    case LUA_VUSERDATA:
      return gco2u(object)->nuvalue ? &gco2u(object)->sequence : NULL;
    default: return NULL;  /* individually atomic pointer fields */
  }
}
l_sinline LUA_ARM_INLINE int luaA_localtable (lua_State *L, Table *table) {
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L))
    return 0;
  return !luaC_tracing(L) || luaC_strongtable(G(L), table);
}
l_sinline int luaA_local (lua_State *L, GCObject *object) {
  if (object->tt == LUA_VTABLE) return luaA_localtable(L, gco2t(object));
  return __atomic_load_n(luaA_sharing(object), __ATOMIC_ACQUIRE) ==
         cast(uintptr_t, L);
}
LUAI_FUNC void luaA_share (lua_State *L, GCObject *object);
LUAI_FUNC void luaA_sharevalue (lua_State *L, const TValue *value);
/* Publish a small table without transitive promotion or a safepoint. */
LUAI_FUNC int luaA_tryshareleaf (lua_State *L, Table *table);
LUAI_FUNC void luaA_publish (lua_State *L, GCObject *owner,
                            const TValue *value);
/* Split values are validated by the owner's sequence before GC follows their
** pointer representations. The caller owns the mutation scope. */
#define luaA_store(L,to,from) setobj2t(L,to,from)

LUAI_FUNC void luaA_begin (lua_State *L, GCObject *object, LuaObjectScope *scope);
/* Opaque native bytes may stay borrowed while execution is detached. Managed
** user values and metatables retain ordinary object ownership. */
LUAI_FUNC void luaA_beginpayload (lua_State *L, Udata *object,
                                 LuaObjectScope *scope);
/* The caller registers interest and then rechecks its predicate under
** world.mutex. After a wake it must register again before waiting. */
l_sinline void luaA_watchlock (LuaObjectLock *lock) {
  __atomic_fetch_or(&lock->word, LUA_OBJECT_WAITING, __ATOMIC_SEQ_CST);
}
l_sinline int luaA_lockwatched (const LuaObjectLock *lock) {
  return (__atomic_load_n(&lock->word, __ATOMIC_SEQ_CST) &
          LUA_OBJECT_WAITING) != 0;
}
/* A scanner must defer busy objects; it cannot wait on a mutator which may
** itself be awaiting collection. Return the reservation to luaA_endscan. */
LUAI_FUNC int luaA_tryscan (lua_State *L, GCObject *object);
LUAI_FUNC void luaA_watchscan (lua_State *L, GCObject *object);
LUAI_FUNC void luaA_endscan (lua_State *L, GCObject *object, int reservation);
enum { ACCESS_OWNED = 1, ACCESS_BORROWED };

l_sinline int luaA_tryownership (LuaObjectLock *lock, uintptr_t token) {
  uintptr_t word = __atomic_load_n(&lock->word, __ATOMIC_SEQ_CST);
  uintptr_t owner = word & ~LUA_OBJECT_WAITING;
  lua_assert(!(token & LUA_OBJECT_WAITING));
  if (owner == token) return ACCESS_BORROWED;
  if (owner == 0 && __atomic_compare_exchange_n(&lock->word, &word,
          token | (word & LUA_OBJECT_WAITING), 0, __ATOMIC_SEQ_CST,
          __ATOMIC_RELAXED))
    return ACCESS_OWNED;
  return 0;
}

LUAI_FUNC void luaA_notifyaccess (lua_State *L);

/* Either the release observes the waiter bit, or the observer's next
** predicate check sees the released ownership. */
l_sinline void luaA_unlockwatched (lua_State *L, LuaObjectLock *lock) {
  if (__atomic_exchange_n(&lock->word, 0, __ATOMIC_SEQ_CST) & LUA_OBJECT_WAITING)
    luaA_notifyaccess(L);
}

l_sinline void luaA_advanceversion (uint64_t *sequence, unsigned delta) {
  __atomic_store_n(sequence, __atomic_load_n(sequence, __ATOMIC_RELAXED) +
                             delta, __ATOMIC_RELEASE);
}

/* A single user value has no independent buffer writers. Ownership
** alone serializes version changes. Multi-slot probes must also join
** any direct scalar transfer before opening a write interval. */
l_sinline int luaA_tryuserdata (lua_State *L, Udata *owner) {
  int held;
  lua_assert(owner->nuvalue != 0);
  if (owner->nuvalue != 1) return luaA_tryscan(L, obj2gco(owner));
  held = luaA_tryownership(&owner->access, cast(uintptr_t, luaX_token(L)));
  if (held == ACCESS_OWNED) luaA_advanceversion(&owner->sequence, 1);
  return held;
}

l_sinline void luaA_enduserdata (lua_State *L, Udata *owner, int held) {
  lua_assert(held != 0 && owner->nuvalue != 0 &&
             luaA_lockowner(&owner->access) == luaX_token(L));
  if (held == ACCESS_OWNED) {
    luaA_advanceversion(&owner->sequence, 1);
    luaA_unlockwatched(L, &owner->access);
  }
}

/* A VM-owned partition has permanent storage and needs no collectable root. */
LUAI_FUNC void luaA_beginlock (lua_State *L, LuaObjectLock *lock,
                              LuaObjectScope *scope);
/* A native scope owns this VM partition while detached. Its caller records
** the owner for unwind and releases it only when this returns true. */
LUAI_FUNC int luaA_begindetached (lua_State *L, LuaObjectLock *lock);
LUAI_FUNC void luaA_enddetached (lua_State *L, LuaObjectLock *lock);
LUAI_FUNC void luaA_end (lua_State *L, LuaObjectScope *scope);
/* End access but retain scope->root; the caller later pops that native root. */
LUAI_FUNC void luaA_endrooted (lua_State *L, LuaObjectScope *scope);
LUAI_FUNC void luaA_unwind (lua_State *L, LuaObjectScope *target);
LUAI_FUNC void luaA_release (lua_State *L);
/* Read an inline split value. Validate before interpreting any pointer or
** tag. The caller must retain the result before releasing stack admission. */
l_sinline LUA_ARM_INLINE int luaA_readslot (const uint64_t *sequence, const TValue *slot,
                            TValue *value) {
  uint64_t before = __atomic_load_n(sequence, __ATOMIC_ACQUIRE);
  if (before & 1) return 0;
  __atomic_load(&slot->value_, &value->value_, __ATOMIC_ACQUIRE);
  value->tt_ = __atomic_load_n(&slot->tt_, __ATOMIC_ACQUIRE);
  return before == __atomic_load_n(sequence, __ATOMIC_ACQUIRE);
}

LUAI_FUNC int luaA_tryregistry (global_State *g, TValue *value);
LUAI_FUNC int luaA_readregistryfield (lua_State *, const char *, TValue *);
LUAI_FUNC int luaA_cachedregistryfield (lua_State *, const char *, TValue *);
LUAI_FUNC int luaA_readpackageregistry (lua_State *, unsigned, TValue *);
LUAI_FUNC void luaA_getregistry (lua_State *L, LuaNativeRoot *result);
LUAI_FUNC void luaA_storeregistry (lua_State *L, const TValue *value);

l_sinline Table *luaA_objectmeta (const TValue *object) {
  Table **binding = ttistable(object) ? &hvalue(object)->metatable
                                    : &uvalue(object)->metatable;
  return __atomic_load_n(binding, __ATOMIC_ACQUIRE);
}

l_sinline Table *luaA_readmetatable (global_State *g, const TValue *object) {
  return ttistable(object) || ttisfulluserdata(object) ? luaA_objectmeta(object)
    : __atomic_load_n(&g->mt[ttype(object)], __ATOMIC_ACQUIRE);
}

LUAI_FUNC void luaA_getmetatable (lua_State *L, const TValue *object,
                                 LuaNativeRoot *result);
LUAI_FUNC void luaA_setmetatable (lua_State *L, const TValue *object, Table *mt);
/* Both objects stay rooted by the caller across promotion or a receiver wait. */
LUAI_FUNC int luaA_bindprivateuserdata (lua_State *L, Udata *owner, Table *mt);
/* Caller owns the userdata and has run the deletion barrier. */
LUAI_FUNC void luaA_storeudatameta (Udata *owner, Table *mt);
LUAI_FUNC void luaA_invalidatedirectindex (lua_State *L, Table *mt);
/* Admission retains the published index during a nonparking lookup. */
l_sinline Table *luaA_stringindex (lua_State *L) {
  return __atomic_load_n(&G(L)->string_index, __ATOMIC_ACQUIRE);
}
LUAI_FUNC void luaA_metafield (lua_State *L, const TValue *object, TString *key,
                              LuaNativeRoot *result, int event);
/* Snapshot a primitive type's metafield without parking. The caller shades
** the result before use and roots it before any safepoint. */
LUAI_FUNC int luaA_readtypefield (lua_State *L, int type, TString *key,
                                  TValue *result);
LUAI_FUNC int luaA_readobjectfield (lua_State *L, const TValue *object,
                                   TString *key, TValue *result);
/* Keys and assigned values must remain rooted across ownership waits. */
LUAI_FUNC lu_byte luaA_index (lua_State *L, Table *table, const TValue *key,
                             TValue *result, LuaNativeRoot *method);
/* The receiver, key and value are caller-rooted snapshots. */
LUAI_FUNC int luaA_assign (lua_State *L, const TValue *object, const TValue *key,
                          TValue *value, LuaNativeRoot *method);
/* Keep an existing subtable or install the rooted candidate. A zero result
** leaves a missing field with __newindex to the ordinary assignment path. */
LUAI_FUNC int luaA_installsubtable (lua_State *L, const TValue *object,
                                     TString *name, LuaNativeRoot *candidate);

#endif
