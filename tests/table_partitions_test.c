#include <lapi.h>
#include <lauxlib.h>
#include <lgc.h>
#include <lstate.h>
#include <ltable.h>
#include <ltableaccess.h>
#include <lualib.h>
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
  lua_State *main, *first, *second, *same, *layout;
  lua_State *preparing;
  Table *table;
  LuaHashPart *first_part;
  lua_Integer denied_key, sparse_key;
  int first_ref, second_ref;
  unsigned deny_count;
  unsigned part, deny_after;
  int entered, release, finished, waiting, part_woken, same_done,
      layout_waiting, layout_done;
} probe = {.mutex = PTHREAD_MUTEX_INITIALIZER,
           .changed = PTHREAD_COND_INITIALIZER};

static void hold_partition(void);

void *__real_luaM_realloc_(lua_State *, void *, size_t, size_t);
void *__wrap_luaM_realloc_(lua_State *L, void *old, size_t bytes, size_t size) {
  if (L == probe.preparing && old == NULL &&
      size ==
          sizeof(LuaHashDirectory) + LUA_ARRAY_SHARDS * sizeof(LuaIntHash *))
    hold_partition();
  if (L == probe.main && old == NULL && size != 0 && probe.deny_after != 0 &&
      --probe.deny_after == 0)
    return NULL;
  return __real_luaM_realloc_(L, old, bytes, size);
}

static void hold_partition(void) {
  require(pthread_mutex_lock(&probe.mutex) == 0);
  if (!probe.entered) {
    probe.entered = 1;
    require(pthread_cond_broadcast(&probe.changed) == 0);
    while (!probe.release)
      require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  }
  require(pthread_mutex_unlock(&probe.mutex) == 0);
}

void __real_luaH_releasepart(lua_State *, Table *, LuaHashPart *);
void __wrap_luaH_releasepart(lua_State *L, Table *table, LuaHashPart *part) {
  if (L == probe.first && table == probe.table && part == probe.first_part)
    hold_partition();
  __real_luaH_releasepart(L, table, part);
}

void __real_luaH_openpart(Table *, LuaHashPart *, LuaPartNotice *);
void __wrap_luaH_openpart(Table *table, LuaHashPart *part,
                          LuaPartNotice *notice) {
  if (probe.first_ref != 0 && table == probe.table && part == probe.first_part)
    hold_partition();
  __real_luaH_openpart(table, part, notice);
}

void __real_luaQ_wait(lua_State *, pthread_mutex_t *, pthread_cond_t *,
                      LuaWaiter **);
void __wrap_luaQ_wait(lua_State *L, pthread_mutex_t *mutex,
                      pthread_cond_t *cond, LuaWaiter **list) {
  if (L == probe.same) {
    require(pthread_mutex_lock(&probe.mutex) == 0);
    if (!probe.waiting) {
      require(mutex != &G(L)->world.mutex);
      require(cond == &probe.first_part->changed);
      require(list == &probe.first_part->waiters);
      probe.waiting = 1;
      require(pthread_cond_broadcast(&probe.changed) == 0);
    }
    require(pthread_mutex_unlock(&probe.mutex) == 0);
  }
  if (L == probe.layout) {
    require(pthread_mutex_lock(&probe.mutex) == 0);
    if (!probe.layout_waiting) {
      require(cond == &G(L)->world.changed);
      require(__atomic_load_n(&probe.table->sequence, __ATOMIC_ACQUIRE) & 1);
      probe.layout_waiting = 1;
      require(pthread_cond_broadcast(&probe.changed) == 0);
    }
    require(pthread_mutex_unlock(&probe.mutex) == 0);
  }
  __real_luaQ_wait(L, mutex, cond, list);
}

void __real_luaQ_wake(pthread_cond_t *, LuaWaiter **);
void __wrap_luaQ_wake(pthread_cond_t *cond, LuaWaiter **list) {
  __real_luaQ_wake(cond, list);
  if (probe.first_part != NULL && cond == &probe.first_part->changed) {
    require(pthread_mutex_lock(&probe.mutex) == 0);
    probe.part_woken = 1;
    require(pthread_cond_broadcast(&probe.changed) == 0);
    require(pthread_mutex_unlock(&probe.mutex) == 0);
  }
}

static unsigned partition(lua_Integer key) { return luaH_inthashpart(key); }

static void put(lua_State *L, lua_Integer key, lua_Integer number) {
  lua_pushinteger(L, number);
  lua_rawseti(L, 1, key);
}

static void check(lua_State *L, lua_Integer key, lua_Integer number) {
  require(lua_rawgeti(L, 1, key) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == number);
  lua_pop(L, 1);
}

/* Keep the coroutine rooted on L until the caller resets its stack. */
static lua_State *share_table(lua_State *L, int index) {
  lua_State *peer = lua_newthread(L);
  lua_pushvalue(L, index);
  lua_xmove(L, peer, 1);
  return peer;
}

static void check_sparse_value(lua_State *L) {
  require(lua_rawgeti(L, 1, probe.sparse_key) == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 8002);
  lua_pop(L, 2);
}

/* The old negative keys qualify for pages even when the insertion that
   exhausts the flat hash belongs to a different storage class. */
static void check_mixed_partition(lua_State *L, int array_key) {
  lua_State *reader;
  const Table *table;
  lua_settop(L, 0);
  lua_createtable(L, 0, 256);
  table = lua_topointer(L, 1);
  reader = share_table(L, 1);
  for (int i = 1; i <= 256; ++i)
    put(L, array_key && i > 128 ? 4096 + i : -i, i);
  require(luaH_hashparts(table) == 1);
  if (array_key)
    put(L, 4096 + 257, 257);
  else {
    lua_pushinteger(L, 257);
    lua_setfield(L, 1, "label");
  }
  require(luaH_hashparts(table) == LUA_HASH_PARTS);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= 256; ++i)
    check(reader, array_key && i > 128 ? 4096 + i : -i, i);
  if (array_key)
    check(reader, 4096 + 257, 257);
  else {
    require(lua_getfield(reader, 1, "label") == LUA_TNUMBER);
    require(lua_tointeger(reader, -1) == 257);
    lua_pop(reader, 1);
  }
}

/* A private compact hash can acquire children both in an integer leaf
   and in a new array block before it is moved to another coroutine. */
static void check_partition_children(lua_State *L) {
  const lua_Integer keys[] = {-1, 1};
  const Table *children[2];
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaE_setdebt(G(L), MAX_LMEM);
  __atomic_store_n(&G(L)->pacer.hard, MAX_LMEM, __ATOMIC_RELAXED);
  lua_unlock(L);
  lua_newtable(L);
  Table *owner = (Table *)lua_topointer(L, 1);
  for (int i = 1; i <= 512; ++i)
    put(L, -i, i);
  require(luaH_hashparts(owner) == LUA_HASH_PARTS);
  for (int i = 0; i < 2; ++i) {
    lua_createtable(L, 1, 0);
    children[i] = lua_topointer(L, -1);
    lua_pushinteger(L, 42 + i);
    lua_rawseti(L, -2, 1);
    lua_rawseti(L, 1, keys[i]);
  }
  require(luaH_partcontains(luaH_partarray(owner, 1), 1));
  for (unsigned i = 0; i < LUA_NURSERY_MIN_TABLES; ++i) {
    lua_newtable(L);
    lua_pop(L, 1);
  }
  lua_lock(L);
  require(luaC_nurserytable(L, owner));
  unsigned before = L->nursery_tables;
  require(before >= LUA_NURSERY_MIN_TABLES + 3);
  luaC_collectnursery(L);
  require(L->nursery_tables == before);
  lua_unlock(L);
  lua_State *reader = share_table(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 2; ++i) {
    require(lua_rawgeti(reader, 1, keys[i]) == LUA_TTABLE);
    require(lua_topointer(reader, -1) == children[i]);
    require(luaA_tableowner(children[i]) == LUA_OBJECT_SHARED);
    require(lua_rawgeti(reader, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(reader, -1) == 42 + i);
    lua_pop(reader, 1);
    lua_pushinteger(reader, 70 + i);
    lua_rawseti(reader, -2, 1);
    lua_pop(reader, 1);
    require(lua_rawgeti(L, 1, keys[i]) == LUA_TTABLE);
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 70 + i);
    lua_pop(L, 2);
  }
}

