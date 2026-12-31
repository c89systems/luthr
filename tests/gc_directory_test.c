#include <laccess.h>
#include <lapi.h>
#include <lauxlib.h>
#include <lcoroscope.h>
#include <ldo.h>
#include <lgc.h>
#include <lmempage.h>
#include <lstackapi.h>
#include <lstate.h>
#include <lstring.h>
#include <ltable.h>
#include <lualib.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)

static lua_State *observed, *first_publisher, *second_publisher;
static unsigned published, unrelated;
static unsigned trim_calls;
static int count_trims;
static lua_State *move_during_trim;
static __thread int reject_string_locks;
static global_State *notice_vm;
static unsigned notices;

void __real_luaSC_notifygc(global_State *);
void __wrap_luaSC_notifygc(global_State *g) {
  if (g == notice_vm)
    ++notices;
  __real_luaSC_notifygc(g);
}

void __real_luaA_beginlock(lua_State *, LuaObjectLock *, LuaObjectScope *);
void __wrap_luaA_beginlock(lua_State *L, LuaObjectLock *lock,
                           LuaObjectScope *scope) {
  require(!reject_string_locks ||
          (uintptr_t)lock - (uintptr_t)G(L)->strt >= sizeof(G(L)->strt));
  __real_luaA_beginlock(L, lock, scope);
}

void __real_luaM_flushdebt(lua_State *);
void __wrap_luaM_flushdebt(lua_State *owner) {
  if (observed != NULL && luaW_iscollector(observed)) {
    if (owner == first_publisher)
      published |= 1;
    else if (owner == second_publisher)
      published |= 2;
    else
      unrelated++;
  }
  __real_luaM_flushdebt(owner);
}

void __real_luaD_shrinkstack(lua_State *L, lua_State *owner);
void __wrap_luaD_shrinkstack(lua_State *L, lua_State *owner) {
  if (count_trims)
    trim_calls++;
  if (move_during_trim &&
      L->participation.next == &move_during_trim->participation) {
    /* A sweep can unlink the next stack while the trimmer has dropped
     * the world mutex. Keep its storage live and re-enroll it ahead of
     * the walk so a stale visit is observable without freeing memory. */
    luaW_unregister(move_during_trim);
    luaW_register(move_during_trim);
    move_during_trim = NULL;
  }
  __real_luaD_shrinkstack(L, owner);
}

enum { PUBLISH_GROUP = 8 * LUA_PUBLISH_SHARDS };

struct batch_writer {
  lua_State **stacks;
  pthread_barrier_t *start;
};

static void publish_table(lua_State *co, int i) {
  lua_createtable(co, 1, 0);
  lua_pushinteger(co, i);
  lua_rawseti(co, -2, 1);
}

static void *add_publishers(void *data) {
  struct batch_writer *writer = data;
  pthread_barrier_wait(writer->start);
  for (int i = 3 * PUBLISH_GROUP; i < 4 * PUBLISH_GROUP; i++)
    publish_table(writer->stacks[i], i);
  return NULL;
}

static void recycle_publisher(lua_State *co) {
  int claim = luaX_tryreserve(co);
  require(claim == 1);
  luaW_unregister(co);
  luaW_register(co);
  luaX_endreserve(co, claim);
}

/* Retire empty batches from the middle and head of a shard while
 * another producer adds tables. Reuse the removed stacks before the
 * stop so a stale link or a lost suffix cannot pass unnoticed. */
static void remove_publishers(lua_State *L) {
  lua_State *stacks[4 * PUBLISH_GROUP];
  pthread_barrier_t start;
  struct batch_writer writer = {stacks, &start};
  pthread_t worker;
  require(lua_checkstack(L, 4 * PUBLISH_GROUP));
  for (int i = 0; i < 4 * PUBLISH_GROUP; i++)
    stacks[i] = lua_newthread(L);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 3 * PUBLISH_GROUP; i++) {
    if (i / PUBLISH_GROUP == 1)
      publish_table(stacks[i], i);
    else {
      lua_lock(stacks[i]);
      require(luaW_trytrackpublisher(stacks[i]));
      lua_unlock(stacks[i]);
    }
  }
  require(!pthread_barrier_init(&start, NULL, 2));
  require(!pthread_create(&worker, NULL, add_publishers, &writer));
  pthread_barrier_wait(&start);
  lua_lock(L);
  for (int i = 0; i < PUBLISH_GROUP; i++)
    recycle_publisher(stacks[i]);
  for (int i = 3 * PUBLISH_GROUP - 1; i >= 2 * PUBLISH_GROUP; i--)
    recycle_publisher(stacks[i]);
  lua_unlock(L);
  require(!pthread_join(worker, NULL));
  require(!pthread_barrier_destroy(&start));
  for (int i = 0; i < 3 * PUBLISH_GROUP; i++)
    if (i / PUBLISH_GROUP != 1)
      publish_table(stacks[i], i);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 4 * PUBLISH_GROUP; i++) {
    require(stacks[i]->new_tables == NULL);
    require(lua_rawgeti(stacks[i], 1, 1) == LUA_TNUMBER);
    require(lua_tointeger(stacks[i], -1) == i);
  }
}

