/* Private allocation-page layout and initialization. */
#ifndef lmempage_h
#define lmempage_h

#include "lua.h"
#include "llimits.h"
#include "lexec.h"
#include "lobject.h"
#include <stdint.h>

struct global_State;
struct LuaAllocationCache;
struct LuaExecution;
struct GCObject;

typedef struct LuaAllocPage LuaAllocPage;
#define LUA_PAGE_TRACE_WORDS 16
typedef union LuaAllocBlock LuaAllocBlock;
union LuaAllocBlock {
  struct {
    uintptr_t page;  /* aligned page identity and allocation flags */
    union {
      LuaAllocBlock *next;  /* free blocks only */
      struct GCObject *object;  /* live allocation membership */
    } link;
  } block;
  union { LUAI_MAXALIGN; } alignment;
};

struct LuaAllocPage {
  LuaAllocPage *next;
  LuaAllocPage **previous;  /* pool-mutex allocation directory */
  LuaAllocPage *available_next;
  LuaAllocPage **available_previous;  /* pool mutex; NULL unless offered */
  LuaAllocPage *dirty_next;  /* uniquely published notification/retirement link */
  struct LuaAllocationCache *owner;  /* pool mutex protects cache association */
  LuaAllocBlock *local;  /* sole allocation owner, or a borrowed cache lease */
  uint64_t remote;  /* atomic head and tail offsets, count and notice bit */
  LuaAllocBlock *notified;  /* first return stays allocated until its notice is claimed */
  size_t bytes;
  uint64_t sweep_epoch;  /* zero until first collectable object */
  unsigned used;  /* owner allocations, less returns collected in batches */
  unsigned blockbytes;  /* payload capacity, excluding the block header */
  unsigned pool;
  unsigned state;  /* protected by the allocation pool mutex */
  LuaAllocPage *trace_next;  /* owned by the page notice until it is retired */
  uint64_t trace_slots[LUA_PAGE_TRACE_WORDS];  /* atomic pending mark slots */
  unsigned trace_pending;  /* atomic word summary and notice ownership */
  unsigned trace_scale;  /* reciprocal of the slot stride in 16-bit units */
  size_t task_bytes;  /* payload of allocated slots while task-owned */
  uintptr_t task_owner;  /* Lua state and its private nursery bit */
  lu_byte task_backing;
  lu_byte task_listed;  /* userdata tracked by the nursery's object list */
  lu_byte task_dirty;
  unsigned virgin;  /* next slot outside the recycled free list */
  unsigned thread_slots;  /* initialized header prefix in a coroutine slab */
  unsigned capacity;  /* number of allocation slots */
  unsigned slot_end;  /* slot metadata follows the allocation slots */
  unsigned task_stamps;  /* inherited stamp or biased offset to leaf marks */
  LuaAllocPage *sweep_next;
  LuaAllocPage **sweep_previous;  /* pool-mutex collector directory */
};

l_sinline int luaMP_haslocal (const LuaAllocPage *page) {
  return page->local != NULL || page->virgin < page->capacity;
}

#define LUA_PAGE_TASK_PRIVATE cast(uintptr_t, 1)

l_sinline uintptr_t luaMP_pageowner (const LuaAllocPage *page) {
  return __atomic_load_n(&page->task_owner, __ATOMIC_ACQUIRE);
}

l_sinline int luaMP_taskprivate (const LuaAllocPage *page) {
  return (luaMP_pageowner(page) & LUA_PAGE_TASK_PRIVATE) != 0;
}

l_sinline lua_State *luaMP_rowowner (const LuaAllocPage *page) {
  return cast(lua_State *, luaMP_pageowner(page) & ~LUA_PAGE_TASK_PRIVATE);
}

typedef struct LuaUserdataPools {
  pthread_mutex_t mutex[LUA_ALLOC_USERDATA_BINS];
  LuaAllocPage *pages[LUA_ALLOC_USERDATA_BINS];
  LuaAllocPage *available[LUA_ALLOC_USERDATA_BINS];
  LuaAllocPage *sweep[LUA_ALLOC_USERDATA_BINS];
  LuaAllocPage *cursor[LUA_ALLOC_USERDATA_BINS];
} LuaUserdataPools;