static void check_prefilled_hash(lua_State *L, lua_Integer step) {
  lua_State *reader;
  Table *table;
  unsigned count = 0;
  lua_settop(L, 0);
  lua_createtable(L, 0, 0);
  table = (Table *)lua_topointer(L, 1);
  for (lua_Integer i = 1; i <= 4096; ++i)
    put(L, -i * step, i);
  require(luaH_hashparts(table) == LUA_HASH_PARTS);
  require(luaH_partintegers(table, partition(-step)) != NULL);
  lua_pushnil(L);
  while (lua_next(L, 1) != 0) {
    lua_Integer key = lua_tointeger(L, -2);
    require(key < 0 && key % step == 0);
    require(lua_tointeger(L, -1) == -key / step);
    lua_pop(L, 1);
    put(L, key, -key / step + 1);
    ++count;
  }
  require(count == 4096);
  /* The directory already exists before the table leaves its owner. */
  require(luaL_loadstring(
              L,
              "local t=...; t.count=0; "
              "for i=1,512 do t.count=t.count+1 end; "
              "assert(t.count==512 and t.missing==nil); "
              "t.__index={answer=42}; assert(setmetatable({},t).answer==42); "
              "t.count=false; assert(t.count==false); "
              "t.count=nil; t.__index=nil; assert(t.count==nil)") == LUA_OK);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  put(L, INT32_MIN, 12);
  put(L, 0, 89);
  reader = share_table(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  for (lua_Integer i = 1; i <= 4096; ++i)
    check(reader, -i * step, i + 1);
  check(reader, INT32_MIN, 12);
  check(reader, 0, 89);
  put(reader, -step, LUA_MAXINTEGER);
  check(L, -step, LUA_MAXINTEGER);
  lua_pop(reader, 1);
}

static int reject_insert(lua_State *L) {
  probe.deny_after = probe.deny_count;
  put(L, probe.denied_key, -probe.denied_key);
  return 0;
}

static void reject_at(lua_State *L, int table, lua_Integer key,
                      unsigned allocation) {
  probe.denied_key = key;
  probe.deny_count = allocation;
  lua_pushcfunction(L, reject_insert);
  lua_pushvalue(L, table);
  require(lua_pcall(L, 1, 0, 0) == LUA_ERRMEM);
  lua_pop(L, 1);
  require(probe.deny_after == 0);
  require(lua_rawgeti(L, table, key) == LUA_TNIL);
  lua_pop(L, 1);
}

static void reject(lua_State *L, lua_Integer key, unsigned allocation) {
  reject_at(L, 1, key, allocation);
}

static void *hold_writer(void *unused) {
  (void)unused;
  put(probe.first, -1, LUA_MAXINTEGER);
  return NULL;
}

static void *contend(void *unused) {
  (void)unused;
  put(probe.same, -1, 7001);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.same_done = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  return NULL;
}

static void *change_metatable(void *unused) {
  (void)unused;
  lua_createtable(probe.layout, 0, 0);
  require(lua_setmetatable(probe.layout, 1));
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.layout_done = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  return NULL;
}

static void *grow_partition(void *unused) {
  lua_Integer key = (lua_Integer)1 << 40;
  const Value *first_block = NULL;
  const LuaPartArray *array;
  unsigned inserted = 0;
  (void)unused;
  /* Update and grow sparse positive keys while another partition is held. */
  put(probe.second, probe.sparse_key, 8001);
  check(probe.second, probe.sparse_key, 8001);
  lua_newtable(probe.second);
  lua_pushinteger(probe.second, 8002);
  lua_rawseti(probe.second, -2, 1);
  lua_rawseti(probe.second, 1, probe.sparse_key);
  check_sparse_value(probe.second);
  while (inserted < 400) {
    if (partition(key) == probe.part) {
      put(probe.second, key, key);
      check(probe.second, key, key);
      ++inserted;
    }
    ++key;
  }
  for (unsigned i = 1; i <= 512; ++i) {
    lua_Integer index = luaH_indexfrompart(probe.part, i);
    put(probe.second, index, i);
    array = luaH_partarray(probe.table, probe.part);
    if (array != NULL && first_block == NULL)
      first_block = array->blocks[0];
  }
  array = luaH_partarray(probe.table, probe.part);
  require(luaH_partcapacity(array) >= 256);
  require(first_block != NULL && array->blocks[0] == first_block);
  for (unsigned i = 1; i <= 512; ++i) {
    lua_Integer index = luaH_indexfrompart(probe.part, i);
    check(probe.second, index, i);
    lua_pushnil(probe.second);
    lua_rawseti(probe.second, 1, index);
  }
  check(probe.second, -1, LUA_MAXINTEGER);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.finished = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  return NULL;
}

static void run(lua_State *L, const char *source) {
  int status = luaL_dostring(L, source);
  if (status != LUA_OK)
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
  require(status == LUA_OK);
}

static void check_dense_parts(lua_State *L) {
  l_mem capacity;
  run(L, "local big=1<<40; "
         "for i=1,8192 do t[i]=i end; assert(rawlen(t)==8192); "
         "for i=1,128 do t[big+i]=-i end; "
         "assert(t[17]==17 and t[big+17.0]==-17 and t[big+129]==nil); "
         "local dense,sparse=0,0; for k,v in pairs(t) do "
         "if type(k)=='number' then "
         "if k>big then assert(v==big-k); sparse=sparse+1 "
         "else assert(k==v); dense=dense+1 end end end; "
         "assert(dense==8192 and sparse==128); "
         "local seen; setmetatable(t,{"
         "__index=function(_,k) assert(k==nil); return 41 end,"
         "__newindex=function(_,k,v) assert(k==nil); seen=v end}); "
         "t[nil]=t[nil]+1; assert(seen==42); "
         "assert(rawget(t,nil)==nil and next(t,nil)==next(t)); "
         "local ok,err=pcall(rawset,t,nil,42); "
         "assert(not ok and err:find('table index is nil',1,true)); "
         "setmetatable(t,nil); "
         "t[2048.0]={42}; collectgarbage('collect'); assert(t[2048][1]==42); "
         "setmetatable(t,{__mode='k'}); "
         "collectgarbage('collect'); assert(t[2048][1]==42); "
         "setmetatable(t,{__mode='v'}); "
         "local keep={84}; t[2047]=keep; "
         "collectgarbage('collect'); collectgarbage('collect'); "
         "assert(t[2048]==nil and t[2047]==keep); "
         "local k=next(t); while k do t[k]=nil; k=next(t,k) end; "
         "assert(next(t)==nil and #t==0)");
  capacity = luaH_arrayslots(probe.table);
  require(capacity >= 4096);
  put(L, 1 << 30, 17);
  check(L, 1 << 30, 17);
  require(luaH_arrayslots(probe.table) == capacity);
}

static void *append_dense_slot(void *state) {
  lua_State *L = state;
  lua_pushinteger(L, 43);
  lua_rawseti(L, -2, 3);
  return NULL;
}

static void check_dense_allocation_failure(lua_State *L) {
  Table *table;
  Node *nodes;
  lua_Integer hash_key = -1, sparse = LUA_MAXINTEGER;
  lua_settop(L, 0);
  lua_createtable(L, 0, 256);
  table = (Table *)lua_topointer(L, 1);
  lua_State *peer = share_table(L, 1);
  /* Give partition one a full hash while leaving its array empty. */
  for (unsigned i = 0; i <= 256; ++i) {
    while (partition(sparse) == 1)
      --sparse;
    put(L, sparse--, i);
  }
  require(luaH_hashparts(table) == LUA_HASH_PARTS);
  while (partition(hash_key) != 1)
    --hash_key;
  put(L, hash_key, 31);
  nodes = luaH_hashnodes(table, 1);
  reject(L, 1, 2);
  require(luaH_arrayslots(table) == 0);
  check(L, hash_key, 31);
  put(L, 1, 42);
  check(L, 1, 42);
  require(luaH_hashnodes(table, 1) == nodes);
  require(luaH_arrayslots(table) == 1);
  require(lua_rawlen(L, 1) == 1);
  check(L, hash_key, 31);
  check(L, sparse + 1, 256);
  {
    const LuaPartArray *array = luaH_partarray(table, 1);
    const LuaPartArray *grown;
    LuaTableWriter *element;
    pthread_t writer;
    /* Growing from one to four slots allocates two blocks. Fail the last
     * allocation after the first block and spare hash are prepared. */
    reject(L, 3, 4);
    require(luaH_partarray(table, 1) == array);
    require(luaH_arrayslots(table) == 1);
    check(L, 1, 42);
    check(L, hash_key, 31);
    lua_gc(L, LUA_GCCOLLECT);
    lua_lock(L);
    array = luaH_partarray(table, 1);
    element = luaH_claimwriter(L, table, arrayval(array->blocks[0], 0),
                               table->sequence);
    require(element != NULL);
    require(pthread_create(&writer, NULL, append_dense_slot, peer) == 0);
    require(pthread_join(writer, NULL) == 0);
    grown = luaH_partarray(table, 1);
    require(grown != array && grown->size == 4 && array->size == 1);
    require(grown->blocks[0] == array->blocks[0]);
    luaH_releasewriter(L, table, element);
    lua_unlock(L);
    check(L, 3, 43);
  }
  /* A constructor hook can make SETLIST target this published receiver. */
  lua_pushvalue(L, 1);
  lua_pushinteger(L, 92);
  lua_newtable(L);
  lua_pushinteger(L, 93);
  lua_rawseti(L, -2, 1);
  lua_lock(L);
  luaH_setlist(L, table, L->top.p - 3, 2, 3);
  lua_unlock(L);
  lua_pop(L, 3);
  lua_gc(L, LUA_GCCOLLECT);
  check(L, 1, 42);
  check(L, 2, 92);
  require(lua_rawgeti(L, 1, 3) == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 93);
  lua_pop(L, 2);
  require(lua_rawlen(L, 1) == 3);
}

static int reject_block_change(lua_State *L) {
  probe.deny_after = 1;
  put(L, probe.denied_key, LUA_MININTEGER);
  return 0;
}

struct retained_integer {
  lua_State *observer;
  Table *table;
  lua_Integer before, after;
  unsigned offset;
  int prefix, loaded, changed;
};

static void *try_saved_integer(void *argument) {
  struct retained_integer *race = argument;
  unsigned offset = race->offset;
  Value *block, *cell;
  lua_Integer expected;
  lua_lock(race->observer);
  if (race->prefix)
    block = luaH_readarray(race->table);
  else {
    block = luaH_partslot(luaH_partarray(race->table, 1), &offset);
    require(luaH_partinteger(block));
  }
  cell =
      race->prefix ? luaH_integercell(block, offset) : arrayval(block, offset);
  expected = luaH_partintload(cell);
  require(expected == race->before);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  race->loaded = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  while (!race->changed)
    require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(!__atomic_compare_exchange_n(&cell->i, &expected, 520, 0,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  require(expected == race->after);
  lua_unlock(race->observer);
  return NULL;
}

static void wait_for_integer(struct retained_integer *race, pthread_t *writer) {
  require(pthread_create(writer, NULL, try_saved_integer, race) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!race->loaded)
    require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
}

static void finish_integer(struct retained_integer *race, pthread_t writer) {
  require(pthread_mutex_lock(&probe.mutex) == 0);
  race->changed = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_join(writer, NULL) == 0);
}

static int redirect_reserved_index(lua_State *L) {
  lua_pushvalue(L, 3);
  lua_rawseti(L, 1, -1);
  return 0;
}

static void check_initial_array_block(lua_State *L, int shared) {
  lua_State *reader = L;
  lua_settop(L, 0);
  lua_newtable(L);
  if (shared) {
    reader = share_table(L, 1);
  }
  lua_gc(L, LUA_GCSTOP);
  require(lua_rawlen(reader, 1) == 0);
  probe.deny_after = 1;
  put(L, 1, 1);
  require(probe.deny_after == 1);
  probe.deny_after = 0;
  /* Failure to grow the inline singleton retains its value and border. */
  reject(L, 2, 1);
  check(reader, 1, 1);
  require(lua_rawlen(reader, 1) == 1);
  put(L, 2, 2);
  probe.deny_after = 1;
  for (int i = 3; i <= LUA_SHARED_INTEGER_ARRAY_MIN; ++i)
    put(L, i, i);
  require(probe.deny_after == 1);
  probe.deny_after = 0;
  require(lua_rawlen(reader, 1) == LUA_SHARED_INTEGER_ARRAY_MIN);
  for (int i = 1; i <= LUA_SHARED_INTEGER_ARRAY_MIN; ++i)
    check(reader, i, i);
  put(L, 2, LUA_MININTEGER);
  check(reader, 2, LUA_MININTEGER);
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  check(reader, 1, 1);
  check(reader, LUA_SHARED_INTEGER_ARRAY_MIN, LUA_SHARED_INTEGER_ARRAY_MIN);
}

static void check_reserved_array_blocks(lua_State *L) {
  const lua_Integer first = 8193, missing = 24577, redirected = 28673;
  lua_settop(L, 0);
  lua_createtable(L, 8, 0);
  lua_State *writer = share_table(L, 1);
  for (int i = 1; i <= 8; ++i)
    put(writer, i, i);
  for (int i = 0; i < 64; ++i)
    put(writer, first + i, i);

  Table *table = (Table *)lua_topointer(L, 1);
  require(luaH_hashparts(table) == 1);
  for (unsigned allocation = 1; allocation <= 3; ++allocation)
    reject_at(L, 1, first + 64, allocation);
  require(luaH_hashparts(table) == 1);
  put(writer, first + 64, 64);
  require(luaH_hashparts(table) == LUA_HASH_PARTS);
  for (int i = 0; i <= 64; ++i)
    check(writer, first + i, i);

  put(L, 65, 65);
  probe.deny_after = 1;
  put(L, 256, 256);
  require(probe.deny_after == 1); /* both keys use the first reserved page */
  probe.deny_after = 0;
  put(writer, 65, LUA_MININTEGER);
  check(L, 65, LUA_MININTEGER);
  check(L, 256, 256);

  reject_at(L, 1, missing, 1);
  put(writer, missing, 85);
  check(L, missing, 85);
  lua_newtable(L);
  lua_pushcfunction(L, redirect_reserved_index);
  lua_setfield(L, -2, "__newindex");
  require(lua_setmetatable(L, 1));
  lua_pushinteger(L, 91);
  lua_seti(L, 1, redirected);
  check(L, -1, 91);
  require(lua_rawgeti(L, 1, redirected) == LUA_TNIL);
  lua_pop(L, 1);

  lua_newtable(writer);
  lua_pushinteger(writer, 99);
  lua_rawseti(writer, -2, 1);
  lua_rawseti(writer, 1, redirected);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, 1, redirected) == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 99);
  lua_pop(L, 2);
  for (int i = 1; i <= 8; ++i)
    check(L, i, i);
  lua_pushvalue(L, 1);
  lua_setglobal(L, "reserved_array");
  run(L, "local seen,n={},0; "
         "for k,v in pairs(reserved_array) do "
         "  assert(not seen[k]); seen[k]=v; n=n+1 end; "
         "assert(n==78 and seen[65]==math.mininteger and seen[256]==256); "
         "assert(not seen[9] and not seen[64] and not seen[257]); "
         "reserved_array=nil");
}

