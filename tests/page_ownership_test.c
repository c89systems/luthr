#include <lapi.h>
#include <lauxlib.h>
#include <ldo.h>
#include <lgc.h>
#include <lmem.h>
#include <lmempage.h>
#include <lstate.h>
#include <lstring.h>
#include <ltask.h>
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

struct fixture {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  lua_State *main;
  void *held;
  size_t live, cap;
  unsigned denied, deny_growth, entered, release, stopped, help;
};
static struct fixture *active;
static __thread unsigned interrupt, handoff;
static __thread unsigned produce, polls;
static __thread unsigned measured, admissions;
static __thread unsigned stops;
static LuaExecution *rebind_execution;
static LuaAllocationCache *rebind_cache;
static CallInfo *rebind_frame;

static __thread unsigned counting_locks, locks;
int __real_pthread_mutex_lock(pthread_mutex_t *);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
  if (counting_locks)
    locks++;
  return __real_pthread_mutex_lock(mutex);
}

void __real_luaW_stop(lua_State *);
void __wrap_luaW_stop(lua_State *L) {
  if (measured)
    stops++;
  __real_luaW_stop(L);
}

void __real_luaW_heapenter(lua_State *);
void __wrap_luaW_heapenter(lua_State *L) {
  if (measured)
    admissions++;
  __real_luaW_heapenter(L);
}

__typeof__(luaAL_enter) __real_luaAL_enter, __wrap_luaAL_enter;
int __wrap_luaAL_enter(lua_State *L) {
  if (rebind_execution != NULL) {
    LuaExecution *execution = rebind_execution;
    rebind_execution = NULL;
    __atomic_store_n(execution->allocation_cache->permission, NULL,
                     __ATOMIC_RELEASE);
    __atomic_store_n(rebind_cache->permission, execution, __ATOMIC_RELEASE);
    execution->allocation_cache = rebind_cache;
    rebind_frame = luaM_allocframes(L, sizeof(CallInfo));
    require(rebind_frame != NULL);
  }
  return __real_luaAL_enter(L);
}

void __real_luaQ_poll(lua_State *);
void __wrap_luaQ_poll(lua_State *L) {
  if (produce) {
    void *block;
    produce = 0;
    block = luaM_malloc_(L, 64, 0);
    memset(block, 0xa5, 64);
    luaM_free_(L, block, 64);
    produce = 1;
    require(++polls <=
            16); /* a page job must not chase later returns forever */
  }
  if ((interrupt || handoff) &&
      __atomic_load_n(&G(L)->allocation_pending, __ATOMIC_ACQUIRE) != NULL) {
    require(L->world_depth == 0 && luaW_scope(L).heap == 0);
    if (interrupt) {
      interrupt = 0;
      luaD_throw(L, LUA_ERRRUN);
    } else {
      LuaWorldScope scope = luaW_detach(L);
      handoff = 0;
      require(pthread_mutex_lock(&active->mutex) == 0);
      active->entered = 1;
      require(pthread_cond_broadcast(&active->changed) == 0);
      while (!active->release)
        require(pthread_cond_wait(&active->changed, &active->mutex) == 0);
      require(pthread_mutex_unlock(&active->mutex) == 0);
      luaW_attach(L, scope);
    }
  }
  __real_luaQ_poll(L);
}

static void *allocate(void *context, void *pointer, size_t old, size_t size) {
  struct fixture *f = context;
  void *replacement;
  if (pointer == NULL)
    old = 0;
  require(f->live >= old);
  if (size == 0) {
    if (pointer != NULL && pointer == f->held) {
      require(pthread_mutex_lock(&f->mutex) == 0);
      f->stopped = luaW_stopped(&G(f->main)->world);
      f->entered = 1;
      require(pthread_cond_broadcast(&f->changed) == 0);
      while (!f->release)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
      f->held = NULL;
      require(pthread_mutex_unlock(&f->mutex) == 0);
    }
    free(pointer);
    f->live -= old;
    return NULL;
  }
  if ((f->deny_growth && size > old) ||
      (f->cap != 0 && size > f->cap - (f->live - old))) {
    f->denied++;
    return NULL;
  }
  replacement = realloc(pointer, size);
  if (replacement != NULL)
    f->live = f->live - old + size;
  return replacement;
}

static LuaAllocPage *pageof(void *block) {
  return luaMP_page((LuaAllocBlock *)block - 1);
}

