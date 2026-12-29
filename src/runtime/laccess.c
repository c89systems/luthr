/*
** Scoped access to shared Lua objects.
** See Copyright Notice in lua.h
*/
#define laccess_c
#define LUA_CORE
#include "lprefix.h"

#include "laccess.h"
#include "lgc.h"
#include "ldo.h"
#include "lroots.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "ltm.h"

static LuaObjectLock *objectlock (GCObject *object) {
  lua_assert(object->tt == LUA_VTABLE || object->tt == LUA_VLCL ||
             object->tt == LUA_VCCL || object->tt == LUA_VUSERDATA);
  switch (object->tt) {
    case LUA_VTABLE: return &gco2t(object)->access;
    case LUA_VLCL: return &gco2lcl(object)->access;
    case LUA_VCCL: return &gco2ccl(object)->access;
    default: return &gco2u(object)->access;
  }
}

enum { VERSION_ENTER_LOCAL, VERSION_ENTER_SHARED, VERSION_TRY, VERSION_LEAVE };

static int claimvalues (uint64_t *sequence, int drain) {
  /* Holding the gate closes admission to new scalar transfers. A
  ** transfer that already sampled the free gate can still win the
  ** sequence. It cannot wait for the gate. If its one attempt to claim
  ** the gate fails, it releases the sequence before retrying. Only
  ** ordinary owners drain it. Scanners must be able to defer. */
  while (__atomic_fetch_or(sequence, 1, __ATOMIC_ACQ_REL) & 1) {
    if (!drain) return 0;
    do { lua_spinpause(); }
    while (__atomic_load_n(sequence, __ATOMIC_ACQUIRE) & 1);
  }
  return 1;
}

l_sinline int version (GCObject *object, LuaObjectLock *lock, int transition) {
  if (object != NULL && lock == objectlock(object)) {
    uint64_t *sequence = luaA_sequence(object);
    if (sequence != NULL) {
      int shared = transition == VERSION_ENTER_SHARED || transition == VERSION_TRY;
      if (shared && object->tt == LUA_VUSERDATA && gco2u(object)->nuvalue > 1)
        return claimvalues(sequence, transition != VERSION_TRY);
      if (shared && object->tt == LUA_VTABLE) {
        /* Preserve a first writer's advertisement if it published before
        ** our layout admission closed. The drain uses the resulting flag. */
        __atomic_fetch_or(sequence, 1, __ATOMIC_RELEASE);
      }
      else {
        unsigned delta = transition == VERSION_LEAVE && object->tt == LUA_VTABLE
                         ? LUA_TABLE_VERSION_STEP - 1 : 1;
        luaA_advanceversion(sequence, delta);
      }
    }
  }
  return 1;
}

static int tryaccess (lua_State *, LuaObjectLock *, GCObject *, int);

static int mutatoraccess (lua_State *L, LuaObjectLock *lock, GCObject *object) {
  if (object != NULL && lock == objectlock(object) && luaA_local(L, object)) {
    uintptr_t token = cast(uintptr_t, luaX_token(L));
    uintptr_t word = __atomic_load_n(&lock->word, __ATOMIC_RELAXED);
    if ((word & ~LUA_OBJECT_WAITING) == token) return ACCESS_BORROWED;
    lua_assert((word & ~LUA_OBJECT_WAITING) == 0 && !(token & LUA_OBJECT_WAITING));
    __atomic_store_n(&lock->word, token | (word & LUA_OBJECT_WAITING),
                     __ATOMIC_RELEASE);
    version(object, lock, VERSION_ENTER_LOCAL);
    return ACCESS_OWNED;
  }
  return tryaccess(L, lock, object, VERSION_ENTER_SHARED);
}

static int tryaccess (lua_State *L, LuaObjectLock *lock, GCObject *object,
                      int transition) {
  int held = luaA_tryownership(lock, cast(uintptr_t, luaX_token(L)));
  if (held != ACCESS_OWNED) return held;
  if (!version(object, lock, transition)) {
    luaA_unlockwatched(L, lock);
    return 0;
  }
  return held;
}

int luaA_tryscan (lua_State *L, GCObject *object) {
  int reservation = tryaccess(L, objectlock(object), object, VERSION_TRY);
  if (reservation == ACCESS_OWNED && object->tt == LUA_VTABLE &&
      !luaH_quiescewriters(L, gco2t(object), 0)) {
    luaA_endscan(L, object, reservation);
    return 0;
  }
  return reservation;
}

