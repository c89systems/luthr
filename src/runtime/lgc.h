/*
** $Id: lgc.h $
** Garbage Collector
** See Copyright Notice in lua.h
*/

#ifndef lgc_h
#define lgc_h


#include <stddef.h>


#include "lobject.h"
#include "lstate.h"
#include "lmempage.h"
#include "ltask.h"

/* Use the allocator class that covers the base frame's C API reserve.
** Growth supplies space for larger Lua and native activations. */
l_sinline int luaE_managedcapacity (void) {
  size_t need = luaE_stackbytes(1 + LUA_MINSTACK);
  if (need <= LUA_ALLOC_MAX)
    return cast_int(luaMP_binbytes(luaMP_sizeclass(need)) /
                    sizeof(StackValue)) - EXTRA_STACK;
  return 1 + LUA_MINSTACK;
}

l_sinline int luaE_inlinecapacity (const lua_State *L) {
  return luaE_hostinline(L) ? HOST_STACK_SIZE : luaE_managedcapacity();
}

l_sinline StkId luaE_inlinebase (LX *body) {
  return cast(StkId, cast_charp(body) + offsetof(LuaInlineThread, stack_alignment));
}

/* A managed slab enumerates thread records without stepping over their
** registers. A record and its slot in the stack array have one lifetime. */
l_sinline StkId luaE_managedstack (LX *body) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, body) - 1;
  LuaAllocPage *page = luaMP_page(block);
  if (page != NULL) {
    lua_assert(page->pool == LUA_ALLOC_THREAD_POOL);
    return cast(StkId, cast_charp(page) + luaMP_slotend(page) +
                       luaMP_slotindex(page, block) *
                       luaE_stackbytes(luaE_managedcapacity()));
  }
  return luaE_inlinebase(body);
}

l_sinline StkId luaE_stackbacking (lua_State *L) {
  LX *body = cast(LX *, cast_charp(L) - offsetof(LX, l));
  lua_assert(L->stack_storage != LUA_STACK_SEPARATE);
  return luaE_hostinline(L) ? luaE_inlinebase(body) : luaE_managedstack(body);
}

l_sinline int luaE_inlinestack (lua_State *L, StkId stack) {
  return L->stack_storage != LUA_STACK_SEPARATE && stack == luaE_stackbacking(L);
}

/* Allocation membership is independent of finalization and trace queues.
** The embedded main thread alone has no allocator prefix; it is always the
** last allocation and its header link is never used by other queues. */
static inline GCObject **luaC_alloclink (GCObject *o) {
  char *memory = cast_charp(o);
  if (o->tt == LUA_VTHREAD) {
    if (o == obj2gco(mainthread(G(gco2th(o))))) return &o->next;
    memory -= offsetof(LX, l);
  }
  return &(cast(LuaAllocBlock *, memory) - 1)->block.link.object;
}

#define luaC_allocnext(o) (*luaC_alloclink(o))

static inline GCObject **luaC_graylink (GCObject *o) {
  switch (o->tt) {
    case LUA_VTABLE: return &gco2t(o)->gclist;
    case LUA_VLCL: return &gco2lcl(o)->gclist;
    case LUA_VCCL: return &gco2ccl(o)->gclist;
    case LUA_VTHREAD: return &gco2th(o)->gclist;
    case LUA_VPROTO: return &gco2p(o)->gclist;
    case LUA_VROOTSNAPSHOT: return &gco2roots(o)->gclist;
    case LUA_VUPVAL: return &gco2upv(o)->gclist;
    case LUA_VUSERDATA: return &gco2u(o)->gclist;
    default: lua_assert(0); return NULL;
  }
}

typedef struct LuaGCFrame {
  struct LuaGCFrame *previous;
  global_State *global;
  lua_State *reclaimer;  /* stable owner of this batch's destruction queue */
  GCObject *retired, *retired_tail;
  l_mem retired_bytes;
  int batch;
  int host_mark;  /* defer this host's idle worker wake until its first slice ends */
} LuaGCFrame;

enum {
  TRACE_INIT, TRACE_PENDING, TRACE_MARK, TRACE_EPHEMERONS, TRACE_VALUES, TRACE_FINALIZERS,
  TRACE_CLEAR, TRACE_VERIFY
};
enum { TRACE_MAJOR = 1, TRACE_YOUNG, TRACE_GENERATIONAL, TRACE_ADAPTIVE };
#define luaC_tracephase(g) \
  __atomic_load_n(&(g)->trace_plan.phase, __ATOMIC_ACQUIRE)
#define luaC_traceepoch(g) __atomic_load_n(&(g)->trace_epoch, __ATOMIC_ACQUIRE)
#define luaC_weakstamp(g) __atomic_load_n(&(g)->weak_stamp, __ATOMIC_RELAXED)
#define luaC_waitingstacks(g) \
  ((luaW_control(&(g)->world) & LUA_WORLD_STACK_ROOTS) != 0)
#define luaC_tracerunnable(g) \
  (__atomic_load_n(&(g)->trace_ready, __ATOMIC_ACQUIRE) || \
   __atomic_load_n(&(g)->barrier_ready, __ATOMIC_ACQUIRE))
#define luaC_tracepending(g) (luaC_tracerunnable(g) || luaC_waitingstacks(g))

l_sinline int luaC_barriernotice (global_State *g) {
  return (__atomic_load_n(&g->barrier_ready, __ATOMIC_ACQUIRE) &
          LUA_BARRIER_NOTICE) != 0;
}

l_sinline int luaC_traceblocked (global_State *g) {
  return __atomic_load_n(&g->trace_advance, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&g->trace_busy, __ATOMIC_ACQUIRE) ||
         (luaC_waitingstacks(g) && !luaC_tracerunnable(g));
}

#define luaC_markstate(g) \
  cast_uint(__atomic_load_n(&(g)->world.control, __ATOMIC_RELAXED) & \
            LUA_WORLD_MARK_MASK)
#define luaC_tracingglobal(g) \
  ((__atomic_load_n(&(g)->world.control, __ATOMIC_ACQUIRE) & LUA_MARK_ACTIVE) != 0)
l_sinline int luaC_scanready (global_State *g) {
  const unsigned bits = LUA_MARK_ACTIVE | LUA_MARK_ARMING;
  return (__atomic_load_n(&g->world.control, __ATOMIC_ACQUIRE) & bits) ==
    LUA_MARK_ACTIVE;
}