static void throw_poll(LuaExecution *execution, lua_State *L) {
  require(execution->allocation_cache == NULL);
  luaD_throw(L, LUA_ERRRUN);
}

static void poll_pages(lua_State *L, void *unused) {
  (void)unused;
  luaQ_poll(L);
}

static void retained(lua_State *L, struct fixture *f) {
  unsigned char *first, *second;
  LuaAllocPage *page;
  lua_lock(L);
  first = luaM_malloc_(L, 128, 0);
  memset(first, 0xa5, 128);
  page = pageof(first);
  require(page != NULL && page->owner != NULL);
  lua_unlock(L);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  require(page->owner != NULL && page->owner->pages[page->pool] == page);
  f->cap = f->live;
  measured = 1;
  second = luaM_malloc_(L, 128, 0);
  measured = 0;
  require(pageof(second) == page && admissions == 0 && f->denied == 0);
  require(first[0] == 0xa5 && first[127] == 0xa5);
  f->cap = 0;
  luaM_free_(L, first, 128);
  luaM_free_(L, second, 128);
  lua_unlock(L);
}

static void pressure(lua_State *L, struct fixture *f) {
  lua_State *worker = lua_newthread(L);
  CallInfo *first, *second;
  LuaAllocPage *page;
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  first = luaM_allocframes(L, sizeof(CallInfo));
  require(first != NULL);
  page = pageof(first);
  lua_unlock(L);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaM_reclaimpages(L); /* Leave a clean, nonempty owner cache. */
  require(page->owner != NULL && page->owner->pages[page->pool] == page);
  require(__atomic_load_n(&G(L)->allocation_dirty, __ATOMIC_ACQUIRE) == NULL);
  f->cap = f->live;
  lua_unlock(L);
  lua_lock(worker);
  second = luaM_allocframes(worker, sizeof(CallInfo));
  require(second != NULL && pageof(second) == page && f->denied != 0);
  lua_unlock(worker);
  lua_lock(L);
  f->cap = 0;
  luaM_free_(L, first, sizeof(*first));
  luaM_free_(L, second, sizeof(*second));
  lua_unlock(L);
}

static int nested_call(lua_State *L) {
  lua_Integer depth = lua_tointeger(L, 1);
  if (depth == 0)
    lua_pushinteger(L, 42);
  else {
    lua_pushcfunction(L, nested_call);
    lua_pushinteger(L, depth - 1);
    lua_call(L, 1, 1);
  }
  return 1;
}

static void private_cache(lua_State *L, struct fixture *f) {
  lua_State *first = lua_newthread(L), *second = lua_newthread(L);
  lua_lock(L);
  void *foreign = luaM_malloc_(L, 128, 0);
  lua_unlock(L);

  /* Returning another owner's block and probing the local pools require
     no backing admission, even with no room to grow the heap. */
  lua_lock(second);
  f->deny_growth = 1;
  measured = 1;
  luaM_free_(second, foreign, 128);
  require(luaM_trycachedbytes(second, 128) == NULL);
  require(luaM_trycachedobject(second, 64) == NULL);
  measured = 0;
  require(f->denied == 0 && admissions == 0);
  require(luaM_realloc_(second, NULL, 0, 128) == NULL);
  require(f->denied != 0 && second->allocation == NULL);
  f->deny_growth = 0;
  lua_unlock(second);

  /* The first coroutine holds the VM loan. The second has room for a
     shallow call chain, but not a private page. Reuse it without growth. */
  if (luaE_hostinline(second)) {
    f->cap = f->live + 512;
    for (int i = 0; i < 2; i++) {
      lua_pushcfunction(second, nested_call);
      lua_pushinteger(second, 2);
      require(lua_pcall(second, 1, 1, 0) == LUA_OK);
      require(lua_gettop(second) == 1 && lua_tointeger(second, 1) == 42);
      lua_pop(second, 1);
      f->cap = f->live;
    }
    f->cap = 0;
  }

  /* A failed first allocation leaves both coroutines usable. Exercise
     the auxiliary userdata pools before either stack is retired. */
  for (int i = 0; i < 2; i++) {
    lua_State *co = i ? second : first;
    unsigned char *data = lua_newuserdatauv(co, 1024, 1);
    memset(data, i + 1, 1024);
    lua_pushinteger(co, 42 + i);
    require(lua_setiuservalue(co, 1, 1));
  }
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 2; i++) {
    lua_State *co = i ? second : first;
    unsigned char *data = lua_touserdata(co, 1);
    require(data && data[0] == i + 1 && data[1023] == i + 1);
    require(lua_getiuservalue(co, 1, 1) == LUA_TNUMBER);
    require(lua_tointeger(co, -1) == 42 + i);
  }
  lua_pop(L, 2);
  lua_gc(L, LUA_GCCOLLECT);
}

