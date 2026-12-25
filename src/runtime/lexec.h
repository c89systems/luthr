/* Private task execution transitions. See Copyright Notice in lua.h */
#ifndef lexec_h
#define lexec_h

#include "lua.h"
#include "llimits.h"
#include "lpolicy.h"
#include <pthread.h>
#include <stdint.h>
#include <time.h>

struct lua_longjmp;
struct LuaWaiter;
struct TValue;
struct LuaTaskRoot;
struct NativeStackContext;
typedef struct LuaCallScope LuaCallScope;

/* Condition variables with elapsed-time deadlines. On Linux the timed wait
** must use the caller's time ABI, including armhf's time64 callers. */
LUAI_FUNC int luaQ_initmonotoniccond (pthread_cond_t *condition);
#if defined(__APPLE__)
LUAI_FUNC int luaQ_timedwait (pthread_cond_t *condition, pthread_mutex_t *mutex,
                            const struct timespec *deadline);
#else
#define luaQ_timedwait pthread_cond_timedwait
#endif

/* An attached runtime C activation owns its state across API calls. The
** record lives on the logical execution's retained C stack. */
typedef struct LuaApiRegion {
  struct LuaApiRegion *previous;
  lua_State *state;
} LuaApiRegion;

typedef struct LuaWorldScope {
  unsigned collection;
  unsigned heap;
  LuaApiRegion *api_region;  /* detached activation, restored only on attach */
} LuaWorldScope;
#define LUA_ALLOC_TABLE_POOL 12  /* bare tables with page-local first cells */
#define LUA_ALLOC_BINS (LUA_ALLOC_TABLE_POOL + 1)
#define LUA_ALLOC_HOST_THREAD_POOL (2 * LUA_ALLOC_BINS)
#define LUA_ALLOC_POOLS (LUA_ALLOC_HOST_THREAD_POOL + 1)
/* Ordinary objects, call frames, coroutine records, stacks and array blocks. */
#define LUA_ALLOC_THREAD_POOL LUA_ALLOC_POOLS
#define LUA_ALLOC_STACK_POOL (LUA_ALLOC_THREAD_POOL + 1)
#define LUA_ALLOC_STACK_CLASSES 6
#define LUA_ALLOC_ARRAY_POOL (LUA_ALLOC_STACK_POOL + LUA_ALLOC_STACK_CLASSES)
#define LUA_ALLOC_SLOT_POOLS (2 + LUA_ALLOC_STACK_CLASSES)
#define LUA_ALLOC_TOTAL_POOLS (LUA_ALLOC_POOLS + LUA_ALLOC_SLOT_POOLS)
#define LUA_ALLOC_USERDATA_POOL LUA_ALLOC_TOTAL_POOLS
#define LUA_ALLOC_USERDATA_BINS 8

typedef struct LuaUserdataCache {
  struct LuaAllocPage *pages[LUA_ALLOC_USERDATA_BINS];
  unsigned char growth[LUA_ALLOC_USERDATA_BINS];
} LuaUserdataCache;

/* Bound spare private backing by the number of execution slots. */
#define LUA_SLOT_SPARES 4
typedef struct LuaSlotAllocPages {
  struct LuaAllocPage *spare;
  unsigned spare_count;
  uint64_t nursery_epoch;
  l_mem nursery_spend;  /* private turnover charge in this epoch */
  struct LuaAllocPage *pages[LUA_ALLOC_SLOT_POOLS];
  unsigned char growth[LUA_ALLOC_SLOT_POOLS];
  LuaUserdataCache userdata;
  union LuaAllocBlock *backing;
  size_t backing_bytes;
} LuaSlotAllocPages;
typedef struct LuaAllocationCache {
  struct LuaAllocationCache *next;  /* VM registry, collection/quiescence */
  struct global_State *global;
  lua_State *thread;  /* unmanaged cache: borrow its coroutine gate */
  void **permission;  /* managed cache: borrow its slot's ownership word */
  void (*returned)(void *);  /* notify an idle slot after a collector borrows it */
  void *context;
  struct LuaAllocPage *pages[LUA_ALLOC_POOLS];
  uint64_t used_pools;  /* pools attached since the last cache release */
  unsigned char growth[LUA_ALLOC_POOLS];  /* backing-size history survives handoffs */
  uint64_t growth_epoch;  /* a collection invalidates stale capacity demand */
  LuaSlotAllocPages *slot_pages;  /* allocated with a scheduler slot */
  LuaUserdataCache *userdata;  /* optional cache for unmanaged coroutines */
} LuaAllocationCache;

