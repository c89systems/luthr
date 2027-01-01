/*
** $Id: lstate.h $
** Global State
** See Copyright Notice in lua.h
*/

#ifndef lstate_h
#define lstate_h

#include <stdint.h>
#include "lua.h"
#include "lgate.h"
#include "lworld.h"
#include "lexec.h"
#include "lallocator.h"
#include "lpacer.h"


/* Some header files included here need this definition */
typedef struct CallInfo CallInfo;


#include "lobject.h"
#include "ltm.h"
#include "lzio.h"

/* Thread slabs publish fully initialized records. A user hook may raise
** during construction and needs the ordinary GC allocation chain. */
#if !defined(luai_userstatethread) && !defined(luai_userstatefree) && \
    !defined(luai_userstateresume) && !defined(luai_userstateyield)
#define LUA_PRIVATE_SPAWN
#endif

/*
** Garbage-collected objects are discoverable until retirement:
**
** 'allgc' links shared allocations through luaC_alloclink. Allocator pages
** track tables and some userdata and long strings separately. Coroutines
** also hold unpublished allocations and private nurseries.
** 'sweep_plan': the detached cohort, survivors, and retries of an active sweep;
** claimed batches remain owned until publication, with no safepoint between.
**
** Independent indices use 'next' in CommonHeader:
** 'finobj': objects marked for finalization;
** 'tobefnz': objects ready to be finalized;
** 'fixedgc': strings retained until shutdown, including reserved words.
**
** For the generational collector, some of these lists have marks for
** generations between sweep jobs. Each mark points to the first element for
** that particular generation; that generation goes until the next mark.
**
** 'allgc' -> 'survival': new objects;
** 'survival' -> 'old1': objects that survived one collection;
** 'old1' -> NULL: objects old enough to skip in a young sweep.
**
** 'finobj' -> 'finobjsur': new objects marked for finalization;
** 'finobjsur' -> 'finobjold1': objects that survived one collection;
** 'finobjold1' -> NULL: old objects, skipped by minor discovery.
**
** Registration can put older objects at the head of the finalizer index.
** Allocation membership remains stable. Newly promoted objects and older
** objects written by mutators use the same remembered-object queue.
*/

/*
** Shared trace lists use 'gclist' through luaC_graylink, including for
** open and closed upvalues. Work can also reside in barrier shards, table
** page queues, private batches or deferred work. Strings need no payload
** scan and use 'next' for barrier publication.
**
** 'gray': objects ready to scan;
** 'grayagain': remembered owners and watched old threads for young traces,
** plus weak tables awaiting a second visit after propagation;
** 'weak': tables with weak values to be cleared;
** 'ephemeron': ephemeron tables with white->white entries;
** 'allweak': tables with weak keys and/or weak values to be cleared.
*/



/*
** About 'nCcalls':  This count has two parts: the lower 16 bits counts
** the number of recursive invocations in the C stack; the higher
** 16 bits counts the number of non-yieldable calls in the stack.
** (They are together so that we can change and save both with one
** instruction.)
*/


/* true if this thread does not have non-yieldable calls in the stack */
#define yieldable(L)		((luaE_calldepth(L) & 0xffff0000) == 0)

/* real number of C calls */
#define getCcalls(L)	(luaE_calldepth(L) & 0xffff)


/* Increment the number of non-yieldable calls */
#define incnny(L)	luaE_adjustcalls(L, 0x10000u)

/* Decrement the number of non-yieldable calls */
#define decnny(L)	luaE_adjustcalls(L, -0x10000u)

/* Non-yieldable call increment */
#define nyci	(0x10000 | 1)




struct lua_longjmp;  /* defined in ldo.c */


/*
** Type for VM trap flags. Hook configuration uses explicit lock-free atomics;
** asynchronous setters no longer walk or modify active CallInfo records.
*/
#if !defined(l_signalT)
#include <signal.h>
#define l_signalT	sig_atomic_t
#endif


/*
** Extra stack space to handle TM calls and some other extras. This
** space is not included in 'stack_last'. It is used only to avoid stack
** checks, either because the element will be promptly popped or because
** there will be a stack check soon after the push. Function frames
** never use this extra space, so it does not need to be kept clean.
*/
#define EXTRA_STACK   5


/*
** API string cache. The address hash uses the high bits of a mixed
** product, so aligned input buffers can use all N sets even with a
** power of two. Keep two candidates per set for changing buffers.
*/
#if !defined(STRCACHE_N)
#define STRCACHE_N              32
#define STRCACHE_M              2
#endif

enum { LUA_FIELD_HINTS = 8 };
#ifndef LUA_REGISTRY_FIELDS
#define LUA_REGISTRY_FIELDS 4
#endif
#ifndef LUA_HOST_REGISTRY_FIELDS
#define LUA_HOST_REGISTRY_FIELDS 16
#endif
#ifndef LUA_HOST_STRING_CACHE
#define LUA_HOST_STRING_CACHE 1
#endif
#ifndef LUA_RECENT_STRING_HINT
#define LUA_RECENT_STRING_HINT 1
#endif
#ifndef LUA_IMMUTABLE_NATIVE_STRING_HINT
#define LUA_IMMUTABLE_NATIVE_STRING_HINT 1
#endif
_Static_assert(LUA_IMMUTABLE_NATIVE_STRING_HINT == 0 || LUA_IMMUTABLE_NATIVE_STRING_HINT == 1,
               "immutable native string hint must be 0 or 1");
#ifndef LUA_REGISTRY_REFERENCE_HINTS
#define LUA_REGISTRY_REFERENCE_HINTS 1
#endif
#ifndef LUA_PACKAGE_BINDING_HINTS
#define LUA_PACKAGE_BINDING_HINTS 1
#endif
enum { LUA_REGISTRY_NAME_BYTES = 32 };
enum { LUA_LEAF_RESULTS = 4 };

typedef struct LuaRegistryBinding {
  const Table *table;
  const uint64_t *partition_version;
  uint64_t binding, layout, revision;
  TValue value;
} LuaRegistryBinding;

typedef struct LuaPackageBinding {
  uint64_t sequence;
  LuaRegistryBinding snapshot;
} LuaPackageBinding;

typedef struct LuaRegistryField {
  LuaRegistryBinding snapshot;
  char name[LUA_REGISTRY_NAME_BYTES];
} LuaRegistryField;

typedef struct LuaRegistryReference {
  lua_Integer key;
  uint64_t binding, layout, block_version;
  Table *table;
  const struct LuaHashPart *part;
  const Value *payload;
  const lu_byte *tag;
} LuaRegistryReference;

