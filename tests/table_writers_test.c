#include <laccess.h>
#include <lapi.h>
#include <lauxlib.h>
#include <limits.h>
#include <ltable.h>
#include <ltableaccess.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)

static struct {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  lua_State *first, *second, *layout;
  Table *table;
  LuaHashCell *atomic_cell;
  int entered, release, second_done, layout_waiting, layout_done;
  int rejected;
  int hash, record, graph, deleting, collision, second_parent, length;
  lua_Integer second_key;
  unsigned first_slot;
  char hash_second[32];
} probe = {.mutex = PTHREAD_MUTEX_INITIALIZER,
           .changed = PTHREAD_COND_INITIALIZER};

static void hold(void) {
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.entered = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  while (!probe.release)
    require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
}

int __real_luaH_replacehashcell(LuaHashCell *, uint64_t *, uint64_t);
int __wrap_luaH_replacehashcell(LuaHashCell *cell, uint64_t *old,
                                uint64_t replacement) {
  if (cell == probe.atomic_cell && !probe.entered) {
    hold();
    int committed = __real_luaH_replacehashcell(cell, old, replacement);
    probe.rejected = !committed;
    return committed;
  }
  return __real_luaH_replacehashcell(cell, old, replacement);
}

void __real_luaA_begin(lua_State *, GCObject *, LuaObjectScope *);
void __wrap_luaA_begin(lua_State *L, GCObject *object, LuaObjectScope *scope) {
  __real_luaA_begin(L, object, scope);
  if (L == probe.first && object == (GCObject *)probe.table && !probe.entered)
    hold(); /* Old implementation owns the whole table. */
}

void __real_luaH_elementstore(lua_State *, Table *, Value *, lu_byte *,
                              const TValue *) __attribute__((weak));
void __wrap_luaH_elementstore(lua_State *L, Table *table, Value *payload,
                              lu_byte *tag, const TValue *value) {
  if (L == probe.first && table == probe.table && !probe.entered)
    hold(); /* The element is claimed, before its split value is stored. */
  __real_luaH_elementstore(L, table, payload, tag, value);
}

void __real_luaH_recordstore(lua_State *, Table *, Value *, uintptr_t *,
                             unsigned, lu_byte, const TValue *);
void __wrap_luaH_recordstore(lua_State *L, Table *table, Value *payload,
                             uintptr_t *tags, unsigned index, lu_byte oldtag,
                             const TValue *value) {
  if (L == probe.first && table == probe.table && !probe.entered)
    hold();
  __real_luaH_recordstore(L, table, payload, tags, index, oldtag, value);
}

void __real_luaQ_wait(lua_State *, pthread_mutex_t *, pthread_cond_t *,
                      LuaWaiter **);
void __wrap_luaQ_wait(lua_State *L, pthread_mutex_t *mutex,
                      pthread_cond_t *changed, LuaWaiter **waiters) {
  if (L == probe.layout) {
    require(pthread_mutex_lock(&probe.mutex) == 0);
    probe.layout_waiting = 1;
    require(pthread_cond_broadcast(&probe.changed) == 0);
    require(pthread_mutex_unlock(&probe.mutex) == 0);
  }
  __real_luaQ_wait(L, mutex, changed, waiters);
}