struct array_write {
  lua_State *state;
  lua_Integer key;
};

static void *open_shared_lane(void *argument) {
  struct array_write *write = argument;
  put(write->state, write->key, write->key);
  return NULL;
}

static pthread_t pause_array_writer(struct array_write *write) {
  pthread_t thread;
  struct timespec deadline;
  probe.entered = probe.release = 0;
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 10;
  require(pthread_create(&thread, NULL, open_shared_lane, write) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.entered)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  return thread;
}

static void resume_array_writer(pthread_t thread) {
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.release = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_join(thread, NULL) == 0);
}

static void check_shared_dense_growth(lua_State *L) {
  const int first = LUA_ARRAY_BLOCK + 1, second = 2 * LUA_ARRAY_BLOCK + 1;
  const int third = 3 * LUA_ARRAY_BLOCK + 1, fourth = 4 * LUA_ARRAY_BLOCK + 1;
  LuaHashDirectory *directory;
  Table *table;
  Value *prefix, *old;
  lua_State *writer;
  struct array_write write;
  pthread_t thread;
  lua_settop(L, 0);
  lua_newtable(L);
  table = (Table *)lua_topointer(L, 1);
  writer = share_table(L, 1);
  for (int i = 1; i <= 8; ++i)
    put(L, i, i);
  lua_gc(L, LUA_GCSTOP);
  old = luaH_readarray(table);
  for (unsigned allocation = 1; allocation <= 5; ++allocation) {
    reject(L, first, allocation);
    require(luaH_hashdir(table->node) == NULL && luaH_readarray(table) == old);
    require(lua_rawlen(L, 1) == 8);
  }

  /* A second writer can update the prefix and publish its own tail while
     the first is allocating. A losing preparation keeps both values. */
  probe.preparing = writer;
  write = (struct array_write){writer, first};
  thread = pause_array_writer(&write);
  put(L, 1, 101);
  put(L, second, second);
  directory = luaH_hashdir(table->node);
  prefix = luaH_readarray(table);
  require(directory != NULL && luaH_integerarray(table));
  require(luaH_arrayslots(table) == LUA_ARRAY_STRIPE + LUA_ARRAY_BLOCK);
  resume_array_writer(thread);
  probe.preparing = NULL;
  check(L, 1, 101);
  check(L, first, first);
  check(L, second, second);
  put(L, 1, 1);

  /* A failed page or lane allocation leaves the same published prefix. */
  reject(L, third, 1);
  reject(L, third, 2);
  require(luaH_arrayslots(table) == LUA_ARRAY_STRIPE + 2 * LUA_ARRAY_BLOCK);
  require(luaH_hashdir(table->node) == directory &&
          luaH_readarray(table) == prefix);

  /* A writer retains its lane through publication. A second lane must
     still be able to open its first page and publish a value. */
  probe.first = writer;
  probe.table = table;
  probe.first_part = luaH_part(directory, 4);
  write.key = third;
  thread = pause_array_writer(&write);
  put(L, fourth, fourth);
  check(L, fourth, fourth);
  resume_array_writer(thread);
  probe.first_part = NULL;
  probe.table = NULL;
  probe.first = NULL;
  lua_gc(L, LUA_GCRESTART);
  check(L, third, third);
  for (int i = 9; i < fourth; ++i)
    put(L, i, i);
  require(luaH_hashdir(table->node) == directory &&
          luaH_readarray(table) == prefix);
  require(luaH_arrayslots(table) == LUA_ARRAY_STRIPE + 5 * LUA_ARRAY_BLOCK);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawlen(writer, 1) == (lua_Unsigned)fourth);
  lua_pushvalue(L, 1);
  lua_setglobal(L, "shared_dense_growth");
  run(L, "local t=shared_dense_growth; local count=0; "
         "for k,v in pairs(t) do assert(v==k); count=count+1 end; "
         "assert(count==#t and count==1025); shared_dense_growth=nil");
}

