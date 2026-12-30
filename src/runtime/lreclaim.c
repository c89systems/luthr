/*
** Private garbage retirement and concurrent destruction.
** See Copyright Notice in lua.h
*/
#define lreclaim_c
#define LUA_CORE
#include "lprefix.h"

#include "laccess.h"
#include "lfunc.h"
#include "lgc.h"
#include "lmem.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"

static void registerreclaimer (lua_State *L, LuaWorld *world);
static void unregisterreclaimer (lua_State *L, LuaWorld *world);

static void freeupval (lua_State *L, UpVal *uv) {
  lua_assert(!upisopen(uv));  /* retirement has detached all stack links */
  luaM_free(L, uv);
}


static void freeobj (lua_State *L, GCObject *o) {
  switch (o->tt) {
    case LUA_VPROTO:
      luaF_freeproto(L, gco2p(o));
      break;
    case LUA_VROOTSNAPSHOT:
      luaM_freemem(L, o, luaC_rootsnapshotbytes(gco2roots(o)->capacity));
      break;
    case LUA_VUPVAL:
      freeupval(L, gco2upv(o));
      break;
    case LUA_VLCL: {
      LClosure *cl = gco2lcl(o);
      lua_assert(luaA_lockowner(&cl->access) == NULL);
      luaM_freemem(L, cl, sizeLclosure(cl->nupvalues));
      break;
    }
    case LUA_VCCL: {
      CClosure *cl = gco2ccl(o);
      lua_assert(luaA_lockowner(&cl->access) == NULL);
      luaM_freemem(L, cl, sizeCclosure(cl->nupvalues));
      break;
    }
    case LUA_VTABLE:
      luaH_free(L, gco2t(o));
      break;
    case LUA_VTHREAD:
      luaE_freethread(L, gco2th(o));
      break;
    case LUA_VUSERDATA: {
      Udata *u = gco2u(o);
      luaM_freemem(L, o, sizeudata(u->nuvalue, u->len));
      break;
    }
    case LUA_VSHRSTR: case LUA_VLNGSTR: {
      TString *ts = gco2ts(o);
      if (ts->shrlen == LSTRMEM) {
        LuaOwnedString *owner = cast(LuaOwnedString *, ts);
        luaAL_freeexternal(L, owner->falloc, owner->ud, ts->contents,
                           ts->u.lnglen + 1);
      }
      luaM_freemem(L, ts, luaS_size(ts));
      break;
    }
    default: lua_assert(0);
  }
}

/* The caller owns the dead coroutine's gate, or complete quiescence. */
static void retirethreadlinks (lua_State *L, lua_State *thread) {
    lua_assert(thread != L && thread->native_depth == 0);
    if (__atomic_load_n(&thread->stack_gate.word, __ATOMIC_RELAXED) &
        LUA_GATE_DORMANT) {
      lua_assert(thread->participation.previous == NULL &&
                 thread->openupval == NULL && !thread->reclaim_registered &&
                 thread->publish_previous == NULL);
      return;
    }
    luaM_releasecache(L, thread->allocation);
    luaF_dropupvals(thread, 1);
    luaW_unregister(thread);
    if (thread->reclaim_pages) L->reclaim_pages = 1;
    /* An abandoned protected collection may leave private garbage behind. */
    luaX_checksync(pthread_mutex_lock(&G(L)->world.mutex));
    if (luaC_retired(thread) != NULL) {
      thread->retired_tail->next = luaC_retired(L);
      if (luaC_retired(L) == NULL) L->retired_tail = thread->retired_tail;
      __atomic_store_n(&L->retired, luaC_retired(thread), __ATOMIC_RELEASE);
      __atomic_store_n(&thread->retired, NULL, __ATOMIC_RELEASE);
      thread->retired_tail = NULL;
    }
    if (thread->reclaim_registered) {
      lua_assert(thread->reclaim_workers == 0);
      unregisterreclaimer(thread, &G(L)->world);
    }
    luaX_checksync(pthread_mutex_unlock(&G(L)->world.mutex));
}

static void publishgarbage (lua_State *L, GCObject *head, GCObject *tail) {
  if (L->retired_tail != NULL) L->retired_tail->next = head;
  else __atomic_store_n(&L->retired, head, __ATOMIC_RELEASE);
  L->retired_tail = tail;
  if (!(G(L)->gcstp & GCSTPCLS) && !L->reclaim_registered)
    registerreclaimer(L, &G(L)->world);
}