LUAI_FUNC unsigned luaMP_sweepcount (struct global_State *g);
LUAI_FUNC LuaAllocPage *luaMP_poolhead (struct global_State *g, unsigned pool);
LUAI_FUNC LuaAllocPage *luaMP_sweepstart (struct global_State *g, unsigned pool,
                                        int young);
LUAI_FUNC LuaAllocPage **luaMP_sweepcursor (struct global_State *g, unsigned pool);
LUAI_FUNC pthread_mutex_t *luaMP_sweepmutex (struct global_State *g, unsigned pool);
LUAI_FUNC void luaMP_untracksweep (struct global_State *g, LuaAllocPage *page);

l_sinline unsigned luaMP_sweeppool (unsigned index) {
  return index < LUA_ALLOC_BINS ? index
    : index < LUA_SWEEP_POOLS
    ? LUA_ALLOC_HOST_THREAD_POOL + index - LUA_ALLOC_BINS
    : LUA_ALLOC_USERDATA_POOL + index - LUA_SWEEP_POOLS;
}

l_sinline int luaMP_threadpool (unsigned pool) {
  return pool >= LUA_ALLOC_HOST_THREAD_POOL && pool <= LUA_ALLOC_THREAD_RECORD_POOL;
}

/* Task pages reserve this storage after their slots. Keep the same slot
** boundaries after publication, until the backing page is reused. */
typedef struct LuaTaskPageBits {
  uint64_t live[LUA_PAGE_TRACE_WORDS];
  uint64_t young[LUA_PAGE_TRACE_WORDS];
  uint64_t remembered[LUA_PAGE_TRACE_WORDS];  /* untouched rows from old owners */
} LuaTaskPageBits;

typedef struct LuaTableRun {
  LuaAllocPage *page;
  unsigned first;
  unsigned count;
} LuaTableRun;

/* A nonparking caller takes slots one at a time and charges only the
** initialized prefix. The limit covers both page space and GC budget. */
typedef struct LuaTableBatch {
  LuaAllocPage *page;
  size_t size;
  unsigned count, limit;
  LuaRecordShape retained;  /* layout rooted in this task nursery */
  LuaAllocBlock *cursor;  /* private virgin run, NULL for recycled slots */
} LuaTableBatch;

LUAI_FUNC void luaM_committasktables (lua_State *, const LuaTableBatch *, size_t);

#define LUA_PAGE_MARK_LANES UINT64_C(0x0101010101010101)
#define LUA_PAGE_MARK_BIRTH_BIT 6  /* sweep eligibility is in the block header */
#define LUA_PAGE_MARK_DETACHED_BIT 7
#define LUA_PAGE_MARK_DETACHED (1u << LUA_PAGE_MARK_DETACHED_BIT)
#define LUA_PAGE_MARK_BIAS (UCHAR_MAX + 1u)

l_sinline uint64_t *luaMP_leafmarks (LuaAllocPage *page) {
  return page->task_stamps < LUA_PAGE_MARK_BIAS ? NULL :
    cast(uint64_t *, cast_charp(page) + (page->task_stamps - LUA_PAGE_MARK_BIAS));
}

l_sinline uint64_t luaMP_marklanes (unsigned bits) {
  uint64_t lanes = bits;
  lanes = (lanes | (lanes << 28)) & UINT64_C(0x0000000f0000000f);
  lanes = (lanes | (lanes << 14)) & UINT64_C(0x0003000300030003);
  return (lanes | (lanes << 7)) & LUA_PAGE_MARK_LANES;
}

l_sinline unsigned luaMP_markbits (uint64_t lanes) {
  return cast_uint((lanes * UINT64_C(0x0102040810204080)) >> 56);
}

