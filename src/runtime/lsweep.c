/*
** Shared sweep ownership. Payload work never owns a global heap cursor.
** See Copyright Notice in lua.h
*/
#define lsweep_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>
#include "ldo.h"
#include "lgc.h"
#include "ltablestorage.h"
#include "lscheduler.h"
#include "ltable.h"

_Static_assert(LUA_ALLOC_PAGE_MAX / sizeof(LuaAllocBlock) <= UINT16_MAX,
               "sweep slot ranges fit");

/* Full sweeps use the allocator's directory. Young sweeps keep a separate
** queue so they can drop unowned mature pages. The pool mutex protects both
** cursors against the return of a backing page. */
static void findpage (global_State *g, LuaSweepWork *work, unsigned limit) {
  LuaSweepPlan *plan = &g->sweep_plan;
  unsigned pools = luaMP_sweepcount(g);
  unsigned inspected = 0;
  int young = plan->kind == SWEEP_YOUNG;
  while (plan->page_pool < pools && inspected < limit) {
    unsigned pool = luaMP_sweeppool(plan->page_pool);
    pthread_mutex_t *mutex = luaMP_sweepmutex(g, pool);
    LuaAllocPage **cursor = luaMP_sweepcursor(g, pool);
    luaX_checksync(pthread_mutex_lock(mutex));
    while (*cursor != NULL && inspected < limit) {
      LuaAllocPage *page = *cursor;
      uint64_t epoch = __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED);
      *cursor = young ? page->sweep_next : page->next;
      inspected++;
      if (page->state != LUA_PAGE_OPEN || epoch == 0) continue;
      if (young && epoch < plan->epoch) {
        if (page->owner == NULL) luaMP_untracksweep(g, page);
      }
      else {
        page->state = LUA_PAGE_SWEEPING;
        work->page = page;
        /* A birth in the next epoch already rules out bulk release.
        ** Let this claim split the page even if no slots are free. */
        work->full_page = epoch <= plan->epoch && page->owner == NULL &&
          page->available_previous == NULL && !luaMP_haslocal(page) &&
          __atomic_load_n(&page->remote, __ATOMIC_ACQUIRE) == 0;
        break;
      }
    }
    if (*cursor == NULL) plan->page_pool++;
    luaX_checksync(pthread_mutex_unlock(mutex));
    if (work->page != NULL) break;
  }
  work->count = inspected;
}

/* Split a large page into thirds only while the whole extra sweep
** allowance fits below the hard limit. Otherwise use half a page.
** Round each stride up to a packed mark word (eight slots). The cursor
** keeps ranges disjoint even if the allowance changes between claims. */
static unsigned rangeend (global_State *g, unsigned first, unsigned end) {
  l_mem slack = __atomic_load_n(&g->pacer.sweep_slack, __ATOMIC_RELAXED);
  l_mem remaining = luaP_debt(g);
  if (remaining <= 0) return end;
  unsigned chunk = end > 6 * LUA_TRACE_BATCH && slack && remaining >= slack
                 ? ((end + 23) / 24) * 8 : ((end + 15) / 16) * 8;
  return first + chunk < end ? first + chunk : end;
}

/* Return the budget available for any subsequent claim in this batch.
** Only a sole claimant can leave a suffix pinned for the next worker. */
static unsigned takepage (global_State *g, LuaSweepWork *work, unsigned limit) {
  LuaSweepPlan *plan = &g->sweep_plan;
  if (plan->pending.objects.partial != NULL) {
    work->page = plan->pending.objects.partial;
    plan->pending.objects.partial = NULL;
    work->first = plan->pending.objects.slot;
    work->count = 1;
  }
  else findpage(g, work, limit);
  if (work->page != NULL) work->end = work->page->capacity;
  if (plan->kind != SWEEP_YOUNG || plan->busy || g->pacer.parallelism != 1 ||
      ((work->end <= 6 * LUA_TRACE_BATCH || g->pacer.sweep_mode != LUA_PACE_EARLY) &&
       __atomic_load_n(&g->pacer.nursery_scans, __ATOMIC_RELAXED)))
    return limit;
  if (work->page == NULL) {
    /* A short directory walk can leave enough of the request to
    ** return the withheld stack batch. Charge inspected pages first. */
    if (plan->pending.objects.detached &&
        limit - work->count >= LUA_ALLOC_PAGE_MAX / luaE_inlinebytes(HOST_STACK_SIZE)) {
      limit -= work->count;
      work->count = 0;
    }
  }
  else if (!work->full_page && work->end > 3 * LUA_TRACE_BATCH)
    work->end = rangeend(g, work->first, work->end);
  return limit;
}

