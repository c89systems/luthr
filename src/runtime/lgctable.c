/* Read-only strong-table marking. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"
#include <string.h>
#include <limits.h>
#include "lgc.h"
#include "ltableaccess.h"

/* One chunk uses at most 512 bytes of pointer snapshots on a carrier stack.
** A chunk never allocates, takes ownership or crosses a safepoint.
** Admission retains old buffers; sequence validation protects split values.
** Structural moves shade their old edges before moving them across chunks. */
#define TRACE_SLOTS 32

static int snapshot (Table *table, Table *view, Table **metatable,
                     uint64_t *sequence) {
  *sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (*sequence & 1) return 0;
  view->arraydata = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
  view->asize = 0;
  if (view->arraydata != 0 && !(view->arraydata & LUA_RECORD_TAGS))
    view->asize = arraycapacity(luaH_array(view));
  view->node = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  *metatable = __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE);
  return luaH_samelayout(table, *sequence);
}

static int strongmode (lua_State *L, Table *table, Table *metatable,
                       uint64_t sequence) {
  global_State *g = G(L);
  uint64_t state = luaC_tablestate(table);
  if (luaC_weakvalid(g, state))
    return luaC_weakmode(state) == 0 ? 1 : -1;
  if (metatable != NULL) {
    TValue mode;
    if (!luaH_readshortstr(g, NULL, metatable, g->tmname[TM_MODE], &mode)) {
      return luaA_lockowner(&metatable->access) == luaX_token(L) ? -1 : 0;
    }
    if (ttisstring(&mode)) {
      const char *text = getstr(tsvalue(&mode));
      if (strchr(text, 'k') != NULL || strchr(text, 'v') != NULL) return -1;
    }
  }
  if (!luaH_samelayout(table, sequence)) return 0;
  /* Only the claimed marker freezes this epoch. Publishing a strong mode
  ** cannot expose a weak cutoff; weak mode changes retain mutation ownership. */
  luaC_settablestate(table, luaC_weakstamp(g));
  return 1;
}

l_sinline int scanpart (lua_State *L, LuaTraceWork *work, Table *table,
                     const Table *view, unsigned first, unsigned end,
                     int hash, const LuaHashPart *part, int *young) {
  while (first < end) {
    GCObject *edges[TRACE_SLOTS * 2];
    unsigned slots = end - first, count;
    uint64_t sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    unsigned retries = 0;
    if (sequence & 1) return 0;
    if (slots > TRACE_SLOTS) slots = TRACE_SLOTS;
    for (;;) {
      uint64_t revision = part != NULL ?
        __atomic_load_n(&part->version, __ATOMIC_ACQUIRE) : 0;
      if (!(revision & 1)) {
        count = luaH_tracechunk(part == NULL && (sequence & LUA_TABLE_SPLIT_VALUES) ?
                                G(L) : NULL, view, first, slots, hash,
                                part == NULL ? sequence : 0, edges);
        /* Never inspect a target until its tag and payload are validated. */
        if (count == UINT_MAX) return 0;
        if (part == NULL ||
            __atomic_load_n(&part->version, __ATOMIC_ACQUIRE) == revision) {
          if (!luaH_samelayout(table, sequence)) return 0;
          break;
        }
      }
      /* A single partition update should not discard every earlier chunk.
      ** Requeue the table if the writer stalls or a stop is pending. */
      if (++retries == 8 || luaW_stopped(&G(L)->world)) return 0;
      lua_spinpause();
    }
    if (young != NULL && !*young) {
      unsigned i;
      for (i = 0; i < count; i++) {
        if (!isold(edges[i])) {
          *young = 1;
          break;
        }
      }
    }
    luaC_traceedges(work, edges, count);
    first += slots;
    if (luaW_stopped(&G(L)->world)) return 0;
  }
  return 1;
}