/* A native loop can retain a checked callable binding within its activation. */
typedef struct LuaLoopBinding {
  uintptr_t table, key;
  const struct LuaTableWriter *writer;  /* stable for the lifetime of the VM */
  uint64_t epoch, layout, revision;
  TValue value;
} LuaLoopBinding;

typedef struct LuaLoadedChunk {
  uint64_t epoch;
  const TString *source;
  const TString *name;
  Proto *proto;
} LuaLoadedChunk;

enum {
  LUA_PACKAGE_LOADED, LUA_PACKAGE_PRELOAD, LUA_PACKAGE_SEARCHERS,
  LUA_PACKAGE_PRELOAD_ORIGIN, LUA_PACKAGE_KEYS,
  LUA_PACKAGE_REGISTRY_KEYS = LUA_PACKAGE_SEARCHERS
};
enum { LUA_DATE_INTEGER_FIELDS = 8, LUA_DATE_FIELDS = 9 };
enum {
  LUA_DEBUG_SOURCE, LUA_DEBUG_SHORT_SOURCE, LUA_DEBUG_LINE_DEFINED,
  LUA_DEBUG_LAST_LINE_DEFINED, LUA_DEBUG_WHAT, LUA_DEBUG_CURRENT_LINE,
  LUA_DEBUG_UPVALUES, LUA_DEBUG_PARAMETERS, LUA_DEBUG_VARARG, LUA_DEBUG_NAME,
  LUA_DEBUG_NAME_WHAT, LUA_DEBUG_FIRST_TRANSFER, LUA_DEBUG_TRANSFER_COUNT,
  LUA_DEBUG_TAIL_CALL, LUA_DEBUG_EXTRA_ARGS, LUA_DEBUG_ACTIVE_LINES,
  LUA_DEBUG_FUNCTION, LUA_DEBUG_HOOK_KEY, LUA_DEBUG_HOOK_CALL,
  LUA_DEBUG_KEYS = LUA_DEBUG_HOOK_CALL + LUA_HOOKTAILCALL + 1
};
typedef struct LuaStringCache {
  uint64_t epoch;
  uintptr_t entries[STRCACHE_N][STRCACHE_M];  /* pointer and embedded-zero bit */
  uint64_t field_hints[LUA_FIELD_HINTS];  /* hash and one-based hash slot */
#if LUA_REGISTRY_REFERENCE_HINTS
  LuaRegistryReference reference;
#endif
  LuaLoadedChunk chunks[2];  /* last text and binary chunk, respectively */
  uint64_t native_string_epoch;
  TString *native_string;  /* weak shared result, writable only with LSTR_RECYCLE */
#if LUA_RECENT_STRING_HINT
  TString *recent;  /* short C string from a new address row, weak under epoch */
#endif
  unsigned registry_mask;  /* count minus one, UINT_MAX when disabled */
} LuaStringCache;

/* A variable number of named binding hints follows the cache header. */
l_sinline LuaRegistryField *luaE_registryfields (LuaStringCache *cache) {
  return cast(LuaRegistryField *, cache + 1);
}

l_sinline size_t luaE_stringcachebytes (unsigned fields) {
  return sizeof(LuaStringCache) + fields * sizeof(LuaRegistryField);
}

l_sinline size_t luaE_cachesize (const LuaStringCache *cache) {
  return luaE_stringcachebytes(cache->registry_mask + 1);
}


#define BASIC_STACK_SIZE        (2*LUA_MINSTACK)

#define stacksize(th)	cast_int((th)->stack_last.p - (th)->stack.p)


/* kinds of Garbage Collection */
#define KGC_INC		0	/* incremental collection of the full heap */
#define KGC_GENMINOR	1	/* young-generation collection */


typedef struct LuaStringIndex LuaStringIndex;

typedef struct stringtable {
  LuaObjectLock access;
  LuaStringIndex *index;
  unsigned nuse;
  unsigned capacity;
} stringtable;

#define LUA_STRING_SHARDS 32
#define LUA_STRING_INITIAL_SLOTS 4


/*
** Information about a call.
** About union 'u':
** - field 'l' is used only for Lua functions;
** - field 'c' is used only for C functions.
** About union 'u2':
** - field 'funcidx' is used only by C functions while doing a
** protected call;
** - field 'nyield' is used only while a function is "doing" an
** yield (from the yield until the next resume);
** - field 'nres' is used only while closing tbc variables when
** returning from a function;
*/
struct CallInfo {
  StackPointer func;  /* function index in the stack */
  StackPointer top;  /* top for this function */
  struct CallInfo *previous, *next;  /* dynamic call link */
  union {
    unsigned continuation;  /* reserved by a native self call */
    struct {  /* only for Lua functions */
      const Instruction *savedpc;
      volatile l_signalT trap;  /* function is tracing lines/counts */
      int nextraargs;  /* # of extra arguments in vararg functions */
      uint64_t captures;  /* shared bindings, conservatively indexed modulo 64 */
      const Instruction *rootpc;  /* operation whose shadows may be in use */
    } l;
    struct {  /* only for C functions */
      lua_KFunction k;  /* continuation in case of yields */
      ptrdiff_t old_errfunc;
      lua_KContext ctx;  /* context info. in case of yields */
    } c;
  } u;
  union {
    int funcidx;  /* called-function index */
    int nyield;  /* number of values yielded */
    int nres;  /* number of values returned */
  } u2;
  l_uint32 callstatus;
};


/*
** Maximum expected number of results from a function
** (must fit in CIST_NRESULTS).
*/
#define MAXRESULTS	250


/*
** Bits in CallInfo status
*/
/* bits 0-7 are the expected number of results from this function + 1 */
#define CIST_NRESULTS	0xffu

/* bits 8-11 count call metamethods (and their extra arguments) */
#define CIST_CCMT	8  /* the offset, not the mask */
#define MAX_CCMT	(0xfu << CIST_CCMT)

/* Bits 12-14 are used for CIST_RECST (see below) */
#define CIST_RECST	12  /* the offset, not the mask */