static void coroutine_cache(lua_State *L, int unwind) {
  LuaExecution execution = {0};
  LuaTaskRoot task = {0};
  NativeStackContext context = {0}, *previous;
  lua_State *first = lua_newthread(L), *second = lua_newthread(L);
  void *a, *b;
  LuaAllocPage *page;
  int status, results;
  require(luaL_loadstring(first, "return 17") == LUA_OK);
  lua_pushstring(first, "warmed before admission");
  lua_pop(first, 1);
  LuaStringCache *strings = first->strcache;
  require(strings != NULL);
  require(luaTK_admit(first, 0, &task, &execution) == LUA_OK);
  require(!first->host_cache && first->strcache == strings);
  context.execution = &execution;
  previous = luaE_setnativestackcontext(&context);
  lua_lock(first);
  a = luaM_malloc_(first, 128, 0);
  page = pageof(a);
  require(page->owner == first->allocation);
  if (unwind) {
    void *replacement;
    execution.poll = throw_poll;
    require(luaD_rawrunprotected(first, poll_pages, NULL) == LUA_ERRRUN);
    execution.poll = NULL;
    replacement = luaM_malloc_(first, 128, 0);
    require(pageof(replacement) == page);
    luaM_free_(first, replacement, 128);
  }
  lua_unlock(first);
  lua_lock(second);
  b = luaM_malloc_(second, 128, 0);
  require(pageof(b)->owner == second->allocation);
  lua_unlock(second);
  status = luaTK_resume(&task, 0, &results);
  require(status == LUA_OK && results == 1);
  require(luaTK_finish(&task, &status, &results) == LUA_OK);
  require(luaTK_collect(L, &task, &status, &results) == LUA_OK);
  require(page->owner == first->allocation && execution.task == NULL);
  lua_lock(L);
  luaM_free_(L, a, 128);
  luaM_free_(L, b, 128);
  lua_unlock(L);
  luaE_setnativestackcontext(previous);
}

struct busy_cache {
  struct fixture *fixture;
  LuaExecution execution;
  LuaTaskRoot task;
  void *block;
  LuaAllocPage *page;
};

static void *hold_cache(void *argument) {
  struct busy_cache *test = argument;
  struct fixture *f = test->fixture;
  NativeStackContext context = {0}, *previous;
  lua_State *L = test->task.thread;
  void *replacement;
  context.execution = &test->execution;
  previous = luaE_setnativestackcontext(&context);
  lua_lock(L);
  test->block = luaM_allocframes(L, sizeof(CallInfo));
  require(test->block != NULL);
  test->page = pageof(test->block);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->entered = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  replacement = luaM_allocframes(L, sizeof(CallInfo));
  require(replacement != NULL && pageof(replacement) == test->page);
  memset(replacement, 0xa5, sizeof(CallInfo));
  luaM_free_(L, replacement, sizeof(CallInfo));
  lua_unlock(L);
  luaE_setnativestackcontext(previous);
  return NULL;
}

static void busy_cache(lua_State *L, struct fixture *f) {
  struct busy_cache test = {0};
  NativeStackContext context = {0}, *previous;
  lua_State *worker = lua_newthread(L);
  pthread_t holder;
  int status, results;
  unsigned pool;
  require(luaL_loadstring(worker, "return 17") == LUA_OK);
  require(luaTK_admit(worker, 0, &test.task, &test.execution) == LUA_OK);
  test.fixture = f;
  require(pthread_create(&holder, NULL, hold_cache, &test) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->entered)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  lua_lock(L);
  pool = test.page->pool;
  luaM_free_(L, test.block, sizeof(CallInfo));
  measured = 1;
  luaM_reclaimpages(L);
  measured = 0;
  require(stops == 0 && test.page->owner == worker->allocation);
  lua_unlock(L);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_join(holder, NULL) == 0);
  lua_lock(L);
  measured = 1;
  luaM_reclaimpages(L);
  measured = 0;
  require(stops == 0 && worker->allocation->pages[pool] == NULL);
  lua_unlock(L);
  context.execution = &test.execution;
  previous = luaE_setnativestackcontext(&context);
  status = luaTK_resume(&test.task, 0, &results);
  require(status == LUA_OK && results == 1);
  require(luaTK_finish(&test.task, &status, &results) == LUA_OK);
  require(luaTK_collect(L, &test.task, &status, &results) == LUA_OK);
  luaE_setnativestackcontext(previous);
}