static void check_integer_blocks(lua_State *L) {
  const lua_Integer key = luaH_indexfrompart(1, 260);
  const lua_Integer other = luaH_indexfrompart(1, 515);
  const LuaPartArray *array;
  Table *table;
  Value *integers, *next_block;
  unsigned offset = 259, next_offset = 514;
  TValue index, value;
  LuaTableWriter *row;
  struct retained_integer race = {
      .before = LUA_MAXINTEGER, .after = LUA_PART_FROZEN, .offset = 259};
  pthread_t writer;
  lua_settop(L, 0);
  lua_createtable(L, 0, 256);
  race.observer = share_table(L, 1);
  lua_pop(race.observer, 1);
  for (int i = 1; i <= 257; ++i)
    put(L, -i, i);
  for (unsigned i = 1; i <= 520; ++i)
    put(L, luaH_indexfrompart(1, i), i);
  table = (Table *)lua_topointer(L, 1);
  array = luaH_partarray(table, 1);
  integers = luaH_partslot(array, &offset);
  next_block = luaH_partslot(array, &next_offset);
  require(luaH_partinteger(integers) && luaH_partinteger(next_block));

  lua_lock(L);
  row = luaH_claimwriter(L, table, arrayval(integers, offset), table->sequence);
  require(row != NULL);
  setivalue(&index, key);
  setivalue(&value, LUA_MAXINTEGER);
  require(luaH_tryset(L, table, &index, &value, 1));
  luaH_releasewriter(L, table, row);
  lua_unlock(L);
  check(L, key, LUA_MAXINTEGER);

  probe.denied_key = key;
  lua_pushcfunction(L, reject_block_change);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 0, 0) == LUA_ERRMEM);
  lua_pop(L, 1);
  require(probe.deny_after == 0);
  check(L, key, LUA_MAXINTEGER);

  lua_gc(L, LUA_GCSTOP);
  race.table = table;
  wait_for_integer(&race, &writer);
  put(L, key, LUA_MININTEGER);
  finish_integer(&race, writer);
  lua_gc(L, LUA_GCRESTART);
  check(L, key, LUA_MININTEGER);
  offset = 259;
  require(!luaH_partinteger(luaH_partslot(array, &offset)));
  next_offset = 514;
  require(luaH_partslot(array, &next_offset) == next_block);
  check(L, other, 515);

  lua_createtable(L, 0, 1);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  require(lua_setmetatable(L, 1));
  lua_newtable(L);
  lua_rawseti(L, 1, other);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, 1, other) == LUA_TNIL);
  lua_pop(L, 1);
  check(L, key, LUA_MININTEGER);
}

static void check_integer_block_presence(lua_State *L) {
  const lua_Integer hole = luaH_indexfrompart(1, 260);
  unsigned offset = 259;
  Value *block;
  LuaTableWriter *row;
  TValue key, value;
  struct retained_integer race = {
      .before = LUA_PART_EMPTY, .after = LUA_ARRAY_SEALED, .offset = 259};
  pthread_t writer;
  lua_settop(L, 0);
  lua_createtable(L, 0, 256);
  race.observer = share_table(L, 1);
  for (int i = 1; i <= 257; ++i)
    put(L, -i, i);
  for (unsigned i = 1; i <= 512; ++i)
    if (i != 260)
      put(L, luaH_indexfrompart(1, i), i);
  race.table = (Table *)lua_topointer(L, 1);
  block = luaH_partslot(luaH_partarray(race.table, 1), &offset);
  require(luaH_partinteger(block));

  lua_lock(L);
  row = luaH_claimwriter(L, race.table, arrayval(block, offset),
                         race.table->sequence);
  require(row != NULL);
  setivalue(&key, hole);
  setivalue(&value, 260);
  require(luaH_tryset(L, race.table, &key, &value, 0));
  luaH_releasewriter(L, race.table, row);
  lua_unlock(L);
  check(L, hole, 260);
  lua_pushnil(L);
  lua_rawseti(L, 1, hole);

  lua_gc(L, LUA_GCSTOP);
  wait_for_integer(&race, &writer);
  lua_newtable(L);
  require(lua_setmetatable(L, 1));
  finish_integer(&race, writer);
  lua_gc(L, LUA_GCRESTART);
  put(L, luaH_indexfrompart(1, 513), 513);
  offset = 513;
  block = luaH_partslot(luaH_partarray(race.table, 1), &offset);
  require(luaH_partinteger(block));
  require(luaH_partintload(arrayval(block, offset)) == LUA_ARRAY_SEALED);

  require(luaL_loadstring(
              L,
              "local t,hole,first,fresh=...; local calls=0; "
              "setmetatable(t,{__newindex=function(o,k,v) "
              "  calls=calls+1; rawset(o,k,v+1) end}); "
              "assert(rawget(t,hole)==nil); "
              "for k in pairs(t) do assert(k~=hole) end; "
              "local key=hole+0.0; t[key]=10; "
              "assert(t[hole]==11 and calls==1); "
              "t[hole]=nil; t[hole]=20; assert(t[hole]==21 and calls==2); "
              "assert(t[first]==513); "
              "t[fresh]=30; assert(t[fresh]==31 and calls==3); "
              "t[hole]=nil; setmetatable(t,nil); t[hole]=40; "
              "t[fresh]=math.mininteger+2; collectgarbage('collect'); "
              "assert(t[hole]==40 and t[fresh]==math.mininteger+2)") == LUA_OK);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, hole);
  lua_pushinteger(L, luaH_indexfrompart(1, 513));
  lua_pushinteger(L, luaH_indexfrompart(1, 514));
  require(lua_pcall(L, 4, 0, 0) == LUA_OK);
}

static void check_integer_image_growth(lua_State *L, int moves_table_value) {
  const lua_Integer far_key = (lua_Integer)1 << 40;
  Table *table;
  lua_State *observer;
  lua_settop(L, 0);
  lua_createtable(L, 64, 2);
  table = (Table *)lua_topointer(L, 1);
  for (int i = 1; i <= 20; ++i)
    put(L, i, i);
  observer = share_table(L, 1);
  require(!luaH_integerarray(table));
  for (int i = 21; i <= 45; ++i)
    put(L, i, i);
  lua_createtable(L, 1, 0);
  lua_pushinteger(L, 100);
  lua_rawseti(L, -2, 1);
  lua_rawseti(L, 1, far_key);
  if (moves_table_value) {
    lua_createtable(L, 1, 0);
    lua_pushinteger(L, 66);
    lua_rawseti(L, -2, 1);
    lua_rawseti(L, 1, 66);
  } else
    put(L, 66, 66);
  require(table->asize == 64);
  put(L, 65, 65);
  require(table->asize >= 66);
  require(luaH_integerarray(table) == !moves_table_value);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= 45; ++i)
    check(observer, i, i);
  require(lua_rawgeti(observer, 1, 64) == LUA_TNIL);
  lua_pop(observer, 1);
  check(observer, 65, 65);
  if (moves_table_value) {
    require(lua_rawgeti(observer, 1, 66) == LUA_TTABLE);
    require(lua_rawgeti(observer, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(observer, -1) == 66);
    lua_pop(observer, 2);
  } else
    check(observer, 66, 66);
  require(lua_rawgeti(observer, 1, far_key) == LUA_TTABLE);
  require(lua_rawgeti(observer, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(observer, -1) == 100);
  lua_pop(observer, 2);
}

static void check_sparse_array_blocks(lua_State *L) {
  const unsigned start = 20 * LUA_PART_BLOCK_SIZE;
  const lua_Integer trigger = luaH_indexfrompart(1, start + LUA_PART_GROW_RUN);
  const lua_Integer edge = luaH_indexfrompart(1, start + 1);
  const lua_Integer next =
      luaH_indexfrompart(1, start + LUA_PART_BLOCK_SIZE + 1);
  const LuaPartArray *directory;
  Value *first, *second;
  Table *table;
  lua_State *observer;
  unsigned offset;
  lua_settop(L, 0);
  lua_createtable(L, 0, 256);
  table = (Table *)lua_topointer(L, 1);
  observer = share_table(L, 1);
  for (int i = 1; i <= 257; ++i)
    put(L, -i, i);
  for (unsigned i = 1; i < LUA_PART_GROW_RUN; ++i)
    put(L, luaH_indexfrompart(1, start + i), i);
  directory = luaH_partarray(table, 1);
  require(!luaH_partcontains(directory, start + 1));
  reject(L, trigger, 1);
  reject(L, trigger, 2);
  require(luaH_partarray(table, 1) == directory);
  for (unsigned i = 1; i < LUA_PART_GROW_RUN; ++i)
    check(observer, luaH_indexfrompart(1, start + i), i);

  for (unsigned i = LUA_PART_GROW_RUN; i <= LUA_PART_BLOCK_SIZE; ++i)
    put(L, luaH_indexfrompart(1, start + i), i);
  directory = luaH_partarray(table, 1);
  offset = start;
  first = luaH_partslot(directory, &offset);
  require(first != NULL && luaH_partinteger(first) && offset == 0);
  require(luaH_partslots(directory) == LUA_PART_BLOCK_SIZE);
  require(!luaH_partcontains(directory, 1));
  lua_newtable(L);
  require(lua_setmetatable(L, 1));
  put(L, next, 999);
  directory = luaH_partarray(table, 1);
  offset = start;
  require(luaH_partslot(directory, &offset) == first);
  offset = start + LUA_PART_BLOCK_SIZE;
  second = luaH_partslot(directory, &offset);
  require(second != NULL && luaH_partinteger(second) && offset == 0);
  require(luaH_partintload(arrayval(second, 1)) == LUA_ARRAY_SEALED);
  require(luaH_partslots(directory) == 2 * LUA_PART_BLOCK_SIZE);
  put(L, 1, 717);
  check(observer, 1, 717);
  for (unsigned i = 1; i <= LUA_PART_BLOCK_SIZE; ++i)
    check(observer, luaH_indexfrompart(1, start + i), i);
  check(observer, next, 999);
  require(lua_rawlen(L, 1) == 1);

  lua_createtable(L, 1, 0);
  lua_pushinteger(L, 917);
  lua_rawseti(L, -2, 1);
  lua_rawseti(L, 1, edge);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(observer, 1, edge) == LUA_TTABLE);
  require(lua_rawgeti(observer, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(observer, -1) == 917);
  lua_pop(observer, 2);
  lua_pushvalue(L, 1);
  lua_setglobal(L, "sparse_array_blocks");
  lua_pushinteger(L, edge);
  lua_setglobal(L, "sparse_array_edge");
  run(L, "local t=sparse_array_blocks; local seen={}; local n=0; "
         "for k,v in pairs(t) do assert(not seen[k]); seen[k]=true; n=n+1 end; "
         "assert(n==515 and seen[1] and seen[sparse_array_edge]); "
         "setmetatable(t,{__mode='v'}); collectgarbage('collect'); "
         "assert(not rawget(t,sparse_array_edge) and #t==1); "
         "local k=sparse_array_edge; t[k]=8; t[k]=nil; "
         "assert(next(t,k)~=k)");
}

static void check_sparse_block_mixed(lua_State *L, int large_hash) {
  unsigned start = (large_hash ? 513 : 20) * LUA_PART_BLOCK_SIZE;
  const lua_Integer first = luaH_indexfrompart(1, start + 1);
  const lua_Integer wide = first + LUA_PART_BLOCK_SIZE - 1;
  Table *table;
  lua_State *reader;
  lua_settop(L, 0);
  lua_createtable(L, 0, 256);
  table = (Table *)lua_topointer(L, 1);
  reader = share_table(L, 1);
  for (int i = 1; i <= 257; ++i)
    put(L, -i, i);
  if (large_hash) {
    for (lua_Integer key = (lua_Integer)1 << 40, inserted = 0; inserted < 512;
         ++key) {
      if (partition(key) == 1) {
        put(L, key, key);
        ++inserted;
      }
    }
  }
  lua_pushliteral(L, "wide");
  lua_rawseti(L, 1, wide);
  for (unsigned i = LUA_PART_GROW_RUN - 1; i != 0; --i)
    put(L, first + i - 1, i);
  put(L, first + LUA_PART_GROW_RUN - 1, LUA_PART_GROW_RUN);
  require(!luaH_partcontains(luaH_partarray(table, 1), start + 1));
  require(lua_rawgeti(reader, 1, wide) == LUA_TSTRING);
  require(strcmp(lua_tostring(reader, -1), "wide") == 0);
  lua_pop(reader, 1);
  put(L, wide, -4);
  for (unsigned i = 2 * LUA_PART_GROW_RUN - 1; i > LUA_PART_GROW_RUN; --i)
    put(L, first + i - 1, i);
  put(L, first + 2 * LUA_PART_GROW_RUN - 1, 2 * LUA_PART_GROW_RUN);
  require(luaH_partcontains(luaH_partarray(table, 1), start + 1));
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 1; i <= 2 * LUA_PART_GROW_RUN; ++i)
    check(reader, first + i - 1, i);
  check(reader, wide, -4);
  require(lua_rawgeti(reader, 1, first + 2 * LUA_PART_GROW_RUN) == LUA_TNIL);
  lua_pop(reader, 1);
}