static void *first(void *name) {
  if (probe.graph)
    lua_createtable(probe.first, 1, 0);
  if (probe.deleting)
    lua_pushnil(probe.first);
  else
    lua_pushinteger(probe.first, 11);
  if (probe.graph)
    lua_rawseti(probe.first, -2, 1);
  if (probe.hash)
    lua_setfield(probe.first, 1, name != NULL ? name : "field-1");
  else
    lua_rawseti(probe.first, 1, 1);
  return NULL;
}
static void *second(void *unused) {
  unsigned i;
  (void)unused;
  for (i = 0; i < 128; i++) {
    lua_Integer number = i & 1 ? LUA_MININTEGER : LUA_MAXINTEGER;
    lua_pushinteger(probe.second, number);
    if (probe.hash)
      lua_setfield(probe.second, 1, probe.hash_second);
    else
      lua_rawseti(probe.second, 1, probe.second_key);
    require((probe.hash ? lua_getfield(probe.second, 1, probe.hash_second)
                        : lua_rawgeti(probe.second, 1, probe.second_key)) ==
            LUA_TNUMBER);
    require(lua_tointeger(probe.second, -1) == number);
    lua_pop(probe.second, 1);
  }
  if (probe.graph)
    lua_createtable(probe.second, 1, 0);
  lua_pushinteger(probe.second, 22);
  if (probe.graph)
    lua_rawseti(probe.second, -2, 1);
  if (probe.hash)
    lua_setfield(probe.second, 1, probe.hash_second);
  else
    lua_rawseti(probe.second, 1, probe.second_key);
  require((probe.hash ? lua_getfield(probe.second, 1, probe.hash_second)
                      : lua_rawgeti(probe.second, 1, probe.second_key)) ==
          (probe.graph ? LUA_TTABLE : LUA_TNUMBER));
  if (probe.graph)
    require(lua_rawgeti(probe.second, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(probe.second, -1) == 22);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.second_done = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  return NULL;
}
static void *resize(void *unused) {
  (void)unused;
  lua_lock(probe.layout);
  luaH_resizearray(probe.layout, probe.table, 4096);
  lua_unlock(probe.layout);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.layout_done = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  return NULL;
}

static int length_method(lua_State *L) {
  lua_pushinteger(L, 88);
  return 1;
}

static void check_length(lua_State *L, int table, lua_Integer expected) {
  require(luaL_loadstring(L, "local t=...; return #t") == LUA_OK);
  lua_pushvalue(L, table);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == expected);
  lua_pop(L, 1);
}

static void check_length_changes(lua_State *L) {
  int i, table;
  lua_createtable(L, 4, 0);
  table = lua_gettop(L);
  for (i = 1; i < 4; i++) {
    lua_pushinteger(L, i);
    lua_rawseti(L, table, i);
  }
  lua_newtable(L);
  lua_rawseti(L, table, 4);
  require(lua_rawlen(L, table) == 4);
  check_length(L, table, 4);
  lua_createtable(L, 0, 2);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_pushcfunction(L, length_method);
  lua_setfield(L, -2, "__len");
  lua_setmetatable(L, table);
  check_length(L, table, 88);
  require(lua_rawlen(L, table) == 4);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawlen(L, table) == 3);
  check_length(L, table, 88);
  lua_pop(L, 1);
}

static void check_writer_groups(lua_State *L) {
  Table *table;
  Value *low, *high;
  LuaTableWriter *a, *b;
  unsigned i, low_group, high_group;
  uint64_t layout;
  int scan;
  lua_createtable(L, 1024, 0);
  table = (Table *)lua_topointer(L, -1);
  lua_pushvalue(L, -1);
  lua_xmove(L, probe.second, 1);
  lua_pop(probe.second, 1);
  lua_lock(L);
  low = getArrVal(table, 0);
  low_group = luaH_writerindex(low) / LUA_TABLE_WRITERS_PER_GROUP;
  for (i = 1; i < table->asize; i++) {
    high = getArrVal(table, i);
    high_group = luaH_writerindex(high) / LUA_TABLE_WRITERS_PER_GROUP;
    if (low_group != high_group)
      break;
  }
  require(i < table->asize);
  if (low_group > high_group) {
    Value *swap = low;
    low = high;
    high = swap;
  }
  layout = table->sequence;
  a = luaH_claimwriter(L, table, low, layout);
  b = luaH_claimwriter(L, table, high, layout);
  require(a != NULL && b != NULL && a != b);
  require(luaH_samelayout(table, layout));
  require(luaH_beginsplit(table, b, high, layout));
  require(!luaH_samelayout(table, layout));
  require(!luaA_tryscan(L, (GCObject *)table));
  luaH_releasewriter(L, table, a);
  /* The first group is idle. The scan still needs the writer in the next
   * group, even after reopening the layout following the earlier attempt. */
  require(!luaA_tryscan(L, (GCObject *)table));
  luaH_releasewriter(L, table, b);
  scan = luaA_tryscan(L, (GCObject *)table);
  require(scan && (table->sequence & LUA_TABLE_WRITER_FLAGS) == 0);
  luaA_endscan(L, (GCObject *)table, scan);
  lua_unlock(L);
  lua_pop(L, 1);
}