l_sinline uint64_t luaMP_markmask (unsigned start, unsigned count) {
  return (LUA_PAGE_MARK_LANES >> ((8 - count) * 8)) << (start * 8);
}

l_sinline unsigned luaMP_countmarks (uint64_t lanes) {
  return cast_uint((lanes * LUA_PAGE_MARK_LANES) >> 56);
}

l_sinline void luaMP_setrange (uint64_t *bits, uint64_t *also,
                                unsigned first, unsigned count) {
  unsigned word = first / 64;
  unsigned last = first + count - 1;
  uint64_t mask = UINT64_MAX << (first % 64);
  lua_assert(count != 0);
  for (;;) {
    if (word == last / 64) mask &= UINT64_MAX >> (63 - last % 64);
    bits[word] |= mask;
    if (also) also[word] |= mask;
    if (word == last / 64) break;
    word++;
    mask = UINT64_MAX;
  }
}

l_sinline size_t luaMP_slotend (const LuaAllocPage *page) {
  return page->slot_end;
}

l_sinline LuaTaskPageBits *luaMP_taskbits (LuaAllocPage *page) {
  lua_assert(luaMP_taskprivate(page));
  return cast(LuaTaskPageBits *, cast_charp(page) + page->bytes -
                                sizeof(LuaTaskPageBits));
}

#define LUA_PAGE_NOTIFIED (UINT64_C(1) << 63)
#define luaMP_hasremote(page) \
  ((__atomic_load_n(&(page)->remote, __ATOMIC_ACQUIRE) & ~LUA_PAGE_NOTIFIED) != 0)

typedef struct LuaCacheBorrow {
  void **permission;
  lua_State *thread;
  int reservation;
  void (*returned)(void *);
  void *context;
} LuaCacheBorrow;

LUAI_FUNC void luaMP_notify (struct global_State *g, LuaAllocPage *page);
LUAI_FUNC void luaMP_publish (struct global_State *g, LuaAllocPage *page);
LUAI_FUNC void luaMP_return (struct global_State *g, LuaAllocBlock *block);
LUAI_FUNC void luaMP_returnbatch (struct global_State *g, LuaAllocPage *page,
                                LuaAllocBlock *first, LuaAllocBlock *last,
                                 unsigned count);
LUAI_FUNC void luaM_freeobjectbatch (lua_State *L, LuaAllocPage *page,
                                  LuaAllocBlock *first, LuaAllocBlock *last,
                                    unsigned count, l_mem bytes, int private);
LUAI_FUNC void luaMP_resetnotice (LuaAllocPage *page);
LUAI_FUNC void *luaM_trytasktable (lua_State *L, size_t size, int refill);
LUAI_FUNC unsigned luaM_trytasktablerun (lua_State *, size_t, unsigned,
                                         LuaTableRun *);
LUAI_FUNC unsigned luaM_trycachedtablerun (lua_State *, size_t, unsigned,
                                           LuaTableRun *);
LUAI_FUNC void *luaM_trytaskstring (lua_State *L, size_t size, int refill);
LUAI_FUNC void *luaM_trytaskuserdata (lua_State *L, size_t size, int refill);
LUAI_FUNC void luaM_adopttaskpage (lua_State *L, LuaAllocPage *page,
                                 uint64_t epoch, lu_byte mark);
LUAI_FUNC void luaM_borrowprivate (lua_State *L);
LUAI_FUNC void luaM_returnprivate (lua_State *L);
LUAI_FUNC void luaM_discardtaskpage (lua_State *L, LuaAllocPage *page);
LUAI_FUNC size_t luaM_resetemptypage (lua_State *L, LuaAllocPage *page);
LUAI_FUNC void luaM_trimtaskpages (lua_State *L);
/* The caller holds the page's pool mutex throughout the short lease. */
LUAI_FUNC int luaMC_borrow (lua_State *L, struct LuaAllocationCache *cache,
                           LuaCacheBorrow *borrow, int exclusive);