typedef struct LuaExecution {
  void *context;
  struct LuaScheduler *scheduler;  /* production routing, NULL for host drivers */
  LuaPolicy *policy;
  void (*managed_enter)(struct LuaExecution *, lua_State *);
  /* Release only: this may run under a resource bookkeeping mutex. */
  void (*managed_leave)(struct LuaExecution *);
  void (*native_enter)(struct LuaExecution *, lua_State *);
  void (*native_leave)(struct LuaExecution *, lua_State *);
  void (*native_restore)(struct LuaExecution *, lua_State *, unsigned);
  void (*poll)(struct LuaExecution *, lua_State *);
  /* Owner-local request only: no allocation, Lua entry or stack switch. */
  void (*request_handoff)(struct LuaExecution *, lua_State *);
  /* wait releases the supplied mutex and returns unlocked after notification
  ** removes its registration. wake only arranges resumption; it cannot enter
  ** Lua or switch the calling stack. */
  void (*wait)(struct LuaExecution *, pthread_mutex_t *, struct LuaWaiter *);
  void (*wake)(struct LuaExecution *, struct LuaWaiter *);
  /* Reserve/release routing to the current carrier at the outermost pin.
  ** pin returns nonzero on success. Both hooks are nonblocking: no Lua entry,
  ** allocation, migration, or nonlocal exit. Carriers remain reusable while
  ** the pinned execution parks. Missing hooks reject managed pin regions. */
  int (*pin_carrier)(struct LuaExecution *);
  void (*unpin_carrier)(struct LuaExecution *);
  struct lua_longjmp *protected;
  struct LuaTaskRoot *task;  /* atomic binding, cleared at result collection */
  unsigned managed_depth;
  unsigned native_depth;
  unsigned pin_depth;
  pthread_t pinned_carrier;
  LuaAllocationCache *allocation_cache;  /* borrowed managed slot, not a task root */
  LuaCallScope *trusted;  /* runtime-owned C frames, including nested callbacks */
  struct LuaGCFrame *gc_frame;  /* execution-local collector reentrancy */
  struct global_State *empty_policy;  /* clear inherited controls in this VM */
} LuaExecution;

enum { LUA_PIN_INVALID = -1, LUA_PIN_UNAVAILABLE = -2, LUA_PIN_OVERFLOW = -3 };
typedef struct LuaCarrierPin {
  LuaExecution *execution;
  pthread_t carrier;
  int active;
} LuaCarrierPin;

typedef struct LuaOwner {
  void *token;
} LuaOwner;

typedef struct LuaChannelTransfer {
  struct TValue *slot;  /* parked value or the rendezvous channel slot */
  int committed;  /* published by scheduler wake, including for nil messages */
} LuaChannelTransfer;

typedef struct LuaWaiter {
  struct LuaWaiter *next;
  struct LuaWaiter **link;  /* predicate mutex; NULL after notification */
  struct LuaWaitQueue *queue;  /* set for FIFO waits */
  LuaExecution *execution;
  LuaChannelTransfer *transfer;
} LuaWaiter;

typedef struct LuaWaitQueue {
  LuaWaiter *head;
  LuaWaiter **tail;
} LuaWaitQueue;