int luaC_sweepready (global_State *g) {
  LuaSweepPlan *plan = &g->sweep_plan;
  return plan->phase == SWEEP_OBJECTS &&
    (plan->next != plan->limit || plan->pending.objects.partial != NULL ||
     plan->page_pool < luaMP_sweepcount(g));
}

void luaC_beginsweep (lua_State *L, unsigned kind, l_mem marked) {
  global_State *g = G(L);
  LuaSweepPlan *plan = &g->sweep_plan;
  uint64_t epoch = plan->epoch + 1;
  GCObject *main = obj2gco(mainthread(g));
  lua_assert(luaW_iscollector(L) && !luaC_tracing(L) && !luaC_sweeping(L));
  memset(plan, 0, sizeof(*plan));
  /* The stopped cohort contains every shared birth before this boundary.
  ** Allocations during sweeping set the birth bit for the next cycle. */
  __atomic_store_n(&g->young_work, LUA_YOUNG_SURVIVOR, __ATOMIC_RELEASE);
  plan->epoch = epoch;
  plan->kind = kind;
  {
    unsigned pools = luaMP_sweepcount(g);
    for (unsigned i = 0; i < pools; i++) {
      unsigned pool = luaMP_sweeppool(i);
      *luaMP_sweepcursor(g, pool) = luaMP_sweepstart(g, pool, kind == SWEEP_YOUNG);
    }
  }
  __atomic_fetch_and(&g->world.control, ~cast(LuaWorldControl, AGEBITS),
                   __ATOMIC_RELAXED);
  plan->base_marked = marked;
  plan->next = g->allgc;
  plan->middle = kind == SWEEP_YOUNG ? g->survival : NULL;
  plan->limit = kind == SWEEP_YOUNG ? g->old1 : main;
  plan->finhead = g->finobj;
  plan->finsurvival = g->finobjsur;
  plan->tail[0] = &plan->live[0];
  plan->tail[1] = &plan->live[1];
  g->allgc = plan->limit;
  plan->append = &g->allgc;
  luaC_setstate(g, GCSswpallgc);
  if (kind == SWEEP_MAJOR) {
    g->grayagain = g->weak = g->allweak = g->ephemeron = NULL;
  }
  else if (kind == SWEEP_OLD) {
    LuaSweepWork work = {0};
    int result;
    luaC_setkind(g, KGC_GENMINOR);
    result = luaC_sweepobject(L, main, kind, &work);
    if (result == SWEEP_WATCH) {
      plan->watch.head = main;
      plan->watch.tail = luaC_graylink(main);
      *plan->watch.tail = NULL;
    }
  }
  __atomic_fetch_add(&g->world.work_epoch, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&plan->active, 1, __ATOMIC_RELEASE);
  /* The mark driver can still need to restore its enclosing scope. Admit
  ** sweep helpers only when a sweep driver has entered its payload phase. */
  __atomic_store_n(&g->sweep_workers, 0, __ATOMIC_RELEASE);
}

/* world.mutex protects claims and short list publication. A batch remains
** admitted until all of its objects and discoveries have been returned. */
static void take (LuaSweepWork *work, GCObject **source, unsigned count, int gray) {
  GCObject *first = *source, *object = first, **tail = NULL;
  while (object != NULL && work->count < count) {
    tail = gray ? luaC_graylink(object) : luaC_alloclink(object);
    object = *tail;
    work->count++;
  }
  if (tail != NULL) {
    *source = object;
    work->next = first;
    *tail = NULL;  /* the range now belongs exclusively to this batch */
  }
}