static void check_packed_transition(lua_State *L) {
  const char *fields[] = {"field-1", "field-2"};
  LuaRecordStorage *backing = NULL;
  require(
      luaL_dostring(
          L,
          "return {['field-1']=1, ['field-2']=2, sibling=3, floating=0.0}") ==
      LUA_OK);
  probe.table = (Table *)lua_topointer(L, 1);
  probe.hash = probe.graph = 1;
  probe.first = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, probe.first, 1);
  for (unsigned i = 0; i < 2; ++i) {
    struct timespec deadline;
    pthread_t owner;
    probe.entered = probe.release = 0;
    require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 10;
    require(pthread_create(&owner, NULL, first, (void *)fields[i]) == 0);
    require(pthread_mutex_lock(&probe.mutex) == 0);
    while (!probe.entered)
      require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
              0);
    require(pthread_mutex_unlock(&probe.mutex) == 0);

    /* The record owner is inserting a GC edge. An unrelated scalar store
     * must still complete, both before and after backing is installed. */
    lua_pushnumber(L, -0.0);
    lua_setfield(L, 1, "floating");
    require(lua_getfield(L, 1, "floating") == LUA_TNUMBER);
    require(!lua_isinteger(L, -1) && lua_tonumber(L, -1) == 0.0 &&
            signbit(lua_tonumber(L, -1)));
    lua_pop(L, 1);
    lua_pushinteger(L, 42 + i);
    lua_setfield(L, 1, "sibling");
    require(lua_getfield(L, 1, "sibling") == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 42 + i);
    lua_pop(L, 1);
    require(pthread_mutex_lock(&probe.mutex) == 0);
    probe.release = 1;
    require(pthread_cond_broadcast(&probe.changed) == 0);
    require(pthread_mutex_unlock(&probe.mutex) == 0);
    require(pthread_join(owner, NULL) == 0);

    if (i == 0)
      backing = luaH_recordbacking(probe.table->arraydata);
    require(backing != NULL &&
            luaH_recordbacking(probe.table->arraydata) == backing);
    require(luaH_inlinerecordvalues(probe.table)[i].bits == LUA_RECORD_FROZEN);
    require(luaH_recordtag(backing->tags, 2) == LUA_RECORD_PACKED);
    require(luaH_recordtag(backing->tags, 3) == LUA_RECORD_FLOAT);
  }
  /* Replace a widened field through the other stack. A later conversion
   * must copy the new edge and preserve the untouched sibling. */
  lua_pushinteger(L, LUA_MAXINTEGER);
  lua_setfield(L, 1, fields[0]);
  require(lua_getfield(L, 1, fields[0]) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == LUA_MAXINTEGER);
  lua_pop(L, 1);
  /* Age the shared receiver, then replace the edge twice before the
   * next collection. The second child is reachable only through it. */
  lua_gc(L, LUA_GCCOLLECT);
  for (int value = 56; value <= 57; value++) {
    lua_createtable(L, 1, 0);
    lua_pushinteger(L, value);
    lua_rawseti(L, -2, 1);
    lua_setfield(L, 1, fields[0]);
  }
  for (int step = 0; step < 2; step++) {
    lua_gc(L, LUA_GCSTEP, (size_t)0);
    require(lua_getfield(probe.first, 1, fields[0]) == LUA_TTABLE);
    require(lua_rawgeti(probe.first, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(probe.first, -1) == 57);
    lua_pop(probe.first, 2);
  }
  lua_pushinteger(L, 33);
  lua_rawseti(L, 1, 1); /* retire the general record as it grows */
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 0; i < 2; ++i) {
    require(lua_getfield(L, 1, fields[i]) == LUA_TTABLE);
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER &&
            lua_tointeger(L, -1) == (i == 0 ? 57 : 11));
    lua_pop(L, 2);
  }
  require(lua_getfield(L, 1, "sibling") == LUA_TNUMBER &&
          lua_tointeger(L, -1) == 43);
  require(lua_getfield(L, 1, "floating") == LUA_TNUMBER);
  require(!lua_isinteger(L, -1) && lua_tonumber(L, -1) == 0.0 &&
          signbit(lua_tonumber(L, -1)));
}

typedef struct {
  lua_State *state;
  pthread_barrier_t *resize;
  lua_Integer number;
  int graph;
} BackedWriter;