enum { RETURN_WORKERS = 3, RETURN_BLOCKS = 30000 };
struct remote_returns {
  lua_State *workers[RETURN_WORKERS];
  void **blocks;
  unsigned ready, start, done;
};
struct return_worker {
  struct remote_returns *test;
  unsigned index;
};

static void *return_blocks(void *argument) {
  struct return_worker *worker = argument;
  struct remote_returns *test = worker->test;
  lua_State *L = test->workers[worker->index];
  unsigned i;
  lua_lock(L);
  __atomic_fetch_add(&test->ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&test->start, __ATOMIC_ACQUIRE))
    luaX_pollrequests(L);
  for (i = worker->index; i < RETURN_BLOCKS; i += RETURN_WORKERS) {
    luaM_free_(L, test->blocks[i], 64);
    if (i % 127 == 0)
      luaX_pollrequests(L);
  }
  lua_unlock(L);
  __atomic_fetch_add(&test->done, 1, __ATOMIC_RELEASE);
  return NULL;
}

static void remote_returns(lua_State *L) {
  struct remote_returns test = {0};
  struct return_worker workers[RETURN_WORKERS];
  pthread_t threads[RETURN_WORKERS];
  unsigned i;
  test.blocks = calloc(RETURN_BLOCKS, sizeof(*test.blocks));
  require(test.blocks != NULL);
  for (i = 0; i < RETURN_WORKERS; i++)
    test.workers[i] = lua_newthread(L);
  lua_lock(L);
  for (i = 0; i < RETURN_BLOCKS; i++) {
    test.blocks[i] = luaM_malloc_(L, 64, 0);
    memset(test.blocks[i], (int)i, 64);
  }
  lua_unlock(L);
  for (i = 0; i < RETURN_WORKERS; i++) {
    workers[i].test = &test;
    workers[i].index = i;
    require(pthread_create(&threads[i], NULL, return_blocks, &workers[i]) == 0);
  }
  while (__atomic_load_n(&test.ready, __ATOMIC_ACQUIRE) != RETURN_WORKERS) {
  }
  lua_lock(L);
  __atomic_store_n(&test.start, 1, __ATOMIC_RELEASE);
  measured = 1;
  do {
    luaM_reclaimpages(L);
  } while (__atomic_load_n(&test.done, __ATOMIC_ACQUIRE) != RETURN_WORKERS);
  measured = 0;
  require(stops == 0);
  lua_unlock(L);
  for (i = 0; i < RETURN_WORKERS; i++)
    require(pthread_join(threads[i], NULL) == 0);
  lua_lock(L);
  luaM_reclaimpages(L);
  require(G(L)->allocation_dirty == NULL && G(L)->allocation_pending == NULL &&
          G(L)->allocation_retired == NULL &&
          G(L)->allocation_returning == NULL);
  lua_unlock(L);
  free(test.blocks);
}

static void check_sparse_release(lua_State *worker, LuaAllocationCache *cache) {
  lua_lock(worker);
  for (int i = 0; i < 2; i++) {
    void *block;
    LuaAllocPage *page;
    locks = 0;
    counting_locks = 1;
    luaM_releasecache(worker, cache);
    counting_locks = 0;
    require(locks == 0);
    block = luaM_malloc_(worker, 128, 0);
    page = pageof(block);
    if (cache == NULL)
      cache = worker->allocation;
    require(cache != NULL && page->owner == cache);
    counting_locks = 1;
    luaM_releasecache(worker, cache);
    counting_locks = 0;
    require(locks == 1 && page->owner == NULL);
    luaM_free_(worker, block, 128);
    luaM_reclaimpages(worker);
  }
  lua_unlock(worker);
}

static void sparse_release(lua_State *L) {
  lua_State *first = lua_newthread(L);
  lua_State *second = lua_newthread(L);
  check_sparse_release(first, &G(L)->host_allocation);
  check_sparse_release(second, second->allocation);
  lua_pop(L, 2);
}