static void claim (lua_State *L, LuaSweepWork *work, unsigned limit, int shared) {
  global_State *g = G(L);
  LuaSweepPlan *plan = &g->sweep_plan;
  unsigned region;
  if (!luaC_sweeping(L)) return;
  if (plan->phase == SWEEP_OBJECTS && plan->next == plan->limit) {
    limit = takepage(g, work, limit);
    if (work->count == 0 && plan->page_retry != NULL)
      take(work, &plan->page_retry, limit, 0);
    work->paged = work->count != 0;
  }
  if (work->count == 0 && plan->next == plan->limit && plan->retry[0] == NULL &&
      plan->retry[1] == NULL && plan->busy == 0 &&
      plan->phase == SWEEP_OBJECTS)
    plan->phase = SWEEP_THREADS;
  if (plan->phase == SWEEP_THREADS && plan->threads == NULL &&
      plan->pending.objects.detached == NULL && plan->busy == 0) {
    luaC_drainbarriers(L);
    plan->pending.gray[0] = g->grayagain; g->grayagain = NULL;
    plan->pending.gray[1] = g->weak; g->weak = NULL;
    plan->pending.gray[2] = g->allweak; g->allweak = NULL;
    plan->pending.gray[3] = g->ephemeron; g->ephemeron = NULL;
    plan->phase = plan->kind == SWEEP_MAJOR ? SWEEP_DONE : SWEEP_GRAY;
  }
  work->kind = plan->kind;
  work->phase = plan->phase;
  if (plan->phase == SWEEP_OBJECTS && plan->next != plan->limit) {
    if (plan->next == plan->middle) plan->region = 1;
    work->region = plan->region;
    luaC_takeobjects(L, work, &plan->next, plan->limit,
                     plan->region == 0 ? plan->middle : NULL, limit);
    /* Keep one bounded batch of stack storage until page work finishes.
    ** Returning it now can credit an entire allocation interval at the
    ** transition and postpone every outstanding page until the next trigger. */
    if (plan->next == plan->limit && work->detached != NULL) {
      plan->pending.objects.detached = work->detached;
      work->detached = NULL;
    }
  }
  for (region = 0; region < 2 && work->count == 0; region++) {
    if (plan->phase == SWEEP_OBJECTS && plan->retry[region] != NULL) {
      work->region = region;
      take(work, &plan->retry[region], limit, 0);
    }
  }
  if (plan->phase == SWEEP_THREADS) {
    if (plan->pending.objects.detached != NULL) {
      /* This list came from one bounded claim. Like a page, transfer
      ** it as a unit and count its records during the unlocked scan. */
      if (limit >= LUA_ALLOC_PAGE_MAX / luaE_inlinebytes(HOST_STACK_SIZE)) {
        work->detached = plan->pending.objects.detached;
        plan->pending.objects.detached = NULL;
        work->count = 1;
      }
      else {
        take(work, &plan->pending.objects.detached, limit, 0);
        work->detached = work->next;
        work->next = NULL;
      }
    }
    else if (plan->threads != NULL)
      luaC_takeobjects(L, work, &plan->threads, NULL, NULL, limit);
  }
  while (plan->phase == SWEEP_GRAY && work->count == 0) {
    if (plan->gray_index == 4) {
      if (plan->busy == 0 && work->count == 0) plan->phase = SWEEP_DONE;
      break;
    }
    if (plan->pending.gray[plan->gray_index] == NULL) {
      plan->gray_index++;
      continue;
    }
    take(work, &plan->pending.gray[plan->gray_index], limit, 1);
  }
  if (work->count != 0) plan->busy++;
  /* A serial host can pay a bounded incremental sweep directly. Waking
  ** carriers for this slice competes with the host for the same pages.
  ** A complete driver, a scheduled execution or concurrent mutators
  ** can still open the remaining ranges to idle workers. With one
  ** slot there is no helper to wake, so skip the execution check.
  ** With no scheduler yet, a later attachment could start helpers. */
  if (shared || plan->kind != SWEEP_MAJOR || g->pacer.parallelism > 1 ||
      __atomic_load_n(&g->scheduler_slots, __ATOMIC_RELAXED) == 1 ||
      luaQ_current() != NULL)
    __atomic_store_n(&g->sweep_workers, luaC_sweepready(g), __ATOMIC_RELEASE);
}