/* Retirement must settle a bounded allocation even if the owner never
 * returns to managed execution. A second removal must not charge it again. */
static void retire_batch(lua_State *L) {
  lua_State *co = lua_newthread(L);
  if (luaE_hostinline(co)) {
    global_State *g = G(L);
    lua_newuserdatauv(co, 32, 0); /* prime the host page */
    lua_gc(L, LUA_GCCOLLECT);
    lua_lock(L);
    luaE_setdebt(g, 65536);
    lua_unlock(L);
    l_mem before = getgcbytes(g);
    unsigned char *data = lua_newuserdatauv(co, 32, 0);
    data[0] = 42;
    l_mem pending = -luaM_shareddebt(co);
    require(pending > 0 && getgcbytes(g) == before);
    lua_lock(L);
    recycle_publisher(co);
    require(luaM_shareddebt(co) == 0 && getgcbytes(g) == before + pending);
    recycle_publisher(co);
    require(getgcbytes(g) == before + pending);
    lua_unlock(L);
    require(lua_touserdata(co, -1) == data && data[0] == 42);
  }
  lua_pop(L, 1);
}

/* Start a step from the middle of a batch of newly created host stacks.
 * The operation alone keeps an older sibling and its payload alive. */
static int step_with_operation(lua_State *L) {
  LuaCoroutineScope scope;
  lua_State *target = lua_tothread(L, 2);
  lua_State *driver = lua_tothread(L, 3);
  uint64_t before = luaC_traceepoch(G(L));
  require(luaO_begin(L, target, &scope));
  lua_remove(L, 2);
  require(lua_gc(driver, LUA_GCSTEP, (size_t)0) >= 0);
  require(luaC_traceepoch(G(L)) != before);
  while (luaC_tracing(driver) || luaC_sweeping(driver))
    require(lua_gc(driver, LUA_GCSTEP, (size_t)0) >= 0);
  require(lua_rawgeti(L, 1, 1) == LUA_TTHREAD);
  require(lua_tothread(L, -1) == target);
  require(lua_tointeger(target, 1) == 42);
  luaO_end(&scope);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, 1, 1) == LUA_TNIL);
  return 0;
}

static void publish_operation(lua_State *L) {
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushcfunction(L, step_with_operation);
  lua_createtable(L, 1, 0);
  lua_createtable(L, 0, 1);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, -2);
  lua_pushinteger(lua_newthread(L), 42);
  lua_pushvalue(L, -1);
  lua_rawseti(L, -3, 1);
  lua_newthread(L);
  lua_newthread(L);
  lua_call(L, 4, 0);
}

static void publish_batches(lua_State *L, int generational) {
  Table *table;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  publish_operation(L);
  retire_batch(L);
  lua_createtable(L, 1024, 0);
  for (int i = 1; i <= 1024; i++) {
    lua_newthread(L);
    lua_rawseti(L, 1, i);
  }
  first_publisher = lua_newthread(L);
  second_publisher = lua_newthread(L);
  lua_createtable(second_publisher, 32, 0);
  lua_pushinteger(second_publisher, 43);
  lua_rawseti(second_publisher, 1, 1);
  table = (Table *)lua_topointer(second_publisher, 1);
  /* Exercise a published storage batch by making the table visible to
   * another coroutine before the resize. */
  lua_pushvalue(second_publisher, 1);
  lua_xmove(second_publisher, L, 1);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);

  lua_newtable(first_publisher);
  lua_pushinteger(first_publisher, 42);
  lua_rawseti(first_publisher, 1, 1);
  lua_lock(second_publisher);
  require(first_publisher->new_tables != NULL);
  luaH_resize(second_publisher, table, 64, 0);
  require(second_publisher->new_objects == NULL &&
          second_publisher->storage_retired != NULL);
  observed = second_publisher;
  luaW_stop(second_publisher);
  require(published == 3 && unrelated == 0);
  require(first_publisher->new_tables == NULL &&
          second_publisher->storage_retired == NULL);
  observed = NULL;
  luaW_start(second_publisher);
  lua_unlock(second_publisher);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(first_publisher, 1, 1) == LUA_TNUMBER &&
          lua_tointeger(first_publisher, -1) == 42);
  require(lua_rawgeti(second_publisher, 1, 1) == LUA_TNUMBER &&
          lua_tointeger(second_publisher, -1) == 43);
  remove_publishers(L);
  lua_close(L);
}