/* call is running a C function (still in first 16 bits) */
#define CIST_C		(1u << (CIST_RECST + 3))
/* call is on a fresh "luaV_execute" frame */
#define CIST_FRESH	(cast(l_uint32, CIST_C) << 1)
/* function is closing tbc variables */
#define CIST_CLSRET	(CIST_FRESH << 1)
/* function has tbc variables to close */
#define CIST_TBC	(CIST_CLSRET << 1)
/* original value of 'allowhook' */
#define CIST_OAH	(CIST_TBC << 1)
/* call is running a debug hook */
#define CIST_HOOKED	(CIST_OAH << 1)
/* doing a yieldable protected call */
#define CIST_YPCALL	(CIST_HOOKED << 1)
/* call was tail called */
#define CIST_TAIL	(CIST_YPCALL << 1)
/* last hook called yielded */
#define CIST_HOOKYIELD	(CIST_TAIL << 1)
/* function "called" a finalizer */
#define CIST_FIN	(CIST_HOOKYIELD << 1)


#define get_nresults(cs)  (cast_int((cs) & CIST_NRESULTS) - 1)

/*
** Field CIST_RECST stores the "recover status", used to keep the error
** status while closing to-be-closed variables in coroutines, so that
** Lua can correctly resume after an yield from a __close method called
** because of an error.  (Three bits are enough for error status.)
*/
#define getcistrecst(ci)     (((ci)->callstatus >> CIST_RECST) & 7)
#define setcistrecst(ci,st)  \
  check_exp(((st) & 7) == (st),   /* status must fit in three bits */  \
            ((ci)->callstatus = ((ci)->callstatus & ~(7u << CIST_RECST))  \
                                | (cast(l_uint32, st) << CIST_RECST)))


/* active function is a Lua function */
#define isLua(ci)	(!((ci)->callstatus & CIST_C))

/* call is running Lua code (not a hook) */
#define isLuacode(ci)	(!((ci)->callstatus & (CIST_C | CIST_HOOKED)))


#define setoah(ci,v)  \
  ((ci)->callstatus = ((v) ? (ci)->callstatus | CIST_OAH  \
                           : (ci)->callstatus & ~CIST_OAH))
#define getoah(ci)  (((ci)->callstatus & CIST_OAH) ? 1 : 0)


/* Error-unwind headroom belongs to the physical OS thread stack. */
typedef struct NativeStackContext {
  uintptr_t limit;
  lu_byte overflow;
  lu_byte scalar_reentry;  /* scalar reentry mode of the last detached call */
  lu_byte compiled_reentry;  /* the last detached Lua callee had a bounded body */
  LuaExecution *execution;
  struct LuaCoroutineScope *coroutine_scopes;
  struct LuaFileLease *file_leases;
  struct LuaWarningScope *warning_scopes;
  LuaApiRegion *api_region;
  struct LuaThreadContext *host;  /* set for an unmanaged override */
} NativeStackContext __attribute__((aligned(LUA_GATE_OWNER_ALIGNMENT)));

struct LuaCallScope {
  LuaCallScope *previous;
  NativeStackContext *context;
  unsigned native_depth;
  int managed;
  LuaApiRegion api;
  LuaWorldScope world;
};

/* Carrier-local defaults and ambient host scopes share one TLS record. Managed
** fibers supply their own stack/execution context and never retain this record
** across a carrier handoff. */
typedef struct LuaThreadContext {
  NativeStackContext native;
  NativeStackContext *override;
  LuaPolicy *policy;
  struct LuaGCFrame *gc_frame;
} LuaThreadContext;

/* Temporary values owned by a native scope, independently of Lua stack slots.
** Nodes do not move and must be removed before their native storage expires. */
typedef struct LuaNativeRoot {
  struct LuaNativeRoot *previous;
  TValue value;
  const Table *table_view;  /* borrowed resize image, strongly traced until pop */
} LuaNativeRoot;

typedef struct LuaSharingRoots {
  struct LuaSharingRoots *previous;
  GCObject *pending;
  GCObject *current;
} LuaSharingRoots;


/*
** 'per thread' state
*/
typedef union LuaAllocationDebt {
  struct { int32_t shared, total; } batch;
  uint64_t pending;
} LuaAllocationDebt;

#define LUA_TASK_INLINE_ROOTS 32u
#define LUA_TASK_DIRECT_ROOTS 256u
enum { LUA_NURSERY_INACTIVE, LUA_NURSERY_OPEN, LUA_NURSERY_SEALED };
enum { LUA_HOST_INITIAL = 1, LUA_HOST_REUSED };

typedef struct LuaRootSnapshot {
  CommonHeader;
  GCObject *gclist;
  uint64_t epoch;
  lu_mem marked_bytes;
  unsigned capacity;
  unsigned count;
  unsigned next_root;
} LuaRootSnapshot;

#define luaC_rootsnapshotbytes(n) (sizeof(LuaRootSnapshot) + (n) * sizeof(uintptr_t))