static void publish (lua_State *L, LuaSweepWork *work) {
  global_State *g = G(L);
  LuaSweepPlan *plan = &g->sweep_plan;
  unsigned region = work->region;
  if (work->page != NULL) {
    lua_assert(plan->pending.objects.partial == NULL &&
               work->first < work->end && work->end < work->page->capacity);
    plan->pending.objects.partial = work->page;
    plan->pending.objects.slot = work->end;
  }
  if (work->live != NULL) {
    *work->tail = plan->live[region];
    if (plan->live[region] == NULL) plan->tail[region] = work->tail;
    plan->live[region] = work->live;
  }
  if (work->retry != NULL) {
    GCObject **retry = work->paged ? &plan->page_retry : &plan->retry[region];
    *work->retry_tail = *retry;
    *retry = work->retry;
  }
  if (work->threads != NULL) {
    *work->threads_tail = plan->threads;
    plan->threads = work->threads;
  }
  if (work->watch.head != NULL) {
    /* Keep promoted and filtered owners separate from the gray input. */
    *work->watch.tail = plan->watch.head;
    if (plan->watch.head == NULL) plan->watch.tail = work->watch.tail;
    plan->watch.head = work->watch.head;
  }
  plan->addedold += work->addedold;
  plan->minor_work |= work->minor_work;
  lua_assert(plan->busy != 0);
  plan->busy--;
  if (plan->busy == 0 || work->retry != NULL)
    luaQ_wake(&g->phase_changed, &g->phase_waiters);
}

/* All claims have published before the sweep reaches DONE. Mutators' new
** objects stay on their private lists until the next existing world stop. */
static int publishfinish (lua_State *L) {
  global_State *g = G(L);
  LuaSweepPlan *plan = &g->sweep_plan;
  int finalize;
  *plan->tail[1] = plan->limit;
  *plan->tail[0] = plan->live[1];
  *plan->append = plan->live[0];
  if (plan->watch.head != NULL) {
    *plan->watch.tail = g->grayagain;
    g->grayagain = plan->watch.head;
  }
  luaC_endsweep(L);
  finalize = plan->kind != SWEEP_MAJOR && luaC_kind(g) == KGC_GENMINOR &&
             !g->gcemergency && luaC_hasfinalizers(g);
  if (plan->kind != SWEEP_MAJOR && !plan->minor_work &&
      !luaC_hasfinalizers(g) && g->finobj == g->finobjold1)
    __atomic_fetch_and(&g->young_work, ~cast(unsigned, LUA_YOUNG_SURVIVOR),
                       __ATOMIC_RELEASE);
  __atomic_store_n(&plan->active, 0, __ATOMIC_RELEASE);
  if (plan->kind == SWEEP_YOUNG) luaC_publishminor(g);
  luaQ_wake(&g->phase_changed, &g->phase_waiters);
  return finalize;
}

enum { SWEEP_NO_MAINTENANCE, SWEEP_RESIZE_STRINGS, SWEEP_DRAIN_FINALIZERS };

/* The last claimant can publish the completed cycle under the plan mutex.
** The finalizer queue is already rooted and callbacks use ordinary mutator
** admission. Only resizing intern tables needs to join all mutators here. */
static int finishready (lua_State *L) {
  global_State *g = G(L);
  LuaSweepPlan *plan = &g->sweep_plan;
  if (!luaC_sweeping(L) || plan->phase != SWEEP_DONE) return SWEEP_NO_MAINTENANCE;
  lua_assert(plan->busy == 0);
  /* Keep the intern capacity through minor cycles. A following full sweep
  ** can trim it after confirming that the old generation has released it. */
  if (plan->kind != SWEEP_YOUNG && !g->gcemergency &&
      __atomic_load_n(&g->shrink_strings, __ATOMIC_RELAXED))
    return SWEEP_RESIZE_STRINGS;
  return publishfinish(L) ? SWEEP_DRAIN_FINALIZERS : SWEEP_NO_MAINTENANCE;
}