static void growth_handoff(lua_State *L, int collect) {
  LuaAllocationCache cache = {0};
  LuaExecution execution = {0};
  void *owner = &execution;
  NativeStackContext context = {0}, *previous;
  void **blocks = calloc(5000, sizeof(*blocks)), *replacement;
  size_t bytes, cold = 0;
  unsigned count = 0, i;
  require(blocks != NULL);
  cache.global = G(L);
  cache.permission = &owner;
  execution.allocation_cache = &cache;
  context.execution = &execution;
  previous = luaE_setnativestackcontext(&context);
  lua_lock(L);
  do {
    require(count < 5000);
    blocks[count] = luaM_malloc_(L, 128, 0);
    bytes = pageof(blocks[count++])->bytes;
    if (cold == 0)
      cold = bytes;
  } while (bytes < 65536);
  luaM_releasecache(L, &cache); /* admission can return to another task/slot */
  replacement = luaM_malloc_(L, 128, 0);
  require(pageof(replacement)->bytes >= bytes);
  luaM_free_(L, replacement, 128);
  for (i = 0; i < count; i++)
    luaM_free_(L, blocks[i], 128);
  if (collect) {
    lua_unlock(L);
    lua_gc(L, LUA_GCCOLLECT);
    lua_lock(L);
    replacement = luaM_malloc_(L, 128, 0);
    require(pageof(replacement)->bytes == cold);
    luaM_free_(L, replacement, 128);
  }
  luaM_releasecache(L, &cache);
  lua_unlock(L);
  luaE_setnativestackcontext(previous);
  free(blocks);
}

/* Leave one live block on the cold page. Each new borrower can reuse
 * the other slots but needs one more page to finish its burst. */
static size_t host_burst(lua_State *L, LuaAllocPage *first,
                         struct fixture *limit) {
  lua_State *worker = lua_newthread(L);
  void *blocks[16];
  unsigned i, count = first->capacity;
  size_t bytes;
  require(count > 1 && count <= sizeof(blocks) / sizeof(*blocks));
  lua_lock(worker);
  require(worker->host_cache);
  if (limit)
    limit->cap = limit->live + first->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA;
  for (i = 0; i < count; ++i) {
    blocks[i] = luaM_malloc_(worker, 128, 0);
    require((pageof(blocks[i]) == first) == (i + 1 < count));
  }
  bytes = pageof(blocks[count - 1])->bytes;
  if (limit)
    limit->cap = 0;
  luaM_releasecache(worker, &G(L)->host_allocation);
  for (i = 0; i < count; ++i)
    luaM_free_(worker, blocks[i], 128);
  luaM_reclaimpages(worker);
  luaE_returnhostcache(worker);
  lua_unlock(worker);
  lua_pop(L, 1);
  return bytes;
}

static void host_growth(lua_State *L, struct fixture *f) {
  LuaCacheBorrow borrow = {0};
  lua_State *worker;
  unsigned char *held;
  LuaAllocPage *first;
  size_t cold;
  /* A reclaimer can hold the cache without a stack to publish. A stop
   * must leave that reservation intact and the cache reusable on return. */
  lua_lock(L);
  require(luaMC_borrow(L, &G(L)->host_allocation, &borrow, 0));
  luaW_stop(L);
  luaW_start(L);
  require(G(L)->host_permission != NULL);
  luaMC_return(&borrow);
  luaMC_notify(&borrow);
  lua_unlock(L);
  worker = lua_newthread(L);
  lua_lock(worker);
  held = luaM_malloc_(worker, 128, 0);
  memset(held, 0xa5, 128);
  first = pageof(held);
  require(first->owner == &G(L)->host_allocation);
  luaE_returnhostcache(worker);
  lua_unlock(worker);
  lua_pop(L, 1);

  cold = host_burst(L, first, NULL);
  require(host_burst(L, first, NULL) > cold);
  lua_gc(L, LUA_GCCOLLECT);
  require(host_burst(L, first, NULL) == cold);
  require(host_burst(L, first, NULL) == cold);
  require(host_burst(L, first, NULL) > cold);
  require(host_burst(L, first, f) == first->bytes && f->denied == 1);
  require(host_burst(L, first, NULL) == cold);
  require(held[0] == 0xa5 && held[127] == 0xa5);
  lua_lock(L);
  luaM_free_(L, held, 128);
  lua_unlock(L);
}

struct string_borrow {
  lua_State *stack;
  LuaExecution execution;
  pthread_t thread;
};
static __thread struct string_borrow *incoming;