static void check_stable_array_prefix(lua_State *L) {
  enum { prefix = 2048, last = 8193 };
  Table *table;
  Value *original;
  lua_State *observer;
  lua_settop(L, 0);
  lua_createtable(L, prefix, 0);
  table = (Table *)lua_topointer(L, 1);
  for (int i = 1; i <= prefix; ++i)
    put(L, i, i);
  observer = share_table(L, 1);
  require(luaH_integerarray(table));
  original = luaH_readarray(table);
  reject(L, prefix + 1, 1);
  require(luaH_hashdir(table->node) == NULL);
  require(luaH_readarray(table) == original);
  check(observer, prefix, prefix);
  for (int i = prefix + 1; i <= last; ++i)
    put(observer, i, i);
  require(luaH_hashdir(table->node) != NULL);
  require(luaH_readarray(table) == original && table->asize == prefix);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawlen(L, 1) == last);
  for (int i = 1; i <= last; ++i)
    check(L, i, i);
  put(L, prefix, LUA_MAXINTEGER);
  put(L, prefix + 1, LUA_MININTEGER);
  check(observer, prefix, LUA_MAXINTEGER);
  check(observer, prefix + 1, LUA_MININTEGER);
}

static void check_striped_prefix(lua_State *L) {
  Table *table;
  Value *original, *stripe;
  lua_State *observer;
  lua_settop(L, 0);
  lua_createtable(L, 8, 256);
  table = (Table *)lua_topointer(L, 1);
  for (int i = 1; i <= 8; ++i)
    put(L, i, i);
  put(L, 32, 32);
  observer = share_table(L, 1);
  for (int i = 1; i < 256; ++i)
    put(L, -i, i);
  require(luaH_hashdir(table->node) == NULL && table->asize == 8);
  original = luaH_readarray(table);
  reject(L, -256, 2 + LUA_HASH_SHARDS);
  require(luaH_hashdir(table->node) == NULL &&
          luaH_readarray(table) == original);
  check(observer, 32, 32);
  put(L, -256, 256);
  require(luaH_hashdir(table->node) != NULL);
  require(table->asize == LUA_ARRAY_STRIPE && luaH_integerarray(table));
  stripe = luaH_readarray(table);
  for (unsigned i = 1; i < LUA_ARRAY_LANES; ++i) {
    uintptr_t a = (uintptr_t)luaH_integercell(stripe, i - 1);
    uintptr_t b = (uintptr_t)luaH_integercell(stripe, i);
    require((a >> 6) != (b >> 6));
  }
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= 8; ++i)
    check(observer, i, i);
  for (int i = 1; i <= 256; ++i)
    check(observer, -i, i);
  check(observer, 32, 32);
}

static void check_shared_hash_run(lua_State *L) {
  const lua_Integer start = 1 << 18;
  Table *table;
  lua_State *observer;
  lua_settop(L, 0);
  lua_newtable(L);
  table = (Table *)lua_topointer(L, 1);
  observer = share_table(L, 1);
  for (int i = 1; i <= 512; ++i)
    put(L, start + i * 512, i);
  require(luaH_hashdir(table->node) == NULL);
  for (int i = 1; i <= 4096; ++i)
    put(L, start + i, i);
  require(luaH_hashdir(table->node) != NULL && table->asize == 0);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= 4096; ++i)
    check(observer, start + i, i);
  check(observer, start + 512 * 512, 512);
  require(lua_rawgeti(observer, 1, start) == LUA_TNIL);
  lua_pop(observer, 1);
}

static void check_integer_prefix(lua_State *L) {
  struct retained_integer race = {.before = LUA_MAXINTEGER,
                                  .after = LUA_PART_FROZEN,
                                  .offset = 259,
                                  .prefix = 1};
  const lua_Integer key = 260;
  TValue index, value;
  LuaTableWriter *writer;
  Value *old;
  pthread_t thread;
  lua_settop(L, 0);
  lua_createtable(L, 1024, 0);
  for (unsigned i = 1; i <= 1024; ++i)
    if (i != 64)
      put(L, i, i);
  race.table = (Table *)lua_topointer(L, 1);
  race.observer = share_table(L, 1);
  require(race.table->sequence & LUA_TABLE_INTEGER_ARRAY);
  lua_pushvalue(L, 1);
  lua_setglobal(L, "integer_prefix");
  {
    struct retained_integer seal = {.observer = race.observer,
                                    .table = race.table,
                                    .before = LUA_PART_EMPTY,
                                    .after = LUA_ARRAY_SEALED,
                                    .offset = 63,
                                    .prefix = 1};
    lua_gc(L, LUA_GCSTOP);
    wait_for_integer(&seal, &thread);
    lua_newtable(L);
    require(lua_setmetatable(L, 1));
    finish_integer(&seal, thread);
    lua_gc(L, LUA_GCRESTART);
  }
  run(L, "local t=integer_prefix; local calls=0; "
         "setmetatable(t,{__newindex=function(o,k,v) "
         "  calls=calls+1; rawset(o,k,v+1) end}); "
         "local k=64.0; t[k]=100; assert(t[k]==101 and calls==1); "
         "t[k]=200; assert(t[k]==200 and calls==1); "
         "t[k]=nil; t[k]=300; assert(t[k]==301 and calls==2); "
         "local n=0; for i,v in pairs(t) do "
         "  assert(i==n+1 and v==(i==64 and 301 or i)); n=n+1 end; "
         "assert(n==1024 and rawlen(t)==1024); "
         "t[k]=nil; setmetatable(t,nil); t[k]=64; "
         "assert(t[k]==64 and #t==1024)");
  require(race.table->sequence & LUA_TABLE_INTEGER_ARRAY);

  lua_lock(L);
  old = luaH_array(race.table);
  writer = luaH_claimwriter(L, race.table, luaH_integercell(old, key - 1),
                            race.table->sequence);
  require(writer != NULL);
  setivalue(&index, key);
  setivalue(&value, LUA_MAXINTEGER);
  require(luaH_tryset(L, race.table, &index, &value, 1));
  luaH_releasewriter(L, race.table, writer);
  lua_unlock(L);
  check(L, key, LUA_MAXINTEGER);

  probe.denied_key = key;
  lua_pushcfunction(L, reject_block_change);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 0, 0) == LUA_ERRMEM);
  lua_pop(L, 1);
  require(probe.deny_after == 0 &&
          (race.table->sequence & LUA_TABLE_INTEGER_ARRAY) &&
          luaH_array(race.table) == old);
  check(L, key, LUA_MAXINTEGER);

  lua_gc(L, LUA_GCSTOP);
  wait_for_integer(&race, &thread);
  put(L, key, LUA_MININTEGER);
  finish_integer(&race, thread);
  lua_gc(L, LUA_GCRESTART);
  require(!(race.table->sequence & LUA_TABLE_INTEGER_ARRAY));
  check(L, key, LUA_MININTEGER);
  run(L, "local t=integer_prefix; setmetatable(t,{__mode='v'}); "
         "t[259]={}; collectgarbage('collect'); collectgarbage('collect'); "
         "assert(t[259]==nil and t[258]==258 and t[260]==math.mininteger)");

  lua_createtable(L, 512, 0);
  for (unsigned i = 1; i <= 512; ++i) {
    lua_pushinteger(L, i);
    lua_rawseti(L, 3, i);
  }
  lua_pushvalue(L, 3);
  lua_xmove(L, race.observer, 1);
  lua_pushvalue(L, 3);
  lua_setglobal(L, "integer_prefix");
  require(((Table *)lua_topointer(L, 3))->sequence & LUA_TABLE_INTEGER_ARRAY);
  run(L, "local t=integer_prefix; t[513]=false; assert(rawlen(t)==513); "
         "for i=1,512 do assert(t[i]==i) end; assert(t[513]==false)");
}