struct lua_State {
  CommonHeader;
  lu_byte allowhook;
  TStatus status;
  lu_byte gc_check_pending;  /* allocation pending a safepoint check */
  lu_byte hook_reset;  /* asynchronous request to reload the count interval */
  lu_byte host_userdata;  /* mixed list is valid only between managed entries */
  lu_byte stack_clear_pending;  /* dormant snapshot left the unused suffix */
  StackPointer top;  /* first free slot in the stack */
  struct global_State *l_G;
  CallInfo *ci;  /* call info for current function */
  StackPointer stack_last;  /* end of stack (last element + 1) */
  StackPointer stack;  /* stack base */
  UpVal *openupval;  /* list of open upvalues in this stack */
  StackPointer tbclist;  /* list of to-be-closed variables */
  GCObject *gclist;
  struct lua_longjmp *errorJmp;  /* current error recover point */
  CallInfo base_ci;  /* CallInfo for first level (C host) */
  lua_Hook hook;
  ptrdiff_t errfunc;  /* current error handling function (stack index) */
  l_uint32 nCcalls;  /* number of nested non-yieldable or C calls */
  int oldpc;  /* last pc traced */
  size_t call_bytes;
  struct LuaCallBlock *call_blocks;  /* newest block first */
  int basehookcount;
  unsigned hookcount;  /* remaining instructions, owned by the stack */
  l_signalT hookmask;
  struct {  /* info about transferred values (for call/return hooks) */
    int ftransfer;  /* offset of first value transferred */
    int ntransfer;  /* number of values transferred */
  } transferinfo;
  LuaNativeRoot *native_roots;
  LuaSharingRoots *sharing_roots;  /* promotion can outlive a marking epoch */
  struct LuaCallback *callback_owner;
  unsigned callback_active;
  unsigned resume_with_parent;  /* child is executing under the caller's gate */
  struct LuaCoroutineScope *operation;  /* atomic claim on the target */
  struct LuaTaskRoot *task_owner;  /* task reservation or active host nursery */
  LuaParticipation participation;
  unsigned owned_operations;  /* atomic outgoing scopes */
  unsigned operation_roots;  /* atomic coroutine-operation and retirement roots */
  uint64_t withdrawn_debt;  /* bounded accounting retained across opaque C */
  LuaStackGate stack_gate;
  LuaParticipation *admission;  /* shared by a paired stack transaction */
  struct lua_State *stack_peer;  /* other gate in a paired transaction */
  LuaPolicy *policy;
  void (*state_poll)(lua_State *L, void *context);
  void *state_poll_context;
  unsigned poll_remaining;
  unsigned native_depth;
  unsigned world_depth;
  unsigned heap_waiting;
  unsigned object_waiting;
  unsigned root_waiting;  /* atomic hint; borrowing requires world.mutex */
  struct LuaObjectScope *object_scopes;
  uint64_t trace_snapshot;  /* release-published root snapshot epoch */
  uint64_t trace_trimmed;
  lu_mem trace_bytes;
  struct Proto *building_protos;  /* mutable compiler/undumper graphs */
  GCObject *retired;  /* atomic work hint; world mutex protects shared claims */
  GCObject *retired_tail;
  unsigned reclaiming;
  unsigned reclaim_pages;
  struct LuaTableRetirement *storage_retired, *storage_tail;
  size_t storage_bytes;  /* owner-local unpublished retirement batch */
  struct lua_State *reclaim_next;
  unsigned reclaim_workers;  /* world mutex protects work ownership */
  unsigned reclaim_registered;  /* world mutex; helpers may finish the queue */
  lu_mem assist_debt;
  lu_mem trace_debt;  /* unpaid marking work, independent of physical returns */
  unsigned trace_retry;  /* contention generation of last unproductive assist */
  uint64_t assist_epoch;
  GCObject *new_objects;
  GCObject *new_objects_tail;
  GCObject *new_tables;  /* construction list, including bounded host userdata */
  uintptr_t nursery_epoch;
  size_t nursery_tables;
  LuaAllocationDebt allocation_debt;
  l_mem reclaim_credit;  /* freed bytes do not replenish allocation pacing */
  struct lua_State *publish_next;
  struct lua_State **publish_previous;  /* NULL, possible head, or known backlink */
  LuaStringCache *strcache;  /* weak API string cache, allocated on first use */
  unsigned require_slot;  /* one-based bucket hint for the loaded table */
  unsigned preload_slot;
  LuaAllocationCache *allocation;  /* fallback for work outside a slot or host lease */
  lu_byte stack_storage;  /* backing for the initial value stack */
  lu_byte trim_calls;  /* closed stack may release its warm frames at GC */
  lu_byte host_cache;  /* zero or the kind of loan from the VM */
  lu_byte nursery_pinned;  /* an incoming edge was recorded this epoch */
  lu_byte task_nursery;
  lu_byte task_nursery_pending;
  lu_byte task_seal_requested;  /* atomic request, retired under world.mutex */
  lu_byte task_mark_scan;  /* active mature scan, zero when idle */
  unsigned task_finalizable;
  unsigned resume_active;
  unsigned close_active;  /* nesting depth, including recursive self-close */
  lu_byte private_spawn;  /* cleared permanently on observable identity */
  lu_byte thread_exposed;  /* published as a Lua value */
  /* Host channel continuations, owned by this stack gate until publication. */
  struct LuaScheduledTask *wake_head, *wake_tail;
  unsigned wake_count;
  unsigned wake_burst;  /* saturating host wake count across partial flushes */
  CallInfo frames[2];  /* first activation and its first nested call */
};

/* A coroutine operation may read the parent depth without accessing its
** frame or heap. The gate still serializes writers, so an adjustment needs
** only a load and store of the counter word. */
l_sinline l_uint32 luaE_calldepth (const lua_State *L) {
  return __atomic_load_n(&L->nCcalls, __ATOMIC_RELAXED);
}

l_sinline void luaE_setcalls (lua_State *L, l_uint32 calls) {
  __atomic_store_n(&L->nCcalls, calls, __ATOMIC_RELAXED);
}

l_sinline l_uint32 luaE_adjustcalls (lua_State *L, l_uint32 change) {
  l_uint32 depth = luaE_calldepth(L) + change;
  luaE_setcalls(L, depth);
  return depth & 0xffffu;
}


/*
** thread state + extra space
*/
typedef struct LX {
  lu_byte extra_[LUA_EXTRASPACE];
  lua_State l;
} LX;

/* Match the collector's trim target for an idle base frame. stackinuse
** counts the function slot and one slot beyond the frame limit. */
#define HOST_STACK_SIZE (2 * (1 + LUA_MINSTACK + 1))

enum { LUA_STACK_SEPARATE, LUA_STACK_INLINE, LUA_STACK_HOST };

typedef struct LuaInlineThread {
  LX body;
  StackValue stack_alignment;  /* offset of the separately sized value array */
} LuaInlineThread;

#define luaE_stackbytes(size) (((size) + EXTRA_STACK) * sizeof(StackValue))
#define luaE_inlinebytes(size) \
  (offsetof(LuaInlineThread, stack_alignment) + luaE_stackbytes(size))

l_sinline int luaE_hostinline (const lua_State *L) {
  return L->stack_storage == LUA_STACK_HOST;
}

l_sinline void luaE_clearstacktail (lua_State *L) {
  StkId slot;
  for (slot = L->top.p; slot < L->stack_last.p + EXTRA_STACK; ++slot)
    setnilvalue2s(slot);
  L->stack_clear_pending = 0;
}

enum { LUA_CO_RUNNING, LUA_CO_DEAD, LUA_CO_SUSPENDED, LUA_CO_NORMAL,
       LUA_CO_STATUS_COUNT };

/*
** 'global state', shared by all threads of this state
*/
typedef struct LuaTraceList {
  GCObject *head;
  GCObject **tail;
} LuaTraceList;

typedef struct LuaFinalizerOrder {
  uint64_t first, last, varying;
  int unordered;
  GCObject *input;
  LuaTraceList bucket[16];
} LuaFinalizerOrder;

