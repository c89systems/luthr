/* Adaptive stable sorting for the Luthr module. See lua.h for license. */
#define LUA_LIB
#include "lprefix.h"

#include <limits.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lapi.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "ldo.h"
#include "lroots.h"
#include "lscheduler.h"
#include "lspawn.h"
#include "ltable.h"
#include "lvm.h"

enum { MIN_RUN = 8192, MAX_WORKERS = 32 };

static unsigned minimum (unsigned a, unsigned b) { return a < b ? a : b; }

typedef struct Sort {
  TValue *values, *keys;
  unsigned *order, *scratch;
  unsigned count, chunk, width;
  int custom, by;
  LuaNativeRoot valuesroot, keysroot, storage, callback;
} Sort;

/* Keep collectable values alive independently of edits to the source.
** The private strong tables back the untraced contiguous arrays. */
static void roottop (lua_State *L, LuaNativeRoot *root) {
  lua_lock(L);
  luaR_pushroot(L, root);
  luaR_copyroot(L, root, s2v(L->top.p - 1));
  L->top.p--;
  lua_unlock(L);
}

static void newroots (lua_State *L, LuaNativeRoot *root, unsigned n, int shared) {
  lua_createtable(L, cast_int(n), 0);
  if (shared) {
    lua_lock(L);
    luaA_sharevalue(L, s2v(L->top.p - 1));
    lua_unlock(L);
  }
  roottop(L, root);
}

static void store (lua_State *L, TValue *values, unsigned i, LuaNativeRoot *root) {
  setobj(L, &values[i], s2v(L->top.p - 1));
  if (iscollectable(&values[i]))
    luaH_setint(L, hvalue(&root->value), i + 1, &values[i]);
  L->top.p--;
}

static void pollwork (lua_State *L, unsigned *work) {
  if (++*work == LUA_NATIVE_WORK_SLICE) {
    *work = 0;
    luaX_poll(L);
  }
}

/* Called with the Lua stack reserved. Lua calls can relocate that stack. */
static int less (lua_State *L, Sort *sort, unsigned a, unsigned b) {
  const TValue *left = sort->keys + a, *right = sort->keys + b;
  StkId top = L->top.p;
  int result;
  if (sort->custom) {
    setobj2s(L, top, &sort->callback.value);
    setobj2s(L, top + 1, left);
    setobj2s(L, top + 2, right);
    L->top.p += 3;
    luaD_callnoyield(L, top, 1);
    result = !l_isfalse(s2v(L->top.p - 1));
    L->top.p--;
  }
  else if (ttisinteger(left) && ttisinteger(right))
    result = ivalue(left) < ivalue(right);
  else if ((ttisnumber(left) && ttisnumber(right)) ||
           (ttisstring(left) && ttisstring(right)))
    result = luaV_lessthan(L, left, right);
  else {
    setobj2s(L, top, left);
    setobj2s(L, top + 1, right);
    L->top.p += 2;
    lua_unlock(L);
    result = lua_compare(L, -2, -1, LUA_OPLT);
    lua_lock(L);
    L->top.p -= 2;
  }
  return result;
}

static void merge (lua_State *L, Sort *sort, unsigned *src, unsigned *dst,
                   unsigned a, unsigned mid, unsigned b, unsigned end,
                   unsigned lo, unsigned hi, unsigned *work) {
  while (lo < hi) {
    if (b < end && (a == mid || less(L, sort, src[b], src[a])))
      dst[lo++] = src[b++];
    else dst[lo++] = src[a++];
    pollwork(L, work);
  }
}

/* Merge adjacent runs, choosing the left on ties. Workers touch disjoint
** slices of both arrays. Always hand the next phase a result in order[]. */
static void merges (lua_State *L, Sort *sort, unsigned lo, unsigned hi) {
  unsigned *src = sort->order, *dst = sort->scratch;
  unsigned work = 0, i;
  lua_lock(L);
  for (unsigned width = 1; width < hi - lo; width *= 2) {
    unsigned *swap;
    for (i = lo; i < hi;) {
      unsigned mid = i + minimum(width, hi - i);
      unsigned end = mid + minimum(width, hi - mid);
      merge(L, sort, src, dst, i, mid, mid, end, i, end, &work);
      i = end;
    }
    swap = src; src = dst; dst = swap;
  }
  if (src != sort->order) {
    for (i = lo; i < hi;) {
      unsigned n = minimum(hi - i, LUA_NATIVE_WORK_SLICE);
      memcpy(sort->order + i, src + i, n * sizeof(*src));
      i += n;
      luaX_poll(L);
    }
  }
  lua_unlock(L);
}