/* The gate names the incoming execution before it can touch the stack. */
static void *borrow_stack(void *arg) {
  struct string_borrow *b = arg;
  NativeStackContext context = {0}, *previous;
  context.execution = &b->execution;
  previous = luaE_setnativestackcontext(&context);
  lua_lock(b->stack);
  lua_unlock(b->stack);
  luaE_setnativestackcontext(previous);
  return NULL;
}

/* Pause the public string push after bounded admission until the second
 * thread has claimed the full gate and is waiting for our ticket. */
__typeof__(luaS_trylongstr) __real_luaS_trylongstr, __wrap_luaS_trylongstr;
TString *__wrap_luaS_trylongstr(lua_State *L, const char *src, size_t length,
                                int *fresh) {
  struct string_borrow *b = incoming;
  if (b == NULL)
    return __real_luaS_trylongstr(L, src, length, fresh);
  incoming = NULL;
  require(b->stack == L && fresh != NULL);
  require(pthread_create(&b->thread, NULL, borrow_stack, b) == 0);
  while (luaX_boundcontext(L) == NULL)
    sched_yield();
  TString *result = __real_luaS_trylongstr(L, src, length, fresh);
  require(result != NULL && *fresh);
  return result;
}

static void warm_string(lua_State *L, LuaAllocationCache *cache,
                        const char *text, size_t length) {
  LuaAllocPage *page;
  lua_lock(L);
  do {
    TString *s = luaS_cachelstr(L, text, length);
    page = pageof(s);
    require(page != NULL && page->owner == cache);
    setsvalue2s(L, L->top.p, s);
    api_incr_top(L);
  } while (!luaMP_haslocal(page));
  lua_unlock(L);
}

static void string_handoff(lua_State *L, int host) {
  char text[96] = {0};
  struct string_borrow b = {.stack = host ? lua_newthread(L) : L};
  lua_State *worker = b.stack;
  LuaAllocationCache cache = {0};
  NativeStackContext context = {0}, *previous;
  void *owner = &b.execution;
  size_t length;
  LuaAllocationCache *expected = host ? &G(L)->host_allocation : L->allocation;
  require(worker->host_cache == host);
  warm_string(worker, expected, text, sizeof(text));
  /* Warm a distinct page in the incoming slot, in the same size class. */
  cache.global = G(L);
  cache.permission = &owner;
  b.execution.allocation_cache = &cache;
  context.execution = &b.execution;
  previous = luaE_setnativestackcontext(&context);
  warm_string(L, &cache, text, sizeof(text));
  luaE_setnativestackcontext(previous);

  lua_lock(L);
  G(L)->pacer.hard = MAX_LMEM;
  luaE_setdebt(G(L), LUA_GC_ASSIST_BYTES);
  lua_unlock(L);
  text[0] = 'x';
  incoming = &b;
  lua_pushlstring(worker, text, sizeof(text));
  require(incoming == NULL);
  require(pthread_join(b.thread, NULL) == 0);
  const char *value = lua_tolstring(worker, -1, &length);
  require(length == sizeof(text) && memcmp(value, text, length) == 0);
  lua_lock(worker);
  require(pageof(tsvalue(s2v(worker->top.p - 1)))->owner == expected);
  lua_unlock(worker);
  lua_lock(L);
  luaM_releasecache(L, &cache);
  lua_unlock(L);

  /* Even a warm page must give a due collector step a chance to run. */
  warm_string(worker, expected, text, sizeof(text));
  lua_gc(L, LUA_GCRESTART);
  require(luaC_needstep(worker) && !luaC_tracing(worker) &&
          !luaC_sweeping(worker));
  text[0] = 'y';
  lua_pushlstring(worker, text, sizeof(text));
  require(luaC_tracing(worker) || luaC_sweeping(worker) ||
          !luaC_needstep(worker));
}