/* Collection cursors belong to the VM, never to a driver's suspended C stack.
** A helper can therefore finish a phase while its original caller is parked. */
typedef struct LuaTracePlan {
  GCObject *again;
  GCObject *next;
  GCObject *deferred;
  GCObject *tail;
  GCObject *pending;
  GCObject **finalizers;
  GCObject *finalizer_gray;
  GCObject **finalizer_tail;
  GCObject *finalizer_new;
  GCObject **finalizer_newtail;
  LuaTraceList displaced;  /* registrations outside descending ticket order */
  GCObject **finalizer_cursor;  /* last insertion, then the merge position */
  uint64_t penultimate;  /* ticket before the last insertion */
  LuaFinalizerOrder finalizer_order;
  uint64_t round_changes;
  uint64_t clear_changes;
  l_mem base_marked;
  unsigned phase;
  unsigned after;
  unsigned changed;
  unsigned direction;
  unsigned weak_list;
  unsigned finish;
  int roots_pending;  /* native roots captured at the first closed boundary */
  int user_incremental;  /* started by an explicit incremental step */
} LuaTracePlan;

/* A sweep owns its old allocation cohort until every claimed batch returns.
** Newly published allocations stay in allgc, before the append anchor. */
typedef struct LuaSweepPlan {
  GCObject *next, *middle, *limit;
  struct LuaAllocPage *pages[LUA_SWEEP_POOLS];
  unsigned page_pool;
  GCObject *live[2], **tail[2];
  GCObject *retry[2];
  GCObject *page_retry;
  GCObject *threads;
  union {
    struct {
      struct LuaAllocPage *partial;  /* still pinned between young sweep claims */
      unsigned slot;  /* first unvisited slot in the pinned page */
    } objects;
    GCObject *gray[4];  /* populated only after every thread batch returns */
  } pending;
  LuaTraceList watch;  /* remembered work for the next trace */
  GCObject *finhead, *finsurvival;
  GCObject **append;
  l_mem addedold, base_marked;
  lu_mem scanned;  /* bytes covered by sweep batches in this epoch */
  uint64_t epoch;
  unsigned active, busy, kind, region, phase, gray_index, finishing;
  unsigned minor_work;  /* surviving young objects or remembered owners */
} LuaSweepPlan;

#define LUA_BARRIER_SHARDS 16
enum { LUA_BARRIER_NOTICE = 1u << LUA_BARRIER_SHARDS };
typedef struct LuaBarrierQueue {
  GCObject *forward, *back;  /* atomic MPSC heads; claims own intrusive links */
  l_mem leafmarked;  /* attached rows are finished by the producer */
  char padding[64 - 2 * sizeof(GCObject *) - sizeof(l_mem)];
} LuaBarrierQueue;

#define LUA_TABLE_WRITERS 512
#define LUA_TABLE_WRITERS_PER_GROUP (LUA_TABLE_WRITERS / LUA_TABLE_WRITER_GROUPS)
typedef struct LuaTableWriter {
  LuaObjectLock access;  /* table identity and waiter notification */
  uintptr_t slot;  /* representation only; never followed as a GC root */
  uint64_t sequence;
} LuaTableWriter;

#define LUA_PUBLISH_SHARDS 8
#define LUA_HASH_WAIT_SHARDS 16
typedef struct LuaPublishShard {
  pthread_mutex_t mutex;  /* individual removals */
  lua_State *head;  /* atomic prepend, drained during a stop */
} LuaPublishShard;

#define LUA_TASK_SHARDS 16
typedef struct LuaTaskShard {
  pthread_mutex_t mutex;
  struct LuaTaskRoot *head;
  char padding[64];  /* keep adjacent mutexes on distinct cache lines */
} LuaTaskShard;