static void check_backed_value(lua_State *L, int graph) {
  int type = lua_getfield(L, 1, "field");
  if (graph && type == LUA_TTABLE) {
    require(lua_rawequal(L, 2, -1));
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 7);
    lua_pop(L, 1);
  } else {
    require(type == LUA_TNUMBER);
    if (lua_isinteger(L, -1)) {
      lua_Integer number = lua_tointeger(L, -1);
      require(number == LUA_MAXINTEGER || number == LUA_MININTEGER);
    } else {
      lua_Number number = lua_tonumber(L, -1);
      require(number == 0.0 && signbit(number));
    }
  }
  lua_pop(L, 1);
}

static void *backed_writer(void *argument) {
  BackedWriter *writer = argument;
  lua_State *L = writer->state;
  for (unsigned i = 0; i < 4096; ++i) {
    if (i % 3 == 0)
      lua_pushinteger(L, writer->number);
    else if (i % 3 == 1 || !writer->graph)
      lua_pushnumber(L, -0.0);
    else
      lua_pushvalue(L, 2);
    lua_setfield(L, 1, "field");
    check_backed_value(L, writer->graph);
    if (i == 2047) {
      int result = pthread_barrier_wait(writer->resize);
      require(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
    }
  }
  return NULL;
}

static void check_backed_transition(lua_State *L, int graph) {
  pthread_t threads[2];
  pthread_barrier_t resize;
  BackedWriter writers[2];
  const Table *table;
  uint64_t layout;
  int result;
  require(luaL_dostring(L, "return {field=0, sibling=42}") == LUA_OK);
  table = lua_topointer(L, 1);
  lua_createtable(L, 1, 0);
  lua_pushinteger(L, 7);
  lua_rawseti(L, 2, 1);
  require(pthread_barrier_init(&resize, NULL, 3) == 0);
  for (unsigned i = 0; i < 2; ++i) {
    lua_State *state = lua_newthread(L);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_xmove(L, state, 2);
    writers[i] = (BackedWriter){
        state, &resize, i == 0 ? LUA_MININTEGER : LUA_MAXINTEGER, graph};
  }
  lua_pushinteger(L, LUA_MAXINTEGER);
  lua_setfield(L, 1, "field");
  require(luaH_recordbacking(table->arraydata) != NULL);
  layout = table->sequence;
  lua_pushnumber(L, -0.0);
  lua_setfield(L, 1, "field");
  require(table->sequence == layout && !(layout & LUA_TABLE_WRITER_FLAGS));
  check_backed_value(L, graph);
  for (unsigned i = 0; i < 2; ++i)
    require(pthread_create(&threads[i], NULL, backed_writer, &writers[i]) == 0);
  result = pthread_barrier_wait(&resize);
  require(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
  lua_gc(L, LUA_GCSTEP, (size_t)0);
  lua_pushinteger(L, 17);
  lua_rawseti(L, 1, 1);
  for (unsigned i = 0; i < 2; ++i)
    require(pthread_join(threads[i], NULL) == 0);
  require(pthread_barrier_destroy(&resize) == 0);
  require(luaH_recordshape(table->node) == 0);
  lua_gc(L, LUA_GCCOLLECT);
  check_backed_value(L, graph);
  require(lua_getfield(L, 1, "sibling") == LUA_TNUMBER &&
          lua_tointeger(L, -1) == 42);
  require(lua_rawgeti(L, 1, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 17);
}

static int reinsert_newindex(lua_State *L) {
  require(lua_type(L, 1) == LUA_TTABLE && lua_type(L, 2) == LUA_TSTRING);
  require(lua_tointeger(L, 3) == 41);
  lua_pushvalue(L, 2);
  lua_pushinteger(L, 42);
  lua_rawset(L, 1);
  return 0;
}

static void *reinsert_writer(void *argument) {
  lua_State *L = argument;
  for (unsigned i = 0; i < 1024; ++i) {
    int type;
    lua_pushnil(L);
    lua_setfield(L, 1, "turnover");
    lua_pushinteger(L, 42);
    lua_setfield(L, 1, "turnover");
    type = lua_getfield(L, 1, "turnover");
    require(type == LUA_TNIL ||
            (type == LUA_TNUMBER && lua_tointeger(L, -1) == 42));
    lua_pop(L, 1);
  }
  return NULL;
}

static void check_hash_reinsert(lua_State *L) {
  lua_State *first, *second;
  pthread_t a, b;
  Table *table;
  Node *image;
  uint64_t layout;
  TString *key;
  const TValue *slot;
  unsigned mask, bucket, seen = 0;
  char sibling[32];
  lua_createtable(L, 0, 64);
  table = (Table *)lua_topointer(L, 1);
  mask = sizenode(table) - 1;
  lua_pushliteral(L, "turnover");
  key = tsvalue(s2v(L->top.p - 1));
  bucket = key->hash & mask;
  for (unsigned i = 0;; ++i) {
    snprintf(sibling, sizeof(sibling), "sibling-%u", i);
    lua_pushstring(L, sibling);
    unsigned candidate = tsvalue(s2v(L->top.p - 1))->hash & mask;
    lua_pop(L, 1);
    if (candidate == bucket)
      break;
    require(i < 10000);
  }
  lua_pushinteger(L, 17);
  lua_setfield(L, 1, "turnover");
  lua_pushinteger(L, 23);
  lua_setfield(L, 1, sibling);
  first = lua_newthread(L);
  second = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, first, 1);
  lua_pushvalue(L, 1);
  lua_xmove(L, second, 1);
  lua_pushinteger(L, 17);
  lua_setfield(L, 1, "turnover");
  image = table->node;
  slot = luaH_shortslot(image + bucket, key);
  require(ttisinteger(slot) && ivalue(slot) == 17);
  lua_pushnil(L);
  lua_setfield(L, 1, "turnover");
  require(lua_getfield(first, 1, "turnover") == LUA_TNIL);
  lua_pop(first, 1);
  /* A traversal can resume at the deleted key while the other colliding
   * entry remains live. Reusing the key keeps the same hash layout. */
  lua_pushvalue(L, 2);
  if (lua_next(L, 1)) {
    require(lua_tointeger(L, -1) == 23);
    lua_pop(L, 2);
  }
  layout = table->sequence;
  lua_createtable(L, 1, 0);
  lua_pushinteger(L, 42);
  lua_rawseti(L, -2, 1);
  lua_setfield(L, 1, "turnover");
  require(table->node == image && luaH_samelayout(table, layout));
  require(luaH_shortslot(image + bucket, key) == slot);
  require(lua_getfield(first, 1, "turnover") == LUA_TTABLE);
  require(lua_rawgeti(first, -1, 1) == LUA_TNUMBER &&
          lua_tointeger(first, -1) == 42);
  lua_pop(first, 2);

  lua_pushnil(L);
  lua_setfield(L, 1, "turnover");
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, reinsert_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_setmetatable(L, 1);
  lua_pushinteger(L, 41);
  lua_setfield(L, 1, "turnover");
  require(lua_getfield(first, 1, "turnover") == LUA_TNUMBER &&
          lua_tointeger(first, -1) == 42);
  lua_pop(first, 1);
  lua_pushnil(L);
  lua_setmetatable(L, 1);

  require(pthread_create(&a, NULL, reinsert_writer, first) == 0);
  require(pthread_create(&b, NULL, reinsert_writer, second) == 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(pthread_join(a, NULL) == 0 && pthread_join(b, NULL) == 0);
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushnil(L);
  while (lua_next(L, 1)) {
    require(++seen <= 2);
    lua_pop(L, 1);
  }
  require(seen == 2);
  require(lua_getfield(L, 1, sibling) == LUA_TNUMBER &&
          lua_tointeger(L, -1) == 23);
  lua_pop(L, 1);
  require(lua_getfield(L, 1, "turnover") == LUA_TNUMBER &&
          lua_tointeger(L, -1) == 42);
}

static void check_atomic_hash(lua_State *L) {
  struct timespec deadline;
  pthread_t writer;
  TString *name;
  Node *image;
  int scan;
#if UINTPTR_MAX > UINT32_MAX
  {
    uintptr_t limit = UINT64_C(1) << 48;
    TValue value, unpacked;
    uint64_t word;
    /* Exercise the address encoding without depending on the allocator's
     * choice of virtual addresses. Neither pointer is dereferenced. */
    val_(&value).gc = (GCObject *)(limit - 8);
    settt_(&value, ctb(LUA_VTABLE));
    word = luaH_packhash(&value, 0);
    require(word != 0);
    luaH_unpackhash(word, &unpacked);
    require(ttistable(&unpacked) && gcvalue(&unpacked) == gcvalue(&value));
    val_(&value).gc = (GCObject *)limit;
    require(luaH_packhash(&value, 0) == 0);
  }
#endif
  lua_createtable(L, 0, 64);
  probe.table = (Table *)lua_topointer(L, 1);
  lua_pushboolean(L, 0);
  lua_setfield(L, 1, "field-1");
  lua_pushliteral(L, "field-1");
  name = tsvalue(s2v(L->top.p - 1));
  lua_pop(L, 1);
  probe.first = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, probe.first, 1);
  lua_pushboolean(L, 0);
  lua_setfield(L, 1, "field-1");
  lua_pushboolean(L, 0);
  lua_setfield(L, 1, "field-1");
  image = probe.table->node;
  require(image->u.hashflags & LUA_HASH_CELLS);
  probe.atomic_cell = luaH_hashcell(
      image,
      (const Node *)luaH_shortslot(luaH_shortposition(image, name), name));
  require((probe.atomic_cell->word & LUA_HASH_CELL_TAG) == LUA_VFALSE);
  probe.atomic_cell->word =
      LUA_HASH_CELL_EPOCH - LUA_HASH_CELL_STEP + LUA_VFALSE;
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 10;
  require(pthread_create(&writer, NULL, first, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.entered)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(lua_getfield(L, 1, "field-1") == LUA_TBOOLEAN);
  require(!lua_toboolean(L, -1));
  lua_pop(L, 1);
  /* A pending compare neither owns a writer row nor delays the collector
   * or the replacement of the layout containing its original address. */
  lua_lock(L);
  scan = luaA_tryscan(L, obj2gco(probe.table));
  require(scan != 0);
  require((probe.atomic_cell->word & LUA_HASH_CELL_EPOCH) ==
          LUA_HASH_CELL_EPOCH);
  luaA_endscan(L, obj2gco(probe.table), scan);
  luaH_resizearray(L, probe.table, 32);
  require(probe.table->node != image);
  lua_unlock(L);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.release = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_join(writer, NULL) == 0);
  require(probe.rejected);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_getfield(L, 1, "field-1") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 11);
  lua_pop(L, 1);
  lua_pushinteger(L, LUA_MININTEGER);
  lua_setfield(L, 1, "field-1");
  require(lua_getfield(probe.first, 1, "field-1") == LUA_TNUMBER);
  require(lua_tointeger(probe.first, -1) == LUA_MININTEGER);
  lua_pop(probe.first, 1);

  /* An already shared young table still needs a remembered edge when it
   * replaces a scalar in an active cell of the old receiver. */
  lua_pushboolean(L, 0);
  lua_setfield(L, 1, "field-1");
  lua_newtable(L);
  lua_pushinteger(L, 42);
  lua_rawseti(L, -2, 1);
  lua_lock(L);
  GCObject *child = gcvalue(s2v(L->top.p - 1));
  luaA_share(L, child);
  require(!luaC_tracing(L));
  if (luaC_kind(G(L)) == KGC_GENMINOR)
    require(isold(obj2gco(probe.table)) && !isold(child));
  lua_unlock(L);
  lua_setfield(L, 1, "field-1");
  if (luaC_kind(G(L)) == KGC_GENMINOR)
    require(getage(obj2gco(probe.table)) == G_TOUCHED1);
  lua_gc(L, LUA_GCSTEP, (size_t)0);
  require(lua_getfield(probe.first, 1, "field-1") == LUA_TTABLE);
  require(lua_rawgeti(probe.first, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(probe.first, -1) == 42);
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  pthread_t a, b, c;
  struct timespec deadline;
  unsigned i;
  int backed, changes_tag;
  require(argc == 3 && L != NULL);
  probe.record = strstr(argv[2], "record") != NULL;
  probe.hash = probe.record || strstr(argv[2], "hash") != NULL;
  probe.graph = strstr(argv[2], "graph") != NULL;
  probe.deleting = strcmp(argv[2], "hash_delete") == 0;
  changes_tag = probe.graph || probe.deleting;
  backed = strstr(argv[2], "backed") != NULL;
  probe.collision = strcmp(argv[2], "collision") == 0;
  probe.length = strcmp(argv[2], "length") == 0;
  probe.second_key = 2;
  probe.second_parent = 1;
  lua_gc(L, strcmp(argv[1], "generational") == 0 ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  if (strcmp(argv[2], "hash_reinsert") == 0 ||
      strcmp(argv[2], "hash_atomic") == 0) {
    if (strcmp(argv[2], "hash_atomic") == 0)
      check_atomic_hash(L);
    else
      check_hash_reinsert(L);
    lua_close(L);
    require(pthread_cond_destroy(&probe.changed) == 0);
    require(pthread_mutex_destroy(&probe.mutex) == 0);
    return 0;
  }
  if (backed || strcmp(argv[2], "record_packed") == 0) {
    if (backed)
      check_backed_transition(L, probe.graph);
    else
      check_packed_transition(L);
    lua_close(L);
    require(pthread_cond_destroy(&probe.changed) == 0);
    require(pthread_mutex_destroy(&probe.mutex) == 0);
    return 0;
  }
  if (probe.record) {
    require(
        luaL_loadstring(
            L, "local n=...; return {['field-1']=n, ['field-2']=n, spare=0}") ==
        LUA_OK);
    lua_pushinteger(L, LUA_MININTEGER);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    require(luaH_recordshape(((Table *)lua_topointer(L, 1))->node) != 0);
    snprintf(probe.hash_second, sizeof(probe.hash_second), "field-2");
  } else
    lua_createtable(L, probe.hash ? 0 : 1024, probe.hash ? 64 : 0);
  /* A metatable keeps the ordinary row protocol for short keys. */
  if (probe.hash && !probe.record) {
    lua_newtable(L);
    lua_setmetatable(L, -2);
  }
  probe.table = (Table *)lua_topointer(L, 1);
  for (i = 1; !probe.record && i <= (probe.hash ? 1U : 1024U); i++) {
    char key[32];
    /* Exercise the general array's writer rows with a full-width value. */
    lua_pushinteger(L, !probe.hash && i == 1024 ? LUA_MININTEGER : 0);
    if (probe.hash) {
      snprintf(key, sizeof(key), "field-%u", i);
      lua_setfield(L, 1, key);
    } else
      lua_rawseti(L, 1, i);
  }
  if (probe.length)
    require(lua_rawlen(L, 1) == 1024);
  if (probe.hash && !probe.record) {
    const TValue *a;
    unsigned bucket, mask = sizenode(probe.table) - 1;
    lua_pushliteral(L, "field-1");
    bucket = tsvalue(s2v(L->top.p - 1))->hash & mask;
    a = luaH_shortslot(probe.table->node + bucket, tsvalue(s2v(L->top.p - 1)));
    probe.first_slot = (unsigned)((const Node *)a - probe.table->node);
    lua_pop(L, 1);
    for (i = 2; i <= 10000; i++) {
      const TValue *b;
      lua_pushfstring(L, "field-%d", (int)i);
      if ((tsvalue(s2v(L->top.p - 1))->hash & mask) != bucket) {
        lua_pop(L, 1);
        continue;
      }
      /* Force B behind A in the same hash chain. A's busy value must not
       * prevent a lookup from reaching a different, valid B value. */
      lua_pushinteger(L, 0);
      lua_rawset(L, 1);
      lua_pushfstring(L, "field-%d", (int)i);
      b = luaH_shortslot(probe.table->node + bucket,
                         tsvalue(s2v(L->top.p - 1)));
      lua_pop(L, 1);
      if (luaH_writer(G(L), &a->value_) != luaH_writer(G(L), &b->value_))
        break;
    }
    require(i <= 10000);
    snprintf(probe.hash_second, sizeof(probe.hash_second), "field-%u", i);
  }
  if (probe.collision) {
    Table *other;
    lua_createtable(L, 4096, 0);
    probe.second_parent = 2;
    other = (Table *)lua_topointer(L, 2);
    for (i = 1; i <= 4096; i++) {
      lua_pushinteger(L, i == 4096 ? LUA_MININTEGER : 0);
      lua_rawseti(L, 2, i);
    }
    for (i = 0; i < 4096; i++)
      if (luaH_writer(G(L), getArrVal(probe.table, 0)) ==
          luaH_writer(G(L), getArrVal(other, i)))
        break;
    require(i < 4096);
    probe.second_key = (lua_Integer)i + 1;
  }
  probe.first = lua_newthread(L);
  probe.second = lua_newthread(L);
  probe.layout = lua_newthread(L);
  for (i = 0; i < 3; i++) {
    lua_State *state = i == 0   ? probe.first
                       : i == 1 ? probe.second
                                : probe.layout;
    lua_pushvalue(L, i == 1 ? probe.second_parent : 1);
    lua_xmove(L, state, 1);
  }
  require(!(probe.table->sequence & LUA_TABLE_WRITER_FLAGS));
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 10;
  require(pthread_create(&a, NULL, first, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.entered)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_create(&b, NULL, second, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.second_done)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(!probe.release);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  if (probe.length) {
    /* The writer is paused in this table. A cached length depends on the
     * layout and the final tag and can finish without taking ownership. */
    require(lua_rawlen(L, 1) == 1024);
    check_length(L, 1, 1024);
  }
  if (!changes_tag) {
    /* A paused same-type store leaves the previous atomic payload readable. */
    require((probe.hash ? lua_getfield(L, 1, "field-1")
                        : lua_rawgeti(L, 1, 1)) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == (probe.record ? LUA_MININTEGER : 0));
    lua_pop(L, 1);
  }
  /* A collector must defer rather than park, and must preserve the activity
   * hint so the next layout owner still waits for this outstanding writer. */
  lua_lock(L);
  {
    GCObject *edges[2];
    unsigned found;
    /* The layout version is still even. The scanner validates a slot only
     * if a writer can change both its tag and payload. */
    require(!(probe.table->sequence & 1));
    require(probe.table->sequence & LUA_TABLE_WRITER_GROUP_MASK);
    require(!!(probe.table->sequence & LUA_TABLE_SPLIT_VALUES) == changes_tag);
    if (probe.record) {
      TValue value;
      uintptr_t image = probe.table->arraydata;
      int read = luaH_readrecord(G(L), probe.table, image, 0, &value,
                                 probe.table->sequence);
      require(read == !probe.graph);
      if (read)
        require(ttisinteger(&value) && ivalue(&value) == LUA_MININTEGER);
      require(luaH_readrecord(G(L), probe.table, image, 1, &value,
                              probe.table->sequence));
      require(probe.graph ? ttistable(&value) : ttisinteger(&value));
    } else {
      found = luaH_tracechunk(changes_tag ? G(L) : NULL, probe.table,
                              probe.first_slot, 1, probe.hash,
                              probe.table->sequence, edges);
      if (changes_tag)
        require(found == UINT_MAX);
      else if (probe.hash) {
        require(found == 1);
        require(edges[0] == gckey(gnode(probe.table, probe.first_slot)));
      } else
        require(found == 0);
    }
  }
  require(!luaA_tryscan(L, (GCObject *)probe.table));
  require(probe.table->sequence & LUA_TABLE_WRITER_GROUP_MASK);
  lua_unlock(L);
  require(pthread_create(&c, NULL, resize, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.layout_waiting && !probe.layout_done)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(!probe.layout_done && (probe.table->sequence & 1));
  probe.release = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_join(a, NULL) == 0 && pthread_join(b, NULL) == 0);
  require(pthread_join(c, NULL) == 0 && probe.layout_done);
  require(!(probe.table->sequence & LUA_TABLE_WRITER_FLAGS));
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  if (probe.deleting) {
    require(lua_getfield(L, 1, "field-1") == LUA_TNIL);
    lua_pop(L, 1);
    lua_pushinteger(L, 11);
    lua_setfield(L, 1, "field-1");
    require(lua_getfield(L, 1, "field-1") == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 11);
    lua_pop(L, 1);
  } else {
    require(
        (probe.hash ? lua_getfield(L, 1, "field-1") : lua_rawgeti(L, 1, 1)) ==
        (probe.graph ? LUA_TTABLE : LUA_TNUMBER));
    if (probe.graph)
      require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 11);
    lua_pop(L, probe.graph ? 2 : 1);
  }
  require((probe.hash
               ? lua_getfield(L, probe.second_parent, probe.hash_second)
               : lua_rawgeti(L, probe.second_parent, probe.second_key)) ==
          (probe.graph ? LUA_TTABLE : LUA_TNUMBER));
  if (probe.graph)
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 22);
  if (probe.length)
    check_length_changes(L);
  check_writer_groups(L);
  lua_close(L);
  require(pthread_cond_destroy(&probe.changed) == 0);
  require(pthread_mutex_destroy(&probe.mutex) == 0);
  return 0;
}