struct startup_allocator {
  size_t requests, fail_at, live;
  size_t denied_size;
  int denied_cache;
};

static void *startup_alloc(void *argument, void *old, size_t old_size,
                           size_t size) {
  struct startup_allocator *test = argument;
  void *memory;
  if (size == 0) {
    test->live -= old_size;
    free(old);
    return NULL;
  }
  if (size == test->denied_size) {
    test->denied_cache++;
    return NULL;
  }
  if (++test->requests >= test->fail_at)
    return NULL;
  if (old == NULL)
    old_size = 0;
  memory = realloc(old, size);
  if (memory != NULL)
    test->live = test->live - old_size + size;
  return memory;
}

static void check_cached_spans(lua_State *L, lua_State *owner) {
  char source[] = {'k', 'e', 'y', '\0', 'x', '?'};
  char copy[sizeof(source)];
  const size_t width = sizeof(source) - 1;
  size_t len;
  const char *first = lua_pushlstring(owner, source, width);
  require(first[width] == '\0' && memcmp(first, source, width) == 0);
  reject_string_locks = 1;
  require(lua_pushlstring(owner, source, width) == first);
  lua_pop(owner, 1);
  reject_string_locks = 0;

  memcpy(copy, source, sizeof(copy));
  require(lua_pushlstring(owner, copy, width) == first);
  lua_pop(owner, 1);
  /* A zero-terminated lookup must stop at the embedded zero. */
  require(strcmp(lua_pushstring(owner, source), "key") == 0);
  lua_tolstring(owner, -1, &len);
  require(len == 3);
  lua_pop(owner, 1);

  source[4] = 'y';
  require(memcmp(lua_pushlstring(owner, source, width), source, width) == 0);
  require(!lua_rawequal(owner, -1, -2));
  lua_pop(owner, 2);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  require(memcmp(lua_pushlstring(owner, copy, width), copy, width) == 0);
  lua_pop(owner, 1);
}

/* Keep the original value rooted as its bytes move between native
 * buffers. Reusing the same address for a new value must always see the
 * current bytes, including when a previous value was binary. */