void luaC_adoptretired (lua_State *L, lua_State *owner) {
  LuaWorld *world = &G(L)->world;
  GCObject *head;
  if (L == owner || luaC_retired(owner) == NULL) return;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  head = luaC_retired(owner);
  if (head != NULL) {
    publishgarbage(L, head, owner->retired_tail);
    __atomic_store_n(&owner->retired, NULL, __ATOMIC_RELEASE);
    owner->retired_tail = NULL;
    if (owner->reclaim_registered && owner->reclaim_workers == 0)
      unregisterreclaimer(owner, world);
  }
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

void luaC_publishretired (lua_State *L, LuaGCFrame *frame) {
  /* Credits precede queue visibility: physical helpers may immediately return
  ** any published block. Publish accounting once for the whole private batch. */
  if (frame->retired_bytes != 0) {
    luaM_creditretired(L, frame->retired_bytes);
    frame->retired_bytes = 0;
  }
  if (frame->retired == NULL) return;
  publishgarbage(frame->reclaimer, frame->retired, frame->retired_tail);
  frame->retired = frame->retired_tail = NULL;
}

static void retirestorage (lua_State *L, GCObject *o) {
  LuaGCFrame *frame = luaC_gcframe();
  switch (o->tt) {
    case LUA_VPROTO: luaF_retireproto(L, gco2p(o)); break;
    case LUA_VTABLE: luaH_retire(L, gco2t(o)); break;
    case LUA_VTHREAD: luaE_retirethread(L, gco2th(o)); break;
    default: luaM_retire_(L, o, cast_sizet(luaC_objsize(o))); break;
  }
  o->next = NULL;
  if (frame != NULL && frame->global == G(L) && frame->batch) {
    if (frame->retired_tail != NULL) frame->retired_tail->next = o;
    else frame->retired = o;
    frame->retired_tail = o;
    return;
  }
  luaX_checksync(pthread_mutex_lock(&G(L)->world.mutex));
  publishgarbage(L, o, o);
  luaX_checksync(pthread_mutex_unlock(&G(L)->world.mutex));
}

/* Shutdown and emergency callers can borrow fields under quiescence. */
void luaC_retireobject (lua_State *L, GCObject *o) {
  if (o->tt == LUA_VSHRSTR) luaS_remove(L, gco2ts(o));
  else if (o->tt == LUA_VUPVAL) {
    UpVal *uv = gco2upv(o);
    if (upisopen(uv)) {
      luaF_unlinkupval(uv);
      uv->owner = NULL;
    }
  }
  else if (o->tt == LUA_VTHREAD) retirethreadlinks(L, gco2th(o));
  retirestorage(L, o);
}

/* Both checks require exclusive stack access and the world mutex. */
static int busythread (lua_State *thread) {
  return thread->native_depth != 0 || thread->reclaim_registered ||
         thread->reclaim_workers != 0;
}

static int unencumbered (lua_State *thread) {
  return thread->openupval == NULL && luaC_retired(thread) == NULL &&
         __atomic_load_n(&thread->publish_previous, __ATOMIC_RELAXED) == NULL;
}

static int simplethreadlinks (lua_State *thread) {
  return unencumbered(thread) &&
         (thread->allocation == NULL || thread->allocation->used_pools == 0);
}

static int detachable (lua_State *thread) {
  LuaStackGate *gate = &thread->stack_gate;
  return luaX_nativecarrier(gate, __ATOMIC_ACQUIRE) == NULL &&
         thread->allocation == NULL && !busythread(thread) &&
         unencumbered(thread) &&
         (gate->native_state == 0 || gate->native_state == LUA_NATIVE_RESULTS) &&
         !gate->arguments[0] && !gate->arguments[1];
}

/* The world mutex excludes new participant and reclaimer borrows.
** A private allocation cache can still lend its owner's gate independently,
** so leave outstanding reservations to normal retirement. */
static int detachidle (lua_State *L, lua_State *thread) {
  LuaStackGate *gate = &thread->stack_gate;
  LuaStackWord word = __atomic_load_n(&gate->word, __ATOMIC_ACQUIRE);
  /* An inline stack can become dormant only by withdrawing a settled
  ** publication under a full stack reservation. The gate already proves
  ** that no owner or construction storage needs to be retired. */
  if (word == LUA_GATE_DORMANT && thread->inline_stack) {
    luaX_checkidlegate(gate);
    lua_assert(thread->participation.previous == NULL && detachable(thread) &&
               luaE_inlinestack(thread, thread->stack.p) && thread->policy == NULL &&
               thread->call_blocks == NULL && thread->strcache == NULL &&
               luaC_taskrootbytes(thread) == 0 && !thread->reclaim_pages);
    return 1;
  }
  if ((word & ~LUA_GATE_DORMANT) ||
      __atomic_load_n(&gate->values, __ATOMIC_ACQUIRE)) return 0;
  if (!detachable(thread)) return 0;
  /* Inline bodies in this list can return directly to their page.
  ** Bodies with auxiliary host storage retain ordinary retirement. */
  if (thread->inline_stack &&
      (!luaE_inlinestack(thread, thread->stack.p) || thread->policy != NULL ||
       thread->call_blocks != NULL ||
       thread->strcache != NULL || luaC_taskrootbytes(thread) != 0))
    return 0;
  if (word == LUA_GATE_DORMANT) {
    lua_assert(thread->participation.previous == NULL);
  }
  else luaW_unenrollidle(G(L), thread);
  if (thread->reclaim_pages) L->reclaim_pages = 1;
  return 1;
}

lu_mem luaC_retiredetached (lua_State *L, lua_State *thread) {
  lu_mem freed = luaE_freedetached(L, thread);
  if (freed == 0) retirestorage(L, obj2gco(thread));
  return freed;
}

/* With no outstanding sweep claims, no upvalue worker can be between
** reading the owner and unlinking its cell. An unreachable idle stack
** with an empty open list can then leave in the first pass. Otherwise
** defer the decision until every upvalue batch has returned. */
void luaC_takeobjects (lua_State *L, LuaSweepWork *work, GCObject **source,
                       GCObject *limit, GCObject *middle, unsigned count) {
  GCObject **tail = &work->next, **detached = &work->detached;
  unsigned state = luaC_markstate(G(L));  /* stable throughout sweep */
  int threads = work->phase == SWEEP_THREADS;
  int detach = (threads || G(L)->sweep_plan.busy == 0) && !luaW_iscollector(L);
  lua_assert(!(state & LUA_MARK_ACTIVE));
  /* Keep the input cursor independent of both output tails. Adjacent
  ** objects in the same list already have the right link. Only splice
  ** across a change of destination, then terminate both lists below. */
  GCObject *o = *source;
  while (o != limit && work->count < count) {
    lua_assert(o != NULL);
    if (o == middle && work->count != 0) break;
    GCObject **link = luaC_alloclink(o);
    GCObject *next = *link;
    lua_assert(!threads || (o->tt == LUA_VTHREAD && isdead(G(L), o)));
    work->count++;
    /* Thread marks always live in the header, never in a page bitmap. */
    lua_assert(o->tt != LUA_VTHREAD ||
               __atomic_load_n(&o->marked, __ATOMIC_RELAXED) != LUA_TASK_PAGE_MARK);
    /* Ordinary stacks retire in the thread phase, after object work has
    ** settled. Inline stacks can return directly to the host page pool. */
    if (detach && o->tt == LUA_VTHREAD && (threads || gco2th(o)->inline_stack) &&
        (threads || luaC_unmarked(state, __atomic_load_n(&o->marked,
                                                          __ATOMIC_RELAXED))) &&
        detachidle(L, gco2th(o))) {
      lua_assert(isdead(G(L), o));
      if (*detached != o) *detached = o;
      detached = link;
      /* An inline stack is much larger than an ordinary sweep record.
      ** Limit the batch to one page's worth of stacks, preserving
      ** any smaller budget from the caller. */
      if (gco2th(o)->inline_stack && count > LUA_ALLOC_PAGE_MAX / sizeof(LuaHostThread))
        count = LUA_ALLOC_PAGE_MAX / sizeof(LuaHostThread);
    }
    else {
      if (*tail != o) *tail = o;
      tail = link;
    }
    o = next;
  }
  *source = o;
  *tail = *detached = NULL;
}

/* A busy shared index or stack binding is retried, never waited on while a
** batch owns private objects. Stacks with open cells survive the object
** phase so each cell can safely reserve its owner's gate. */
int luaC_tryretire (lua_State *L, GCObject *o) {
  if (luaW_iscollector(L)) {
    luaC_retireobject(L, o);
    return SWEEP_RETIRED;
  }
  if (o->tt == LUA_VSHRSTR) {
    int status = luaS_tryretire(L, gco2ts(o));
    if (status != SWEEP_RETIRED) return status;
  }
  else if (o->tt == LUA_VUPVAL) {
    UpVal *uv = gco2upv(o);
    lua_State *owner;
    int reservation = 0;
    uint64_t writing = luaF_trylockcell(uv);
    if (!writing) return SWEEP_RETRY;
    owner = uv->owner;
    if (owner != NULL) {
      reservation = luaX_tryreserve(owner);
      if (reservation != 0) {
        luaF_unlinkupval(uv);
        uv->owner = NULL;
        luaX_endreserve(owner, reservation);
      }
    }
    luaF_unlockcell(uv, writing);
    if (owner != NULL && reservation == 0) return SWEEP_RETRY;
  }
  else if (o->tt == LUA_VTHREAD) {
    lua_State *thread = gco2th(o);
    int reservation = luaX_tryreserve(thread);
    int busy, unlinked = 0;
    if (reservation == 0) return SWEEP_RETRY;
    if (!(__atomic_load_n(&thread->stack_gate.word, __ATOMIC_RELAXED) &
          LUA_GATE_DORMANT)) {
      luaX_checksync(pthread_mutex_lock(&G(L)->world.mutex));
      busy = busythread(thread);
      /* Most scheduled threads allocated through a slot. If they have
      ** nothing to release or transfer, remove the participation record
      ** under the same lock that establishes the absence of borrowers. */
      if (!busy && simplethreadlinks(thread)) {
        luaW_unenroll(thread);
        unlinked = 1;
      }
      luaX_checksync(pthread_mutex_unlock(&G(L)->world.mutex));
      if (busy || (!unlinked && !luaF_dropupvals(thread, 0))) {
        luaX_endreserve(thread, reservation);
        return SWEEP_RETRY;
      }
    }
    if (!unlinked) retirethreadlinks(L, thread);
    else if (thread->reclaim_pages) L->reclaim_pages = 1;
    luaX_endreserve(thread, reservation);
  }
  retirestorage(L, o);
  return SWEEP_RETIRED;
}

/* Claim a bounded private chain while the work owner remains registered.
** The owner's worker count retains its state until every claimant returns. */
static GCObject *takework (lua_State *owner) {
  GCObject *head = luaC_retired(owner);
  GCObject *last = head;
  unsigned count = 1;
  if (head == NULL) return NULL;
  while (count++ < 64 && last->next != NULL) last = last->next;
  __atomic_store_n(&owner->retired, last->next, __ATOMIC_RELEASE);
  last->next = NULL;
  if (luaC_retired(owner) == NULL) owner->retired_tail = NULL;
  owner->reclaim_workers++;
  return head;
}

/* Caller holds world.mutex. Only a successful claim retains its owner. */
static GCObject *takeavailable (LuaWorld *world, lua_State **owner) {
  lua_State *current = __atomic_load_n(&world->reclaimers, __ATOMIC_RELAXED);
  for (; current != NULL; current = current->reclaim_next) {
    GCObject *work = takework(current);
    if (work != NULL) {
      *owner = current;
      return work;
    }
  }
  return NULL;
}

static int canpark (lua_State *L) {
  return L->world_depth == 0 && L->object_scopes == NULL &&
         luaW_scope(L).heap == 0;
}

static void pollreclaimer (lua_State *L) {
  if (canpark(L)) {
    luaX_pollrequests(L);
    luaQ_poll(L);
  }
}

static lu_mem destroywork (lua_State *L, GCObject *head) {
  lu_mem bytes = 0;
  while (head != NULL) {
    GCObject *o = head;
    lu_mem size = cast(lu_mem, luaC_objsize(o));
    head = o->next;
    bytes = size > cast(lu_mem, MAX_LMEM) - bytes
      ? cast(lu_mem, MAX_LMEM) : bytes + size;
    freeobj(L, o);
  }
  luaM_flushdebt(L);
  return bytes;
}

static int completework (lua_State *L, lua_State *owner) {
  LuaWorld *world = &G(L)->world;
  int finished;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  lua_assert(owner->reclaim_workers != 0);
  owner->reclaim_workers--;
  finished = luaC_retired(owner) == NULL && owner->reclaim_workers == 0;
  if (finished && owner->reclaim_registered)
    unregisterreclaimer(owner, world);
  luaQ_wake(&world->changed, &world->waiters);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  return finished;
}

static void registerreclaimer (lua_State *L, LuaWorld *world) {
  lua_State *head;
  lua_assert(!L->reclaim_registered);
  head = __atomic_load_n(&world->reclaimers, __ATOMIC_RELAXED);
  if (head == NULL && !luaC_tracing(L) && !luaC_sweeping(L))
    __atomic_fetch_add(&world->work_epoch, 1, __ATOMIC_RELEASE);
  L->reclaim_next = head;
  L->reclaim_registered = 1;
  __atomic_store_n(&world->reclaimers, L, __ATOMIC_RELEASE);
}

/* Caller owns world.mutex and has no outstanding claimed chunks. */
static void unregisterreclaimer (lua_State *L, LuaWorld *world) {
  lua_State *head = __atomic_load_n(&world->reclaimers, __ATOMIC_RELAXED);
  lua_assert(luaC_retired(L) == NULL && L->reclaim_workers == 0);
  if (head == L)
    __atomic_store_n(&world->reclaimers, L->reclaim_next, __ATOMIC_RELEASE);
  else {
    lua_State *previous = head;
    while (previous != NULL && previous->reclaim_next != L)
      previous = previous->reclaim_next;
    lua_assert(previous != NULL);
    previous->reclaim_next = L->reclaim_next;
  }
  L->reclaim_next = NULL;
  L->reclaim_registered = 0;
  luaQ_wake(&world->changed, &world->waiters);
}

void luaC_reclaim (lua_State *L) {
  LuaWorld *world = &G(L)->world;
  if (L->reclaiming) return;  /* another entry borrowed a parked stack */
  L->reclaiming = 1;
  L->native_depth++;
  if (canpark(L)) {
    for (;;) {
      GCObject *work;
      luaX_checksync(pthread_mutex_lock(&world->mutex));
      if (luaC_retired(L) != NULL && !L->reclaim_registered)
        registerreclaimer(L, world);
      work = takework(L);
      if (work == NULL) {
        if (L->reclaim_workers == 0) {
          if (L->reclaim_registered) unregisterreclaimer(L, world);
          luaX_checksync(pthread_mutex_unlock(&world->mutex));
          break;
        }
        luaW_waitcollector(L, LUA_WAIT_RECLAIM);
        luaX_checksync(pthread_mutex_unlock(&world->mutex));
        continue;
      }
      luaX_checksync(pthread_mutex_unlock(&world->mutex));
      destroywork(L, work);
      if (completework(L, L)) luaC_finishreclaim(L);
      pollreclaimer(L);  /* no claimed work remains on this C stack */
    }
  }
  else {
    /* Emergency retries and teardown keep their existing exclusive scope. */
    for (;;) {
      GCObject *work;
      lua_State *owner = L;
      luaX_checksync(pthread_mutex_lock(&world->mutex));
      work = takework(L);
      if (work == NULL && G(L)->gcemergency) {
        /* A concurrent sweeper can have published garbage on any execution.
        ** An allocation retry must reclaim available storage from all of them,
        ** without waiting on already-claimed native destruction callbacks. */
        work = takeavailable(world, &owner);
      }
      if (work == NULL) {
        if (L->reclaim_registered && L->reclaim_workers == 0)
          unregisterreclaimer(L, world);
        luaX_checksync(pthread_mutex_unlock(&world->mutex));
        break;
      }
      luaX_checksync(pthread_mutex_unlock(&world->mutex));
      destroywork(L, work);
      completework(L, owner);
    }
  }
  luaM_flushdebt(L);
  if (L->reclaim_pages) {
    L->reclaim_pages = 0;
    if (!(G(L)->gcstp & GCSTPCLS))
      luaC_finishreclaim(L);
  }
  L->native_depth--;
  L->reclaiming = 0;
}

void luaC_assistreclaim (lua_State *L) {
  LuaWorld *world = &G(L)->world;
  lu_mem budget = L->assist_debt;
  L->assist_debt = 0;
  if (budget < LUA_GC_ASSIST_BYTES || L->reclaiming || !canpark(L) ||
      L->assist_epoch !=
        __atomic_load_n(&world->work_epoch, __ATOMIC_ACQUIRE))
    return;
  L->reclaiming = 1;
  L->native_depth++;
  while (budget != 0) {
    lua_State *owner;
    GCObject *work;
    lu_mem done;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    work = takeavailable(world, &owner);
    if (work == NULL) {
      /* Outstanding claims are bounded private batches. No shared work is
      ** available to pay this allocation's debt; waiting could depend on a
      ** callback which needs this very mutator to make progress. */
      luaX_checksync(pthread_mutex_unlock(&world->mutex));
      break;
    }
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    done = destroywork(L, work);
    if (completework(L, owner)) luaC_finishreclaim(L);
    budget = done >= budget ? 0 : budget - done;
    pollreclaimer(L);
  }
  L->native_depth--;
  L->reclaiming = 0;
  if (luaC_retired(L) != NULL || L->reclaim_pages)
    luaC_reclaim(L);
}
