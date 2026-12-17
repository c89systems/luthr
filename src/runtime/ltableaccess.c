/* Bounded visible writers, separate from layout ownership. See lua.h. */
#define LUA_CORE
#include "lprefix.h"
#include <sched.h>
#include "laccess.h"
#include "ltableaccess.h"
#include "ldo.h"
#include "ljit.h"
#include "lvm.h"

_Static_assert(LUA_TABLE_WRITERS % LUA_TABLE_WRITER_GROUPS == 0,
               "writer groups must cover all rows");

static int partbusy (const LuaHashPart *part) {
  return (__atomic_load_n(&part->gate, __ATOMIC_SEQ_CST) &
          LUA_HASH_WRITING) != 0;
}

static pthread_mutex_t *partmutex (global_State *g, LuaHashPart *part) {
  uintptr_t address = cast(uintptr_t, part);
  return &g->hash_wait_mutex[((address >> 6) ^ (address >> 12)) &
                            (LUA_HASH_WAIT_SHARDS - 1)];
}

static int active (global_State *g, Table *table, LuaTableWriter *writer) {
  LuaHashDirectory *directory;
  unsigned i, groups;
  if (writer != NULL)
    return __atomic_load_n(&writer->owner, __ATOMIC_SEQ_CST) == table;
  directory = luaH_hashdir(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE));
  if (directory != NULL)
    for (i = 1; i < LUA_HASH_PARTS; ++i)
      if (partbusy(luaH_part(directory, i))) return 1;
  /* Closing the layout freezes the advertised groups. A claimant whose
  ** group was not published before that close cannot modify storage. */
  groups = cast_uint(__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) &
                     LUA_TABLE_WRITER_GROUP_MASK) >> LUA_TABLE_WRITER_GROUP_SHIFT;
  while (groups != 0) {
    unsigned group = cast_uint(__builtin_ctz(groups));
    unsigned end = (group + 1) * LUA_TABLE_WRITERS_PER_GROUP;
    for (i = group * LUA_TABLE_WRITERS_PER_GROUP; i < end; i++)
      if (__atomic_load_n(&g->table_writers[i].owner, __ATOMIC_SEQ_CST) == table)
        return 1;
    groups &= groups - 1;
  }
  return 0;
}

enum { WAKE_PART = 1, WAKE_LAYOUT = 2 };

void luaH_openpart (Table *table, LuaHashPart *part, LuaPartNotice *notice) {
  unsigned previous = __atomic_fetch_and(&part->gate,
    ~cast_uint(LUA_HASH_WRITING), __ATOMIC_SEQ_CST);
  lua_assert(previous & LUA_HASH_WRITING);
  notice->part = part;
  notice->flags = ((previous & LUA_HASH_WAITING) ? WAKE_PART : 0) |
                  (luaA_lockwatched(&table->access) ? WAKE_LAYOUT : 0);
}

void luaH_notifypart (lua_State *L, const LuaPartNotice *notice) {
  if (notice->flags & WAKE_PART) {
    LuaHashPart *part = notice->part;
    pthread_mutex_t *mutex = partmutex(G(L), part);
    luaX_checksync(pthread_mutex_lock(mutex));
    __atomic_fetch_and(&part->gate, ~cast_uint(LUA_HASH_WAITING), __ATOMIC_SEQ_CST);
    luaQ_wake(&part->changed, &part->waiters);
    luaX_checksync(pthread_mutex_unlock(mutex));
  }
  if (notice->flags & WAKE_LAYOUT) {
    LuaWorld *world = &G(L)->world;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    luaQ_wake(&world->changed, &world->waiters);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
  }
}

void luaH_releasepart (lua_State *L, Table *table, LuaHashPart *part) {
  LuaPartNotice notice;
  luaH_openpart(table, part, &notice);
  if (notice.flags != 0) luaH_notifypart(L, &notice);
}