typedef struct global_State {
  LuaWorld world;
  LuaTableWriter table_writers[LUA_TABLE_WRITERS];
  pthread_mutex_t hash_wait_mutex[LUA_HASH_WAIT_SHARDS];
  struct LuaScheduler *scheduler;
  unsigned host_turn;  /* atomic, one host yielding to its wake batch */
  unsigned scheduler_slots;  /* atomic contention hint, no scheduler borrow */
  unsigned scheduler_thread_limit;  /* atomic; Lua override for later schedulers */
  struct LuaProcess *spawn_processes;  /* world.mutex; unreaped owned commands */
  struct LuaAllocPage *allocation_pages[LUA_ALLOC_POOLS];  /* pool mutex */
  struct LuaAllocPage *allocation_dirty;  /* atomic changed-page queue */
  struct LuaAllocPage *allocation_pending;  /* mutex-claimed finite page job */
  struct LuaAllocPage *allocation_retired;  /* atomic privately empty pages */
  uint64_t allocation_epoch;  /* a finite queue snapshot; helpers may finish it */
  unsigned allocation_busy;
  struct LuaAllocPage *allocation_returning;  /* world mutex, finite return job */
  uint64_t allocation_return_epoch;
  pthread_mutex_t allocation_mutex[LUA_ALLOC_POOLS];
  struct LuaAllocPage *allocation_available[LUA_ALLOC_POOLS];
  LuaAllocationCache *slot_caches;
  LuaAllocationCache main_allocation;
  LuaAllocationCache host_allocation;
  void *host_permission;  /* NULL, borrowing stack, or &host_allocation for reclamation */
  LuaRegistryField host_registry[LUA_HOST_REGISTRY_FIELDS ? LUA_HOST_REGISTRY_FIELDS : 1];
#if LUA_REGISTRY_REFERENCE_HINTS
  LuaRegistryReference host_reference;
#endif
  LuaStringCache *host_strings;  /* idle weak entries, never a GC root */
  LuaAllocator allocator;
  size_t native_loop_bytes;  /* atomic budget for generated code and alignment */
  lua_Hook managed_hook;  /* runtime-owned accounting dispatcher, if any */
  struct LuaCallback *callbacks;  /* registered native roots, metadata-owned */
  struct Table *pipe_meta;  /* immutable shared chunk-pipe metatable */
  struct Table *channel_meta;  /* immutable shared value-channel metatable */
  LuaObjectLock metatable_access[LUA_NUMTYPES];
  LuaObjectLock registry_access;
  LuaObjectLock warning_access;
  LuaObjectLock warning_dispatch;
  LuaObjectLock callbacks_access;
  struct LuaTaskRoot *tasks;  /* host and joined roots, world mutex */
  struct LuaTaskRoot *host_nurseries;  /* unscheduled resumes, world mutex */
  LuaTaskShard task_shards[LUA_TASK_SHARDS];
  int task_admission_closed;  /* writers hold world and all task shards */
  unsigned task_stops;  /* atomic count of admitted/running tasks with a stop */
  TString *operation_error;
  l_mem GCprivate;  /* atomic charged storage outside shared collection */
  l_mem GCused;  /* atomic logical storage paced by shared collection */
  l_mem GCstep;  /* atomic logical byte threshold for a collector step */
  l_mem GCretired;  /* atomic logically dead storage awaiting physical credits */
  l_mem GCmajorlive;  /* logical live storage at the last major collection */
  LuaGCPacer pacer;
  l_mem GCcyclelive;  /* initial tracing cohort, less its logical garbage */
  unsigned gcstep_pending;  /* atomic; automatic startup requested or in progress */
  unsigned trace_weakcutoff;  /* atomic: values, then keys, become collectible */
  unsigned young_work;  /* atomic births and remaining generational work */
  unsigned finalizer_drains;  /* atomic count of active young finalizer drains */
  uint64_t trace_interrupt;  /* emergency takeover invalidates older requests */
  uint64_t trace_epoch;
  uint64_t full_trace_epoch;  /* atomic, announced before full preparation */
  uint64_t major_completed;  /* atomic count at the end of major collection */
  uint64_t weak_stamp;  /* high bits of the tables' per-trace weak state */
  unsigned trace_busy;  /* atomic number of unpublished scanning batches */
  unsigned trace_advance;  /* one complete assist seeking a phase transition */
  unsigned trace_ready;  /* atomic queued-work hint, independent of busy claims */
  unsigned barrier_ready;  /* atomic nonempty shards and pending notice */
  LuaBarrierQueue barriers[LUA_BARRIER_SHARDS];
  unsigned trace_workers;  /* atomic: payloads excluding failed reservations */
  unsigned sweep_workers;  /* atomic: ordinary ranges in an admitted sweep */
  uint64_t trace_changes;  /* atomic monotonic shading progress */
  unsigned trace_retry;  /* atomic notification of released object access */
  unsigned trace_stalls;  /* empty payload batches in the current trace */
  GCObject *trace_deferred;
  GCObject *trace_stacks;  /* blocked stack roots, owned by trace_mutex */
  LuaTracePlan trace_plan;
  LuaSweepPlan sweep_plan;
  l_mem GCmarked;  /* bytes marked in a GC cycle */
  l_mem GCmajorminor;  /* auxiliary counter to control major-minor shifts */
  stringtable strt[LUA_STRING_SHARDS];  /* independently owned intern partitions */
  unsigned shrink_strings;  /* atomic request from a retiring intern shard */
  struct LuaTaskRoot *seal_pending;  /* world.mutex, awaiting acknowledgement */
  struct LuaTaskRoot *seal_cursor;  /* world.mutex, unchecked pending suffix */
  TValue l_registry;
  uint64_t registry_sequence;
  TValue nilvalue;  /* a nil value */
  unsigned int seed;  /* randomized seed for hashes */
  lu_byte gcparams[LUA_GCPN];
  lu_byte gcstate;  /* state of garbage collector */
  lu_byte gckind;  /* kind of GC running */
  lu_byte gc_policy;  /* zero for automatic, otherwise the requested Lua mode */
  lu_byte gcstopem;  /* stops emergency collections */
  lu_byte gcstp;  /* control whether GC is running */
  lu_byte gcemergency;  /* true if this is an emergency collection */
  GCObject *allgc;  /* shared allocations outside the page indices */
  GCObject *finobj;  /* list of collectable objects with finalizers */
  GCObject *gray;  /* list of gray objects */
  GCObject *grayagain;  /* remembered owners, watched threads and revisits */
  GCObject *weak;  /* list of tables with weak values */
  GCObject *ephemeron;  /* list of ephemeron tables (weak keys) */
  GCObject *allweak;  /* list of all-weak tables */
  uintptr_t tobefnz;  /* atomic ready head, tagged while roots are being read */
  GCObject **tobefnz_tail;  /* stopped writer's tail, valid when head is nonzero */
  GCObject *fixedgc;  /* list of objects not to be collected */
  struct LuaCLib *clibs;  /* loaded native libraries, retained until shutdown */
  /* fields for generational collector */
  GCObject *survival;  /* start of objects that survived one GC cycle */
  GCObject *old1;  /* start of the old allocation band */
  GCObject *finobjsur;  /* list of survival objects with finalizers */
  GCObject *finobjold1;  /* list of old1 objects with finalizers */
  lua_CFunction panic;  /* atomic handler for unprotected errors */
  TString *memerrmsg;  /* message for memory-allocation errors */
  TString *errerrmsg;  /* no string lookup on an exhausted native stack */
  TString *stoperrmsg;  /* fixed task stop delivery; never allocates */
  TString *limiterrmsg;
  LuaPolicyFactory policy_factory;
  void *policy_context;
  TString *tmname[TM_N];  /* array with tag-method names */
  TString *type_names[LUA_NUMTYPES];  /* fixed names returned by type() */
  TString *co_status_names[LUA_CO_STATUS_COUNT];
  struct Table *mt[LUA_NUMTYPES];  /* metatables for basic types */
  struct Table *string_index;  /* atomic projection of the installed __index */
  lua_WarnFunction warnf;  /* warning function */
  void *ud_warn;         /* auxiliary data to 'warnf' */
  LX mainth;  /* main thread of this state */
  LuaPublishShard publishers[LUA_PUBLISH_SHARDS];
  GCObject *new_finalizers, *new_finalizers_tail;
  uint64_t finalizer_sequence;
  uint64_t strcache_epoch;
  uint64_t metatable_sequence[LUA_NUMTYPES];  /* primitive metatable publication */
  TString empty_string;
  TString byte_strings[UCHAR_MAX + 1];  /* immutable storage owned by the VM */
  pthread_cond_t phase_changed;
  LuaWaiter *phase_waiters;  /* world.mutex, sweep readiness */
  uint64_t minor_request;  /* world.mutex; odd while an explicit driver owns it */
  uint64_t minor_completed;  /* world.mutex; logical minor completions */
  LuaWaiter *minor_waiters;  /* world.mutex, explicit minor requests */
  pthread_mutex_t trace_mutex;  /* trace batch claims and publication */
  pthread_cond_t trace_changed;
  LuaWaiter *trace_waiters;  /* trace_mutex */
  pthread_mutex_t allocation_spare_mutex;
  struct LuaAllocPage *allocation_spare;
  struct LuaAllocPage **allocation_spare_tail;
  size_t allocation_spare_bytes;
  size_t allocation_page_target;  /* preferred maximum from the backing budget */
  struct LuaAllocPage *trace_page_incoming;  /* atomic producer stack */
  struct LuaAllocPage *trace_pages;  /* imported under trace_mutex */
  struct LuaAllocPage *sweep_pages[LUA_SWEEP_POOLS];  /* pool mutex */
  struct LuaUserdataPools *userdata_pools;  /* published on first medium allocation */
#if LUA_PACKAGE_BINDING_HINTS
  LuaPackageBinding package_registry[LUA_PACKAGE_REGISTRY_KEYS];
#endif
  TString *package_keys[LUA_PACKAGE_KEYS];  /* published when package opens */
  TString *date_keys[LUA_DATE_FIELDS];  /* published when os opens */
  uint16_t date_fields[2][LUA_DATE_FIELDS];  /* hash layout with/without isdst */
  TString *debug_keys[LUA_DEBUG_KEYS];  /* published when debug opens */
  struct LuthrCliInterrupt *cli_interrupt;  /* configured before use */
  int cli_group_active, cli_exit_requested, cli_exit_status;  /* world mutex */
  int task_vm_closing;  /* atomic, set before retiring VM-owned tasks */
  LuaParticipation *trim_cursor;  /* world.mutex, next idle stack to check */
} global_State;