/* Idle workers consume payloads only. Reservation retries and phase changes
** remain with ordinary collector drivers; neither is runnable idle work. */
#define luaC_markready(g) \
  (__atomic_load_n(&(g)->trace_workers, __ATOMIC_ACQUIRE) || \
   __atomic_load_n(&(g)->barrier_ready, __ATOMIC_ACQUIRE))
#define luaC_workerready(g) \
  ((luaC_scanready(g) && luaC_markready(g)) || \
   __atomic_load_n(&(g)->sweep_workers, __ATOMIC_ACQUIRE))

/* A batch owns its payloads until it publishes every list and counter. It
** must not yield or park while these private references are outstanding. */
#define LUA_TRACE_BATCH 64
#define LUA_TRACE_PAGE_SLICES 4
/* Only register object-release notices once retries repeatedly consume a
** useful marking slice. Ordinary short traces keep their original path. */
#define luaC_watchretries(g) \
  (__atomic_load_n(&(g)->trace_stalls, __ATOMIC_RELAXED) >= LUA_TRACE_BATCH / 4)
typedef struct LuaTracePageSlice {
  LuaAllocPage *page;
  uint64_t bits;
  unsigned word;
} LuaTracePageSlice;

typedef struct LuaTraceWork {
  global_State *global;
  LuaTraceList gray, grayagain, weak, allweak, ephemeron, deferred, stacks;
  GCObject *retry, *retry_tail;
  GCObject *objects[LUA_TRACE_BATCH];
  uint64_t claims;
  l_mem marked, promoted;
  lu_mem scanned;
  unsigned count, object_count, phase, direction, changed;
  GCObject *local;  /* discoveries that fit in this claim's remaining budget */
  unsigned local_remaining;
  LuaTracePageSlice pages[LUA_TRACE_PAGE_SLICES];
  unsigned page_count;
  LuaAllocPage *staged_page;
  uint64_t staged_bits;
  unsigned staged_word;
  LuaRecordShape record_shape;  /* last immutable shape retained by this batch */
} LuaTraceWork;

l_sinline int luaC_pagetracepending (global_State *g) {
  return g->trace_pages != NULL ||
    __atomic_load_n(&g->trace_page_incoming, __ATOMIC_ACQUIRE) != NULL;
}

LUAI_FUNC void luaC_queuetracepage (global_State *g, GCObject *object);
LUAI_FUNC void luaC_stagetracepage (LuaTraceWork *work, GCObject *object);
LUAI_FUNC void luaC_flushtracepage (LuaTraceWork *work);
LUAI_FUNC void luaC_claimtracepage (LuaTraceWork *work, unsigned limit);

typedef struct LuaSweepWork {
  LuaAllocPage *page;
  GCObject *next, *live, **tail;
  GCObject *retry, **retry_tail, *threads, **threads_tail, *detached;
  LuaTraceList watch;
  l_mem addedold, freed;
  unsigned count, kind, phase, region, paged, minor_work;
  uint16_t first, end;  /* half-open slot range on a claimed page */
  lu_byte full_page;
  lu_byte borrowing;  /* this batch can observe a live table's backing buffers */
} LuaSweepWork;

LUAI_FUNC LuaGCFrame *luaC_gcframe (void);
LUAI_FUNC int luaC_ingc (lua_State *L);
LUAI_FUNC void luaC_entergc (lua_State *L, LuaGCFrame *frame);
LUAI_FUNC void luaC_leavegc (lua_State *L, LuaGCFrame *frame);

/*
** White is relative to the current mark stamps. Gray tests QUEUEDBIT,
** which reserves the link even while an object is in a private batch or
** waiting for a later young collection. Fixed strings keep that bit set.
** Black means marked with the link released. During tracing, barriers
** cover new strong edges from scanned objects to white objects. See
** lstate.h for the shared queues and their roles.
*/


/*
** Possible states of the Garbage Collector
*/
#define GCSpropagate	0
#define GCSenteratomic	1
#define GCSatomic	2
#define GCSswpallgc	3
#define GCScallfin	4
#define GCSpause	5


#define luaC_state(g) __atomic_load_n(&(g)->gcstate, __ATOMIC_RELAXED)
#define luaC_kind(g) __atomic_load_n(&(g)->gckind, __ATOMIC_RELAXED)
#define luaC_policy(g) __atomic_load_n(&(g)->gc_policy, __ATOMIC_RELAXED)
#define luaC_setstate(g,s) __atomic_store_n(&(g)->gcstate, (s), __ATOMIC_RELAXED)
#define luaC_setkind(g,k) __atomic_store_n(&(g)->gckind, (k), __ATOMIC_RELAXED)
#define issweepphase(g)  (luaC_state(g) == GCSswpallgc)


/*
** some useful bit tricks
*/
#define resetbits(x,m) __atomic_fetch_and(&(x), cast_byte(~(m)), __ATOMIC_RELAXED)
#define setbits(x,m) __atomic_fetch_or(&(x), (m), __ATOMIC_RELAXED)
#define testbits(x,m)		((x) & (m))
#define bitmask(b)		(1<<(b))
#define bit2mask(b1,b2)		(bitmask(b1) | bitmask(b2))
#define l_setbit(x,b)		setbits(x, bitmask(b))
#define resetbit(x,b)		resetbits(x, bitmask(b))
#define testbit(x,b)		testbits(x, bitmask(b))


/*
** The two major stamp bits rotate between three nonzero values. Zero belongs
** to fixed objects. Minor marking has its own parity, so old objects need not
** be touched by young collections. Queue ownership is independent of either
** stamp and of generational age. Clearing QUEUEDBIT releases the intrusive
** link to the next claimant. Claim that link with an acquire RMW.
*/
#define MAJOR0BIT	3
#define MAJOR1BIT	4
#define MINORBIT	5
#define FINALIZEDBIT	6  /* object has been marked for finalization */
#define QUEUEDBIT	7



#define MAJORBITS	bit2mask(MAJOR0BIT, MAJOR1BIT)
#define MARKSTAMPS	(MAJORBITS | bitmask(MINORBIT))