static void assist_rebind(lua_State *L) {
  LuaAllocationCache caches[2] = {{0}};
  LuaExecution execution = {0};
  NativeStackContext context = {0}, *previous;
  void *owners[2] = {&execution, NULL}, *empty;
  CallInfo *frames[64], *kept[64], *result;
  LuaAllocPage *last = NULL;
  unsigned i, count = 0;
  for (i = 0; i < 2; i++) {
    caches[i].global = G(L);
    caches[i].permission = &owners[i];
  }
  execution.allocation_cache = &caches[0];
  context.execution = &execution;
  previous = luaE_setnativestackcontext(&context);
  lua_lock(L);
  for (i = 0; i < 64; i++) {
    frames[i] = luaM_allocframes(L, sizeof(CallInfo));
    require(frames[i] != NULL);
  }
  for (i = 0; i < 64; i++) {
    LuaAllocPage *page = pageof(frames[i]);
    if (page != last)
      kept[count++] = frames[i];
    else
      luaM_free_(L, frames[i], sizeof(*frames[i]));
    last = page;
  }
  require(count >= 3);
  empty = luaM_malloc_(L, 512, 0);
  luaM_free_(L, empty, 512);
  luaM_releasecache(L, &caches[0]);
  /* The assist offers partial frame pages, then returns the empty page's
   * backing. Its admission lends the first slot and resumes on a warm second
   * slot. Another offered page remains, so a stale empty-cache assumption is
   * falsifiable rather than silently taking the later backing slow path. */
  rebind_cache = &caches[1];
  rebind_execution = &execution;
  result = luaM_allocframes(L, sizeof(CallInfo));
  require(rebind_execution == NULL && result != NULL && result != rebind_frame);
  require(pageof(result) == pageof(rebind_frame));
  for (i = 0; i < count; i++)
    luaM_free_(L, kept[i], sizeof(*kept[i]));
  luaM_free_(L, result, sizeof(*result));
  luaM_free_(L, rebind_frame, sizeof(*rebind_frame));
  luaM_releasecache(L, &caches[1]);
  lua_unlock(L);
  luaE_setnativestackcontext(previous);
}

static void single_boundary(lua_State *L) {
  void *block;
  lua_lock(L);
  luaM_reclaimpages(L);
  block = luaM_malloc_(L, 128, 0);
  luaM_free_(L, block, 128);
  measured = 1;
  luaC_finishreclaim(L);
  measured = 0;
  require(stops ==
          0); /* page lifetime handoff never stops application workers */
  lua_unlock(L);
}

static void physical_credit(lua_State *L) {
  void *block;
  l_mem charged, pending, debt;
  lua_lock(L);
  block = luaM_malloc_(L, 128, 0);
  luaW_stop(L);
  charged = gettotalbytes(G(L));
  pending = G(L)->GCretired;
  debt = luaE_getdebt(G(L));
  luaM_retire_(L, block, 128);
  require(gettotalbytes(G(L)) == charged && G(L)->GCretired == pending + 128);
  require(luaE_getdebt(G(L)) == debt + 128);
  luaW_start(L);
  measured = 1;
  luaM_free_(L, block, 128);
  luaM_flushdebt(L);
  measured = 0;
  require(stops == 0 && gettotalbytes(G(L)) == charged - 128);
  require(G(L)->GCretired == pending && luaE_getdebt(G(L)) == debt + 128);
  luaM_reclaimpages(L);
  measured = 1;
  luaC_finishreclaim(L);
  measured = 0;
  require(stops == 0); /* physical accounting needs no pacing rendezvous */
  lua_unlock(L);
}

static void garbage(lua_State *L, struct fixture *f, int hold) {
  enum { BLOCKS = 100000, BYTES = 64 };
  void **blocks = calloc(BLOCKS, sizeof(*blocks));
  unsigned i;
  require(blocks != NULL);
  lua_lock(L);
  for (i = 0; i < BLOCKS; i++) {
    blocks[i] = luaM_malloc_(L, BYTES, 0);
    memset(blocks[i], (unsigned char)i, BYTES);
  }
  if (hold)
    f->held = luaMP_backing(pageof(blocks[BLOCKS / 2]));
  for (i = 0; i < BLOCKS; i++)
    luaM_free_(L, blocks[i], BYTES);
  lua_unlock(L);
  free(blocks);
}

static void pages(lua_State *L, void *unused) {
  (void)unused;
  luaM_reclaimpages(L);
}

static void *collect(void *context) {
  struct fixture *f = context;
  if (f->help) {
    lua_lock(f->main);
    handoff = 1;
    luaM_reclaimpages(f->main);
    require(handoff == 0);
    lua_unlock(f->main);
  } else
    require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  return NULL;
}