#define G(L)	(L->l_G)
#define mainthread(G)	(&(G)->mainth.l)

/*
** 'g->nilvalue' being a nil value flags that the state was completely
** build.
*/
#define completestate(g)	ttisnil(&g->nilvalue)


/*
** Union of all collectable objects
** ISO C99, 6.5.2.3 p.5:
** "if a union contains several structures that share a common initial
** sequence [...], and if the union object currently contains one
** of these structures, it is permitted to inspect the common initial
** part of any of them anywhere that a declaration of the complete type
** of the union is visible."
*/
union GCUnion {
  GCObject gc;  /* common header */
  struct TString ts;
  struct Udata u;
  union Closure cl;
  struct Table h;
  struct Proto p;
  struct LuaRootSnapshot roots;
  struct lua_State th;  /* thread */
  struct UpVal upv;
};


/* macros to convert a GCObject into a specific value
** ISO C99, 6.3.2.2 p.7:
** "A pointer to an object or incomplete type may be converted to a
** pointer to a different object or incomplete type. If the resulting
** pointer is not correctly aligned for the pointed-to type, the
** behavior is undefined. Otherwise, when converted back again, the
** result shall compare equal to the original pointer."
*/
#define gco2(v,T,o)	check_exp((o)->tt == v, cast(T*, o))
#define gco2nv(t,T,o)	check_exp(novariant((o)->tt) == t, cast(T*, o))
#define gco2ts(o)	gco2nv(LUA_TSTRING, TString, o)
#define gco2u(o)	gco2(LUA_VUSERDATA, Udata, o)
#define gco2lcl(o)	(&gco2(LUA_VLCL, Closure, o)->l)
#define gco2ccl(o)	(&gco2(LUA_VCCL, Closure, o)->c)
#define gco2cl(o)	gco2nv(LUA_TFUNCTION, Closure, o)
#define gco2t(o)	gco2(LUA_VTABLE, Table, o)
#define gco2p(o)	gco2(LUA_VPROTO, Proto, o)
#define gco2roots(o)	gco2(LUA_VROOTSNAPSHOT, LuaRootSnapshot, o)
#define gco2th(o)	gco2(LUA_VTHREAD, lua_State, o)
#define gco2upv(o)	gco2(LUA_VUPVAL, UpVal, o)


/*
** macro to convert a Lua object into a GCObject
*/
#define obj2gco(v)  \
	check_exp(novariant((v)->tt) >= LUA_TSTRING, cast(GCObject*, v))


#define getgcbytes(g) __atomic_load_n(&(g)->GCused, __ATOMIC_RELAXED)

/* The running pacer uses only GCused. Live samples can straddle a transfer
** between counters. Exact totals require a stop and batch publication. */
l_sinline l_mem getlivebytes (const global_State *g) {
  lu_mem bytes = cast(lu_mem, getgcbytes(g));
  bytes += cast(lu_mem, __atomic_load_n(&g->GCprivate, __ATOMIC_RELAXED));
  return cast(l_mem, bytes);
}

l_sinline l_mem gettotalbytes (const global_State *g) {
  lu_mem bytes = cast(lu_mem, getlivebytes(g));
  bytes += cast(lu_mem, __atomic_load_n(&g->GCretired, __ATOMIC_RELAXED));
  return cast(l_mem, bytes);
}

l_sinline int luaM_hasdebt (const lua_State *L) {
  return __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED) != 0 ||
         L->allocation_debt.pending != 0 || L->reclaim_credit != 0;
}

l_sinline l_mem luaM_shareddebt (const lua_State *L) {
  LuaAllocationDebt withdrawn;
  withdrawn.pending = __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED);
  return cast(l_mem, L->allocation_debt.batch.shared) + withdrawn.batch.shared;
}

l_sinline l_mem luaE_stepdebt (const global_State *g, l_mem used) {
  l_mem step = __atomic_load_n(&g->GCstep, __ATOMIC_RELAXED);
  return step < used - MAX_LMEM ? -MAX_LMEM : step - used;
}

l_sinline l_mem luaE_getdebt (const global_State *g) {
  return luaE_stepdebt(g, getgcbytes(g));
}

l_sinline l_mem luaP_debt (const global_State *g) {
  l_mem limit = __atomic_load_n(&g->pacer.hard, __ATOMIC_RELAXED);
  return limit - getgcbytes(g);
}


LUAI_FUNC void luaE_setdebt (global_State *g, l_mem debt);
LUAI_FUNC void luaE_freethread (lua_State *L, lua_State *L1);
LUAI_FUNC void luaE_reborrowhostcache (lua_State *L);
LUAI_FUNC void luaE_publishhost (lua_State *L);
LUAI_FUNC void luaE_returnhostcache (lua_State *L);
LUAI_FUNC void luaE_returnhostpages (lua_State *L);
LUAI_FUNC void luaE_retirethread (lua_State *L, lua_State *thread);
LUAI_FUNC lu_mem luaE_freedetached (lua_State *L, lua_State *thread);
LUAI_FUNC void luaE_trimstringcaches (lua_State *L);
LUAI_FUNC lu_mem luaE_threadsize (lua_State *L);
LUAI_FUNC void luaE_prepareframes (lua_State *L);
LUAI_FUNC CallInfo *luaE_extendCI (lua_State *L, int err);
LUAI_FUNC int luaE_cantrimCI (lua_State *L);
LUAI_FUNC void luaE_shrinkCI (lua_State *L, lua_State *owner);
/* Two spare frames allow a finalizer and its nested call. */
l_sinline CallInfo *luaE_cireserve (CallInfo *active) {
  CallInfo *spare = active->next;
  return spare != NULL ? spare->next : NULL;
}
LUAI_FUNC void luaE_checkcstack (lua_State *L);
LUAI_FUNC LuaThreadContext *luaE_threadcontext (void);
LUAI_FUNC uintptr_t luaE_initnativestack (void);
LUAI_FUNC NativeStackContext *luaE_getnativestackcontext (void);
LUAI_FUNC NativeStackContext *luaE_setnativestackcontext (NativeStackContext *context);