static int reject_integer_resize(lua_State *L) {
  Table *table = (Table *)lua_topointer(L, 1);
  probe.deny_after = 1;
  lua_lock(L);
  luaH_resizearray(L, table, table->asize * 2);
  lua_unlock(L);
  return 0;
}

static void check_integer_growth(lua_State *L) {
  Table *table;
  Value *old;
  lua_State *observer;
  lua_settop(L, 0);
  lua_createtable(L, 512, 0);
  table = (Table *)lua_topointer(L, 1);
  for (int i = 1; i <= 300; ++i)
    put(L, i, i);
  observer = share_table(L, 1);
  require(luaH_integerarray(table) && lua_rawlen(L, 1) == 300);
  old = luaH_array(table);
  lua_pushcfunction(L, reject_integer_resize);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 0, 0) == LUA_ERRMEM);
  lua_pop(L, 1);
  require(probe.deny_after == 0 && luaH_array(table) == old &&
          luaH_integerarray(table));
  for (int i = 1; i <= 300; ++i)
    check(L, i, i);
  lua_lock(L);
  luaH_resize(L, table, 128, 256);
  lua_unlock(L);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= 300; ++i)
    check(observer, i, i);
  require(lua_rawlen(L, 1) == 300);

  /* A partial group becomes striped when dense growth extends its backing. */
  enum { prefix = 1073 };
  lua_settop(L, 0);
  lua_createtable(L, prefix, 0);
  for (int i = 1; i <= prefix; ++i)
    put(L, i, i);
  table = (Table *)lua_topointer(L, 1);
  observer = share_table(L, 1);
  require(luaH_integerarray(table));
  old = luaH_readarray(table);
  probe.denied_key = prefix + 1;
  lua_pushvalue(L, 1);
  lua_setglobal(L, "partial_prefix");
  run(L, "local t=partial_prefix; local n=rawlen(t); local sum=0; "
         "for i=1,n do t[i]=t[i]+1 end; "
         "for i=n,1,-1 do sum=sum+t[i]; t[i]=t[i]-1 end; "
         "assert(sum==n*(n+3)//2 and rawlen(t)==n and t[n+1]==nil); "
         "partial_prefix=nil");
  lua_pushcfunction(L, reject_block_change);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 0, 0) == LUA_ERRMEM);
  lua_pop(L, 1);
  require(probe.deny_after == 0 && luaH_readarray(table) == old);
  put(observer, prefix + 1, prefix + 1);
  require(luaH_integerarray(table) && table->asize > prefix);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= prefix + 1; ++i)
    check(L, i, i);
  require(lua_rawlen(L, 1) == prefix + 1);
  require(lua_rawgeti(L, 1, prefix + 2) == LUA_TNIL);
  lua_pop(L, 1);
}

static void check_integer_keys(lua_State *L, int count, lua_Integer stride) {
  int linked = 0;
  Table *table;
  int index;
  lua_newtable(L);
  index = lua_gettop(L);
  lua_pushvalue(L, index);
  lua_xmove(L, probe.second, 1);
  lua_pop(probe.second, 1);
  for (int i = 1; i <= count; ++i) {
    lua_pushinteger(L, i);
    lua_rawseti(L, index, -(lua_Integer)i * stride);
  }
  table = (Table *)lua_topointer(L, index);
  require(luaH_hashparts(table) == LUA_HASH_PARTS);
  if (stride == 1) {
    lua_Integer anchor = -count;
    lua_Integer outlier = -((lua_Integer)1 << 28);
    unsigned lane = partition(anchor);
    LuaIntHash *root = luaH_partintegers(table, lane);
    LuaIntHash *leaf = luaH_intleaf(root, anchor);
    int visited = 0;
    require(root->flags & LUA_INT_DIRECT_DIRECTORY);
    require(leaf != NULL);
    lua_pushnil(L);
    while (lua_next(L, index) != 0) {
      require(lua_tointeger(L, -1) == -lua_tointeger(L, -2));
      lua_pop(L, 1);
      ++visited;
    }
    require(visited == count);

    while (partition(outlier) != lane)
      outlier -= LUA_INT_PAGE_SIZE;
    reject_at(L, index, outlier, 1);
    require(luaH_partintegers(table, lane) == root);
    lua_pushinteger(L, 123);
    lua_rawseti(L, index, outlier);
    root = luaH_partintegers(table, lane);
    require((root->flags & (LUA_INT_DIRECTORY | LUA_INT_DIRECT_DIRECTORY)) ==
            LUA_INT_DIRECTORY);
    require(luaH_intleaf(root, anchor) == leaf);
    lua_gc(L, LUA_GCCOLLECT);
    require(lua_rawgeti(L, index, outlier) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 123);
    lua_pop(L, 1);
  }
  /* A dense shard of regularly spaced keys should avoid long chains. */
  for (unsigned part = 1; part < LUA_HASH_PARTS; ++part) {
    const Node *nodes = luaH_hashnodes(table, part);
    unsigned size = luaH_nodesize(nodes);
    for (unsigned i = 0; i < size; ++i) {
      const Node *node = nodes + i;
      linked += gnext(node) != 0;
      for (unsigned length = 1; gnext(node) != 0; ++length) {
        require(length < 8);
        node += gnext(node);
      }
    }
  }
  /* Partitioning a dense range should leave almost all keys at home. */
  require(stride != 1 || linked <= count / 16);
  for (int i = 1; i <= count; ++i) {
    require(lua_rawgeti(L, index, -(lua_Integer)i * stride) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
  }
  for (int i = 0; i < 512; ++i) {
    lua_Integer key = LUA_MININTEGER + (lua_Integer)i * 0x100000000LL;
    lua_pushinteger(L, i);
    lua_rawseti(L, index, key);
    lua_pushnumber(L, (lua_Number)key);
    require(lua_rawget(L, index) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
}

static void check_sparse_integer_ranges(lua_State *L) {
  const lua_Integer base = (lua_Integer)1 << 40;
  const lua_Integer starts[] = {base + 256, base + 65536, base - 8192,
                                base + ((lua_Integer)1 << 32)};
  enum { count = 1024, ranges = sizeof(starts) / sizeof(starts[0]) };
  lua_newtable(L);
  int index = lua_gettop(L);
  lua_State *writer = share_table(L, index);
  for (int i = 0; i < 256; ++i)
    put(writer, starts[0] + i, i);
  reject_at(L, index, starts[0] + 256, 5);
  reject_at(L, index, starts[0] + 256, 10);
  for (int i = 0; i < 256; ++i)
    check(writer, starts[0] + i, i);
  for (int range = 0; range < ranges; ++range)
    for (int i = 0; i < count; ++i)
      put(writer, starts[range] + i, range * count + i);

  lua_gc(L, LUA_GCCOLLECT);
  for (int range = 0; range < ranges; ++range)
    for (int i = 0; i < count; ++i) {
      lua_pushnumber(L, (lua_Number)(starts[range] + i));
      require(lua_rawget(L, index) == LUA_TNUMBER);
      require(lua_tointeger(L, -1) == range * count + i);
      lua_pop(L, 1);
    }

  lua_Integer distant = base + ((lua_Integer)1 << 24);
  reject_at(L, index, distant, 2);
  put(writer, distant, 101);
  check(writer, distant, 101);
  lua_pushnil(L);
  lua_rawseti(L, index, distant);

  int removed = 0;
  lua_pushnil(L);
  while (lua_next(L, index) != 0) {
    int value = (int)lua_tointeger(L, -1);
    require(value >= 0 && value < ranges * count);
    require(lua_tointeger(L, -2) == starts[value / count] + value % count);
    lua_pop(L, 1);
    lua_pushvalue(L, -1);
    lua_pushnil(L);
    lua_rawset(L, index);
    ++removed;
  }
  require(removed == ranges * count && lua_rawlen(L, index) == 0);
  lua_Integer live = starts[1] + 7, dead = starts[2] + 9;
  lua_newtable(writer);
  lua_pushinteger(writer, 42);
  lua_setfield(writer, -2, "proof");
  lua_rawseti(writer, 1, live);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, index, live) == LUA_TTABLE);
  require(lua_getfield(L, -1, "proof") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  /* The stack keeps one wide value live while another page loses its value. */
  lua_newtable(L);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  require(lua_setmetatable(L, index));
  lua_newtable(writer);
  lua_rawseti(writer, 1, dead);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, index, live) == LUA_TTABLE);
  require(lua_rawequal(L, -1, -2));
  require(lua_rawgeti(L, index, dead) == LUA_TNIL);
  lua_pop(L, 3);
  lua_pushnil(L);
  require(lua_setmetatable(L, index));
  put(writer, dead, 73);
  check(writer, dead, 73);
  lua_settop(L, index - 1);
}

