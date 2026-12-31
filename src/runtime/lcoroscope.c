/* Coroutine operation ownership. See Copyright Notice in lua.h */
#define lcoroscope_c
#define LUA_CORE
#include "lprefix.h"

#include "lapi.h"
#include "lcoroscope.h"
#include "lgc.h"

void luaO_publish (LuaCoroutineScope *scope) {
  if (scope->ownership == LUA_CO_LOCAL) {
    lua_State *source = scope->source, *target = scope->target;
    luaW_enrollpeer(target);
    scope->ownership = LUA_CO_SHARED;
    lua_assert(__atomic_load_n(&target->operation, __ATOMIC_RELAXED) == NULL);
    __atomic_store_n(&target->operation, scope, __ATOMIC_RELEASE);
    /* A later trace sees these roots in the participation directory. A
    ** trace that already sampled the directory gets both from the barrier. */
    __atomic_fetch_add(&source->owned_operations, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&target->operation_roots, 1, __ATOMIC_RELEASE);
    luaC_tracepointer(source, source);
    luaC_tracepointer(source, target);
  }
}

int luaO_claim (lua_State *L, lua_State *co, LuaCoroutineScope *scope,
                int root) {
  int available;
  lua_assert(G(L) == G(co));
  lua_assert(L->native_depth != 0);  /* caller's C activation */
  available = __atomic_load_n(&co->task_owner, __ATOMIC_ACQUIRE) == NULL &&
              __atomic_load_n(&co->operation, __ATOMIC_ACQUIRE) == NULL &&
              co->resume_active == 0 && co->close_active == 0 &&
              co->callback_active == 0 &&
              !(co->status == LUA_OK && co->ci != &co->base_ci);
  if (available) {
    scope->context = luaX_boundcontext(L);
    lua_assert(scope->context == luaE_getnativestackcontext());
    scope->previous = scope->context->coroutine_scopes;
    scope->context->coroutine_scopes = scope;
    scope->source = L;
    scope->target = co;
    scope->ownership = LUA_CO_LOCAL;
    if (root) luaO_publish(scope);
  }
  return available;
}

/* The owner still holds both gates. Publish before a poll or native call
** can make either stack independently accessible. */
void luaO_publishpair (lua_State *source, lua_State *target) {
  LuaCoroutineScope *scope = luaX_boundcontext(source)->coroutine_scopes;
  for (; scope != NULL; scope = scope->previous) {
    if (scope->source == source && scope->target == target) {
      luaO_publish(scope);
      return;
    }
  }
}

int luaO_begin (lua_State *L, lua_State *co, LuaCoroutineScope *scope) {
  int available;
  luaX_lockpair(L, co);
  available = luaO_claim(L, co, scope, 1);
  luaX_unlockpair(L, co);
  return available;
}
/* Recovery can yield the claim to an error handler while keeping the target
** rooted. Unwinding can retire scopes without borrowing either Lua stack. */
static void release (LuaCoroutineScope *scope) {
  if (scope->ownership == LUA_CO_SHARED) {
    lua_assert(__atomic_load_n(&scope->target->operation, __ATOMIC_RELAXED) == scope);
    __atomic_store_n(&scope->target->operation, NULL, __ATOMIC_RELEASE);
    scope->ownership = LUA_CO_RELEASED;
  }
}

void luaO_end (LuaCoroutineScope *scope) {
  NativeStackContext *context = scope->context;
  lua_assert(context == luaE_getnativestackcontext() &&
             context->coroutine_scopes == scope);
  release(scope);
  context->coroutine_scopes = scope->previous;
  if (scope->ownership == LUA_CO_RELEASED) {
    lua_assert(__atomic_load_n(&scope->source->owned_operations, __ATOMIC_RELAXED) != 0);
    lua_assert(__atomic_load_n(&scope->target->operation_roots, __ATOMIC_RELAXED) != 0);
    __atomic_fetch_sub(&scope->source->owned_operations, 1, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&scope->target->operation_roots, 1, __ATOMIC_RELEASE);
  }
}

void luaO_release (LuaCoroutineScope *boundary) {
  LuaCoroutineScope *scope = luaE_getnativestackcontext()->coroutine_scopes;
  for (; scope != boundary; scope = scope->previous) {
    lua_assert(scope != NULL);
    luaO_publish(scope);
    release(scope);
  }
}

void luaO_unwind (LuaCoroutineScope *boundary) {
  NativeStackContext *context = luaE_getnativestackcontext();
  while (context->coroutine_scopes != boundary) {
    lua_assert(context->coroutine_scopes != NULL);
    luaO_end(context->coroutine_scopes);
  }
}

l_sinline int statusowned (lua_State *co) {
  if (__atomic_load_n(&co->task_owner, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&co->operation, __ATOMIC_ACQUIRE) != NULL || co->resume_active ||
      co->close_active || co->callback_active) return LUA_CO_NORMAL;
  if (co->status == LUA_YIELD) return LUA_CO_SUSPENDED;
  if (co->status != LUA_OK) return LUA_CO_DEAD;
  if (co->ci != &co->base_ci) return LUA_CO_NORMAL;
  return co->top.p == co->ci->func.p + 1 ? LUA_CO_DEAD : LUA_CO_SUSPENDED;
}

int luaO_trystatus (lua_State *L, lua_State *co) {
  int reservation, status;
  if (L == co) return LUA_CO_RUNNING;
  reservation = luaX_tryreserve(co);
  if (reservation == 0) return -1;
  status = statusowned(co);
  luaX_endreserve(co, reservation);
  return status;
}

int luaO_status (lua_State *L, lua_State *co) {
  int status = luaO_trystatus(L, co);
  if (status >= 0) return status;
  LuaWorldScope suspended = luaW_suspendapi();
  lua_lock(co);
  status = statusowned(co);
  lua_unlock(co);
  luaW_restoreapi(suspended);
  return status;
}