/* Task pages allocate their tables with a reserved mark byte. The page
** supplies their first shared mark after publication. */
#define LUA_TASK_PAGE_MARK cast_byte(bit2mask(FINALIZEDBIT, QUEUEDBIT))
LUAI_FUNC lu_byte luaC_materializemark (const GCObject *o);
LUAI_FUNC lu_byte luaC_peekpagemark (const GCObject *o);

l_sinline lu_byte luaC_getmarked (const GCObject *o) {
  lu_byte mark = __atomic_load_n(&o->marked, __ATOMIC_RELAXED);
  if (l_unlikely(mark == LUA_TASK_PAGE_MARK)) return luaC_materializemark(o);
  return mark;
}

#define getmarked(x) luaC_getmarked(cast(const GCObject *, (x)))
l_sinline lu_byte luaC_peekmarked (const GCObject *o) {
  lu_byte mark = __atomic_load_n(&o->marked, __ATOMIC_RELAXED);
  return l_unlikely(mark == LUA_TASK_PAGE_MARK) ? luaC_peekpagemark(o) : mark;
}
/* A new object's mark precedes publication of its slot or list link.
** The allocating stack owns it exclusively until that publication. */
l_sinline void luaC_initmark (GCObject *o, lu_byte mark) {
  __atomic_store_n(&o->marked, mark, __ATOMIC_RELAXED);
}

/* Diagnostic reads can run outside metadata ownership. An exchange also
** makes these atomic writes visible to Helgrind's instruction-level model. */
#define setmarked(x,m) \
  ((void)__atomic_exchange_n(&(x)->marked, (m), __ATOMIC_RELAXED))
#define isgray(x) testbit(luaC_peekmarked(cast(const GCObject *, (x))), QUEUEDBIT)

#define tofinalize(x)	testbit(getmarked(x), FINALIZEDBIT)

#define nw2black(x) \
  ((void)__atomic_fetch_and(&(x)->marked, cast_byte(~bitmask(QUEUEDBIT)), \
                            __ATOMIC_RELEASE))


/* object age in generational mode */
#define G_NEW		0	/* created in current cycle */
#define G_SURVIVAL	1	/* created in previous cycle */
#define G_SURVIVAL_DIRTY 2  /* survivor received a younger edge */
#define G_SURVIVAL_CLEAN 3  /* survivor scanned without young edges */
#define G_TOUCHED0      4  /* old owner written during concurrent marking */
#define G_OLD           5  /* old object (not to be visited) */
#define G_TOUCHED1      6  /* old object to scan in two minor cycles */
#define G_TOUCHED2      7  /* old object to scan in one minor cycle */

#define AGEBITS		7  /* all age bits (111) */
#define luaC_newmark(g) cast_byte(luaC_markstate(g) & (MARKSTAMPS | AGEBITS))