typedef struct LuaStopWait {
  LuaWaiter waiter;
  struct LuaStopWait *shutdown_next;  /* private to the shutdown borrower */
  pthread_mutex_t *mutex;
  pthread_cond_t *changed;
  unsigned observers;  /* atomic borrows, last release wakes world.changed */
  int close_only;  /* a cleanup wait can continue until VM destruction */
} LuaStopWait;

LUAI_FUNC LuaExecution *luaQ_current (void);
/* Private binding-author regions. Initially zeroed storage and its execution
** outlive every use; the caller serializes access to each record. A region
** belongs to both its logical execution and physical carrier. Multiple regions
** may retire in any order. A binding must close its native resources on that
** owner before unpinning, including protected error/stop cleanup, and retire
** all regions before task completion is published or a foreign callback detaches.
** Cleanup must already be installed before creating the native resource.
** Pinning does not root a Lua value or
** adapt arbitrary finalizers/callbacks. An unmanaged owner is thread-local.
** Rejection preserves the record and routing. No allocation or native join. */
LUAI_FUNC int luaQ_pincarrier (LuaCarrierPin *pin);
LUAI_FUNC int luaQ_pinowner (const LuaCarrierPin *pin);
LUAI_FUNC int luaQ_unpincarrier (LuaCarrierPin *pin);
/* Trusted runtime code only: body and continuations cannot retain foreign TLS
** or perform opaque blocking work. Zero-capture implementations have canonical
** GC-rooted identities for the VM lifetime; captured closures remain distinct.
** Ordinary native functions remain foreign by default. */
LUAI_FUNC void luaQ_pushmanaged (lua_State *L, lua_CFunction function, int n);
LUAI_FUNC void luaQ_entermanaged (lua_State *L, LuaExecution *execution);
LUAI_FUNC int luaQ_tryentermanaged (LuaExecution *execution);
LUAI_FUNC void luaQ_leavemanaged (LuaExecution *execution);
/* Native admission can precede stack ownership. The caller supplies either
** its bound execution or the ambient driver; L may be NULL at that boundary. */
LUAI_FUNC void luaQ_beginnative (lua_State *L, LuaExecution *execution);
LUAI_FUNC int luaQ_cancelcleanupwait (lua_State *L, int record);
LUAI_FUNC void luaQ_endnative (lua_State *L, LuaExecution *execution);
LUAI_FUNC void luaQ_restorenative (LuaExecution *execution, lua_State *L,
                                  unsigned depth);
LUAI_FUNC void luaQ_poll (lua_State *L);
LUAI_FUNC void luaQ_requesthandoff (lua_State *L);
/* Bounded CPU work in trusted C helpers. Call outside object ownership, using
** an attached C activation or this helper's API entry for state ownership.
** All borrowed Lua values must remain rooted across this migration point.
** Initialize the caller-local counter to zero. Does not charge bytecode fuel. */
enum { LUA_NATIVE_WORK_SLICE = 1024 };
LUAI_FUNC void luaQ_workpoll (lua_State *L, unsigned *work, size_t amount);
/* Charge a completed bounded chunk; the operation itself must be bounded. */
l_sinline void luaQ_workn (lua_State *L, unsigned *work, size_t amount) {
  if (l_unlikely(amount >= LUA_NATIVE_WORK_SLICE - *work))
    luaQ_workpoll(L, work, amount);
  else *work += cast_uint(amount);
}