static void check_moving_names(lua_State *L, lua_State *owner) {
  char source[] = "customer-000";
  char copy[sizeof(source)];
  const char *original = lua_pushstring(owner, source);
  require(lua_pushstring(owner, source) == original);
  lua_pop(owner, 1);
  for (int i = 0; i < 32; ++i) {
    char *current = i % 2 ? source : copy;
    size_t len;
    memcpy(current, original, sizeof(source));
    require(lua_pushstring(owner, current) == original);
    lua_pop(owner, 1);
    current[9] = '1';
    require(strcmp(lua_pushstring(owner, current), "customer-100") == 0);
    require(!lua_rawequal(owner, -1, -2));
    lua_pop(owner, 1);
    current[9] = '\0';
    lua_pushlstring(owner, current, sizeof(source) - 1);
    require(strcmp(lua_pushstring(owner, current), "customer-") == 0);
    require(!lua_rawequal(owner, -1, -2));
    require(lua_tolstring(owner, -1, &len) != NULL && len == 9);
    lua_pop(owner, 2);
    if (i % 8 == 3)
      lua_gc(L, LUA_GCCOLLECT);
  }
  lua_pop(owner, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(strcmp(lua_pushstring(owner, "customer-"), "customer-") == 0);
  lua_pop(owner, 1);
}

static void check_recent_name(lua_State *L, lua_State *owner) {
  char buffers[32][24];
  char *first = buffers[0], *moved = NULL;
  const char name[] = "relocated-c-string";
  lua_pushlstring(owner, name, sizeof(name) - 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(luaX_trysharedread(owner));
  require(owner->strcache != NULL);
  memcpy(first, name, sizeof(name));
  for (size_t i = 1; i < sizeof(buffers) / sizeof(*buffers); i++) {
    char *buffer = buffers[i];
    if (luaS_cstringset(first) != luaS_cstringset(buffer)) {
      moved = buffer;
      memcpy(moved, name, sizeof(name));
      break;
    }
  }
  require(moved != NULL);
  TString *original = luaS_borrowcstring(owner, first);
  require(original != NULL && strcmp(getstr(original), name) == 0);
  require(owner->strcache->entries[luaS_cstringset(moved)][0] == 0);
#if LUA_RECENT_STRING_HINT
  require(owner->strcache->recent == original);
#endif
  require(luaS_borrowcstring(owner, moved) == original);
  require(owner->strcache->entries[luaS_cstringset(moved)][0] != 0);
  luaX_leavesharedread(owner);
  lua_pop(owner, 1);
  lua_gc(L, LUA_GCCOLLECT);
  moved[0] = 'R';
  require(strcmp(lua_pushstring(owner, moved), "Relocated-c-string") == 0);
  lua_pop(owner, 1);
}

static void host_string_reserve(lua_State *L, int generational) {
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_State *first = lua_newthread(L);
  if (!luaE_hostinline(first)) return;
  require(first->host_cache);
  require(strcmp(lua_pushstring(first, "old host input"), "old host input") == 0);
  lua_pop(first, 1);
  require(luaL_loadstring(first, "return 43") == LUA_OK);
  LuaStringCache *cache = first->strcache;
  require(cache != NULL);
  int results;
  require(lua_resume(first, NULL, 0, &results) == LUA_OK);
  require(results == 1 && lua_tointeger(first, -1) == 43);
  require(!first->host_cache && first->strcache == NULL);
  require(G(L)->host_strings == (LUA_HOST_STRING_CACHE ? cache : NULL));
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  lua_State *second = lua_newthread(L);
  require(second->host_cache && G(L)->host_strings == NULL);
  require(second->strcache == (LUA_HOST_STRING_CACHE ? cache : NULL));
  require(strcmp(lua_pushstring(second, "new host input"), "new host input") == 0);
}

static void check_cached_results(lua_State *L, lua_State *owner) {
  static const char sources[][8] = {"0aQ\0xd1", "0aR\0xd1", "2aQ\0xd3"};
  static const char reversed[] = "dx\0Qa";
  luaL_requiref(owner, LUA_STRLIBNAME, luaopen_string, 0);
  lua_getfield(owner, 1, "match");
  lua_getfield(owner, 1, "reverse");
  for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++)
    lua_pushexternalstring(owner, sources[i], sizeof(sources[i]) - 1, NULL,
                           NULL);
  lua_pushliteral(owner, "^.(.....).$");
  lua_pushexternalstring(owner, reversed, sizeof(reversed) - 1, NULL, NULL);

  for (int cycle = 0; cycle < 3; cycle++) {
    for (int i = 0; i < 3; i++) {
      size_t len;
      const char *value;
      lua_pushvalue(owner, 2);
      lua_pushvalue(owner, 4 + i);
      lua_pushvalue(owner, 7);
      /* The middle source collides with the first. The last must still hit. */
      reject_string_locks = i == 2;
      lua_call(owner, 2, 1);
      reject_string_locks = 0;
      value = lua_tolstring(owner, -1, &len);
      require(value != NULL && len == 5 &&
              memcmp(value, sources[i] + 1, 5) == 0);
      if (i == 0) {
        /* Repeat the result so it is eligible for the interned cache. */
        lua_pushvalue(owner, 2);
        lua_pushvalue(owner, 4);
        lua_pushvalue(owner, 7);
        lua_call(owner, 2, 1);
        require(lua_rawequal(owner, -1, -2));
        lua_pop(owner, 1);
      }
    }
    require(lua_rawequal(owner, 9, 11) && !lua_rawequal(owner, 9, 10));
    lua_pushvalue(owner, 3);
    lua_pushvalue(owner, 8);
    reject_string_locks = 1;
    lua_call(owner, 1, 1);
    reject_string_locks = 0;
    require(lua_rawequal(owner, 9, -1));

    lua_settop(owner, 8);
    lua_gc(L, LUA_GCCOLLECT);
    lua_gc(L, LUA_GCCOLLECT);
  }
  lua_settop(owner, 0);
}

static void invalidate_string_cache(int generational) {
  struct startup_allocator test = {.fail_at = SIZE_MAX};
  lua_State *L = lua_newstate(startup_alloc, &test, 42);
  lua_State *owner;
  char source[4097];
  lu_mem initial_size;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  owner = lua_newthread(L);
  require(owner->strcache == NULL);
  initial_size = luaE_threadsize(owner);
  size_t cache_bytes = luaE_stringcachebytes(luaE_hostinline(owner)
    ? LUA_HOST_REGISTRY_FIELDS : LUA_REGISTRY_FIELDS);
  memset(source, 'a', sizeof(source) - 1);
  source[sizeof(source) - 1] = '\0';
  test.denied_size = cache_bytes + sizeof(LuaAllocBlock);
  require(strcmp(lua_pushstring(owner, source), source) == 0);
  require(test.denied_cache == 1 && owner->strcache == NULL);
  require(luaE_threadsize(owner) == initial_size);
  lua_pop(owner, 1);
  test.denied_size = 0;
  for (int i = 0; i < 3; i++) {
    uint64_t epoch;
    const char *value = lua_pushstring(owner, source);
    require(strcmp(value, source) == 0);
    require(owner->strcache != NULL &&
            luaE_threadsize(owner) == initial_size + cache_bytes);
    size_t len;
    require(lua_tolstring(owner, -1, &len) == value &&
            len == sizeof(source) - 1);
    epoch = owner->strcache->epoch;
    require(epoch == G(L)->strcache_epoch);
    require(lua_pushstring(owner, source) == value);
    lua_pop(owner, 2);
    lua_gc(L, LUA_GCCOLLECT);
    require(owner->strcache->epoch == epoch && G(L)->strcache_epoch != epoch);
    source[0]++;
  }
  lua_lock(L);
  luaW_stop(L);
  /* Reuse of epoch one must also invalidate owners that last used it. */
  owner->strcache->epoch = 1;
  G(L)->strcache_epoch = UINT64_MAX;
  luaS_clearcache(G(L));
  require(G(L)->strcache_epoch == 1 && owner->strcache->epoch == 0);
  luaW_start(L);
  lua_unlock(L);
  require(strcmp(lua_pushstring(owner, source), source) == 0);
  lua_pop(owner, 1);
  check_cached_spans(L, owner);
  check_moving_names(L, owner);
  check_recent_name(L, owner);
  check_cached_results(L, owner);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  lua_close(L);
  require(test.live == 0);
}

static void byte_strings(lua_State *L, int generational) {
  char source[UCHAR_MAX + 1][2];
  const char *identity[UCHAR_MAX + 1], *empty;
  lua_State *owner;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  lua_newtable(L);
  owner = lua_newthread(L);
  reject_string_locks = 1;
  empty = lua_pushlstring(L, NULL, 0);
  lua_pop(L, 1);
  for (int i = 0; i <= UCHAR_MAX; i++) {
    source[i][0] = (char)i;
    source[i][1] = '\0';
    identity[i] = lua_pushlstring(L, source[i], 1);
    lua_pop(L, 1);
    lua_pushexternalstring(L, source[i], 1, NULL, NULL);
    lua_pushinteger(L, i);
    lua_rawset(L, 1);
  }
  reject_string_locks = 0;
  lua_gc(L, LUA_GCCOLLECT);
  reject_string_locks = 1;
  require(lua_pushstring(owner, "") == empty);
  for (int i = 0; i <= UCHAR_MAX; i++) {
    require(lua_pushlstring(owner, source[i], 1) == identity[i]);
    lua_pop(owner, 1);
    if (i != 0) {
      require(lua_pushstring(owner, source[i]) == identity[i]);
      lua_pop(owner, 1);
    }
    require(lua_pushlstring(L, source[i], 1) == identity[i]);
    require(lua_rawget(L, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
  }
  reject_string_locks = 0;
  lua_close(L);
}

static void startup_strings(void) {
  struct startup_allocator test = {.fail_at = SIZE_MAX};
  lua_State *state = lua_newstate(startup_alloc, &test, 42);
  size_t requests;
  require(state != NULL);
  requests = test.requests;
  lua_close(state);
  require(test.live == 0);
  for (size_t fail = 1; fail <= requests; fail++) {
    test = (struct startup_allocator){.fail_at = fail};
    state = lua_newstate(startup_alloc, &test, 42);
    if (state != NULL)
      lua_close(state);
    require(test.live == 0);
  }
}

static l_mem reported_bytes(lua_State *L) {
  l_mem kb = lua_gc(L, LUA_GCCOUNT);
  return kb * 1024 + lua_gc(L, LUA_GCCOUNTB);
}

static void collect_stack_storage(lua_State *L, int generational) {
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  /* Use a nested coroutine so the child's private storage cannot be
   * returned to the VM as a reusable host cache. Keep the string interned
   * and initialize the shared userdata pools before measuring the child. */
  lua_State *parent = lua_newthread(L);
  lua_pushstring(parent, "private stack");
  lua_newuserdatauv(parent, 800, 0);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  l_mem baseline = reported_bytes(L);
  for (int i = 0; i < 2; ++i) {
    lua_State *child = lua_newthread(parent);
    require(lua_checkstack(child, 256));
    lua_pushstring(child, "private stack");
    lua_newuserdatauv(child, 800, 0);
    lua_lock(child);
    for (int j = 0; j < 3; ++j)
      require(luaE_extendCI(child, 1) != NULL);
    lua_unlock(child);
    l_mem owned = (l_mem)luaE_threadsize(child) + (l_mem)sizeudata(0, 800);
    require(reported_bytes(L) == baseline + owned);
    lua_pop(parent, 1);
    require(lua_gc(L, LUA_GCCOLLECT) == 0);
    require(reported_bytes(L) == baseline);
  }
  lua_close(L);
}

static void trim_idle_stacks(lua_State *L, int generational) {
  lua_State *large, *moved, *frames, *packed;
  size_t first_block, frame_capacity;
  int packed_size, initial_size;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, 128, 0);
  for (int i = 1; i <= 128; i++) {
    lua_newthread(L);
    lua_rawseti(L, 1, i);
  }

  large = lua_newthread(L);
  lua_pushinteger(large, 42);
  lua_lock(large);
  require(luaD_reallocstack(large, 1024, 1));
  lua_unlock(large);

  moved = lua_newthread(L);
  lua_pushinteger(moved, 73);
  lua_lock(moved);
  require(luaD_reallocstack(moved, 1024, 1));
  lua_unlock(moved);

  frames = lua_newthread(L);
  initial_size = stacksize(frames);
  lua_lock(frames);
  luaE_prepareframes(frames);
  require(luaE_extendCI(frames, 1) != NULL);
  first_block = frames->call_bytes;
  for (int i = 1; i < 5; i++)
    require(luaE_extendCI(frames, 1) != NULL);
  lua_unlock(frames);
  frame_capacity = frames->call_bytes;
  require(first_block > 0 && frame_capacity > 5 * first_block);
  require(stacksize(frames) == initial_size);

  packed = lua_newthread(L);
  require(lua_checkstack(packed, 80));
  for (int i = 1; i <= 80; i++)
    lua_pushinteger(packed, i);
  packed_size = stacksize(packed);

  move_during_trim = moved;
  count_trims = 1;
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  count_trims = 0;
  require(move_during_trim == NULL);
  require(stacksize(moved) == 1024);
  require(trim_calls == 2);
  require(stacksize(large) < 1024 && lua_tointeger(large, -1) == 42);
  if (luaE_hostinline(large))
    require(luaE_inlinestack(large, large->stack.p));
  require(frames->call_bytes < frame_capacity &&
          stacksize(frames) == initial_size);
  require(stacksize(packed) == packed_size && lua_tointeger(packed, -1) == 80);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(stacksize(moved) < 1024 && lua_tointeger(moved, -1) == 73);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(frames->call_bytes == 2 * first_block);
  /* Cross the warm reserve twice, with a full trim between calls. */
  for (int i = 0; i < 2; ++i) {
    require(luaL_loadstring(frames, "local function f(n) if n==0 then "
                                    "return 0 end return 1+f(n-1) end "
                                    "return f(12)") == LUA_OK);
    require(lua_pcall(frames, 0, 1, 0) == LUA_OK);
    require(lua_tointeger(frames, -1) == 12);
    require(frames->call_bytes > 2 * first_block);
    lua_pop(frames, 1);
    for (int j = 0; j < 3; j++)
      require(lua_gc(L, LUA_GCCOLLECT) == 0);
    require(frames->call_bytes == 2 * first_block);
  }
  /* Closing keeps the reserve available for immediate reuse. Collection
   * can return it once the stack is empty, without losing the inline pair. */
  require(lua_closethread(frames, NULL) == LUA_OK);
  require(frames->call_bytes == 2 * first_block);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(frames->call_bytes == 0 && lua_gettop(frames) == 0);
  for (int i = 0; i < 2; ++i) {
    int results;
    require(luaL_loadstring(frames, "local function f(n) if n==0 then "
                                    "return 7 end return 1+f(n-1) end "
                                    "return f(12)") == LUA_OK);
    require(lua_resume(frames, L, 0, &results) == LUA_OK && results == 1);
    require(lua_tointeger(frames, -1) == 19);
    require(lua_closethread(frames, NULL) == LUA_OK);
    frame_capacity = frames->call_bytes;
    require(frame_capacity > 2 * first_block);
    require(lua_gc(L, LUA_GCCOLLECT) == 0);
    require(frames->call_bytes >= frame_capacity / 2);
    for (int j = 0; j < 4; ++j)
      require(lua_gc(L, LUA_GCCOLLECT) == 0);
    require(frames->call_bytes == 0);
  }
  /* The close error is still a live result. Only discard the small
   * blocks after the host consumes it. */
  require(luaL_loadstring(frames, "local function f(n) if n==0 then "
                                  "return missing() end return 1+f(n-1) end "
                                  "return f(3)") == LUA_OK);
  int results;
  require(lua_resume(frames, L, 0, &results) == LUA_ERRRUN);
  require(lua_closethread(frames, NULL) == LUA_ERRRUN);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(frames->call_bytes != 0 && lua_gettop(frames) == 1);
  require(strstr(lua_tostring(frames, -1), "missing") != NULL);
  lua_pop(frames, 1);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(frames->call_bytes == 0);
  for (int i = 0; i < 2; ++i) {
    require(lua_closethread(packed, NULL) == LUA_OK);
    require(lua_gettop(packed) == 0);
    if (luaE_hostinline(packed))
      require(luaE_inlinestack(packed, packed->stack.p));
    require(lua_checkstack(packed, 80));
    for (int j = 1; j <= 80; ++j)
      lua_pushinteger(packed, j);
    require(lua_tointeger(packed, 80) == 80);
  }
  lua_close(L);
}

enum { ACTORS = LUA_BARRIER_SHARDS * 2, ROWS = 32, OBJECTS = ACTORS * ROWS };

static void barrier_notices(lua_State *L) {
  global_State *g = G(L);
  GCObject *objects[3];
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, 3, 0);
  for (unsigned i = 0; i < 3; ++i) {
    lua_newtable(L);
    objects[i] = (GCObject *)lua_topointer(L, -1);
    lua_rawseti(L, 1, i + 1);
  }
  lua_lock(L);
  luaW_stop(L);
  luaC_runtilstate(L, GCSpropagate, 1);
  luaW_start(L);
  notice_vm = g;
  require(iswhite(g, objects[0]) && iswhite(g, objects[1]) &&
          iswhite(g, objects[2]));
  luaC_traceobject(L, objects[0]);
  require(luaC_barriernotice(g));
  luaC_notifybarriers(g);
  require(notices == 1 && !luaC_barriernotice(g) && g->barrier_ready != 0);
  luaC_traceobject(L, objects[1]);
  luaC_notifybarriers(g);
  require(notices == 1 && isgray(objects[0]) && isgray(objects[1]));
  luaC_drainbarriers(L);
  require(g->barrier_ready == 0);

  luaC_traceobject(L, objects[2]);
  require(luaC_barriernotice(g));
  lua_unlock(L);
  require(notices == 2 && !luaC_barriernotice(g) && g->barrier_ready != 0);
  notice_vm = NULL;
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 1; i <= 3; ++i) {
    require(lua_rawgeti(L, 1, i) == LUA_TTABLE);
    lua_pop(L, 1);
  }
  lua_close(L);
}
struct producer {
  lua_State *state;
  GCObject **objects;
  Table *child;
  pthread_barrier_t *start;
  unsigned *done;
};