static void check_interleaved_ranges(lua_State *L) {
  const lua_Integer base = ((lua_Integer)1 << 40) + 37;
  for (int groups = 8; groups <= 16; groups += 4) {
    lua_newtable(L);
    int index = lua_gettop(L);
    lua_pushvalue(L, index);
    lua_xmove(L, probe.second, 1);
    lua_pop(probe.second, 1);
    for (int i = 0; i < 256; ++i) {
      for (int j = 0; j < groups; ++j) {
        lua_pushinteger(L, i + j);
        lua_rawseti(L, index, base + j * LUA_INT_RANGE_SIZE + i * 256);
      }
    }
    Table *table = (Table *)lua_topointer(L, index);
    LuaHashDirectory *dir = luaH_hashdir(table->node);
    require(dir != NULL && luaH_intstridehint(dir->intbase, base) != 0);
    /* A mismatched suffix must not disturb surrounding direct ranges. */
    lua_pushinteger(L, 42);
    lua_rawseti(L, index, base + 1);
    lua_gc(L, LUA_GCCOLLECT);
    for (int j = 0; j < groups; ++j) {
      for (int i = 0; i < 256; ++i) {
        lua_rawgeti(L, index, base + j * LUA_INT_RANGE_SIZE + i * 256);
        require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == i + j);
        lua_pop(L, 1);
      }
    }
    lua_rawgeti(L, index, base + 1);
    require(lua_tointeger(L, -1) == 42);
    lua_pop(L, 2);
  }
}