/* Release the pool mutex before notifying a returned lease. */
LUAI_FUNC void luaMC_return (LuaCacheBorrow *borrow);
LUAI_FUNC void luaMC_notify (LuaCacheBorrow *borrow);

#define LUA_ALLOC_PAGE_HEADER \
  (((sizeof(LuaAllocPage) + sizeof(LuaAllocBlock) - 1) / sizeof(LuaAllocBlock)) \
    * sizeof(LuaAllocBlock))
#define LUA_ALLOC_MAX 512
#define LUA_ALLOC_USERDATA_MAX 2048
#define LUA_ALLOC_PAGE_MAX 65536
#define LUA_TABLE_PAGE_INLINE 16

l_sinline unsigned luaMP_slotindex (const LuaAllocPage *page,
                                    const LuaAllocBlock *block) {
  unsigned offset = cast_uint(cast(const char *, block) -
    cast(const char *, page)) - LUA_ALLOC_PAGE_HEADER;
  unsigned slot = (offset * page->trace_scale) >> 16;
  lua_assert(offset < LUA_ALLOC_PAGE_MAX &&
    slot * (page->blockbytes + sizeof(*block)) == offset);
  return slot;
}

l_sinline LuaAllocBlock *luaMP_slotblock (LuaAllocPage *page, unsigned slot) {
  size_t stride = sizeof(LuaAllocBlock) + page->blockbytes;
  return cast(LuaAllocBlock *, cast_charp(page) + LUA_ALLOC_PAGE_HEADER +
                              slot * stride);
}

l_sinline uint64_t *luaMP_finalizerstamp (LuaAllocPage *page,
                                        const LuaAllocBlock *block) {
  return cast(uint64_t *, cast_charp(page) + luaMP_slotend(page)) +
         luaMP_slotindex(page, block);
}

/* The first array cells follow the finalizer tickets. Empty rows can share
** cache lines with the next header without touching this part of the page. */
l_sinline Value *luaMP_tablearrayat (const LuaAllocPage *page, unsigned slot) {
  size_t base = luaMP_slotend(page) + page->capacity * sizeof(uint64_t);
  lua_assert(page->pool == LUA_ALLOC_TABLE_POOL && slot < page->capacity);
  return cast(Value *, cast_charp(page) + base + slot * LUA_TABLE_PAGE_INLINE);
}

l_sinline Value *luaMP_tablearray (const LuaAllocPage *page,
                                    const LuaAllocBlock *block) {
  return luaMP_tablearrayat(page, luaMP_slotindex(page, block));
}

l_sinline size_t luaMP_binbytes (unsigned bin) {
  static const unsigned short sizes[LUA_ALLOC_BINS] =
    {16, 32, 64, 96, 112, 128, 160, 192, 256, 288, 320, LUA_ALLOC_MAX, sizeof(Table)};
  lua_assert(bin < LUA_ALLOC_BINS);
  return sizes[bin];
}

/* Class lookup in 16-byte units. 96 and 112 fit compact records.
** The 288 and 320 byte classes cover small hash and mixed table layouts. */
l_sinline unsigned luaMP_sizeclass (size_t bytes) {
  static const unsigned char bins[LUA_ALLOC_MAX / 16 + 1] = {
    0, 0, 1, 2, 2, 3, 3, 4, 5, 6, 6, 7, 7, 8, 8, 8, 8,
    9, 9, 10, 10, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11
  };
  lua_assert(bytes <= LUA_ALLOC_MAX);
  return bins[(bytes + 15) / 16];
}
enum { LUA_PAGE_OPEN, LUA_PAGE_RETURNING, LUA_PAGE_SWEEPING, LUA_PAGE_SWEPT };
enum { LUA_BLOCK_RETIRED = 1, LUA_BLOCK_COLLECTABLE = 2, LUA_BLOCK_NEW = 4,
       LUA_BLOCK_PARITY = 8, LUA_BLOCK_BIRTH = LUA_BLOCK_NEW | LUA_BLOCK_PARITY,
       LUA_BLOCK_FLAGS = LUA_BLOCK_RETIRED | LUA_BLOCK_COLLECTABLE | LUA_BLOCK_BIRTH };