static void *publish(void *argument) {
  struct producer *producer = argument;
  lua_State *L = producer->state;
  unsigned i;
  int status = pthread_barrier_wait(producer->start);
  require(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
  lua_lock(L);
  for (i = 0; i < ROWS; i++) {
    GCObject *object = producer->objects[i];
    if (producer->child != NULL) {
      TValue value;
      sethvalue(L, &value, producer->child);
      luaH_setint(L, gco2t(object), 2, &value);
    } else {
      require(iswhite(G(L), object));
      luaC_traceobject(L, object);
    }
  }
  lua_unlock(L);
  __atomic_fetch_add(producer->done, 1, __ATOMIC_RELEASE);
  return NULL;
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  struct producer producers[ACTORS];
  pthread_t workers[ACTORS];
  pthread_barrier_t start;
  GCObject **objects = calloc(OBJECTS, sizeof(*objects));
  unsigned i, done = 0;
  Table *child = NULL;
  int back;
  require(argc == 2 && L != NULL && objects != NULL);
  if (strcmp(argv[1], "notice") == 0) {
    free(objects);
    barrier_notices(L);
    return 0;
  }
  if (strncmp(argv[1], "publish_", 8) == 0) {
    free(objects);
    publish_batches(L, strcmp(argv[1], "publish_generational") == 0);
    return 0;
  }
  if (strncmp(argv[1], "string_cache_", 13) == 0) {
    free(objects);
    lua_close(L);
    invalidate_string_cache(strcmp(argv[1], "string_cache_generational") == 0);
    return 0;
  }
  if (strncmp(argv[1], "host_string_reserve_", 20) == 0) {
    free(objects);
    host_string_reserve(L, strcmp(argv[1], "host_string_reserve_generational") == 0);
    lua_close(L);
    return 0;
  }
  if (strncmp(argv[1], "byte_strings_", 13) == 0) {
    free(objects);
    byte_strings(L, strcmp(argv[1], "byte_strings_generational") == 0);
    return 0;
  }
  if (strcmp(argv[1], "string_startup") == 0) {
    free(objects);
    lua_close(L);
    startup_strings();
    return 0;
  }
  if (strncmp(argv[1], "storage_", 8) == 0) {
    free(objects);
    collect_stack_storage(L, strcmp(argv[1], "storage_generational") == 0);
    return 0;
  }
  if (strncmp(argv[1], "trim_", 5) == 0) {
    free(objects);
    trim_idle_stacks(L, strcmp(argv[1], "trim_generational") == 0);
    return 0;
  }
  back = strcmp(argv[1], "remembered") == 0;
  lua_gc(L, back ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, OBJECTS, 0);
  for (i = 0; i < OBJECTS; i++) {
    lua_createtable(L, 2, 0);
    objects[i] = (GCObject *)lua_topointer(L, -1);
    lua_pushinteger(L, i + 1);
    lua_rawseti(L, -2, 1);
    lua_rawseti(L, 1, i + 1);
  }
  if (back) {
    lua_gc(L, LUA_GCCOLLECT);
    lua_newtable(L);
    lua_pushinteger(L, 42);
    lua_rawseti(L, -2, 1);
    child = (Table *)lua_topointer(L, -1);
  }
  require(lua_checkstack(L, ACTORS + 1));
  require(pthread_barrier_init(&start, NULL, ACTORS) == 0);
  for (i = 0; i < ACTORS; i++) {
    producers[i].state = lua_newthread(L);
    producers[i].objects = objects + i * ROWS;
    producers[i].child = child;
    producers[i].start = &start;
    producers[i].done = &done;
  }
  lua_lock(L);
  if (!back) {
    luaW_stop(L);
    luaC_runtilstate(L, GCSpropagate, 1);
    require(luaC_tracing(L));
    luaW_start(L);
    for (i = 0; i < OBJECTS; i++)
      require(iswhite(G(L), objects[i]));
  }
  for (i = 0; i < ACTORS; i++)
    require(pthread_create(&workers[i], NULL, publish, &producers[i]) == 0);
  pthread_mutex_t *queues = back ? &G(L)->world.mutex : &G(L)->trace_mutex;
  /* More producers than shards guarantee collisions. Consume concurrently,
   * including empty-directory passes and producer publication/clear races. */
  while (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != ACTORS) {
    require(pthread_mutex_lock(queues) == 0);
    luaC_drainbarriers(L);
    require(pthread_mutex_unlock(queues) == 0);
    sched_yield();
  }
  for (i = 0; i < ACTORS; i++)
    require(pthread_join(workers[i], NULL) == 0);
  require(pthread_mutex_lock(queues) == 0);
  luaC_drainbarriers(L);
  require(G(L)->barrier_ready == 0);
  for (i = 0; i < LUA_BARRIER_SHARDS; i++)
    require(G(L)->barriers[i].forward == NULL &&
            G(L)->barriers[i].back == NULL);
  for (i = 0; i < OBJECTS; i++)
    require(isgray(objects[i]));
  require(pthread_mutex_unlock(queues) == 0);
  lua_unlock(L);
  /* Retire every producer root before finishing collection. Published work
   * belongs to the VM, and its target graph must survive producer retirement.
   */
  lua_settop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  for (i = 0; i < OBJECTS; i++) {
    require(lua_rawgeti(L, 1, i + 1) == LUA_TTABLE);
    lua_rawgeti(L, -1, 1);
    require(lua_tointeger(L, -1) == (lua_Integer)i + 1);
    lua_pop(L, 1);
    if (back) {
      require(lua_rawgeti(L, -1, 2) == LUA_TTABLE);
      lua_rawgeti(L, -1, 1);
      require(lua_tointeger(L, -1) == 42);
      lua_pop(L, 2);
    }
    lua_pop(L, 1);
  }
  lua_close(L);
  free(objects);
  require(pthread_barrier_destroy(&start) == 0);
  return 0;
}