/* Each worker owns a fixed output stripe, even for the final merge.
** Binary search finds how many left-run entries precede that stripe.
** Equal entries from the left must precede all ties from the right. */
static void stripe (lua_State *L, Sort *sort, unsigned lo, unsigned hi) {
  unsigned width = sort->width;
  unsigned start = lo - lo % (2 * width);
  unsigned mid = start + minimum(width, sort->count - start);
  unsigned end = mid + minimum(width, sort->count - mid);
  unsigned a = lo - minimum(lo - start, end - mid);
  unsigned limit = minimum(lo, mid), b, work = 0;
  unsigned *src = sort->order;
  lua_lock(L);
  while (a < limit) {
    unsigned pos = a + (limit - a) / 2;
    b = mid + (lo - pos);
    if (less(L, sort, src[b - 1], src[pos])) limit = pos;
    else a = pos + 1;
  }
  b = mid + (lo - a);
  merge(L, sort, src, sort->scratch, a, mid, b, end, lo, hi, &work);
  lua_unlock(L);
}

static void run (lua_State *L, Sort *sort, unsigned index) {
  unsigned i, work = 0, lo = index * sort->chunk;
  unsigned hi = minimum(lo + sort->chunk, sort->count);
  if (sort->width != 0) {
    stripe(L, sort, lo, hi);
    return;
  }
  if (sort->by) {
    lua_lock(L);
    for (i = lo; i < hi; i++) {
      setobj2s(L, L->top.p, &sort->callback.value);
      setobj2s(L, L->top.p + 1, &sort->values[i]);
      L->top.p += 2;
      luaD_callnoyield(L, L->top.p - 2, 1);
      store(L, sort->keys, i, &sort->keysroot);
      pollwork(L, &work);
    }
    lua_unlock(L);
  }
  merges(L, sort, lo, hi);
}

static int worker (lua_State *L) {
  unsigned index;
  Sort *sort = luaSC_workerdata(L, &index);
  if (sort == NULL) return luaL_error(L, "invalid sort worker invocation");
  run(L, sort, index);
  /* A successful self-close also ends the coroutine, but returns no values. */
  lua_pushboolean(L, 1);
  return 1;
}

static LuaScheduler *scheduler (lua_State *L) {
  LuaExecution *execution = luaQ_current();
  LuaScheduler *s;
  LuaWorldScope scope;
  /* Keep per-invocation controls on their original execution. */
  if (L->policy != NULL || lua_gethook(L) != NULL) return NULL;
  /* Re-entry through an opaque native frame retains a permit that a
  ** worker may need. Nested native calls on this execution reuse it. */
  if (execution != NULL)
    return execution->native_depth == 0 ? execution->scheduler : NULL;
  scope = luaW_suspendapi();
  if (luaSP_scheduler(L, &s) != 0) s = NULL;
  luaW_restoreapi(scope);
  return s;
}

static void dispatch (lua_State *L, Sort *sort, unsigned count) {
  LuaNativeRoot records;
  LuaScheduler *s;
  const uintptr_t mask = _Alignof(LuaWorker) - 1;
  void *storage;
  LuaWorker *workers;
  unsigned i;
  luaL_checkstack(L, cast_int(count) + 8, "sort workers");
  /* Stack gate tags require stronger alignment than userdata provides
  ** (256 bytes on ARMhf). Keep the original userdata rooted through join. */
  storage = lua_newuserdatauv(L, count * sizeof(*workers) + mask, 0);
  workers = cast(LuaWorker *, (cast(uintptr_t, storage) + mask) & ~mask);
  memset(workers, 0, count * sizeof(*workers));
  roottop(L, &records);
  for (i = 0; i < count; i++) {
    LuaWorldScope scope;
    workers[i].thread = lua_newthread(L);
    luaQ_pushmanaged(L, worker, 0);
    scope = luaW_suspendapi();
    lua_xmove(L, workers[i].thread, 1);
    luaW_restoreapi(scope);
  }
  /* Allocations can run a finalizer whose task group replaces or frees
  ** the idle VM scheduler. Resolve it after preparation for every batch.
  ** If capacity shrank, preserve the existing run boundaries locally. */
  s = scheduler(L);
  if (s != NULL && s->config.slots >= count)
    luaSC_runworkers(L, s, workers, count, sort);
  else {
    for (i = 0; i < count; i++) run(L, sort, i);
  }
  lua_pop(L, cast_int(count));
  lua_lock(L);
  luaR_poproot(L, &records);
  lua_unlock(L);
}