static int finishmaintenance (lua_State *L, uint64_t epoch, int complete) {
  global_State *g = G(L);
  LuaWorld *world = &g->world;
  LuaSweepPlan *plan = &g->sweep_plan;
  int finalize = 0;
  if (complete) luaW_collectenter(L);
  else {
    unsigned expected = 0;
    if (!luaW_ownsheap(L) &&
        !__atomic_compare_exchange_n(&plan->finishing, &expected, 1, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    if (!luaW_trycollectenter(L)) {
      __atomic_store_n(&plan->finishing, 0, __ATOMIC_RELEASE);
      return 0;
    }
  }
  if (!luaC_sweeping(L) || plan->epoch != epoch) {
    if (plan->epoch == epoch)
      __atomic_store_n(&plan->finishing, 0, __ATOMIC_RELEASE);
    luaW_heapleave(L);
    return 0;
  }
  luaW_stop(L);
  luaW_heapleave(L);
  if (luaC_sweeping(L) && plan->epoch == epoch) {
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    finalize = publishfinish(L);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    luaC_shrinkstrings(L);
  }
  luaW_start(L);
  return finalize;
}

static void releasepageclaim (global_State *g, LuaSweepWork *work) {
  LuaAllocPage *page = work->page;
  pthread_mutex_t *mutex = luaMP_sweepmutex(g, page->pool);
  luaX_checksync(pthread_mutex_lock(mutex));
  page->state = LUA_PAGE_OPEN;
  /* The entire page has returned its work, with no records awaiting
  ** retry. An unowned page cannot receive allocations until reattachment. */
  if (work->kind == SWEEP_YOUNG && work->first == 0 && work->retry == NULL &&
      page->owner == NULL &&
      __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) <= g->sweep_plan.epoch)
    luaMP_untracksweep(g, page);
  luaX_checksync(pthread_mutex_unlock(mutex));
  work->page = NULL;
}

luaAT_entry(static, lu_mem, sweepbatch,
            (lua_State *L, unsigned limit, int advance, int complete),
            (L, limit, advance, complete)) {
  LuaSweepWork work = {0};
  LuaGCFrame frame;
  LuaWorld *world = &G(L)->world;
  uint64_t epoch = G(L)->sweep_plan.epoch;
  int finish, finalize;
  unsigned previous, scanned;
  lu_mem bytes = 0;
  if (!luaC_sweeping(L) || limit == 0) return 0;
  luaC_entergc(L, &frame);
  frame.batch = 1;
  if (limit > LUA_TRACE_BATCH) limit = LUA_TRACE_BATCH;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  previous = __atomic_load_n(&G(L)->sweep_workers, __ATOMIC_RELAXED);
  claim(L, &work, limit, previous || complete);
  finish = advance ? finishready(L) : SWEEP_NO_MAINTENANCE;
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  if (!previous && luaC_workerready(G(L))) luaSC_notifygc(G(L));
  scanned = work.count;
  if (work.count != 0) {
    /* Charge every slot visited, including unused ones. The final
    ** range also pays for page metadata and alignment. */
    if (work.page != NULL) {
      size_t stride = sizeof(LuaAllocBlock) + work.page->blockbytes;
      bytes = work.end == work.page->capacity ? work.page->bytes : work.end * stride;
      bytes -= work.first * stride;
    }
    luaC_scansweep(L, &work);
    if (work.borrowing) luaHS_scanend(L);
    if (work.count != 0) scanned = work.count;
    if (work.page != NULL && work.end == work.page->capacity)
      releasepageclaim(G(L), &work);
    frame.batch = 0;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    luaC_publishretired(L, &frame);
    /* Only an empty claim with no outstanding work can reach DONE. */
    lua_assert(G(L)->sweep_plan.phase != SWEEP_DONE);
    publish(L, &work);
    /* Slice bounds follow the memory walked. Keep the allocation pacer's
    ** estimate in object units, independent of page occupancy. Only the
    ** mutex owner advances the cursor, but drivers sample it unlocked. */
    if (bytes == 0) bytes = cast(lu_mem, scanned) * sizeof(GCObject);
    lu_mem *cursor = &G(L)->sweep_plan.scanned;
    __atomic_store_n(cursor, __atomic_load_n(cursor, __ATOMIC_RELAXED) + bytes,
                     __ATOMIC_RELAXED);
    luaP_work(G(L), cast(lu_mem, scanned) * sizeof(GCObject));
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
  }
  frame.batch = 0;
  finalize = finish == SWEEP_RESIZE_STRINGS
           ? finishmaintenance(L, epoch, complete)
           : finish == SWEEP_DRAIN_FINALIZERS;
  if (finalize && luaD_checkminstack(L)) luaC_runfinalizers(L);
  luaC_leavegc(L, &frame);
  return cast(lu_mem, scanned) * sizeof(GCObject);
}

lu_mem luaC_sweepbatch (lua_State *L, unsigned limit, int complete) {
  return sweepbatch(L, limit, 1, complete);
}

/* Background capacity never runs finalizers or changes collector phases. */
lu_mem luaC_sweeppayload (lua_State *L, unsigned limit) {
  return sweepbatch(L, limit, 0, 0);
}