l_sinline NativeStackContext *luaE_resolvestack (LuaThreadContext *thread) {
  return thread->override != NULL ? thread->override : &thread->native;
}

l_sinline NativeStackContext *luaX_boundcontext (lua_State *L) {
  return luaX_gateowner(__atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED));
}

/* Only the stack owner can follow admission. A paired resume can retain
** the parent's managed gate while the child executes its Lua hooks. */
l_sinline int luaW_hasmanagedadmission (lua_State *L) {
  lua_State *owner = L->admission->thread;
  LuaStackWord word = __atomic_load_n(&owner->stack_gate.word, __ATOMIC_RELAXED);
  return (word & LUA_GATE_MANAGED) && luaX_gateowner(word) == luaX_boundcontext(L);
}

/* Only a gate owner may use its bound context. Stack-only operations and
** bootstrap construction resolve their ambient context when needed. */
l_sinline NativeStackContext *luaX_context (lua_State *L) {
  NativeStackContext *context = luaX_boundcontext(L);
  return context != NULL ? context : luaE_getnativestackcontext();
}

l_sinline LuaExecution *luaX_execution (lua_State *L) {
  return luaX_context(L)->execution;
}

/* Only an unmanaged context refers to carrier-local policy and GC
** state. Its host is explicit for an override. The default context
** is the first member of its host record. */
l_sinline LuaThreadContext *luaX_contexthost (NativeStackContext *context) {
  lua_assert(context->execution == NULL);
  return context->host != NULL ? context->host : cast(LuaThreadContext *, context);
}

l_sinline LuaPolicy *luaX_contextpolicy (NativeStackContext *context) {
  LuaExecution *execution = context->execution;
  return execution != NULL ? execution->policy : luaX_contexthost(context)->policy;
}

/* A protected boundary follows its logical execution across worker
** handoffs. Resolve the collector chain from that same context. */
l_sinline struct LuaGCFrame **luaX_gcslot (NativeStackContext *context) {
  LuaExecution *execution = context->execution;
  return execution != NULL ? &execution->gc_frame
                           : &luaX_contexthost(context)->gc_frame;
}

/* A bounded allocation can extend an existing publication or make one
** nonblocking attempt to join the producer list. */
l_sinline int luaW_ensurepublisher (lua_State *L) {
  return __atomic_load_n(&L->publish_previous, __ATOMIC_RELAXED) != NULL ||
         luaW_trytrackpublisher(L);
}

l_sinline void *luaX_token (lua_State *L) {
  return luaX_context(L);
}

l_sinline int luaX_isowner (lua_State *L, const LuaOwner *owner) {
  return __atomic_load_n(&owner->token, __ATOMIC_ACQUIRE) == luaX_token(L);
}

/* The caller holds world.mutex and has retired the publisher link. */
l_sinline void luaW_unlinkparticipant (lua_State *L) {
  LuaParticipation *participant = &L->participation;
  lua_assert(__atomic_load_n(&L->owned_operations, __ATOMIC_RELAXED) == 0 &&
             __atomic_load_n(&L->operation_roots, __ATOMIC_RELAXED) == 0 &&
             __atomic_load_n(&L->operation, __ATOMIC_RELAXED) == NULL);
  lua_assert(__atomic_load_n(&L->publish_previous, __ATOMIC_RELAXED) == NULL);
  lua_assert(luaW_active(participant) == 0 && participant->storage_scan == 0);
#if defined(__linux__)
  lua_assert(__atomic_load_n(&participant->file_probe, __ATOMIC_RELAXED) == NULL);
#endif
  if (participant->previous != NULL) {
    *participant->previous = participant->next;
    if (participant->next != NULL)
      participant->next->previous = participant->previous;
    participant->previous = NULL;
  }
}

/* The sweeper holds world.mutex on a dead, idle stack. Pending
** enrollment, cursor handoff and any unsettled allocation state still
** require the full removal path. */
l_sinline void luaW_unenrollidle (global_State *g, lua_State *thread) {
  LuaParticipation *part = &thread->participation;
  if (g->trim_cursor == part ||
      g->world.rendezvous_cursor == part || thread->host_cache ||
      __atomic_load_n(&thread->withdrawn_debt, __ATOMIC_ACQUIRE) != 0 ||
      part->previous == NULL) {
    luaW_unenroll(thread);
    return;
  }
  luaW_unlinkparticipant(thread);
}

l_sinline int luaW_ownsheap (lua_State *L) {
  void *owner = __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE);
  return owner != NULL && owner == luaX_token(L);
}

LUAI_FUNC void luaE_nativestackerror (lua_State *L, NativeStackContext *context,
                                     uintptr_t position);
LUAI_FUNC void luaE_incCstack (lua_State *L);
LUAI_FUNC void luaE_warning (lua_State *L, const char *msg, int tocont);
LUAI_FUNC void luaE_warnstack (lua_State *L, int count);
LUAI_FUNC void luaE_unwindwarnings (NativeStackContext *context,
                                    struct LuaWarningScope *boundary);
LUAI_FUNC void luaE_warnerror (lua_State *L, const char *where);
LUAI_FUNC TStatus luaE_resetthread (lua_State *L, TStatus status);
/* A known backing budget sizes allocation pages at VM construction. */
LUAI_FUNC lua_State *luaE_newstate (lua_Alloc f, void *ud, unsigned seed,
                                    size_t budget);
/* State ownership and a protected allocation boundary are required.
** Copy 'entries' values starting at argument one into the fresh frame. */
LUAI_FUNC lua_State *luaE_spawnthread (lua_State *, int, int, LuaNativeRoot *);
LUAI_FUNC void luaE_resetspawn (lua_State *, lua_State *, int);
LUAI_FUNC lua_State *luaE_newthread (lua_State *L, int collector, int entries);


#endif