/* Only the anchor needs loading from the array. The card and layout
** checks validate that the remaining entries still name this same run. */
static int scanrowcard (lua_State *L, LuaTraceWork *work, Table *table,
                        const Table *view, unsigned first, unsigned end,
                        uint64_t *card, uint64_t stamp, uint64_t layout,
                        uint64_t epoch, int *young_edges) {
  unsigned start = first + luaH_cardrunstart(stamp);
  unsigned count = luaH_cardruncount(stamp), stop = start + count;
  GCObject *anchor;
  int young = 0;
  int *ages = epoch != 0 ? &young : young_edges;
  if (work->phase != TRACE_MARK || stop > end ||
      (layout & LUA_TABLE_SPLIT_VALUES))
    return -1;
  if (__atomic_load_n(getArrTag(view, start), __ATOMIC_ACQUIRE) !=
      ctb(LUA_VTABLE))
    return -1;
  anchor = __atomic_load_n(&getArrVal(view, start)->gc, __ATOMIC_ACQUIRE);
  if (__atomic_load_n(card, __ATOMIC_ACQUIRE) != stamp ||
      !luaH_samelayout(table, layout))
    return -1;
  if (!luaC_tracerowrun(work, anchor, count, ages)) return -1;
  if (!scanpart(L, work, table, view, first, start, 0, NULL, ages) ||
      !scanpart(L, work, table, view, stop, end, 0, NULL, ages))
    return 0;
  if (epoch != 0 && !young) {
    uint64_t clean = LUA_ARRAY_CARD_RUN | (stamp & LUA_ARRAY_CARD_RUN_MASK) |
                     (epoch << LUA_ARRAY_CARD_RUN_BITS);
    __atomic_compare_exchange_n(card, &stamp, clean, 0,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  if (young_edges != NULL && young) *young_edges = 1;
  return 1;
}

/* A scalar card has no edges for any trace. A young-clean stamp also skips
** old edges for its major epoch. A reference store dirties either proof;
** the existing barriers shade edges if the store races with the skip. */
static int scanarray (lua_State *L, LuaTraceWork *work, Table *table,
                      const Table *view, uint64_t layout, int *young_edges) {
  global_State *g = G(L);
  uint64_t epoch = 0;
  uint64_t *cards;
  unsigned first;
  if (view->asize < LUA_ARRAY_CARD_MIN)
    return scanpart(L, work, table, view, 0, view->asize, 0, NULL, young_edges);
  if (isold(obj2gco(table)) && (luaC_markstate(g) & LUA_MARK_YOUNG)) {
    epoch = __atomic_load_n(&g->major_completed, __ATOMIC_ACQUIRE) + 1;
    if (epoch > luaH_cardrunepoch(LUA_ARRAY_CARD_RUN - 1)) epoch = 0;
  }
  cards = luaH_arraycards(view);
  for (first = 0; first < view->asize; first += LUA_ARRAY_CARD_SLOTS) {
    uint64_t *card = &cards[first / LUA_ARRAY_CARD_SLOTS];
    uint64_t stamp = __atomic_load_n(card, __ATOMIC_ACQUIRE);
    unsigned end = first + LUA_ARRAY_CARD_SLOTS;
    int young = 0, clearing, scanned;
    if (stamp == LUA_ARRAY_CARD_SCALAR || (epoch != 0 && stamp == epoch)) {
      if (luaW_stopped(&g->world)) return 0;
      continue;
    }
    if (end > view->asize) end = view->asize;
    if (luaH_cardhasrun(stamp)) {
      if (epoch == 0 || luaH_cardrunepoch(stamp) != epoch) {
        scanned = scanrowcard(L, work, table, view, first, end, card, stamp,
                              layout, epoch, young_edges);
        if (scanned == 0 ||
            (scanned < 0 &&
             !scanpart(L, work, table, view, first, end, 0, NULL, young_edges)))
          return 0;
      }
      if (luaW_stopped(&g->world)) return 0;
      continue;
    }
    if (epoch == 0) {
      if (!scanpart(L, work, table, view, first, end, 0, NULL, young_edges))
        return 0;
      continue;
    }
    /* Acquire the dirty publication before reading the slots. Publish the
    ** proof only if no writer dirtied the card during this scan. */
    clearing = stamp != LUA_ARRAY_CARD_SCANNING &&
      __atomic_compare_exchange_n(card, &stamp, LUA_ARRAY_CARD_SCANNING, 0,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    scanned = scanpart(L, work, table, view, first, end, 0, NULL,
                       clearing ? &young : NULL);
    if (clearing) {
      uint64_t expected = LUA_ARRAY_CARD_SCANNING;
      __atomic_compare_exchange_n(card, &expected, scanned && !young ? epoch : 0,
                                  0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    if (!scanned) return 0;
  }
  return 1;
}

static int scanintvalues (lua_State *L, LuaTraceWork *work, Table *table,
                           const LuaHashPart *part, unsigned partition,
                           LuaIntHash *root, LuaIntHash *hash,
                           uint64_t revision) {
  const TValue *values = luaH_intvalues(hash);
  unsigned i = 0;
  if (values == NULL) return 1;
  while (i < hash->size) {
    GCObject *edges[TRACE_SLOTS];
    uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    unsigned end = i + TRACE_SLOTS, count = 0;
    if ((layout | revision) & 1) return 0;
    if (luaH_partintegers(table, partition) != root ||
        __atomic_load_n(&part->version, __ATOMIC_ACQUIRE) != revision) return 0;
    if (end > hash->size) end = hash->size;
    for (; i < end; ++i) {
      if (__atomic_load_n(&values[i].tt_, __ATOMIC_ACQUIRE) & BIT_ISCOLLECTABLE)
        edges[count++] = __atomic_load_n(&val_(&values[i]).gc, __ATOMIC_ACQUIRE);
    }
    if (__atomic_load_n(&part->version, __ATOMIC_ACQUIRE) != revision ||
        !luaH_samelayout(table, layout)) return 0;
    luaC_traceedges(work, edges, count);
    if (luaW_stopped(&G(L)->world)) return 0;
  }
  return 1;
}

luaAT_entry(, int, luaC_scanstrong,
            (lua_State *L, LuaTraceWork *work, Table *table), (L, work, table)) {
  Table view, *metatable;
  LuaRecordShape keys;
  LuaHashDirectory *directory;
  unsigned i, parts;
  lu_mem bytes;
  uint64_t sequence;
  int mode, references, young = 0;
  int *young_edges = NULL;
  if (!snapshot(table, &view, &metatable, &sequence)) {
    /* A nested collection can borrow its own suspended native operation.
    ** Its partial construction image is stable under that existing owner;
    ** waiting for this execution's odd sequence would wait on ourselves. */
    if (luaA_lockowner(&table->access) == luaX_token(L))
      return -1;
    return 0;
  }
  mode = strongmode(L, table, metatable, sequence);
  if (mode != 1) return mode;
  keys = luaH_recordshape(view.node);
  if (keys != 0) {
    GCObject *edges[LUA_RECORD_MAX_FIELDS + 2];
    Value *values = luaH_inlinerecordvalues(table);
    uintptr_t tags = luaH_recordtags(view.arraydata);
    unsigned count = 1;
    edges[0] = luaH_recordobject(keys);
    if (metatable != NULL) edges[count++] = obj2gco(metatable);
    for (i = 0; i < luaH_recordcount(keys); i++) {
      lu_byte tag = luaH_recordtag(tags, i);
      if (tag == LUA_RECORD_WIDE || (sequence & LUA_TABLE_SPLIT_VALUES)) {
        TValue value = {0};
        if (!luaH_readrecord(G(L), table, view.arraydata, i, &value, sequence))
          return 0;
        if (iscollectable(&value)) edges[count++] = val_(&value).gc;
      }
      else if (tag & BIT_ISCOLLECTABLE)
        __atomic_load(&values[i].gc, &edges[count++], __ATOMIC_ACQUIRE);
    }
    if (!luaH_samelayout(table, sequence))
      return 0;
    luaC_traceedges(work, edges, count);
    work->marked += luaH_size(table, &view);
    luaC_finishstrong(work, obj2gco(table), 0);
    return 1;
  }
  directory = luaH_hashdir(view.node);
  references = luaH_isrefdir(view.node);
  if (metatable != NULL) {
    GCObject *edge = obj2gco(metatable);
    luaC_traceedges(work, &edge, 1);
  }
  else if (directory == NULL && getage(obj2gco(table)) == G_SURVIVAL &&
           (luaC_markstate(G(L)) & LUA_MARK_YOUNG))
    young_edges = &young;
  if (!scanarray(L, work, table, &view, sequence, young_edges)) return 0;
  parts = directory != NULL ? LUA_HASH_PARTS : 1;
  bytes = luaH_size(table, &view);
  for (i = directory != NULL ? 1u : 0u; i < parts; ++i) {
    const LuaHashPart *part = directory != NULL ? luaH_part(directory, i) : NULL;
    if (i != 0) {
      const LuaPartArray *array = __atomic_load_n(&part->array, __ATOMIC_ACQUIRE);
      unsigned block, count = luaH_partblockcount(array);
      LuaIntHash *integers = references ? NULL :
        __atomic_load_n(&directory->integers[i - 1], __ATOMIC_ACQUIRE);
      view.node = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
      {
        unsigned index, count = luaH_intleafcount(integers);
        for (index = 0; index < count; ++index) {
          uint64_t revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
          LuaIntHash *leaf = luaH_intscanleaf(integers, index);
          if ((index % TRACE_SLOTS == 0) && luaW_stopped(&G(L)->world)) return 0;
          if (!scanintvalues(L, work, table, part, i, integers, leaf, revision))
            return 0;
        }
      }
      for (block = 0; block < count; ++block) {
        Value *slots = luaH_partblockview(array, block);
        if (slots == NULL || luaH_partinteger(slots)) continue;
        view.arraydata = cast(uintptr_t, slots);
        if (!scanpart(L, work, table, &view, 0, luaH_arraycapacity(slots),
                      0, references ? part : NULL, young_edges)) return 0;
      }
    }
    if (!scanpart(L, work, table, &view, 0, luaH_nodesize(view.node), 1,
                  part, young_edges)) return 0;
  }
  work->marked += cast(l_mem, bytes);
  /* A structural move can carry an existing young edge behind the scan.
  ** The same image must survive all chunks. A young write vetoes the proof
  ** in the age byte even if the write preserves the layout and tag. */
  luaC_finishstrong(work, obj2gco(table), young_edges != NULL && !young &&
                    luaH_samelayout(table, sequence));
  return 1;
}

int luaC_tablesize (Table *table, l_mem *bytes) {
  Table view, *metatable;
  uint64_t sequence;
  if (!snapshot(table, &view, &metatable, &sequence)) return 0;
  *bytes = cast(l_mem, luaH_size(table, &view));
  return 1;
}