static void parallel (lua_State *L, Sort *sort, unsigned count) {
  dispatch(L, sort, count);
  for (sort->width = sort->chunk; sort->width < sort->count; sort->width *= 2) {
    unsigned *swap;
    dispatch(L, sort, count);
    swap = sort->order; sort->order = sort->scratch; sort->scratch = swap;
  }
}

static int sortlist (lua_State *L, int by) {
  Sort sort;
  LuaNativeRoot target;
  unsigned n, i, work = 0, workers = 1;
  lua_Unsigned len;
  size_t stride = (by ? 2 : 1) * sizeof(TValue) + 2 * sizeof(unsigned);
  luaL_checktype(L, 1, LUA_TTABLE);
  if (by || !lua_isnoneornil(L, 2)) luaL_checktype(L, 2, LUA_TFUNCTION);
  lua_settop(L, 2);
  len = lua_rawlen(L, 1);
  luaL_argcheck(L, len <= INT_MAX && len < MAX_SIZE / stride, 1,
                "array too large");
  if (len == 0 || (len == 1 && !by)) return 0;
  n = sort.count = cast_uint(len);
  sort.width = 0;
  sort.by = by;
  sort.custom = !by && !lua_isnil(L, 2);
  if (n >= 2 * MIN_RUN) {
    LuaScheduler *s = scheduler(L);
    if (s != NULL)
      workers = minimum(s->config.slots, minimum(n / MIN_RUN, MAX_WORKERS));
  }
  sort.chunk = (n + workers - 1) / workers;
  sort.values = lua_newuserdatauv(L, stride * n, 0);
  roottop(L, &sort.storage);
  sort.keys = by ? sort.values + n : sort.values;
  sort.order = cast(unsigned *, sort.keys + n);
  sort.scratch = sort.order + n;
  newroots(L, &sort.valuesroot, n, 0);
  if (by) newroots(L, &sort.keysroot, n, workers > 1);
  lua_lock(L);
  luaR_pushroot(L, &sort.callback);
  luaR_copyroot(L, &sort.callback, s2v(L->ci->func.p + 2));
  luaR_pushroot(L, &target);
  luaR_copyroot(L, &target, s2v(L->ci->func.p + 1));
  for (i = 0; i < n; i++) {
    lu_byte tag = luaH_getint(L, hvalue(&target.value), i + 1, s2v(L->top.p));
    if (tagisempty(tag)) setnilvalue(s2v(L->top.p));
    api_incr_top(L);
    store(L, sort.values, i, &sort.valuesroot);
    sort.order[i] = i;
    pollwork(L, &work);
  }
  if (workers > 1) {
    luaA_sharevalue(L, &sort.callback.value);
    luaA_sharevalue(L, &sort.valuesroot.value);
  }
  lua_unlock(L);
  if (workers > 1) parallel(L, &sort, workers);
  else run(L, &sort, 0);
  lua_lock(L);
  luaTK_checkstop(L);
  for (i = 0; i < n; i++) {
    luaH_setint(L, hvalue(&target.value), i + 1, sort.values + sort.order[i]);
    pollwork(L, &work);
  }
  luaR_poproot(L, &target);
  luaR_poproot(L, &sort.callback);
  if (by) luaR_poproot(L, &sort.keysroot);
  luaR_poproot(L, &sort.valuesroot);
  luaR_poproot(L, &sort.storage);
  lua_unlock(L);
  return 0;
}

int luaB_sort (lua_State *L) { return sortlist(L, 0); }
int luaB_sortby (lua_State *L) { return sortlist(L, 1); }