void luaA_watchscan (lua_State *L, GCObject *object) {
  LuaObjectLock *lock;
  if (!luaC_watchretries(G(L))) return;
  lock = objectlock(object);
  luaA_watchlock(lock);
  /* If the owner released before registration, allow another attempt.
  ** Otherwise its normal notification publishes the retry opportunity. */
  if (luaA_lockowner(lock) == NULL)
    __atomic_fetch_add(&G(L)->trace_retry, 1, __ATOMIC_RELAXED);
}

void luaA_notifyaccess (lua_State *L) {
  LuaWorld *world = &G(L)->world;
  if (luaC_tracing(L) && luaC_watchretries(G(L)))
    __atomic_fetch_add(&G(L)->trace_retry, 1, __ATOMIC_RELAXED);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  luaQ_wake(&world->changed, &world->waiters);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

void luaA_endscan (lua_State *L, GCObject *object, int reservation) {
  LuaObjectLock *lock = objectlock(object);
  lua_assert(reservation != 0 && luaA_lockowner(lock) == luaX_token(L));
  if (reservation == ACCESS_OWNED) {
    version(object, lock, VERSION_LEAVE);
    luaA_unlockwatched(L, lock);
  }
}

static void beginaccess (lua_State *L, LuaObjectLock *lock, GCObject *object,
                         LuaObjectScope *scope) {
  LuaWorld *world = &G(L)->world;
  scope->lock = lock;
  scope->held = 0;
  scope->saved_top = -1;
  luaR_pushroot(L, &scope->root);
  if (object != NULL) { setgcovalue(L, &scope->root.value, object); }
  if (object != NULL) luaC_tracepointer(L, object);
  scope->previous = L->object_scopes;
  L->object_scopes = scope;
  /* A collector reads/mutates objects under quiescence, including ones whose
  ** owner is pinned at an allocation boundary. It must not wait on that owner. */
  if (!luaW_iscollector(L)) {
    if (isLua(L->ci) && L->top.p < L->ci->top.p) {
      scope->saved_top = savestack(L, L->top.p);
      L->top.p = L->ci->top.p;  /* publish all registers before a possible wait */
    }
    scope->held = mutatoraccess(L, lock, object);
    if (!scope->held) {
      if (l_unlikely(L->resume_with_parent)) luaX_releaseparent(L);
      luaX_checksync(pthread_mutex_lock(&world->mutex));
      luaA_watchlock(lock);
      if (luaW_stopped(world) ||
          !(scope->held = tryaccess(L, lock, object, VERSION_ENTER_SHARED))) {
        /* Never acquire an unrelated object behind metadata ownership. */
        lua_assert(!luaW_ownsheap(L));
        lua_assert(luaW_active(L->admission) != 0);
        L->native_depth++;
        L->object_waiting++;
        luaW_deactivate(L);
        luaQ_wake(&world->changed, &world->waiters);
        for (;;) {
          luaW_waitresume(L);
          luaA_watchlock(lock);
          scope->held = tryaccess(L, lock, object, VERSION_ENTER_SHARED);
          if (scope->held) break;
          luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
        }
        luaW_resume(L);
        luaC_checksnapshot(L);
        L->object_waiting--;
        L->native_depth--;
      }
      luaX_checksync(pthread_mutex_unlock(&world->mutex));
    }
    if (object != NULL && object->tt == LUA_VTABLE && scope->held == ACCESS_OWNED)
      luaH_quiescewriters(L, gco2t(object), 1);
    if (object != NULL && object->tt == LUA_VTABLE && luaC_tracing(L))
      luaC_prepareweak(L, gco2t(object));
  }
  else if (object != NULL && object->tt == LUA_VTABLE && lock == objectlock(object))
    luaH_syncatomic(gco2t(object));
}

void luaA_begin (lua_State *L, GCObject *object, LuaObjectScope *scope) {
  if (object->tt == LUA_VTABLE) luaA_mutabletable(L, gco2t(object));
  beginaccess(L, objectlock(object), object, scope);
}

uintptr_t luaA_untagtable (lua_State *L, Table *table, uintptr_t sharing) {
  LuaAllocPage *page = luaA_ownerpage(sharing);
  uintptr_t pageowner = luaMP_pageowner(page);
  lua_State *owner = cast(lua_State *, pageowner & ~LUA_PAGE_TASK_PRIVATE);
  uintptr_t resolved = owner == NULL ? LUA_OBJECT_SHARED : cast(uintptr_t, owner);
  lua_assert(owner == NULL || owner == L || luaW_iscollector(L));
  UNUSED(L);
  if (pageowner & LUA_PAGE_TASK_PRIVATE) luaC_unbindtaskrow(owner, page, table);
  else (void)getmarked(table);
  /* A private row has one mutator. After publication every opener resolves
  ** to the same permanent shared state. */
  __atomic_store_n(&table->sharing, resolved, __ATOMIC_RELEASE);
  return resolved;
}

void luaA_beginpayload (lua_State *L, Udata *object, LuaObjectScope *scope) {
  beginaccess(L, &object->payload_access, obj2gco(object), scope);
}

void luaA_beginlock (lua_State *L, LuaObjectLock *lock, LuaObjectScope *scope) {
  beginaccess(L, lock, NULL, scope);
}

int luaA_begindetached (lua_State *L, LuaObjectLock *lock) {
  uintptr_t token = cast(uintptr_t, luaQ_ownertoken());
  int held = luaA_tryownership(lock, token);
  if (!held) {
    LuaWorld *world = &G(L)->world;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    do {
      luaA_watchlock(lock);
      held = luaA_tryownership(lock, token);
      if (!held) luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
    } while (!held);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
  }
  return held == ACCESS_OWNED;
}

void luaA_enddetached (lua_State *L, LuaObjectLock *lock) {
  lua_assert(luaA_lockowner(lock) == luaQ_ownertoken());
  luaA_unlockwatched(L, lock);
}

static void releasescope (lua_State *L, LuaObjectScope *scope) {
  int reservation = scope->held;
  scope->held = 0;
  lua_assert(!reservation || luaA_lockowner(scope->lock) == luaX_token(L));
  if (reservation == ACCESS_OWNED) {
    GCObject *object = iscollectable(&scope->root.value)
      ? gcvalue(&scope->root.value) : NULL;
    version(object, scope->lock, VERSION_LEAVE);
    if (object != NULL && scope->lock == objectlock(object) && luaA_local(L, object))
      __atomic_store_n(&scope->lock->word, 0, __ATOMIC_RELEASE);
    else
      luaA_unlockwatched(L, scope->lock);
  }
}

void luaA_endrooted (lua_State *L, LuaObjectScope *scope) {
  lua_assert(L->object_scopes == scope);
  releasescope(L, scope);
  if (scope->saved_top >= 0)
    L->top.p = restorestack(L, scope->saved_top);
  L->object_scopes = scope->previous;
}

void luaA_end (lua_State *L, LuaObjectScope *scope) {
  luaA_endrooted(L, scope);
  luaR_poproot(L, &scope->root);
}

/* Called before longjmp, while abandoned scopes' native storage still lives.
** The protected boundary restores its saved root head immediately after jump. */
void luaA_unwind (lua_State *L, LuaObjectScope *target) {
  while (L->object_scopes != target) {
    LuaObjectScope *scope = L->object_scopes;
    lua_assert(scope != NULL);
    releasescope(L, scope);
    L->object_scopes = scope->previous;
  }
}

/* Error handlers may execute arbitrary Lua before the final throw. Retain the
** roots, but release object ownership; the failed operation never resumes. */
void luaA_release (lua_State *L) {
  LuaObjectScope *scope;
  for (scope = L->object_scopes; scope != NULL; scope = scope->previous)
    releasescope(L, scope);
}

/* Managed admission and the replacement barrier retain the old registry
** until a successful snapshot has been shaded or rooted. */
luaAT_entry(, int, luaA_tryregistry, (global_State *g, TValue *value), (g, value)) {
  return luaA_readslot(&g->registry_sequence, &g->l_registry, value);
}

void luaA_getregistry (lua_State *L, LuaNativeRoot *result) {
  global_State *g = G(L);
  TValue value;
  if (luaA_tryregistry(g, &value))
    luaR_copyroot(L, result, &value);
  else {
    LuaObjectScope access;
    luaA_beginlock(L, &g->registry_access, &access);
    luaR_copyroot(L, result, &g->l_registry);
    luaA_end(L, &access);
  }
}

void luaA_storeregistry (lua_State *L, const TValue *value) {
  global_State *g = G(L);
  uint64_t before;
  lua_assert(luaW_iscollector(L) ||
             luaA_lockowner(&g->registry_access) == luaX_token(L));
  luaA_sharevalue(L, value);
  luaC_prewrite(L, &g->l_registry, value);
  before = __atomic_load_n(&g->registry_sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&g->registry_sequence, before + 1, __ATOMIC_RELEASE);
  setobj2t(L, &g->l_registry, value);
  __atomic_store_n(&g->registry_sequence, before + 2, __ATOMIC_RELEASE);
}

void luaA_getmetatable (lua_State *L, const TValue *object, LuaNativeRoot *result) {
  /* A binding is a single pointer. Managed admission and the writer's
  ** deletion barrier keep a detached metatable alive until we root it. */
  Table *mt = luaA_readmetatable(G(L), object);
  if (mt != NULL) { sethvalue(L, &result->value, mt); }
  else setnilvalue(&result->value);
}

void luaA_storeudatameta (Udata *owner, Table *mt) {
  /* Saturate at an odd version to prevent reuse after counter exhaustion. */
  uint32_t changing = __atomic_load_n(&owner->metatable_version,
                                      __ATOMIC_RELAXED) | 1u;
  __atomic_store_n(&owner->metatable_version, changing, __ATOMIC_RELEASE);
  __atomic_store_n(&owner->metatable, mt, __ATOMIC_RELEASE);
  if (l_likely(changing != UINT32_MAX))
    __atomic_store_n(&owner->metatable_version, changing + 1u, __ATOMIC_RELEASE);
}

/* The layout scope excludes all writers. A detached metatable may still
** carry the flag. Invalidating a newer binding is harmless if it changes
** after the identity check. */
void luaA_invalidatedirectindex (lua_State *L, Table *mt) {
  global_State *g = G(L);
  if (__atomic_load_n(&g->mt[LUA_TSTRING], __ATOMIC_ACQUIRE) == mt)
    __atomic_store_n(&g->string_index, NULL, __ATOMIC_RELEASE);
  __atomic_fetch_and(&mt->flags, cast_byte(~LUA_TABLE_DIRECT_INDEX),
                     __ATOMIC_RELEASE);
}

void luaA_setmetatable (lua_State *L, const TValue *object, Table *mt) {
  LuaNativeRoot rooted_object, rooted_mt;
  luaR_pushroot(L, &rooted_object);
  luaR_setroot(L, &rooted_object, object);
  object = &rooted_object.value;
  luaR_pushroot(L, &rooted_mt);
  if (mt) sethvalue(L, &rooted_mt.value, mt);
  if (ttistable(object) || ttisfulluserdata(object)) {
    LuaObjectScope first, second;
    GCObject *owner = gcvalue(object);
    GCObject *other = mt ? obj2gco(mt) : owner;
    int pair = owner != other;
    int ownerfirst = cast(uintptr_t, owner) < cast(uintptr_t, other);
    if ((ttistable(object) && luaC_tasktable(hvalue(object))) ||
        (luaC_taskuserdata(owner) && mt != NULL &&
         !(luaA_tableowner(mt) & LUA_OBJECT_SHARED)))
      luaC_sealtask(L);
    luaA_begin(L, ownerfirst ? owner : other, &first);
    if (pair) luaA_begin(L, ownerfirst ? other : owner, &second);
    if (luaC_taskuserdata(owner)) {
      global_State *g = G(L);
      TValue method;
      /* Layout contention does not make a private object escape. */
      int finalizable = mt != NULL && !(g->gcstp & GCSTPCLS) &&
        !tagisempty(luaH_getshortowned(mt, g->tmname[TM_GC], &method));
      if (luaC_bindtaskuserdata(L, uvalue(object), mt, finalizable))
        goto end;
    }
    if (mt != NULL) luaA_publish(L, owner, &rooted_mt.value);
    luaC_prewriteptr(L, luaA_objectmeta(object), mt);
    if (ttistable(object)) luaH_storemetatable(L, hvalue(object), mt);
    else luaA_storeudatameta(uvalue(object), mt);
    if (mt) {
      luaC_objbarrier(L, gcvalue(object), mt);
      luaC_checkfinalizer(L, gcvalue(object), mt);
    }
  end:
    if (pair) luaA_end(L, &second);
    luaA_end(L, &first);
  }
  else {
    int type = ttype(object);
    global_State *g = G(L);
    uint64_t sequence;
    Table *index = NULL;
    LuaObjectScope access, layout;
    int cache = type == LUA_TSTRING && mt != NULL && luaA_localtable(L, mt) &&
      mt->metatable == NULL &&
      !(__atomic_load_n(&mt->sequence, __ATOMIC_RELAXED) & 1);
    /* Start with a private, strong metatable. Keep its layout owned until
    ** both the binding and the derived index are visible to other states. */
    if (cache) luaA_begin(L, obj2gco(mt), &layout);
    luaA_beginlock(L, &g->metatable_access[type], &access);
    if (cache) {
      TValue field;
      if (luaH_getshortowned(mt, g->tmname[TM_INDEX], &field) == LUA_VTABLE) {
        index = hvalue(&field);
        __atomic_fetch_or(&mt->flags, LUA_TABLE_DIRECT_INDEX, __ATOMIC_RELEASE);
      }
    }
    if (mt != NULL) luaA_share(L, obj2gco(mt));
    luaC_prewriteptr(L, __atomic_load_n(&g->mt[type], __ATOMIC_RELAXED), mt);
    sequence = __atomic_load_n(&g->metatable_sequence[type], __ATOMIC_RELAXED);
    __atomic_store_n(&g->metatable_sequence[type], sequence + 1, __ATOMIC_RELEASE);
    if (type == LUA_TSTRING)
      __atomic_store_n(&g->string_index, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g->mt[type], mt, __ATOMIC_RELEASE);
    if (index != NULL)
      __atomic_store_n(&g->string_index, index, __ATOMIC_RELEASE);
    __atomic_store_n(&g->metatable_sequence[type], sequence + 2, __ATOMIC_RELEASE);
    luaA_end(L, &access);
    if (cache) luaA_end(L, &layout);
  }
  luaR_poproot(L, &rooted_mt);
  luaR_poproot(L, &rooted_object);
}

/* Discover under owner access and retain it when address order permits.
** Recheck after acquiring both objects; GC can run during an ownership wait. */
static int objectandmeta (lua_State *L, const TValue *object,
                          LuaObjectScope *first, LuaObjectScope *second,
                          LuaNativeRoot *metatable) {
  GCObject *owner = gcvalue(object);
  for (;;) {
    Table *mt;
    luaA_begin(L, owner, first);
    mt = luaA_objectmeta(object);
    if (mt) { sethvalue(L, &metatable->value, mt); }
    else setnilvalue(&metatable->value);
    if (mt == NULL || obj2gco(mt) == owner) {
      return 1;
    }
    else {
      GCObject *other = obj2gco(mt);
      int ownerfirst = cast(uintptr_t, owner) < cast(uintptr_t, other);
      if (ownerfirst)
        luaA_begin(L, other, second);
      else {
        luaA_end(L, first);
        luaA_begin(L, other, first);
        luaA_begin(L, owner, second);
      }
      if (luaA_objectmeta(object) == mt)
        return 2;
      luaA_end(L, second);
      luaA_end(L, first);
    }
  }
}

static void endpair (lua_State *L, LuaObjectScope *first,
                      LuaObjectScope *second, int count) {
  if (count == 2) luaA_end(L, second);
  luaA_end(L, first);
}

/* The returned value is copied into the caller's live, GC-visible snapshot. */
static void metafield (lua_State *L, Table *mt, TString *key,
                       LuaNativeRoot *result, int event) {
  TValue value;
  setnilvalue(&result->value);
  if (mt == NULL)
    return;
  if (tagisempty(luaH_getshortowned(mt, key, &value))) {
    if (event >= 0 && event <= TM_EQ)
      __atomic_fetch_or(&mt->flags, cast_byte(1u << event), __ATOMIC_RELAXED);
  }
  else
    luaR_setroot(L, result, &value);
}

/* Managed admission retains the metatable and its buffers through this
** nonparking lookup. Validate the type slot as well as the table snapshot:
** a detached metatable can be modified before it is installed again. */
int luaA_readtypefield (lua_State *L, int type, TString *key, TValue *result) {
  global_State *g = G(L);
  uint64_t sequence;
  TValue value;
  Table *mt;
  if (type == LUA_TSTRING && key == g->tmname[TM_INDEX]) {
    Table *index = luaA_stringindex(L);
    if (index != NULL) {
      sethvalue(L, result, index);
      return 1;
    }
  }
  sequence = __atomic_load_n(&g->metatable_sequence[type], __ATOMIC_ACQUIRE);
  if (sequence & 1) return 0;
  mt = __atomic_load_n(&g->mt[type], __ATOMIC_ACQUIRE);
  if (mt == NULL) setnilvalue(&value);
  else if (!luaH_readshortstr(g, L, mt, key, &value)) return 0;
  if (__atomic_load_n(&g->metatable_sequence[type], __ATOMIC_ACQUIRE) != sequence)
    return 0;
  setobj(L, result, &value);
  return 1;
}

/* The receiver version covers the entire method lookup, including a
** detach/reattach of the same metatable. The table reader covers its fields
** and falls back if weak cutoffs or layout changes need ownership. */
l_sinline LUA_ARM_INLINE int readboundfield (
    lua_State *L, const TValue *object, TString *key, TValue *result) {
  Table *mt;
  mt = luaA_objectmeta(object);
  if (mt == NULL) {
    setnilvalue(result);
    return 1;
  }
  return luaH_readshortstr(G(L), L, mt, key, result);
}

luaAT_entry(, int, luaA_readobjectfield,
    (lua_State *L, const TValue *object, TString *key, TValue *result),
    (L, object, key, result)) {
  if (ttisfulluserdata(object)) {
    const uint32_t *binding = &uvalue(object)->metatable_version;
    uint32_t before = __atomic_load_n(binding, __ATOMIC_ACQUIRE);
    return !(before & 1) && readboundfield(L, object, key, result) &&
           before == __atomic_load_n(binding, __ATOMIC_ACQUIRE);
  }
  else {
    const uint64_t *binding = &hvalue(object)->sequence;
    uint64_t before = __atomic_load_n(binding, __ATOMIC_ACQUIRE);
    return !(before & 1) && readboundfield(L, object, key, result) &&
           before == __atomic_load_n(binding, __ATOMIC_ACQUIRE);
  }
}

void luaA_metafield (lua_State *L, const TValue *object, TString *key,
                     LuaNativeRoot *result, int event) {
  LuaNativeRoot owner, metatable, rooted_key;
  LuaObjectScope first, second;
  TValue value;
  int perobject = ttistable(object) || ttisfulluserdata(object);
  if (perobject ? luaA_readobjectfield(L, object, key, &value)
                : luaA_readtypefield(L, ttype(object), key, &value)) {
    luaR_setroot(L, result, &value);
    return;
  }
  luaR_pushroot(L, &owner);
  luaR_setroot(L, &owner, object);
  luaR_pushroot(L, &metatable);
  luaR_pushroot(L, &rooted_key);
  setsvalue(L, &rooted_key.value, key);
  if (perobject) {
    int count = objectandmeta(L, &owner.value, &first, &second, &metatable);
    Table *mt = ttistable(&metatable.value) ? hvalue(&metatable.value) : NULL;
    metafield(L, mt, key, result, event);
    endpair(L, &first, &second, count);
  }
  else {
    int type = ttype(&owner.value);
    for (;;) {
      Table *mt;
      luaA_getmetatable(L, &owner.value, &metatable);
      mt = ttistable(&metatable.value) ? hvalue(&metatable.value) : NULL;
      if (mt) luaA_begin(L, obj2gco(mt), &first);
      if (__atomic_load_n(&G(L)->mt[type], __ATOMIC_ACQUIRE) == mt) {
        metafield(L, mt, key, result, event);
        if (mt) luaA_end(L, &first);
        break;
      }
      if (mt) luaA_end(L, &first);
    }
  }
  luaR_poproot(L, &rooted_key);
  luaR_poproot(L, &metatable);
  luaR_poproot(L, &owner);
}

/* The interpreter already tried the nonparking lookup and the first
** inherited hit. Keep the rooted retries and ordered pair acquisition
** out of the hot instruction stream. */
lu_byte __attribute__((cold)) luaA_index (lua_State *L, Table *table,
    const TValue *key, TValue *result, LuaNativeRoot *method) {
  LuaNativeRoot owner, metatable;
  LuaObjectScope first, second;
  lu_byte tag;
  int count;
  if (luaH_tryindex(L, table, key, result, &method->value, &tag, 0)) {
    luaC_tracevalue(L, &method->value);
    return tag;
  }
  luaR_pushroot(L, &owner);
  sethvalue(L, &owner.value, table);
  luaR_pushroot(L, &metatable);
  /* A reader behind a temporary layout owner need not become the next
  ** exclusive writer. Keep the metatable rooted if the wait can park,
  ** then resolve the key and binding again under renewed admission. */
  for (int retry = 0; retry < 4 && !L->resume_with_parent; retry++) {
    Table *wait = table;
    if (luaH_privateindex(L, table) && table->metatable != NULL) {
      wait = table->metatable;
      sethvalue(L, &metatable.value, wait);
      luaC_tracepointer(L, wait);
    }
    /* Retry once even if the owner released before registration. */
    if (!luaH_waitlayout(L, wait) && retry != 0) break;
    if (luaH_tryindex(L, table, key, result, &method->value, &tag, 0)) {
      luaC_tracevalue(L, &method->value);
      goto done;
    }
  }
  count = objectandmeta(L, &owner.value, &first, &second, &metatable);
  tag = luaH_getowned(table, key, result);
  if (!tagisempty(tag)) luaC_tracevalue(L, result);
  setnilvalue(&method->value);
  if (tagisempty(tag)) {
    Table *mt = ttistable(&metatable.value) ? hvalue(&metatable.value) : NULL;
    metafield(L, mt, G(L)->tmname[TM_INDEX], method, TM_INDEX);
    if (ttisnil(&method->value)) {
      setnilvalue(result);
      tag = LUA_VNIL;
    }
  }
  endpair(L, &first, &second, count);
 done:
  luaR_poproot(L, &metatable);
  luaR_poproot(L, &owner);
  return tag;
}

int luaA_assign (lua_State *L, const TValue *object, const TValue *key,
                 TValue *value, LuaNativeRoot *method) {
  Table *table = hvalue(object);
  LuaNativeRoot metatable;
  LuaObjectScope first, second;
  int handled, count;
  setnilvalue(&method->value);
  if (luaA_mutabletable(L, table) & LUA_OBJECT_SHARED) {
    luaA_sharevalue(L, key);
    luaA_sharevalue(L, value);
    if (luaH_setshared(L, table, key, value, 0)) return 1;
  }
  /* Only a missing key with a metatable needs paired ownership. Recheck
  ** after the ordered pair is acquired: either object may have changed. */
  luaR_pushroot(L, &metatable);
  count = objectandmeta(L, object, &first, &second, &metatable);
  handled = luaH_assignowned(L, table, key, value, 0);
  if (!handled) {
    Table *mt = hvalue(&metatable.value);
    metafield(L, mt, G(L)->tmname[TM_NEWINDEX], method, TM_NEWINDEX);
    handled = ttisnil(&method->value);
    if (handled) luaH_assignowned(L, table, key, value, 1);
  }
  endpair(L, &first, &second, count);
  luaR_poproot(L, &metatable);
  return handled;
}

int luaA_installsubtable (lua_State *L, const TValue *object,
                           TString *name, LuaNativeRoot *candidate) {
  Table *table = hvalue(object);
  LuaNativeRoot metatable;
  LuaObjectScope first, second;
  TValue current;
  Table *mt;
  lu_byte tag;
  int count, handled = 1;
  lua_assert(ttistable(&candidate->value));
  /* Complete publication of the candidate's graph before owning the
  ** destination. The field may gain another table while we prepare it. */
  luaA_sharevalue(L, &candidate->value);
  luaR_pushroot(L, &metatable);
  count = objectandmeta(L, object, &first, &second, &metatable);
  tag = luaH_getshortowned(table, name, &current);
  mt = luaA_objectmeta(object);
  if (novariant(tag) == LUA_TTABLE)
    luaR_setroot(L, candidate, &current);
  else if (tagisempty(tag) && mt != NULL &&
           !tagisempty(luaH_getshortowned(mt, G(L)->tmname[TM_NEWINDEX], &current)))
    handled = 0;
  else {
    TValue key;
    setsvalue(L, &key, name);
    luaH_assignowned(L, table, &key, &candidate->value, 1);
  }
  endpair(L, &first, &second, count);
  luaR_poproot(L, &metatable);
  return handled;
}