#define getage(o)	(luaC_peekmarked(cast(const GCObject *, (o))) & AGEBITS)
static inline void luaC_setage (GCObject *o, lu_byte age) {
  lu_byte marked = getmarked(o), changed;
  do {
    changed = cast_byte((marked & ~AGEBITS) | age);
  } while (!__atomic_compare_exchange_n(&o->marked, &marked, changed, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}
#define setage(o,a) luaC_setage(obj2gco(o), (a))
#define isold(o)	(getage(o) > G_SURVIVAL_CLEAN)

static inline int luaC_unmarked (unsigned state, lu_byte marked) {
  if (state & LUA_MARK_YOUNG)
    return (marked & AGEBITS) <= G_SURVIVAL_CLEAN &&
           ((marked ^ state) & bitmask(MINORBIT)) != 0;
  return (marked & MAJORBITS) != 0 &&
         ((marked ^ state) & MAJORBITS) != 0;
}
#define iswhite(g,o) luaC_unmarked(luaC_markstate(g), \
                                   luaC_peekmarked(cast(const GCObject *, (o))))
#define isblack(g,o) (!iswhite((g),(o)) && !isgray(o))

enum { NURSERY_TAG = 1, NURSERY_ROOT = 2, NURSERY_LIVE = 4, NURSERY_TASK = 8,
       NURSERY_STEP = 16, NURSERY_TASKOLD = 16, NURSERY_TASK_EDGES = 32,
       NURSERY_PAGED = 64 };

#define LUA_TASK_PAGE_STATE (NURSERY_TAG | NURSERY_TASK | NURSERY_PAGED)

#define luaC_tablestate(t) __atomic_load_n(&(t)->gcstate, __ATOMIC_ACQUIRE)

l_sinline LUA_ARM_INLINE int luaC_tasktablestate (const Table *table, uint64_t state) {
  if ((state & (NURSERY_TAG | NURSERY_TASK)) != (NURSERY_TAG | NURSERY_TASK))
    return 0;
  if (state & NURSERY_PAGED) {
    LuaAllocPage *page = luaMP_page(cast(const LuaAllocBlock *, table) - 1);
    return luaMP_taskprivate(page);
  }
  return 1;
}

l_sinline LUA_ARM_INLINE int luaC_tasktable (const Table *table) {
  return luaC_tasktablestate(table, luaC_tablestate(table));
}

l_sinline LUA_ARM_INLINE int luaC_taskstring (const GCObject *object) {
  return object->tt == LUA_VLNGSTR &&
         (__atomic_load_n(&gco2ts(object)->extra, __ATOMIC_ACQUIRE) & LSTR_TASK);
}

enum { TASK_UDATA = 1, TASK_UDATA_LIVE = 2, TASK_UDATA_OLD = 4 };

l_sinline LUA_ARM_INLINE int luaC_taskuserdata (const GCObject *object) {
  return object->tt == LUA_VUSERDATA &&
         (__atomic_load_n(&gco2u(object)->task_flags, __ATOMIC_ACQUIRE) &
          TASK_UDATA);
}

l_sinline LUA_ARM_INLINE int luaC_taskobject (const GCObject *object) {
  if (object->tt == LUA_VTABLE) return luaC_tasktable(gco2t(object));
  if (object->tt == LUA_VUSERDATA) return luaC_taskuserdata(object);
  return luaC_taskstring(object);
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic warning "-Wtsan"
#endif
l_sinline int luaC_objectdead (global_State *g, const GCObject *object) {
  unsigned state = cast_uint(__atomic_load_n(&g->world.control,
                            __ATOMIC_ACQUIRE)) & LUA_WORLD_MARK_MASK;
  for (;;) {
    unsigned current;
    if ((state & LUA_MARK_ACTIVE) || !luaC_unmarked(state, luaC_peekmarked(object)))
      return 0;
    /* A new trace can mark the object after we read the previous phase.
    ** Do not compare that colour with the old phase's stamp. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    current = cast_uint(__atomic_load_n(&g->world.control,
                        __ATOMIC_ACQUIRE)) & LUA_WORLD_MARK_MASK;
    if (current == state) return !luaC_taskobject(object);
    state = current;
  }
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#define isdead(g,o) luaC_objectdead((g), cast(const GCObject *, (o)))

static inline lu_byte luaC_stamp (unsigned state, lu_byte marked) {
  unsigned bits = state & LUA_MARK_YOUNG ? bitmask(MINORBIT)
                                       : MARKSTAMPS | AGEBITS;
  return cast_byte((marked & ~bits) | (state & bits));
}

/* Intern resurrection owns the shard, while a sweeper rechecks under the
** same ownership. A leaf is immediately marked and owns no trace queue. */
static inline void luaC_revive (global_State *g, GCObject *o) {
  unsigned state = luaC_markstate(g);
  lu_byte marked = getmarked(o), changed;
  do {
    changed = cast_byte(luaC_stamp(state, marked) & ~bitmask(QUEUEDBIT));
  } while (!__atomic_compare_exchange_n(&o->marked, &marked, changed, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}


/*
** New and survival objects are young. Promotion remembers objects with
** outgoing edges for two subsequent young collections unless the mark found
** only old edges. An inserted young edge vetoes that proof until sweep. A child
** born during the parent's sweep lies outside that frozen cohort and needs
** both scans before it matures. A major selected for generational execution
** stamps its objects and allocations old during marking. The quiescent switch
** then enables remembered barriers before any young allocation or write, so
** conversion needs no later whole-heap promotion scan.
**
** An old-to-young write remembers its owner, independently of marking its
** referent. TOUCHED1 and TOUCHED2 cover two subsequent minor scans. Writes
** during marking start at TOUCHED0: a scan in the current cycle cannot count
** as one of those two future scans when the child was allocated black.
** Gray weak tables and watched threads already own their collection link.
*/


/*
** {======================================================
** Default Values for GC parameters
** =======================================================
*/

/*
** Minor collections will shift to major ones after LUAI_MINORMAJOR%
** bytes become old.
*/
#define LUAI_MINORMAJOR         70

/*
** Major collections will shift to minor ones after a collection
** collects at least LUAI_MAJORMINOR% of the new bytes.
*/
#define LUAI_MAJORMINOR         50

/*
** A young (minor) collection will run after creating LUAI_GENMINORMUL%
** new bytes.
*/
#define LUAI_GENMINORMUL         20


/* incremental */

/* Number of bytes must be LUAI_GCPAUSE% before starting new cycle */
#define LUAI_GCPAUSE    250

/*
** Step multiplier: The collector handles LUAI_GCMUL% work units for
** each new allocated word. (Each "work unit" corresponds roughly to
** sweeping one object or traversing one slot.)
*/
#define LUAI_GCMUL      200

/* How many bytes to allocate before next GC step */
#define LUAI_GCSTEPSIZE	(200 * sizeof(Table))


#define setgcparam(g,p,v)  (g->gcparams[LUA_GCP##p] = luaO_codeparam(v))
#define applygcparam(g,p,x)  luaO_applyparam(g->gcparams[LUA_GCP##p], x)

/* }====================================================== */


/*
** Control when GC is running:
*/
#define GCSTPUSR	1  /* bit true when GC stopped by user */
#define GCSTPGC		2  /* bit true when GC stopped by itself */
#define GCSTPCLS	4  /* bit true when closing Lua state */
#define gcrunning(g)	((g)->gcstp == 0)


/*
** Does one step of collection when debt becomes zero. 'pre'/'pos'
** allows some adjustments to be done only when needed. macro
** 'condchangemem' is used only for heavy tests (forcing a full
** GC cycle on every opportunity)
*/

#if !defined(HARDMEMTESTS)
#define condchangemem(L,pre,pos,emg)	((void)0)
#else
#define condchangemem(L,pre,pos,emg)  \
	{ if (gcrunning(G(L))) { pre; luaC_fullgc(L, emg); pos; } }
#endif

#define luaC_needstep(L) \
    (luaE_getdebt(G(L)) <= -luaM_shareddebt(L))

#define LUA_GC_ASSIST_BYTES 65536

/* Honor a request for smaller incremental slices at both trace startup
** and host allocation polls. */
l_sinline int luaC_defaultsteps (const global_State *g) {
  return g->gcparams[LUA_GCPSTEPSIZE] >= luaO_codeparam(LUAI_GCSTEPSIZE) &&
         g->gcparams[LUA_GCPSTEPMUL] >= luaO_codeparam(LUAI_GCMUL);
}

/* Short-lived allocators may never accumulate a full work quota. When
** the next allocation batch could force completion, let them help one
** batch at a time. Include unpublished growth before taking a fast path. */
l_sinline int luaC_sweepdue (const lua_State *L) {
  l_mem used = getgcbytes(G(L));
  l_mem pending = -luaM_shareddebt(L);
  const LuaGCPacer *p = &G(L)->pacer;
  l_mem remaining = __atomic_load_n(&p->hard, __ATOMIC_RELAXED) - used;
  return L->trace_debt >= LUA_GC_ASSIST_BYTES ||
         (remaining <= LUA_GC_ASSIST_BYTES + pending &&
          (remaining <= pending ||
           __atomic_load_n(&p->goal, __ATOMIC_RELAXED) - used <= pending));
}

#define luaC_retired(L) __atomic_load_n(&(L)->retired, __ATOMIC_ACQUIRE)
#define luaC_hasreclaimers(L) \
    (__atomic_load_n(&G(L)->world.reclaimers, __ATOMIC_ACQUIRE) != NULL)
#define luaC_needassist(L) \
    ((L)->assist_debt >= LUA_GC_ASSIST_BYTES && luaC_hasreclaimers(L))
#define luaC_cyclepressure(L) \
    (luaP_debt(G(L)) <= -luaM_shareddebt(L))
#define luaC_needtraceassist(L) \
    (luaC_tracing(L) && gcrunning(G(L)) && \
     !(L)->reclaiming && \
     ((L)->trace_debt >= LUA_GC_ASSIST_BYTES || luaC_cyclepressure(L)))

#define luaC_condGC(L,pre,pos) \
    { if (!luaC_ingc(L)) { \
      if (luaC_sweeping(L) && gcrunning(G(L)) && \
          luaC_sweepdue(L)) \
        { pre; luaC_assistsweep(L); pos; } \
      else if (luaC_needtraceassist(L)) { pre; luaC_assisttrace(L); pos; } \
      else { \
        if (gcrunning(G(L)) && luaC_needassist(L)) \
          { pre; luaC_assistreclaim(L); pos; } \
        if (!luaC_tracing(L) && !luaC_sweeping(L) && \
          gcrunning(G(L)) && (luaC_needstep(L) || luaC_cyclepressure(L)) && \
          ((L)->world_depth != 0 || \
           !__atomic_load_n(&G(L)->gcstep_pending, __ATOMIC_RELAXED) || \
           luaC_cyclepressure(L))) \
          { pre; luaC_step(L); pos; } } \
	  condchangemem(L,pre,pos,0); } }

/* more often than not, 'pre'/'pos' are empty */
#define luaC_checkGC(L)		luaC_condGC(L,(void)0,(void)0)

enum {
  LUA_WEAK_MODE_SHIFT = 1,
  LUA_WEAK_CLEARED_SHIFT = 3,
  LUA_WEAK_VALUES_LATE = 32,
  LUA_WEAK_STAMP_STEP = 64
};

#define luaC_settablestate(t,v) __atomic_store_n(&(t)->gcstate, (v), __ATOMIC_RELEASE)

l_sinline void luaC_notetaskedges (Table *table, uint64_t state) {
  if (!(state & NURSERY_TASK_EDGES))
    luaC_settablestate(table, state | NURSERY_TASK_EDGES);
}

LUAI_FUNC int luaC_taskedge (lua_State *L, GCObject *owner, GCObject *value);
/* Record an edge from a proven private table without having to seal its heap. */
LUAI_FUNC int luaC_trytaskedge (lua_State *L, Table *table, uint64_t state,
                                GCObject *value);

/* Only for an owner allocated since the last safepoint. It cannot be
** old, so a link inside the same task heap needs no remembered entry.
** Retain other references without publishing a partially charged page. */
l_sinline int luaC_tryyounglink (lua_State *L, Table *owner, const TValue *value) {
  uint64_t state = luaC_tablestate(owner);
  if (L->task_mark_scan || !luaC_tasktablestate(owner, state)) return 0;
  if (!luaC_taskobject(gcvalue(value)))
    return luaC_trytaskedge(L, owner, state, gcvalue(value));
  luaC_notetaskedges(owner, state);
  return 1;
}

LUAI_FUNC int luaC_tasklayout (lua_State *L, Table *table, GCObject *keys);
LUAI_FUNC int luaC_trytasklayout (lua_State *L, GCObject *keys);
LUAI_FUNC int luaC_taskallocate (lua_State *L, GCObject *object, size_t bytes);
LUAI_FUNC GCObject *luaC_trytasktable (lua_State *L, size_t size, int refill);
LUAI_FUNC void luaC_begintablebatch (lua_State *, LuaTableBatch *, LuaRecordShape);
LUAI_FUNC void luaC_endtablebatch (lua_State *, LuaTableBatch *);

l_sinline void luaC_inittasktable (GCObject *object) {
  luaC_initmark(object, LUA_TASK_PAGE_MARK);
  object->tt = LUA_VTABLE;
  object->next = NULL;
  gco2t(object)->gcstate = LUA_TASK_PAGE_STATE;
}

LUAI_FUNC unsigned luaC_trytasktablerun (lua_State *, size_t, unsigned,
                                         LuaTableRun *);
LUAI_FUNC void luaC_linktasktablerun (lua_State *, Table *,
                                      const LuaTableRun *);
LUAI_FUNC void luaC_unbindtaskrow (lua_State *, LuaAllocPage *, Table *);
typedef struct LuaTableBirth {
  uint64_t epoch;
  uintptr_t header, sharing, nursery;
  lu_byte mark, leaf;
} LuaTableBirth;

LUAI_FUNC unsigned luaC_trycachedtables (lua_State *, size_t, unsigned, uintptr_t,
                                         LuaTableRun *, LuaTableBirth *);
LUAI_FUNC void luaC_linkcachedtablerun (lua_State *, Table *,
                                        const LuaTableRun *,
                                        const LuaTableBirth *, GCObject *);
LUAI_FUNC GCObject *luaC_trytaskstring (lua_State *L, size_t size, int refill);
LUAI_FUNC int luaC_tasktableeligible (lua_State *L, size_t bytes);
LUAI_FUNC int luaC_taskpagefits (lua_State *L, size_t bytes);
/* The nursery is closed under the stack gate before the task driver can
** retire its record. Stack readers only follow a live nursery's owner. */
l_sinline const LuaTaskHeap *luaC_taskheap (const lua_State *L) {
  return L->task_nursery != LUA_NURSERY_INACTIVE ? &L->task_owner->heap : NULL;
}

l_sinline int luaC_hastaskheap (const lua_State *L) {
  const LuaTaskHeap *heap = luaC_taskheap(L);
  return heap != NULL && (heap->objects != NULL || heap->page_list != NULL);
}

l_sinline unsigned luaC_taskrootcount (const lua_State *L) {
  const LuaTaskHeap *heap = luaC_taskheap(L);
  return heap != NULL ? heap->root_count : 0;
}
LUAI_FUNC GCObject *luaC_newuserdata (lua_State *L, size_t size, int leaf);
LUAI_FUNC GCObject *luaC_trytaskuserdata (lua_State *L, size_t size, int refill);
LUAI_FUNC void luaC_publishtaskuserdata (lua_State *L, GCObject *object);
LUAI_FUNC int luaC_bindtaskuserdata (lua_State *L, Udata *userdata, Table *mt,
                                    int finalizable);
/* Both claims exclude marking. Only a storage ticket can fill the hint. */
LUAI_FUNC int luaC_trybindtaskmeta (lua_State *L, Udata *userdata, Table *mt,
                                    int cached);
#if !defined(HARDSTACKTESTS)
LUAI_FUNC lua_CFunction luaC_nextfinalizer (lua_State *L, LuaNativeRoot *root,
                                           unsigned *hint, StkId func);
#endif
LUAI_FUNC void luaC_runtaskfinalizers (lua_State *L);
l_sinline uint64_t luaC_orderfinalizer (global_State *g) {
  return __atomic_add_fetch(&g->finalizer_sequence, 1, __ATOMIC_SEQ_CST);
}
LUAI_FUNC int luaC_markfinalizable (lua_State *L, GCObject *object);
LUAI_FUNC void luaC_transferfinalizer (lua_State *L, GCObject *object);
LUAI_FUNC void luaC_sealtask (lua_State *L);
LUAI_FUNC void luaC_publishtask (lua_State *L);
LUAI_FUNC void luaC_sealtasks (lua_State *L);
LUAI_FUNC void luaC_preparefull (lua_State *L);
LUAI_FUNC void luaC_pollseal (lua_State *L);
/* world.mutex, after the task's nursery has been drained */
LUAI_FUNC void luaC_retireseal (lua_State *L);
LUAI_FUNC void luaC_endtask (lua_State *L);
LUAI_FUNC void luaC_taskbacking (lua_State *L, Table *table, size_t bytes);
LUAI_FUNC void luaC_taskresize (lua_State *L, Table *table, l_mem change);
LUAI_FUNC void luaC_taskrelocate (lua_State *L, const Node *base,
                                 const Node *slot);
LUAI_FUNC void luaC_taskstep (lua_State *L);
LUAI_FUNC void luaC_finishtasknursery (lua_State *L, void *argument);
LUAI_FUNC void luaC_freetaskroots (lua_State *L);
#define LUA_NURSERY_MIN_TABLES 32u
#define LUA_NURSERY_SCANS_PER_CYCLE 16u
LUAI_FUNC void luaC_collectnursery (lua_State *L);
/* End a bounded call while the host still owns its stack ticket. */
LUAI_FUNC void luaC_finishhost (lua_State *L);

/* The slots are already visible to the shared collector. Invalidate only
** the stack's scratch links and its local construction membership. */
l_sinline void luaC_endconstruction (lua_State *L) {
  if (L->new_tables != NULL) {
    L->new_tables = NULL;
    L->nursery_tables = 0;
    L->nursery_pinned = 0;
    L->host_userdata = 0;
    L->nursery_epoch += NURSERY_STEP;
  }
}

#define LUA_TASK_ROOT_LIVE cast(uintptr_t, 1u)
#define LUA_TASK_ROOT_LAYOUT cast(uintptr_t, 2u)
#define LUA_TASK_ROOT_FLAGS (LUA_TASK_ROOT_LIVE | LUA_TASK_ROOT_LAYOUT)
l_sinline GCObject *luaC_taskrootat (lua_State *thread, unsigned index) {
  return cast(GCObject *, thread->task_owner->heap.roots[index] & ~LUA_TASK_ROOT_FLAGS);
}

l_sinline size_t luaC_taskrootsize (unsigned capacity) {
  return capacity * (sizeof(uintptr_t) + 2 * sizeof(uint16_t)) +
    (capacity > LUA_TASK_DIRECT_ROOTS ? sizeof(uintptr_t) : 0);
}

/* Large directories store the prepared snapshot pointer before the roots.
** Inline and small heap directories use the same compact layout as before. */
l_sinline uintptr_t *luaC_taskrootallocation (const lua_State *L) {
  const LuaTaskHeap *heap = &L->task_owner->heap;
  return heap->roots - (heap->root_capacity > LUA_TASK_DIRECT_ROOTS);
}

l_sinline size_t luaC_taskrootbytes (const lua_State *L) {
  const LuaTaskHeap *heap = luaC_taskheap(L);
  return heap != NULL && heap->root_capacity > LUA_TASK_INLINE_ROOTS
    ? luaC_taskrootsize(heap->root_capacity) : 0;
}

l_sinline int luaC_weakvalid (global_State *g, uint64_t state) {
  return (state & (~cast(uint64_t, LUA_WEAK_STAMP_STEP - 1) | NURSERY_TAG)) ==
         luaC_weakstamp(g);
}

l_sinline unsigned luaC_weakmode (uint64_t state) {
  return (state & NURSERY_TAG) ? 0 : cast_uint(state >> LUA_WEAK_MODE_SHIFT) & 3;
}

l_sinline int luaC_strongtable (global_State *g, Table *table) {
  uint64_t state = luaC_tablestate(table);
  if (luaC_weakvalid(g, state)) return luaC_weakmode(state) == 0;
  /* A private task table has no shared weak cutoff. Its outgoing
  ** directory retains the referents until collection or publication. */
  return __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL ||
         luaC_tasktablestate(table, state);
}

l_sinline int luaC_nurserystate (lua_State *L, uint64_t state) {
  return (state & ~cast(uint64_t, NURSERY_ROOT | NURSERY_LIVE)) ==
         L->nursery_epoch;
}

l_sinline int luaC_nurserytable (lua_State *L, Table *t) {
  return __atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) == cast(uintptr_t, L) &&
         luaC_nurserystate(L, luaC_tablestate(t));
}

LUAI_FUNC void luaC_pinnursery (lua_State *L, Table *t);

/* Remember incoming edges from objects that survive independently of this
** unpublished cohort. Edges inside the cohort will be traced locally. */
l_sinline LUA_ARM_INLINE void luaC_nurseryedge (lua_State *L, GCObject *owner,
                                               GCObject *value) {
  if (value->tt == LUA_VTABLE && luaC_nurserytable(L, gco2t(value)) &&
      (owner->tt != LUA_VTABLE || !luaC_nurserytable(L, gco2t(owner))))
    luaC_pinnursery(L, gco2t(value));
}

l_sinline LUA_ARM_INLINE int luaC_barrierneeded (lua_State *L, GCObject *owner,
                                                GCObject *value) {
  lu_byte marked, referent;
  if (luaC_hastaskheap(L) && luaC_taskedge(L, owner, value)) return 0;
  /* The shared trace publishes all newborns before local work can resume. */
  if (luaC_tracingglobal(G(L))) return 1;
  luaC_nurseryedge(L, owner, value);
  if (luaC_kind(G(L)) != KGC_GENMINOR) return 0;
  marked = getmarked(owner);
  if ((marked & AGEBITS) <= G_SURVIVAL) return 0;
  referent = luaC_peekmarked(value);
  return (referent & AGEBITS) <= G_SURVIVAL_CLEAN;
}

/* A single write can both shade a referent and remember its owner. */
#define luaC_objbarrier(L,p,o) \
        (luaC_barrierneeded(L, obj2gco(p), obj2gco(o)) ? \
         luaC_syncbarrier(L, obj2gco(p), obj2gco(o)) : cast_void(0))

#define luaC_barrier(L,p,v) (  \
	iscollectable(v) ? luaC_objbarrier(L,p,gcvalue(v)) : cast_void(0))

LUAI_FUNC void luaC_fix (lua_State *L, GCObject *o);
LUAI_FUNC void luaC_freeallobjects (lua_State *L);
LUAI_FUNC void luaC_step (lua_State *L);
LUAI_FUNC int luaC_userstep (lua_State *L, l_mem bytes);
LUAI_FUNC void luaC_publishminor (global_State *g);

enum { LUA_YOUNG_WORK = 1, LUA_YOUNG_SURVIVOR = 2 };

/* Clear pending work only after the stopped sweep takes responsibility for
** the new objects, remembered edges, finalizers, and policy changes. */
l_sinline void luaC_noteyoung (global_State *g) {
  if (!(__atomic_load_n(&g->young_work, __ATOMIC_RELAXED) & LUA_YOUNG_WORK))
    __atomic_fetch_or(&g->young_work, LUA_YOUNG_WORK, __ATOMIC_RELEASE);
}
LUAI_FUNC void luaC_runtilstate (lua_State *L, int state, int fast);
LUAI_FUNC void luaC_fullgc (lua_State *L, int isemergency);
enum { SWEEP_MAJOR, SWEEP_YOUNG, SWEEP_OLD };
enum { SWEEP_OBJECTS, SWEEP_THREADS, SWEEP_GRAY, SWEEP_DONE };
enum { SWEEP_RETRY, SWEEP_LIVE, SWEEP_RETIRED, SWEEP_WATCH };
#define luaC_sweeping(L) \
  __atomic_load_n(&G(L)->sweep_plan.active, __ATOMIC_ACQUIRE)

/* A bounded allocation cannot enter the collector. Compare the step
** threshold and pressure limit against the same snapshot of local debt. */
l_sinline int luaC_canallocate (lua_State *L, int allowpending) {
  global_State *g = G(L);
  l_mem used, pending;
  if (luaC_needassist(L)) return 0;
  if (luaC_sweeping(L)) return !luaC_sweepdue(L);
  used = getgcbytes(g);
  pending = -luaM_shareddebt(L);
  if (__atomic_load_n(&g->pacer.hard, __ATOMIC_RELAXED) - used <= pending)
    return 0;
  return luaE_stepdebt(g, used) > pending ||
         (allowpending && __atomic_load_n(&g->gcstep_pending, __ATOMIC_RELAXED));
}

LUAI_FUNC void luaC_beginsweep (lua_State *L, unsigned kind, l_mem marked);
LUAI_FUNC int luaC_sweepready (global_State *g);
LUAI_FUNC lu_mem luaC_sweepbatch (lua_State *L, unsigned limit, int complete);
LUAI_FUNC lu_mem luaC_sweeppayload (lua_State *L, unsigned limit);
LUAI_FUNC void luaC_scansweep (lua_State *L, LuaSweepWork *work);
LUAI_FUNC void luaC_waitsweep (lua_State *L);
LUAI_FUNC void luaC_pollsweep (lua_State *L);
LUAI_FUNC void luaC_assistsweep (lua_State *L);
LUAI_FUNC int luaC_sweepobject (lua_State *L, GCObject *object, unsigned kind,
                              LuaSweepWork *work);
LUAI_FUNC void luaC_endsweep (lua_State *L);
LUAI_FUNC void luaC_shrinkstrings (lua_State *L);
LUAI_FUNC void luaC_runfinalizers (lua_State *L);
l_sinline int luaC_hasfinalizers (global_State *g) {
  return __atomic_load_n(&g->tobefnz, __ATOMIC_ACQUIRE) != 0;
}
/* Claim allocation lists and detach idle host stacks under world.mutex. */
LUAI_FUNC void luaC_takeobjects (lua_State *, LuaSweepWork *, GCObject **,
                                GCObject *limit, GCObject *middle, unsigned count);
LUAI_FUNC int luaC_tryretire (lua_State *L, GCObject *object);
LUAI_FUNC lu_mem luaC_retiredetached (lua_State *L, lua_State *thread);
/* Publish a complete private batch while holding world.mutex. */
LUAI_FUNC void luaC_publishretired (lua_State *L, LuaGCFrame *frame);
LUAI_FUNC int luaC_sweepgray (GCObject *object);
LUAI_FUNC GCObject *luaC_newobj (lua_State *L, lu_byte tt, size_t sz);
LUAI_FUNC GCObject *luaC_newobjdt (lua_State *L, lu_byte tt, size_t sz,
                                                 size_t offset);
LUAI_FUNC GCObject *luaC_newtable (lua_State *L, size_t size, int tasklocal);
LUAI_FUNC GCObject *luaC_tryhostobject (lua_State *L, size_t size, lu_byte tt);
LUAI_FUNC GCObject *luaC_trycachedtable (lua_State *L, size_t size);
LUAI_FUNC GCObject *luaC_newresultstring (lua_State *L, size_t size);
LUAI_FUNC GCObject *luaC_tryresultstring (lua_State *L, size_t size, int bounded);
/* A mutator keeps its own allocation list until the next publication. */
l_sinline void luaC_linkobjects (lua_State *L, GCObject *head, GCObject *tail,
                                  GCObject **link) {
  luaC_noteyoung(G(L));
  *link = L->new_objects;
  if (L->new_objects == NULL) {
    luaW_trackpublisher(L);
    L->new_objects_tail = tail;
  }
  L->new_objects = head;
}
LUAI_FUNC void luaC_publishobjects (lua_State *L, GCObject *head, GCObject *tail);
LUAI_FUNC void luaC_publishthread (lua_State *L, LX *storage);
LUAI_FUNC int luaC_canbulkthread (lua_State *thread);
LUAI_FUNC void luaC_publishshort (lua_State *L, GCObject *o);
LUAI_FUNC void luaC_syncbarrier (lua_State *L, GCObject *o, GCObject *v);
/* Drain under trace_mutex during concurrent tracing, world.mutex during
** shared sweep, or exclusive ownership. Producers may still publish. */
LUAI_FUNC void luaC_drainbarriers (lua_State *L);
LUAI_FUNC void luaC_publishbarrier (lua_State *, GCObject *, int back);
LUAI_FUNC void luaC_publishleafmarks (lua_State *, lu_mem claims);
LUAI_FUNC void luaC_notifybarriers (global_State *);
/* Shared list publication owns the active collector's queue or quiescence. */
LUAI_FUNC void luaC_linktrace (global_State *, GCObject *);
/* Private work-list inspection; caller owns quiescent collection. */
LUAI_FUNC GCObject *luaC_barriernext (GCObject *object);
/* A hybrid deletion/insertion barrier shades before mutation. No allocator,
** object ownership or collection request is permitted on these paths. */
#define luaC_tracing(L) luaC_tracingglobal(G(L))
#define luaC_tracevalue(L,v) \
  { const TValue *trace_v_ = (v); \
    if (luaC_tracing(L) && iscollectable(trace_v_)) \
      luaC_traceobject((L), gcvalue(trace_v_)); }
#define luaC_prewrite(L,old,newv) \
  { if (luaC_tracing(L)) { luaC_tracevalue((L),(old)); \
      luaC_tracevalue((L),(newv)); } }
#define luaC_tracepointer(L,p) \
  { if (luaC_tracing(L)) { GCObject *trace_p_ = cast(GCObject *, (p)); \
      if (trace_p_ != NULL) luaC_traceobject((L), trace_p_); } }
#define luaC_prewriteptr(L,old,newp) \
  { luaC_tracepointer((L),(old)); luaC_tracepointer((L),(newp)); }
LUAI_FUNC void luaC_traceobject (lua_State *L, GCObject *object);
/* Return the number of stacks whose roots were published by this call. */
LUAI_FUNC unsigned luaC_snapshot (lua_State *L, lua_State *thread);
LUAI_FUNC int luaC_snapshotparked (lua_State *L, lua_State *thread);
LUAI_FUNC void luaC_snapshotproto (lua_State *L, Proto *proto);
LUAI_FUNC void luaC_traceview (lua_State *L, const Table *view);
LUAI_FUNC unsigned luaC_checksnapshot (lua_State *L);
LUAI_FUNC void luaC_trimstack (lua_State *L);
LUAI_FUNC lu_mem luaC_tracebatch (lua_State *L, unsigned limit);
LUAI_FUNC void luaC_readytrace (global_State *g);
/* Zero rechecks all pending roots when the world reopens. */
LUAI_FUNC int luaC_readystack (global_State *g, uintptr_t stack);
LUAI_FUNC unsigned luaC_skiplivefinalizers (global_State *g, unsigned limit);
/* Strong tables use bounded, validated reads under the admission storage epoch.
** Return -1 for weak/borrowed ownership, 0 to defer, or 1 on completion. */
LUAI_FUNC int luaC_scanstrong (lua_State *, LuaTraceWork *, Table *);
LUAI_FUNC int luaC_tablesize (Table *, l_mem *);
LUAI_FUNC void luaC_traceedges (LuaTraceWork *, GCObject **, unsigned);
LUAI_FUNC int luaC_tracerowrun (LuaTraceWork *, GCObject *, unsigned, int *);
LUAI_FUNC int luaC_preserverowrun (lua_State *, GCObject *, unsigned, lu_mem *);
LUAI_FUNC void luaC_finishstrong (LuaTraceWork *, GCObject *, int old_edges);
LUAI_FUNC int luaC_scanvalues (lua_State *, LuaTraceWork *, GCObject *);
LUAI_FUNC unsigned luaC_objectchunk (GCObject *, unsigned, unsigned,
                                     GCObject **);
/* Claims and publication hold trace_mutex. Scanning owns the local batch. */
LUAI_FUNC void luaC_claimtrace (lua_State *L, LuaTraceWork *work, unsigned limit);
LUAI_FUNC void luaC_scantrace (lua_State *L, LuaTraceWork *work, unsigned limit);
LUAI_FUNC void luaC_publishtrace (lua_State *L, LuaTraceWork *work);
LUAI_FUNC void luaC_advancetrace (lua_State *L);
/* Publish the mark plan and accounting after the barrier handshake.
** The caller owns world.mutex, or has stopped the world. */
LUAI_FUNC void luaC_publishtraceplan (global_State *g);
LUAI_FUNC void luaC_initialtrace (lua_State *L);
LUAI_FUNC void luaC_finishroots (lua_State *L);
LUAI_FUNC void luaC_finishtrace (lua_State *L);
LUAI_FUNC void luaC_assisttrace (lua_State *L);
LUAI_FUNC void luaC_polltrace (lua_State *L);
LUAI_FUNC void luaC_pollhostthread (lua_State *L);
/* Caller owns the table. Resolve the current weak cutoff before publishing
** a result or deciding whether an entry exists. New stores shade both edges. */
LUAI_FUNC void luaC_prepareweak (lua_State *L, Table *table);
LUAI_FUNC void luaC_waittrace (lua_State *L);
/* Destroy privately retired garbage. Normal collection calls this after
** resuming mutators; exclusive VM teardown also uses the same path. */
LUAI_FUNC void luaC_reclaim (lua_State *L);
LUAI_FUNC void luaC_adoptretired (lua_State *L, lua_State *owner);
LUAI_FUNC void luaC_assistreclaim (lua_State *L);
LUAI_FUNC l_mem luaC_objsize (GCObject *object);
LUAI_FUNC void luaC_retireobject (lua_State *L, GCObject *object);
LUAI_FUNC void luaC_finishreclaim (lua_State *L);
/* Collector or exclusive incomplete-VM cleanup only. Publish complete local
** construction lists, exact allocation totals and finalizer registrations. */
LUAI_FUNC void luaC_publish (lua_State *L);
LUAI_FUNC void luaC_checkfinalizer (lua_State *L, GCObject *o, Table *mt);
/* The caller has published the receiver's graph and checked eligibility. */
LUAI_FUNC void luaC_registerfinalizer (lua_State *L, GCObject *o);
LUAI_FUNC int luaC_selectmode (lua_State *L, int mode);


#endif