/* Either the layout owner sees this claim or we see the closed layout
** before modifying storage. The directory is fixed for this table. */
l_sinline int validpart (lua_State *L, Table *table, LuaHashPart *part,
                          uint64_t layout) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (luaH_isrefdir(image) && part == luaH_part(luaH_hashdir(image), LUA_MAIN_REFS) &&
      luaH_mainrefs(G(L))) return 0;
  return luaA_lockowner(&table->access) == NULL && luaH_strongaccess(L, table) &&
    ((__atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE) ^ layout) &
     ~cast(uint64_t, LUA_TABLE_WRITER_FLAGS)) == 0;
}

int luaH_tryclaimpart (lua_State *L, Table *table, LuaHashPart *part,
                        uint64_t layout, LuaPartNotice *notice) {
  unsigned gate = __atomic_load_n(&part->gate, __ATOMIC_RELAXED);
  if ((gate & LUA_HASH_WRITING) ||
      !__atomic_compare_exchange_n(&part->gate, &gate,
          gate | LUA_HASH_WRITING, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
    return 0;
  if (validpart(L, table, part, layout)) return 1;
  luaH_openpart(table, part, notice);
  return 0;
}

int luaH_claimpart (lua_State *L, Table *table, LuaHashPart *part,
                    uint64_t layout) {
  unsigned spins;
  /* A partition writer never allocates or reaches a safepoint. A short
  ** retry can finish the write before it needs to publish roots and park. */
  for (spins = 0;; ++spins) {
    unsigned gate = __atomic_load_n(&part->gate, __ATOMIC_RELAXED);
    if (!(gate & LUA_HASH_WRITING) &&
        __atomic_compare_exchange_n(&part->gate, &gate,
          gate | LUA_HASH_WRITING, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
      break;
    if (spins == 32 || luaW_stopped(&G(L)->world)) return -1;
    lua_spinpause();
  }
  if (!validpart(L, table, part, layout)) {
    luaH_releasepart(L, table, part);
    return 0;
  }
  return 1;
}

l_sinline void openwriter (Table *table, LuaTableWriter *writer,
                            LuaPartNotice *notice) {
  uint64_t sequence = __atomic_load_n(&writer->sequence, __ATOMIC_RELAXED);
  if (sequence & 1)
    __atomic_store_n(&writer->sequence, sequence + 1, __ATOMIC_RELEASE);
  __atomic_store_n(&writer->owner, NULL, __ATOMIC_SEQ_CST);
  /* Same observer handshake as object ownership: a registering waiter either
  ** sees this departure, or this release sees its registration and wakes it. */
  if (__atomic_load_n(&writer->waiting, __ATOMIC_SEQ_CST) ||
      luaA_lockwatched(&table->access))
    notice->flags |= WAKE_LAYOUT;
}

void luaH_releasewriter (lua_State *L, Table *table, LuaTableWriter *writer) {
  LuaPartNotice notice = {0};
  openwriter(table, writer, &notice);
  if (notice.flags != 0) luaH_notifypart(L, &notice);
}

static int advertise (Table *table, uint64_t layout, uint64_t flag) {
  uint64_t current = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  lua_assert(!(layout & 1));
  /* Flags only accumulate while this even layout is current. A structural
  ** owner closes the layout before it can drain writers and clear them. */
  while (((current ^ layout) & ~cast(uint64_t, LUA_TABLE_WRITER_FLAGS)) == 0) {
    if ((current & flag) ||
        __atomic_compare_exchange_n(&table->sequence, &current, current | flag,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return 1;
  }
  return 0;
}

int luaH_offeratomic (Table *table, uint64_t layout) {
  return advertise(table, layout, LUA_TABLE_SPLIT_VALUES);
}

luaAT_entry(, int, luaH_replacehashcell,
    (LuaHashCell *cell, uint64_t *old, uint64_t next), (cell, old, next)) {
  return __atomic_compare_exchange_n(&cell->word, old, next, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Old addresses stay valid for optimistic readers. Increment the revision
** before the owner can change a key or move a value out of this image. */
static int invalidatehashcells (Table *table) {
  Node *nodes = table->node;
  unsigned i, count;
  if (luaH_recordshape(nodes) != 0 || luaH_hashdir(nodes) != NULL ||
      !(nodes->u.hashflags & LUA_HASH_CELLS)) return 0;
  count = luaH_nodesize(nodes);
  for (i = 0; i < count; i++) {
    Node *node = nodes + i;
    LuaHashCell *cell = luaH_hashcell(nodes, node);
    uint64_t word = __atomic_load_n(&cell->word, __ATOMIC_RELAXED);
    if ((word & LUA_HASH_CELL_EPOCH) == LUA_HASH_CELL_EPOCH) continue;
    word = __atomic_add_fetch(&cell->word, LUA_HASH_CELL_STEP, __ATOMIC_SEQ_CST);
    if (word & LUA_HASH_CELL_TAG) {
      TValue value;
      luaH_unpackhash(word, &value);
      __atomic_store(&node->u.value_, &val_(&value), __ATOMIC_RELEASE);
      __atomic_store_n(&node->u.tt_, rawtt(&value), __ATOMIC_RELEASE);
      if (isempty(&value))
        __atomic_store_n(&node->u.key_tt, LUA_TDEADSTR, __ATOMIC_RELEASE);
      __atomic_store_n(&cell->word, word & LUA_HASH_CELL_EPOCH,
                       __ATOMIC_RELEASE);
    }
  }
  return 1;
}

/* A stopped collector can use the ordinary node image without claiming
** layout ownership. Mutators have already left their admissions. */
void luaH_syncatomic (Table *table) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_RELAXED);
  if ((layout & LUA_TABLE_SPLIT_VALUES) && invalidatehashcells(table)) {
    uint64_t version = (layout & 1) ? 0 : LUA_TABLE_VERSION_STEP;
    __atomic_store_n(&table->sequence,
      (layout & ~cast(uint64_t, LUA_TABLE_SPLIT_VALUES)) + version,
      __ATOMIC_RELEASE);
  }
}

l_sinline LuaTableWriter *tryclaimwriter (lua_State *L, Table *table,
                                          unsigned index, uint64_t layout,
                                          LuaPartNotice *notice) {
  unsigned group = index / LUA_TABLE_WRITERS_PER_GROUP;
  LuaTableWriter *writer = &G(L)->table_writers[index];
  Table *empty = NULL;
  if (!__atomic_compare_exchange_n(&writer->owner, &empty, table, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return NULL;
  /* A layout owner either sees the claimed row, or closes the even version
  ** before the claimant advertises itself. An odd version rejects new writers. */
  if (luaA_lockowner(&table->access) != NULL ||
      !luaH_strongaccess(L, table) ||
      !advertise(table, layout, 1u << (LUA_TABLE_WRITER_GROUP_SHIFT + group))) {
    openwriter(table, writer, notice);
    return NULL;
  }
  return writer;
}

LuaTableWriter *luaH_claimwriter (lua_State *L, Table *table, const void *slot,
                                  uint64_t layout) {
  LuaPartNotice notice = {0};
  LuaTableWriter *writer = tryclaimwriter(L, table, luaH_writerindex(slot),
                                         layout, &notice);
  if (notice.flags != 0) luaH_notifypart(L, &notice);
  return writer;
}

/* A layout borrow never writes an element, so it can use any free row.
** Probe a bounded number on collision. Writers of actual values must use
** the exact row their concurrent readers check. */
LuaTableWriter *luaH_borrowlayout (lua_State *L, Table *table,
                                    const void *owner, uint64_t layout) {
  LuaPartNotice notice = {0};
  unsigned start = luaH_writerindex(owner), i;
  for (i = 0; i < 4; i++) {
    unsigned row = (start + i) & (LUA_TABLE_WRITERS - 1);
    LuaTableWriter *writer = tryclaimwriter(L, table, row, layout, &notice);
    if (writer != NULL) return writer;
    if (notice.flags != 0) {
      luaH_notifypart(L, &notice);
      break;
    }
  }
  return NULL;
}

int luaH_beginsplit (Table *table, LuaTableWriter *writer, Value *slot,
                     uint64_t layout) {
  /* Announce split publication before either component changes. A reader
  ** using the previous layout must detect this change on validation. */
  if (!advertise(table, layout, LUA_TABLE_SPLIT_VALUES)) return 0;
  luaH_beginrow(writer, slot);
  return 1;
}

/* The caller has claimed layout ownership. A scanner defers busy tables;
** mutators park with that ownership rooted, as ordinary object waits do. */
int luaH_quiescewriters (lua_State *L, Table *table, int wait) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_RELAXED);
  lua_assert(layout & 1);
  /* Layout ownership closes entry. A prior main-stack transaction cannot
  ** park or take another claim and finishes before releasing its ticket. */
  if (luaH_isrefdir(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE))) {
    while (luaH_mainrefs(G(L))) {
      if (!wait) return 0;
      sched_yield();
    }
  }
  if (active(G(L), table, NULL)) {
    if (!wait) return 0;
    luaH_waitwriters(L, table, NULL);
  }
  if (layout & LUA_TABLE_SPLIT_VALUES) invalidatehashcells(table);
  if (layout & LUA_TABLE_WRITER_FLAGS)
    __atomic_store_n(&table->sequence, layout & ~cast(uint64_t, LUA_TABLE_WRITER_FLAGS),
                     __ATOMIC_RELEASE);
  return 1;
}

static int writersbusy (lua_State *L, Table *table, LuaTableWriter *writer) {
  if (writer == NULL) luaA_watchlock(&table->access);  /* caller owns the layout */
  return active(G(L), table, writer);
}

static int watchlayout (lua_State *L, Table *table, LuaTableWriter *writer) {
  uintptr_t token = cast(uintptr_t, luaX_token(L));
  uintptr_t word = __atomic_load_n(&table->access.word, __ATOMIC_SEQ_CST);
  cast_void(writer);
  /* Registration belongs to an owner we can wait for. A release that
  ** precedes registration must leave the open layout unmarked. */
  for (;;) {
    uintptr_t owner = word & ~LUA_OBJECT_WAITING;
    if (owner == 0 || owner == token) return 0;
    if ((word & LUA_OBJECT_WAITING) ||
        __atomic_compare_exchange_n(&table->access.word, &word,
          word | LUA_OBJECT_WAITING, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
      return 1;
  }
}

/* Preserve the whole Lua frame while the coroutine is off the active set. */
static ptrdiff_t parkaccess (lua_State *L) {
  ptrdiff_t saved_top = -1;
  lua_assert(!luaW_ownsheap(L));
  if (isLua(L->ci) && L->top.p < L->ci->top.p) {
    saved_top = savestack(L, L->top.p);
    L->top.p = L->ci->top.p;
  }
  L->native_depth++;
  L->object_waiting++;
  luaW_deactivate(L);
  return saved_top;
}

static void resumeaccess (lua_State *L, ptrdiff_t saved_top) {
  luaW_resume(L);
  luaC_checksnapshot(L);
  L->object_waiting--;
  L->native_depth--;
  if (saved_top >= 0) L->top.p = restorestack(L, saved_top);
}

static void waittable (lua_State *L, Table *table, LuaTableWriter *writer,
                       int (*busy)(lua_State *, Table *, LuaTableWriter *)) {
  LuaWorld *world = &G(L)->world;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  if (writer != NULL)
    __atomic_fetch_add(&writer->waiting, 1, __ATOMIC_SEQ_CST);
  if (luaW_stopped(world) || busy(L, table, writer)) {
    ptrdiff_t saved_top = parkaccess(L);
    luaQ_wake(&world->changed, &world->waiters);
    for (;;) {
      luaW_waitresume(L);
      if (!busy(L, table, writer)) break;
      luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
    }
    resumeaccess(L, saved_top);
  }
  if (writer != NULL)
    __atomic_fetch_sub(&writer->waiting, 1, __ATOMIC_SEQ_CST);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

void luaH_waitwriters (lua_State *L, Table *table, LuaTableWriter *writer) {
  waittable(L, table, writer, writersbusy);
}

void luaH_waitpart (lua_State *L, LuaHashPart *part) {
  global_State *g = G(L);
  LuaWorld *world = &g->world;
  if (!partbusy(part) && !luaW_stopped(world)) return;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  if (partbusy(part) || luaW_stopped(world)) {
    ptrdiff_t saved_top = parkaccess(L);
    pthread_mutex_t *mutex = partmutex(g, part);
    if (luaW_control(world) & LUA_WORLD_STORAGE_WAIT)
      luaQ_wake(&world->changed, &world->waiters);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));

    /* The rooted receiver keeps its partition alive off the active set.
    ** Registration and notification share the shard mutex. A waiter sees
    ** the open gate or its bit is visible to the writer that opens it. */
    luaX_checksync(pthread_mutex_lock(mutex));
    while (__atomic_fetch_or(&part->gate, LUA_HASH_WAITING,
                             __ATOMIC_SEQ_CST) & LUA_HASH_WRITING)
      luaQ_wait(L, mutex, &part->changed, &part->waiters);
    if (part->waiters == NULL)
      __atomic_fetch_and(&part->gate, ~cast_uint(LUA_HASH_WAITING), __ATOMIC_SEQ_CST);
    luaX_checksync(pthread_mutex_unlock(mutex));

    luaX_checksync(pthread_mutex_lock(&world->mutex));
    luaW_waitresume(L);
    resumeaccess(L, saved_top);
  }
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

/* Waiting for a layout change is not a request to own the following layout.
** Reentrant native borrows and the quiescent collector keep their scoped path. */
int luaH_waitlayout (lua_State *L, Table *table) {
  void *owner = luaA_lockowner(&table->access);
  if (luaW_iscollector(L) || owner == NULL || owner == luaX_token(L)) return 0;
  waittable(L, table, NULL, watchlayout);
  return 1;
}

l_sinline void tracewrite (lua_State *L, Value *payload, lu_byte oldtag,
                            const TValue *value) {
  if (luaC_tracing(L)) {
    if (oldtag & BIT_ISCOLLECTABLE) luaC_traceobject(L, payload->gc);
    if (iscollectable(value)) luaC_traceobject(L, gcvalue(value));
  }
}

/* No allocation, wait, callback or safepoint between row claim and release. */
void luaH_elementstore (lua_State *L, Table *table, Value *payload, lu_byte *tag,
                         const TValue *value) {
  lu_byte oldtag = *tag;
  if (oldtag == value->tt_ && !iscollectable(value)) {
    luaO_storevalue(payload, value->value_);
    return;
  }
  lua_assert(tagisempty(oldtag) || oldtag == value->tt_ ||
    (__atomic_load_n(&luaH_writer(G(L), payload)->sequence, __ATOMIC_RELAXED) & 1));
  tracewrite(L, payload, oldtag, value);
  luaO_storevalue(payload, value->value_);
  if (oldtag != value->tt_) __atomic_store_n(tag, value->tt_, __ATOMIC_RELEASE);
  luaC_barrierback(L, obj2gco(table), value);
}

void luaH_recordstore (lua_State *L, Table *table, Value *payload,
                       uintptr_t *word, unsigned index, lu_byte oldtag,
                       const TValue *value) {
  lu_byte newtag = ttisnil(value) ? LUA_VEMPTY : rawtt(value);
  if (oldtag == newtag && !iscollectable(value)) {
    luaO_storevalue(payload, value->value_);
    return;
  }
  tracewrite(L, payload, oldtag, value);
  if (!ttisnil(value)) luaO_storevalue(payload, value->value_);
  if (oldtag != newtag) {
    uintptr_t mask = luaH_recordtagbits(index, LUA_RECORD_TAG_MASK);
    uintptr_t tags = __atomic_load_n(word, __ATOMIC_RELAXED);
    uintptr_t next;
    lua_assert(__atomic_load_n(&luaH_writer(G(L), payload)->sequence,
                               __ATOMIC_RELAXED) & 1);
    do { next = (tags & ~mask) | luaH_recordtagbits(index, newtag); }
    while (!__atomic_compare_exchange_n(word, &tags, next, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  }
  luaC_barrierback(L, obj2gco(table), value);
}

typedef struct LocalField {
  lu_byte *node_tag;
  unsigned index;
  lu_byte tag;
} LocalField;

l_sinline Value *localshortfield (Table *table, TString *name, LocalField *field) {
  Node *nodes = table->node;
  LuaRecordShape keys = luaH_recordshape(nodes);
  if (gettableflags(table) & (LUA_TABLE_STRING_INDEX | LUA_TABLE_STRING_RANGES))
    return NULL;
  if (keys != 0) {
    uintptr_t tags = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
    unsigned index = luaH_recordindex(keys, name);
    if (index == luaH_recordcount(keys)) return NULL;
    field->node_tag = NULL;
    field->index = index;
    field->tag = luaH_recordtag(tags, index);
    return luaH_inlinerecordvalues(table) + index;
  }
  else {
    Node *node;
    lua_assert(luaH_hashdir(nodes) == NULL);
    node = luaH_shortposition(nodes, name);
    if (!keyisshrstr(node) || keystrval(node) != name) return NULL;
    field->node_tag = &node->u.tt_;
    field->index = 0;
    field->tag = __atomic_load_n(field->node_tag, __ATOMIC_ACQUIRE);
    return &node->u.value_;
  }
}

/* A private scalar replacement preserves both the key and the graph. The
** marker can see the field without taking ownership. While it is tracing,
** use its ordinary version protocol for any tag change. A present field
** also bypasses __newindex when the table has a metatable. */
l_sinline int replacelocalscalar (lua_State *L, Table *table, TString *name,
                                   const TValue *value) {
  lu_byte tag = rawtt(value);
  LocalField field;
  Value *payload;
  if (tagisempty(tag) || (tag & BIT_ISCOLLECTABLE)) return 0;
  payload = localshortfield(table, name, &field);
  if (payload == NULL || tagisempty(field.tag) ||
      (field.tag & BIT_ISCOLLECTABLE) ||
      (tag != field.tag && luaC_tracing(L))) return 0;
  luaO_storevalue(payload, val_(value));
  if (tag != field.tag) {
    if (field.node_tag != NULL)
      __atomic_store_n(field.node_tag, tag, __ATOMIC_RELEASE);
    else luaH_setrecordtag(&table->arraydata, field.index, tag);
  }
  return 1;
}

int luaH_tryaddfield (lua_State *L, Table *table, TString *name,
                      lua_Integer delta, TValue *result) {
  LocalField field;
  Value *payload;
  lua_Integer sum;
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1))
    return 0;
  payload = localshortfield(table, name, &field);
  if (payload == NULL || field.tag != LUA_VNUMINT) return 0;
  /* The field is present throughout and neither key nor tag changes. */
  sum = intop(+, __atomic_load_n(&payload->i, __ATOMIC_RELAXED), delta);
  __atomic_store_n(&payload->i, sum, __ATOMIC_RELEASE);
  setivalue(result, sum);
  return 1;
}

/* Keep the private lookup's stack frame out of shared assignments. */
static int __attribute__((noinline)) tryprivatefield (lua_State *L, Table *table,
    const TValue *key, TValue *value, int raw) {
  if (ttisshrstring(key) &&
      !(__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) &&
      replacelocalscalar(L, table, tsvalue(key), value)) return 1;
  return luaH_tryset(L, table, key, value, raw);
}

int luaH_trysetfield (lua_State *L, Table *table, const TValue *key, TValue *value,
                      int raw) {
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == cast(uintptr_t, L))
    return tryprivatefield(L, table, key, value, raw);
  return luaH_tryset(L, table, key, value, raw);
}

#if LUA_PORTABLE_FIELD_LOOPS
/* A bounded call can retain this cell while it permits only integer stores
** to existing fields and cannot run user code or reach a safepoint. */
Value *luaH_localintegerfield (lua_State *L, Table *table, TString *name) {
  LocalField field;
  Value *payload;
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1)) return NULL;
  payload = localshortfield(table, name, &field);
  return payload != NULL && field.tag == LUA_VNUMINT ? payload : NULL;
}

int luaH_trylocalscalarfield (lua_State *L, Table *table, TString *name,
                              const TValue *value) {
  return __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == cast(uintptr_t, L) &&
    !(__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) &&
    replacelocalscalar(L, table, name, value);
}
#endif