static void joined(lua_State *L, struct fixture *f, int help) {
  lua_State *worker = lua_newthread(L);
  pthread_t collector;
  require(luaL_loadstring(worker,
                          "return function() local sum=0; for i=1,200000 do "
                          "sum=sum+i end; return sum end") == LUA_OK);
  require(lua_pcall(worker, 0, 1, 0) == LUA_OK);
  lua_pushvalue(worker, -1);
  require(lua_pcall(worker, 0, 1, 0) == LUA_OK);
  lua_pop(worker,
          1); /* warm stack/frame storage before holding the allocator */
  garbage(L, f, !help);
  f->help = (unsigned)help;
  require(pthread_create(&collector, NULL, collect, f) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->entered)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  if (help) {
    lua_lock(worker);
    luaM_reclaimpages(worker);
    require(__atomic_load_n(&G(worker)->allocation_pending, __ATOMIC_ACQUIRE) ==
            NULL);
    lua_unlock(worker);
  } else {
    require(f->stopped == 0);
    lua_pushvalue(worker, -1);
    require(lua_pcall(worker, 0, 1, 0) == LUA_OK);
    require(lua_tointeger(worker, -1) == (lua_Integer)20000100000LL);
  }
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_join(collector, NULL) == 0);
}

int main(int argc, char **argv) {
  struct fixture f = {0};
  lua_State *L;
  require(argc == 2);
  require(pthread_mutex_init(&f.mutex, NULL) == 0);
  require(pthread_cond_init(&f.changed, NULL) == 0);
  L = lua_newstate(allocate, &f, 0);
  require(L != NULL);
  f.main = L;
  active = &f;
  lua_gc(L, LUA_GCSTOP);
  lua_gc(L, LUA_GCCOLLECT);
  if (strcmp(argv[1], "retained") == 0)
    retained(L, &f);
  else if (strcmp(argv[1], "private_cache") == 0)
    private_cache(L, &f);
  else if (strcmp(argv[1], "pressure") == 0)
    pressure(L, &f);
  else if (strcmp(argv[1], "coroutine_cache") == 0 ||
           strcmp(argv[1], "coroutine_cache_unwind") == 0)
    coroutine_cache(L, strcmp(argv[1], "coroutine_cache_unwind") == 0);
  else if (strcmp(argv[1], "busy_cache") == 0)
    busy_cache(L, &f);
  else if (strcmp(argv[1], "remote_returns") == 0)
    remote_returns(L);
  else if (strcmp(argv[1], "sparse_release") == 0)
    sparse_release(L);
  else if (strcmp(argv[1], "growth_handoff") == 0 ||
           strcmp(argv[1], "growth_epoch") == 0)
    growth_handoff(L, strcmp(argv[1], "growth_epoch") == 0);
  else if (strcmp(argv[1], "host_growth") == 0)
    host_growth(L, &f);
  else if (strcmp(argv[1], "string_handoff") == 0 ||
           strcmp(argv[1], "host_string_handoff") == 0)
    string_handoff(L, strcmp(argv[1], "host_string_handoff") == 0);
  else if (strcmp(argv[1], "assist_rebind") == 0)
    assist_rebind(L);
  else if (strcmp(argv[1], "boundary") == 0)
    single_boundary(L);
  else if (strcmp(argv[1], "credit") == 0)
    physical_credit(L);
  else if (strcmp(argv[1], "overlap") == 0 || strcmp(argv[1], "helpers") == 0)
    joined(L, &f, strcmp(argv[1], "helpers") == 0);
  else {
    int finite = strcmp(argv[1], "finite") == 0;
    require(finite || strcmp(argv[1], "unwind") == 0);
    garbage(L, &f, 0);
    lua_lock(L);
    if (finite) {
      produce = 1;
      luaM_reclaimpages(L);
      produce = 0;
      require(polls >= 2 && __atomic_load_n(&G(L)->allocation_dirty,
                                            __ATOMIC_ACQUIRE) != NULL);
    } else {
      interrupt = 1;
      require(luaD_rawrunprotected(L, pages, NULL) == LUA_ERRRUN);
      require(interrupt == 0 && L->world_depth == 0 && luaW_scope(L).heap == 0);
      require(__atomic_load_n(&G(L)->allocation_pending, __ATOMIC_ACQUIRE) !=
              NULL);
    }
    luaM_reclaimpages(L);
    require(__atomic_load_n(&G(L)->allocation_pending, __ATOMIC_ACQUIRE) ==
            NULL);
    lua_unlock(L);
  }
  lua_close(L);
  require(f.live == 0);
  require(pthread_cond_destroy(&f.changed) == 0);
  require(pthread_mutex_destroy(&f.mutex) == 0);
  return 0;
}