l_sinline void luaMP_inittaskblock (LuaAllocPage *page, LuaAllocBlock *block) {
  __atomic_store_n(&block->block.page, cast(uintptr_t, page) | LUA_BLOCK_COLLECTABLE,
                    __ATOMIC_RELAXED);
}

/* Caller owns the private page and accounts for every slot before
** releasing it, entering a barrier that can seal it, or polling. */
l_sinline void *luaMP_taketaskslot (LuaAllocPage *page, int bitmap) {
  LuaAllocBlock *block = page->local;
  unsigned slot;
  lua_assert(luaMP_haslocal(page));
  if (block != NULL) {
    page->local = block->block.link.next;
    slot = luaMP_slotindex(page, block);
  }
  else {
    slot = page->virgin++;
    block = luaMP_slotblock(page, slot);
  }
  luaMP_inittaskblock(page, block);
  if (bitmap) {
    uint64_t bit = UINT64_C(1) << (slot % 64);
    lua_assert(!(page->trace_slots[slot / 64] & bit));
    page->trace_slots[slot / 64] |= bit;
    luaMP_taskbits(page)->young[slot / 64] |= bit;
  }
  return block + 1;
}

/* Preserve the address and size received from the embedder's allocator when
** the tagged page pointer needs stronger alignment. */
#define luaMP_backingextra(a) (_Alignof(LuaAllocBlock) >= (a) ? 0 : \
                               sizeof(void *) + (a) - 1)
#define LUA_ALLOC_PAGE_ALIGNMENT (LUA_BLOCK_FLAGS + 1)
#define LUA_ALLOC_PAGE_BACKING_EXTRA luaMP_backingextra(LUA_ALLOC_PAGE_ALIGNMENT)

l_sinline void *luaMP_backing (LuaAllocPage *page) {
  return LUA_ALLOC_PAGE_BACKING_EXTRA != 0 ? cast(void **, page)[-1] : page;
}

#define luaMP_header(b) __atomic_load_n(&(b)->block.page, __ATOMIC_ACQUIRE)
#define luaMP_retired(b) ((luaMP_header(b) & LUA_BLOCK_RETIRED) != 0)
#define luaMP_pageof(header) cast(LuaAllocPage *, (header) & ~cast(uintptr_t, LUA_BLOCK_FLAGS))
#define luaMP_page(b) \
  luaMP_pageof(luaMP_header(b))

l_sinline uintptr_t luaMP_birth (uint64_t epoch) {
  return LUA_BLOCK_NEW | ((epoch & 1) ? LUA_BLOCK_PARITY : 0);
}

l_sinline void luaMP_young (LuaAllocPage *page, uint64_t epoch) {
  if (__atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) != epoch)
    __atomic_store_n(&page->sweep_epoch, epoch, __ATOMIC_RELAXED);
}

/* The first collectable allocation enrols the page before the next sweep. */
LUAI_FUNC void luaM_enrollsweep (lua_State *L, LuaAllocPage *page,
                                 uint64_t epoch);
l_sinline void luaMP_publishslot (lua_State *L, LuaAllocPage *page,
                                   uint64_t epoch) {
  uint64_t previous = __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED);
  if (l_unlikely(previous == 0))
    luaM_enrollsweep(L, page, epoch);
  else if (previous != epoch)
    __atomic_store_n(&page->sweep_epoch, epoch, __ATOMIC_RELAXED);
}

/* No allocation or safepoint. Keep the page private and remain admitted until
** initialization and publication finish; collection then sees complete pages. */
LUAI_FUNC void luaMP_initpage (lua_State *L, LuaAllocPage *page);
/* Sole allocation owner or borrowed cache lease. Consume a whole return list. */
LUAI_FUNC void luaMP_collectpage (LuaAllocPage *page);
LUAI_FUNC int luaMP_trycollectpage (LuaAllocPage *page);

#endif