static void check_isolated_integer_ranges(lua_State *L) {
  const lua_Integer base = ((lua_Integer)1 << 40) + 29;
  const int count = 4096;
  lua_newtable(L);
  int index = lua_gettop(L);
  lua_State *writer = share_table(L, index);
  lua_newtable(writer);
  lua_pushinteger(writer, 42);
  lua_setfield(writer, -2, "proof");
  lua_rawseti(writer, 1, base - 256);
  for (int i = 2; i <= count; ++i)
    put(writer, base + (i % 2 == 0 ? i : -i) * 256, i);
  reject_at(L, index, base + ((lua_Integer)1 << 28), 1);
  /* A different suffix expands this range without changing its keys. */
  reject_at(L, index, base + 1, 1);
  lua_pushinteger(L, 7);
  lua_rawseti(L, index, base + 1);
  lua_pushliteral(L, "sentinel");
  lua_pushinteger(L, count);
  lua_rawset(L, index);
  lua_gc(L, LUA_GCCOLLECT);

  for (int i = 2; i <= count; ++i) {
    lua_pushnumber(L, (lua_Number)(base + (i % 2 == 0 ? i : -i) * 256));
    require(lua_rawget(L, index) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
  }
  int entries = 0;
  lua_pushnil(L);
  while (lua_next(L, index) != 0) {
    if (lua_isinteger(L, -2)) {
      lua_Integer delta = lua_tointeger(L, -2) - base;
      int i = (int)(delta / 256);
      require(delta == 1 || (delta % 256 == 0 && i >= -count && i <= count));
      if (delta == 1) {
        require(lua_tointeger(L, -1) == 7);
      } else if (i == -1) {
        require(lua_getfield(L, -1, "proof") == LUA_TNUMBER);
        require(lua_tointeger(L, -1) == 42);
        lua_pop(L, 1);
      } else {
        require(i > 0 ? i % 2 == 0 : i % 2 != 0);
        require(lua_tointeger(L, -1) == (i > 0 ? i : -i));
      }
    } else {
      require(strcmp(lua_tostring(L, -2), "sentinel") == 0);
      require(lua_tointeger(L, -1) == count);
    }
    lua_pop(L, 1);
    lua_pushvalue(L, -1);
    lua_pushnil(L);
    lua_rawset(L, index);
    ++entries;
  }
  require(entries == count + 2 && lua_rawlen(L, index) == 0);
  lua_settop(L, index - 1);
}

static void *release_reference(void *argument) {
  lua_State *L = argument;
  luaL_unref(L, LUA_REGISTRYINDEX,
             L == probe.first ? probe.first_ref : probe.second_ref);
  return NULL;
}

static void check_registry_wakes(lua_State *L) {
  pthread_t first, same, layout;
  unsigned lane;
  lua_pushvalue(L, LUA_REGISTRYINDEX);
  probe.table = (Table *)lua_topointer(L, 1);
  probe.first = lua_newthread(L);
  probe.same = lua_newthread(L);
  probe.layout = share_table(L, 1);
  lua_newtable(probe.first);
  probe.first_ref = luaL_ref(probe.first, LUA_REGISTRYINDEX);
  lua_newtable(probe.first);
  probe.second_ref = luaL_ref(probe.first, LUA_REGISTRYINDEX);
  require(probe.second_ref == probe.first_ref + 1);
  lane =
      ((unsigned)probe.first_ref - 1) / LUA_ARRAY_BLOCK % (LUA_HASH_PARTS - 1) +
      1;
  probe.first_part = luaH_part(luaH_hashdir(probe.table->node), lane);
  require(pthread_create(&first, NULL, release_reference, probe.first) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.entered)
    require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_create(&same, NULL, release_reference, probe.same) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.waiting)
    require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_create(&layout, NULL, change_metatable, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.layout_waiting)
    require(pthread_cond_wait(&probe.changed, &probe.mutex) == 0);
  probe.release = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_join(first, NULL) == 0);
  require(pthread_join(same, NULL) == 0 && probe.part_woken);
  require(pthread_join(layout, NULL) == 0 && probe.layout_done);
  probe.first_part = NULL;
  require(lua_rawgeti(L, LUA_REGISTRYINDEX, probe.first_ref) == LUA_TNUMBER);
  require(lua_rawgeti(L, LUA_REGISTRYINDEX, probe.second_ref) == LUA_TNUMBER);
  lua_pop(L, 2);

  /* Both links must survive the competing release and layout change.
   * Refill the same lane and check both values from a sibling stack. */
  lua_pushinteger(probe.first, 41);
  int a = luaL_ref(probe.first, LUA_REGISTRYINDEX);
  lua_pushinteger(probe.first, 42);
  int b = luaL_ref(probe.first, LUA_REGISTRYINDEX);
  require((a == probe.first_ref && b == probe.second_ref) ||
          (a == probe.second_ref && b == probe.first_ref));
  require(lua_rawgeti(probe.same, LUA_REGISTRYINDEX, a) == LUA_TNUMBER);
  require(lua_rawgeti(probe.same, LUA_REGISTRYINDEX, b) == LUA_TNUMBER);
  require(lua_tointeger(probe.same, -2) == 41);
  require(lua_tointeger(probe.same, -1) == 42);
  lua_pop(probe.same, 2);
  luaL_unref(probe.same, LUA_REGISTRYINDEX, a);
  luaL_unref(probe.same, LUA_REGISTRYINDEX, b);
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  LuaHashDirectory *directory;
  pthread_t first, second, same, layout;
  struct timespec deadline;
  unsigned oldsize, total = 657;
  lua_Integer key, empty_slot, peer = -16;
  require(argc == 2);
  require(L != NULL);
  probe.main = L;
  luaL_openlibs(L);
  lua_gc(L, strcmp(argv[1], "generational") == 0 ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  if (strcmp(argv[1], "registry") == 0) {
    check_registry_wakes(L);
    goto done;
  }
  lua_createtable(L, 0, 256);
  probe.table = (Table *)lua_topointer(L, 1);
  probe.first = share_table(L, 1);
  probe.second = share_table(L, 1);
  probe.same = share_table(L, 1);
  probe.layout = share_table(L, 1);
  for (key = 1; key <= 256; ++key)
    if (-key != peer)
      put(L, -key, key);
  put(L, -258, 258);
  require(luaH_hashparts(probe.table) == 1);
  reject(L, -257, 6);
  require(luaH_hashparts(probe.table) == 1);
  for (key = 1; key <= 256; ++key)
    if (-key != peer)
      check(L, -key, key);
  check(L, -258, 258);
  put(L, -257, 257);
  directory = luaH_hashdir(probe.table->node);
  require(directory != NULL);
  require(probe.table->asize == 0);
  probe.first_part = luaH_part(directory, partition(-1));
  put(L, -1, LUA_MAXINTEGER);
  empty_slot = luaH_indexfrompart(partition(-1), 2);
  for (unsigned i = 1; i <= 4; ++i)
    put(L, luaH_indexfrompart(partition(-1), i), i);
  lua_pushnil(L);
  lua_rawseti(L, 1, empty_slot);
  require(luaH_partcapacity(luaH_partarray(probe.table, partition(-1))) >= 2);
  /* Reopen the layout after setting up an empty slot. */
  lua_newtable(L);
  require(lua_setmetatable(L, 1));
  lua_pushnil(L);
  require(lua_setmetatable(L, 1));
  require(!(probe.table->sequence & LUA_TABLE_SPLIT_VALUES));
  probe.part = partition(-1) == 1 ? 2 : 1;
  probe.sparse_key = LUA_MAXINTEGER;
  while (partition(probe.sparse_key) == partition(-1) ||
         partition(probe.sparse_key) == probe.part)
    --probe.sparse_key;
  put(L, probe.sparse_key, 8000);
  oldsize = luaH_nodesize(luaH_hashnodes(probe.table, probe.part));
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 10;
  require(pthread_create(&first, NULL, hold_writer, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.entered)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(partition(peer) == partition(-1));
  /* This insertion fits the held partition's current integer image. */
  {
    uint64_t word;
    LuaIntHash *leaf =
        luaH_intleaf(luaH_partintegers(probe.table, partition(peer)), peer);
    require(leaf != NULL && luaH_intprobe(leaf, peer, &word) != NULL &&
            word == 0);
  }
  put(L, peer, 7000);
  check(L, peer, 7000);
  put(L, peer, 7002);
  check(L, peer, 7002);
  {
    TValue index, value;
    setivalue(&index, empty_slot);
    setivalue(&value, 23);
    lua_lock(L);
    require(luaH_tryset(L, probe.table, &index, &value, 0));
    require(!(probe.table->sequence & LUA_TABLE_SPLIT_VALUES));
    lua_unlock(L);
    check(L, empty_slot, 23);
  }
  require(pthread_create(&same, NULL, contend, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.waiting)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_create(&second, NULL, grow_partition, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.finished)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(luaH_nodesize(luaH_hashnodes(probe.table, probe.part)) > oldsize);
  require(!probe.same_done);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_create(&layout, NULL, change_metatable, NULL) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  while (!probe.layout_waiting && !probe.layout_done)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(probe.layout_waiting && !probe.layout_done);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_mutex_lock(&G(L)->world.mutex) == 0);
  require(pthread_mutex_lock(&probe.mutex) == 0);
  probe.release = 1;
  require(pthread_cond_broadcast(&probe.changed) == 0);
  /* A partition waiter is notified even while global admission is held.
   * The layout waiter still needs the global predicate to reopen. */
  while (!probe.part_woken)
    require(pthread_cond_timedwait(&probe.changed, &probe.mutex, &deadline) ==
            0);
  require(!probe.same_done && !probe.layout_done);
  require(pthread_mutex_unlock(&probe.mutex) == 0);
  require(pthread_mutex_unlock(&G(L)->world.mutex) == 0);
  require(pthread_join(first, NULL) == 0 && pthread_join(second, NULL) == 0);
  require(pthread_join(same, NULL) == 0 && probe.same_done);
  require(pthread_join(layout, NULL) == 0 && probe.layout_done);
  probe.first_part = NULL;
  lua_pushnil(L);
  lua_rawseti(L, 1, peer);
  for (unsigned i = 1; i <= 4; ++i) {
    lua_pushnil(L);
    lua_rawseti(L, 1, luaH_indexfrompart(partition(-1), i));
  }
  lua_gc(L, LUA_GCCOLLECT);
  check_sparse_value(L);
  lua_pushnil(L);
  lua_rawseti(L, 1, probe.sparse_key);
  require(lua_getmetatable(L, 1));
  lua_pop(L, 1);
  {
    Node *nodes = luaH_hashnodes(probe.table, probe.part);
    unsigned size = luaH_nodesize(nodes);
    unsigned filled = 0;
    for (unsigned i = 0; i < size; ++i)
      filled += !isempty(gval(nodes + i));
    key = -((lua_Integer)1 << 40);
    for (; filled < size; --key) {
      if (partition(key) == probe.part) {
        put(L, key, -key);
        ++filled;
        ++total;
      }
    }
    while (partition(key) != probe.part)
      --key;
    reject(L, key, 1);
    require(luaH_hashnodes(probe.table, probe.part) == nodes);
    put(L, key, -key);
    check(L, key, -key);
    ++total;
  }
  {
    unsigned part = partition(-1);
    LuaIntHash *integers = luaH_partintegers(probe.table, part);
    LuaIntHash *leaf;
    uintptr_t image;
    require(integers->flags & LUA_INT_DIRECTORY);
    key = -262144;
    while (partition(key) != part)
      --key;
    reject(L, key, 1);
    require(luaH_partintegers(probe.table, part) == integers);
    check(L, -1, 7001);
    put(L, key, -key);
    check(L, key, -key);
    ++total;

    leaf = luaH_intleaf(integers, key);
    require(leaf != NULL && luaH_intdirect(leaf));
    image = (uintptr_t)leaf;
    key = l_castU2S(luaH_intpagebase(key)) + (luaH_intpageoffset(key) ^ 8);
    reject(L, key, 1);
    require(luaH_partintegers(probe.table, part) == integers);
    require(luaH_intleaf(integers, key) == leaf);
    check(L, -1, 7001);
    put(L, key, -key);
    require((uintptr_t)luaH_intleaf(integers, key) != image);
    check(L, key, -key);
    ++total;
  }
  lua_pushinteger(L, total);
  lua_setglobal(L, "expected");
  lua_pushvalue(L, 1);
  lua_setglobal(L, "t");
  run(L, "local count=0; for k,v in pairs(t) do "
         "assert((k<0 and (v==-k or k==-1 and v==7001)) or "
         "(k>=(1<<40) and k<(1<<41) and k==v)); count=count+1 end; "
         "assert(count==expected and t[-257.0]==257); "
         "count=0; for k,v in pairs(t) do count=count+1; "
         "if k==-2 then t[k]={v} end end; "
         "assert(count==expected and t[-2][1]==2); t[-2]=2; "
         "for i=1,200 do t[i]=i end; assert(#t==200 and t[-1]==7001); "
         "local mt={__newindex=function(o,k,v) rawset(o,k,v+1) end}; "
         "setmetatable(t,mt); t['missing']=9; assert(t.missing==10); "
         "t[-999999]=9; assert(t[-999999]==10); "
         "t[-999999]=9; assert(t[-999999]==9); t[-999999]=nil; "
         "t[19]=nil; t[19]=9; assert(t[19]==10); t[19]=19; "
         "t[math.maxinteger]=7; assert(t[math.maxinteger]==8); "
         "t[math.maxinteger]=9; assert(t[math.maxinteger]==9); "
         "mt.__newindex=nil; mt.__mode='v'; "
         "for i=1,200 do t['weak'..i]={i} end; "
         "t[-3]={}; "
         "local keep=t.weak1; collectgarbage('collect'); "
         "collectgarbage('collect'); "
         "assert(keep and t.weak1==keep and t.weak2==nil and t[-3]==nil and "
         "t[-1]==7001); "
         "mt.__mode='k'; local k={}; t[k]={k}; "
         "collectgarbage('collect'); assert(t[k][1]==k); "
         "k=nil; collectgarbage('collect'); collectgarbage('collect'); "
         "for key in pairs(t) do assert(type(key)~='table'); t[key]=nil end; "
         "assert(next(t)==nil)");
  lua_pushexternalstring(L, "external", 8, NULL, NULL);
  lua_pushinteger(L, 1337);
  lua_rawset(L, 1);
  require(lua_getfield(L, 1, "external") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 1337);
  lua_pop(L, 1);
  lua_pushexternalstring(L, "external", 8, NULL, NULL);
  require(lua_rawget(L, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 1337);
  check_dense_parts(L);
  /* Fill enough pages in each lane to grow its initial directory. */
  check_integer_keys(L, 8 * LUA_INT_PAGE_SIZE * LUA_HASH_SHARDS, 1);
  check_integer_keys(L, 256 * (LUA_HASH_PARTS - 1), 65537);
  check_integer_keys(L, 256 * (LUA_HASH_PARTS - 1), 0x100000000LL);
  check_sparse_integer_ranges(L);
  check_interleaved_ranges(L);
  check_isolated_integer_ranges(L);
  probe.first = probe.second = probe.same = probe.layout = NULL;
  probe.table = NULL;
  check_dense_allocation_failure(L);
  check_initial_array_block(L, 0);
  check_initial_array_block(L, 1);
  check_reserved_array_blocks(L);
  check_shared_dense_growth(L);
  check_integer_blocks(L);
  check_integer_block_presence(L);
  check_integer_image_growth(L, 0);
  check_integer_image_growth(L, 1);
  check_sparse_array_blocks(L);
  check_sparse_block_mixed(L, 0);
  check_sparse_block_mixed(L, 1);
  check_stable_array_prefix(L);
  check_striped_prefix(L);
  check_shared_hash_run(L);
  check_integer_prefix(L);
  check_integer_growth(L);
  check_mixed_partition(L, 0);
  check_mixed_partition(L, 1);
  check_partition_children(L);
  check_prefilled_hash(L, 1);
  check_prefilled_hash(L, 65537);
done:
  lua_close(L);
  require(pthread_cond_destroy(&probe.changed) == 0);
  require(pthread_mutex_destroy(&probe.mutex) == 0);
  return 0;
}