l_sinline void luaQ_work (lua_State *L, unsigned *work) {
  luaQ_workn(L, work, 1);
}
LUAI_FUNC void luaQ_setmanagedhook (lua_State *L, lua_Hook hook);
LUAI_FUNC int luaQ_ismanagedhook (lua_State *L, lua_Hook hook);
LUAI_FUNC void luaQ_setowner (LuaOwner *owner);
LUAI_FUNC int luaQ_isowner (const LuaOwner *owner);
/* The active stack context is stable across carrier movement and outlives
** every scope held by that execution. */
LUAI_FUNC void *luaQ_ownertoken (void);
/* Ordinary waits register under the predicate mutex. Ordinary OS-thread
** waits retire registration on return, including spurious/direct POSIX signals;
** scheduler waits retire on notification. Callers recheck their predicate.
** A wake with no registrations is a no-op. */
LUAI_FUNC void luaQ_wait (lua_State *L, pthread_mutex_t *mutex,
                          pthread_cond_t *changed, LuaWaiter **waiters);
LUAI_FUNC int luaQ_waitcli (lua_State *L, pthread_mutex_t *mutex,
                            pthread_cond_t *changed, LuaWaiter **waiters);
enum { LUA_CHANNEL_READY, LUA_CHANNEL_STOPPED, LUA_CHANNEL_CANCELLED,
       LUA_CHANNEL_DELIVERED };
LUAI_FUNC int luaQ_waitchannel (lua_State *L, pthread_mutex_t *mutex,
                                pthread_cond_t *changed, LuaWaiter **waiters);
/* A delivered scalar has already retired the resource lease. Only that
** outcome returns without the predicate mutex. */
LUAI_FUNC int luaQ_waittransfer (lua_State *L, pthread_mutex_t *mutex,
                                 LuaWaitQueue *queue, struct TValue *slot);
/* A sole channel waiter may register under exclusive object access.
** A successful claim excludes stop observers. Otherwise retire under
** the predicate mutex before releasing the record. */
LUAI_FUNC int luaQ_offertransfer (struct LuaTaskRoot *, LuaStopWait *);
LUAI_FUNC LuaWaiter *luaQ_claimoffer (lua_State *, struct LuaTaskRoot *);
LUAI_FUNC void luaQ_closeoffer (struct LuaTaskRoot *task);
LUAI_FUNC int luaQ_retireoffer (lua_State *, LuaStopWait *);
LUAI_FUNC l_noret luaQ_cliinterrupt (lua_State *L);
/* Returns only if there is no CLI group owner to close the VM. */
LUAI_FUNC void luaQ_requestcliexit (lua_State *L, int status);
LUAI_FUNC int luaQ_sleep (lua_State *L, int milliseconds);
/* Only for a rendezvous that can release every waiter without scheduling a
** continuation. The carrier sleeps with its existing execution slot. */
LUAI_FUNC void luaQ_waitcarrier (lua_State *L, pthread_mutex_t *mutex,
                                 pthread_cond_t *changed, LuaWaiter **waiters);
/* Owned waits only. Returns with mutex held, after retiring registration and
** all request-side borrows. A true result requires the caller to retire its
** resource lease before delivery (or return STOPPED to a quiescent driver). */
LUAI_FUNC int luaQ_waitstop (lua_State *L, pthread_mutex_t *mutex,
                            pthread_cond_t *changed, LuaWaiter **waiters);
/* The resource transfers ownership to head before waking it. */
LUAI_FUNC int luaQ_waitstopfifo (lua_State *L, pthread_mutex_t *mutex,
                                LuaWaitQueue *queue);
/* Selection under the resource mutex transfers the only right to wake.
** The scheduler keeps the selected waiter alive until wake is called. */
LUAI_FUNC void luaQ_takewaiter (LuaWaiter *waiter);
LUAI_FUNC int luaQ_claimtransfer (lua_State *L, LuaWaiter *waiter);
LUAI_FUNC void luaQ_wakewaiter (LuaWaiter *waiter);
/* Called with a request-side borrow; no world mutex remains held. */
LUAI_FUNC void luaQ_interrupt (LuaStopWait *wait);
LUAI_FUNC void luaQ_wake (pthread_cond_t *changed, LuaWaiter **waiters);
LUAI_FUNC void luaQ_wakeclosed (pthread_cond_t *changed, LuaWaiter **waiters);

#endif
