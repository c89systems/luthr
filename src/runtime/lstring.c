/*
** $Id: lstring.c $
** String table (keeps all strings handled by Lua)
** See Copyright Notice in lua.h
*/

#define lstring_c
#define LUA_CORE

#include "lprefix.h"


#include <string.h>
#include <sched.h>

#include "lua.h"

#include "laccess.h"
#include "ldebug.h"
#include "ldo.h"
#include "lexec.h"
#include "lmem.h"
#include "lmemlocal.h"
#include "lobject.h"
#include "lroots.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#include "ltablestorage.h"
#include "luserdata.h"


/*
** Maximum size for string table.
*/
#define MAXSTRTB luaM_limitN(INT_MAX, uintptr_t)

/* Low hash bits select a partition and the remaining bits select a bucket. */
#define stringtableof(g,h) (&(g)->strt[(h) % LUA_STRING_SHARDS])
#define stringbucket(h,n) lmod((h) / LUA_STRING_SHARDS, (n))
#define BUSY_BUCKET cast(uintptr_t, 1)
#define MOVED_BUCKET cast(uintptr_t, 2)
#define BUCKET_FLAGS (BUSY_BUCKET | MOVED_BUCKET)

_Static_assert(_Alignof(TString) >= 4, "string bucket flag alignment");

struct LuaStringIndex {
  unsigned size;
  uintptr_t buckets[];
};

static size_t indexbytes (unsigned size) {
  return sizeof(LuaStringIndex) + cast_sizet(size) * sizeof(uintptr_t);
}

static LuaStringIndex *newindex (lua_State *L, unsigned size) {
  LuaStringIndex *image = luaM_alloccontrol(L, indexbytes(size));
  if (image != NULL) {
    image->size = size;
    memset(image->buckets, 0, cast_sizet(size) * sizeof(uintptr_t));
  }
  return image;
}

void luaS_freeindex (lua_State *L, LuaStringIndex *index) {
  if (index != NULL) luaM_freemem(L, index, indexbytes(index->size));
}

unsigned luaS_indexsize (const stringtable *table) {
  return __atomic_load_n(&table->index, __ATOMIC_ACQUIRE)->size;
}

l_sinline uintptr_t *bucketfor (LuaStringIndex *index, unsigned hash) {
  return &index->buckets[stringbucket(hash, index->size)];
}

/* Compute the bucket offset from the shard while validating its image.
** A resize publishes the new image before its capacity. If the two
** loads straddle publication, retry before touching any bucket. */
l_sinline uintptr_t *probebucket (stringtable *tb, unsigned hash,
                                 uintptr_t *observed, unsigned *size) {
  unsigned capacity = __atomic_load_n(&tb->capacity, __ATOMIC_ACQUIRE);
  LuaStringIndex *index = __atomic_load_n(&tb->index, __ATOMIC_ACQUIRE);
  uintptr_t *bucket;
  if (capacity != index->size) return NULL;
  bucket = &index->buckets[stringbucket(hash, capacity)];
  *observed = __atomic_load_n(bucket, __ATOMIC_ACQUIRE);
  if (size != NULL) *size = capacity;
  return bucket;
}

l_sinline TString *buckethead (uintptr_t word) {
  return cast(TString *, word & ~BUCKET_FLAGS);
}

l_sinline LUA_ARM_INLINE int claimbucket (uintptr_t *bucket, uintptr_t observed) {
  return !(observed & BUCKET_FLAGS) &&
    __atomic_compare_exchange_n(bucket, &observed, observed | BUSY_BUCKET, 0,
                                 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* A structural owner already excludes a second resize. Bucket holders
** finish before allocating backing storage or reaching a safepoint. */
static uintptr_t waitbucket (uintptr_t *bucket) {
  for (;;) {
    uintptr_t observed = __atomic_load_n(bucket, __ATOMIC_ACQUIRE);
    lua_assert(!(observed & MOVED_BUCKET));
    if (claimbucket(bucket, observed)) return observed;
    sched_yield();
  }
}


/*
** generic equality for strings
*/
int luaS_eqstr (TString *a, TString *b) {
  size_t len1, len2;
  const char *s1 = getlstr(a, len1);
  const char *s2 = getlstr(b, len2);
  return ((len1 == len2) &&  /* equal length and ... */
          (memcmp(s1, s2, len1) == 0));  /* equal contents */
}


static unsigned hashbytes (const char *str, size_t l, unsigned h) {
  /* FNV-1a updates let large copies keep hashing across safepoints. */
  for (; l > 0; l--)
    h = (h ^ cast_byte(str[l - 1])) * UINT32_C(16777619);
  return h;
}


/* MurmurHash3's finalizer distributes the low shard and slot bits. */
static unsigned finishhash (unsigned h) {
  h = (h ^ (h >> 16)) * UINT32_C(0x85ebca6b);
  h = (h ^ (h >> 13)) * UINT32_C(0xc2b2ae35);
  return h ^ (h >> 16);
}


unsigned luaS_hash (const char *str, size_t l, unsigned seed) {
  return finishhash(hashbytes(str, l, seed ^ cast_uint(l)));
}

unsigned luaS_computelonghash (TString *ts) {
  unsigned hash;
  if (__atomic_load_n(&ts->extra, __ATOMIC_RELAXED) & LSTR_ZEROHASH) return 0;
  lua_assert(ts->shrlen == LSTRREG && ts->u.lnglen <= LUA_NATIVE_WORK_SLICE);
  /* Both the seed and contents are immutable. Concurrent first users may
  ** compute the same hash without waiting or reading one another's input. */
  hash = luaS_hash(getlngstr(ts), ts->u.lnglen, ts->storage.seed);
  if (hash == 0) __atomic_fetch_or(&ts->extra, LSTR_ZEROHASH, __ATOMIC_RELAXED);
  else __atomic_store_n(&ts->hash, hash, __ATOMIC_RELAXED);
  return hash;
}

/* Lookup must be bounded even under table ownership. Hash larger strings
** before publication, while the constructor still owns the result. */
void luaS_finishlongstr (TString *ts) {
  unsigned seed = ts->hash;
  lua_assert(ts->tt == LUA_VLNGSTR);
  if (ts->shrlen == LSTRREG) {
    if (ts->u.lnglen <= LUA_NATIVE_WORK_SLICE) return;
    seed = ts->storage.seed;
  }
  ts->hash = luaS_hash(getlngstr(ts), ts->u.lnglen, seed);
  ts->extra = ts->hash == 0;
}


/* The result must remain rooted across polls. A source requests a copy;
** otherwise the caller has already filled the result in place. */
void luaS_buildlongstr (lua_State *L, TString *ts, const char *src,
                        unsigned *work) {
  size_t remaining = ts->u.lnglen;
  char *dest = getlngstr(ts);
  unsigned hash = ts->storage.seed ^ cast_uint(remaining);
  lua_assert(ts->tt == LUA_VLNGSTR && ts->shrlen == LSTRREG && ts->hash == 0);
  if (remaining <= LUA_NATIVE_WORK_SLICE) {
    if (src != NULL) {
      memcpy(dest, src, remaining);
      luaQ_workn(L, work, remaining);
    }
    return;
  }
  while (remaining != 0) {
    size_t chunk = remaining < 1024u ? remaining : 1024u;
    remaining -= chunk;
    if (src != NULL) memcpy(dest + remaining, src + remaining, chunk);
    hash = hashbytes(dest + remaining, chunk, hash);
    luaQ_workn(L, work, chunk);
  }
  ts->hash = finishhash(hash);
  ts->extra = ts->hash == 0;
}


/* The old array remains readable until its last borrower leaves. A reader
** can follow links altered by the rehash, but it compares complete strings
** and retries through the authoritative index on a miss. */
static int resizeindex (lua_State *L, stringtable *tb, unsigned size,
                        int stopped) {
  LuaStringIndex *old, *image;
  LuaTableRetirement *retired = NULL;
  unsigned i;
  if (!stopped) {
    retired = luaM_realloc_(L, NULL, 0, sizeof(*retired));
    if (retired == NULL) return 0;
  }
  image = newindex(L, size);
  if (image == NULL) {
    if (retired != NULL) luaM_free(L, retired);
    return 0;
  }
  old = tb->index;
  for (i = 0; i < old->size; i++) {
    /* A writer preceding the move changes this chain. A later writer
    ** must enter through the new image. */
    uintptr_t observed = waitbucket(&old->buckets[i]);
    TString *string = buckethead(observed);
    __atomic_store_n(&old->buckets[i], observed | MOVED_BUCKET, __ATOMIC_RELEASE);
    while (string != NULL) {
      TString *next = string->u.hnext;
      uintptr_t *bucket = bucketfor(image, string->hash);
      __atomic_store_n(&string->u.hnext, buckethead(*bucket), __ATOMIC_RELEASE);
      *bucket = cast(uintptr_t, string);
      string = next;
    }
  }
  __atomic_store_n(&tb->index, image, __ATOMIC_RELEASE);
  __atomic_store_n(&tb->capacity, size, __ATOMIC_RELEASE);
  if (retired == NULL) luaS_freeindex(L, old);
  else {
    *retired = (LuaTableRetirement){
      .nodes = old, .node_bytes = indexbytes(old->size)
    };
    luaHS_publish(L, retired, 0);
  }
  return 1;
}

void luaS_shrink (lua_State *L) {
  global_State *g = G(L);
  unsigned i;
  for (i = 0; i < LUA_STRING_SHARDS; i++) {
    stringtable *tb = &g->strt[i];
    unsigned size = luaS_indexsize(tb);
    unsigned target = size;
    while (target > LUA_STRING_INITIAL_SLOTS &&
           __atomic_load_n(&tb->nuse, __ATOMIC_RELAXED) < target / 4)
      target /= 2;
    if (target == size) continue;
    /* A parked allocator can retain the shard across the stop. */
    if (luaA_lockowner(&tb->access) != NULL || !resizeindex(L, tb, target, 1))
      __atomic_store_n(&g->shrink_strings, 1, __ATOMIC_RELAXED);
  }
}


/*
** Invalidate the weak API caches before sweeping. Only the next owner
** needs to clear a coroutine's entries before it can dereference them.
*/
void luaS_clearcache (global_State *g) {
  if (l_unlikely(++g->strcache_epoch == 0)) {
    LuaParticipation *participant;
    g->strcache_epoch = 1;
    if (g->host_strings != NULL) g->host_strings->epoch = 0;
    for (participant = g->world.participants; participant != NULL;
         participant = participant->next) {
      LuaStringCache *cache = participant->thread->strcache;
      if (cache != NULL) {
        cache->epoch = cache->pointer.epoch = 0;
        cache->native_string_epoch = 0;
        memset(cache->chunks, 0, sizeof(cache->chunks));
#if LUA_MATCH_CACHE_SIZE
        memset(cache->matches, 0, sizeof(cache->matches));
#endif
      }
    }
  }
}


size_t luaS_sizelngstr (size_t len, int kind) {
  switch (kind) {
    case LSTRREG:  /* regular long string */
      /* don't need 'falloc'/'ud', but need space for content */
      return sizestrreg(len);
    case LSTRFIX:  /* fixed external long string */
      /* don't need 'falloc'/'ud' */
      return offsetof(TString, storage);
    default:  /* external long string with deallocation */
      lua_assert(kind == LSTRMEM);
      return sizeof(TString);
  }
}


/*
** creates a new string object
*/
static TString *createstrobj (lua_State *L, size_t totalsize, lu_byte tag,
                              unsigned h) {
  TString *ts;
  GCObject *o;
  o = luaC_newobj(L, tag, totalsize);
  ts = gco2ts(o);
  ts->hash = h;
  ts->extra = 0;
  return ts;
}


static void copyshrstr (TString *ts, const char *str, size_t len) {
  ts->shrlen = cast(ls_byte, len);
  memcpy(getshrstr(ts), str, len);
  getshrstr(ts)[len] = '\0';
}


void luaS_anchorkey (lua_State *L, TString **root, const char *name) {
  if (__atomic_load_n(root, __ATOMIC_ACQUIRE) == NULL) {
    LuaNativeRoot temporary;
    TString *key, *expected = NULL;
    luaR_pushroot(L, &temporary);
    key = luaS_new(L, name);
    setsvalue(L, &temporary.value, key);
    luaC_tracepointer(L, key);
    __atomic_compare_exchange_n(root, &expected, key, 0,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    luaR_poproot(L, &temporary);
  }
}


/* These values are part of global_State and never enter the GC lists. */
static void initfixedstr (TString *ts, const char *str, size_t len,
                           unsigned seed) {
  ts->tt = LUA_VSHRSTR;
  setmarked(obj2gco(ts), bitmask(QUEUEDBIT) | G_OLD);
  ts->next = NULL;
  ts->extra = 0;
  ts->hash = luaS_hash(str, len, seed);
  ts->u.hnext = NULL;
  copyshrstr(ts, str, len);
}


/*
** Initialize the dynamic intern table and the immutable byte strings.
*/
void luaS_init (lua_State *L) {
  global_State *g = G(L);
  int i;
  for (i = 0; i < LUA_STRING_SHARDS; i++) {
    stringtable *tb = &g->strt[i];
    tb->capacity = LUA_STRING_INITIAL_SLOTS;
    tb->index = newindex(L, LUA_STRING_INITIAL_SLOTS);
    if (tb->index == NULL) luaM_error(L);
  }
  /* pre-create memory-error message */
  g->memerrmsg = luaS_newliteral(L, MEMERRMSG);
  luaC_fix(L, obj2gco(g->memerrmsg));  /* it should never be collected */
  g->errerrmsg = luaS_newliteral(L, "error in error handling");
  luaC_fix(L, obj2gco(g->errerrmsg));
  g->stoperrmsg = luaS_newliteral(L, "task stopped");
  luaC_fix(L, obj2gco(g->stoperrmsg));
  g->limiterrmsg = luaS_newliteral(L, "Lua instruction limit exceeded");
  luaC_fix(L, obj2gco(g->limiterrmsg));
  initfixedstr(&g->empty_string, "", 0, g->seed);
  for (i = 0; i <= UCHAR_MAX; i++) {
    char byte = cast_char(i);
    initfixedstr(&g->byte_strings[i], &byte, 1, g->seed);
  }
}


static TString *initlong (lua_State *L, GCObject *object, size_t l) {
  TString *ts = gco2ts(object);
  ts->hash = 0;
  ts->u.lnglen = l;
  ts->shrlen = LSTRREG;  /* signals that it is a regular long string */
  ts->storage.seed = G(L)->seed;
  ts->contents = cast_charp(ts) + REGULAR_STRING_HEADER;
  ts->contents[l] = '\0';  /* ending 0 */
  return ts;
}

TString *luaS_createlngstrobj (lua_State *L, size_t l, int result) {
  GCObject *object;
  if (l_unlikely(l >= MAX_SIZE - sizeof(TString))) luaM_toobig(L);
  object = result ? luaC_newresultstring(L, sizestrreg(l))
                  : luaC_newobj(L, LUA_VLNGSTR, sizestrreg(l));
  return initlong(L, object, l);
}

/* These blocks have no live references. Keep the size and allocation
** ownership intact so page accounting and a concurrent sweep agree. */
static TString *copyrecycled (TString *ts, const char *str, size_t len,
                              int *fresh) {
  lu_byte flags = __atomic_load_n(&ts->extra, __ATOMIC_RELAXED);
  __atomic_store_n(&ts->hash, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&ts->extra, cast_byte(flags & ~(LSTR_RECYCLE | LSTR_ZEROHASH)),
                   __ATOMIC_RELAXED);
  memcpy(getlngstr(ts), str, len);
  *fresh = 1;
  return ts;
}

/* The caller holds the stack and excludes concurrent marking. A null
** 'fresh' permits ordinary allocation and immutable content hits only.
** Only the bounded API call can publish a fresh-string observation. */
TString *luaS_trylongstr (lua_State *L, const char *str, size_t len, int *fresh) {
  TString *ts = L->task_string;
  GCObject *object;
  /* The stack claim protects the recent result against sweep and transfer. */
  if (ts != NULL && ts->shrlen == LSTRREG && ts->u.lnglen == len) {
    lu_byte flags = __atomic_load_n(&ts->extra, __ATOMIC_RELAXED);
    if (!(flags & LSTR_RECYCLE)) {
      if (memcmp(getlngstr(ts), str, len) == 0) return ts;
    }
    else if (fresh != NULL) return copyrecycled(ts, str, len, fresh);
  }
  if (fresh != NULL) {
    LuaStringCache *cache = L->strcache;
    if (cache != NULL && cache->native_string_epoch == G(L)->strcache_epoch) {
      ts = cache->native_string;
      if (ts != NULL && ts->u.lnglen == len) {
        if (__atomic_load_n(&ts->extra, __ATOMIC_RELAXED) & LSTR_RECYCLE) {
          cache->native_string = NULL;
          return copyrecycled(ts, str, len, fresh);
        }
        /* An immutable hit may still be reachable through a Lua capture.
        ** Never grant the caller a fresh-string observation for it. */
        if (memcmp(getlngstr(ts), str, len) == 0) return ts;
      }
    }
  }
  object = luaC_tryresultstring(L, sizestrreg(len), fresh != NULL);
  if (object == NULL) return NULL;
  ts = initlong(L, object, len);
  memcpy(getlngstr(ts), str, len);
  if (fresh != NULL) *fresh = 1;
  return ts;
}

/* Retain only weak pointers. Local sweep drops 'task_string', and shared
** sweep invalidates the cache epoch before releasing any dead string. */
void luaS_recyclelongstr (lua_State *L, TString *ts) {
  lu_byte flags = __atomic_load_n(&ts->extra, __ATOMIC_RELAXED);
  if (flags & LSTR_TASK) {
    lua_assert(ts == L->task_string && (flags & LSTR_TASKPAGE));
    __atomic_store_n(&ts->extra, flags | LSTR_RECYCLE, __ATOMIC_RELAXED);
  }
  else if (L->strcache != NULL) {
    __atomic_store_n(&ts->extra, flags | LSTR_RECYCLE, __ATOMIC_RELAXED);
    L->strcache->native_string = ts;
    L->strcache->native_string_epoch = G(L)->strcache_epoch;
  }
}


static TString *unlinkshort (lua_State *L, stringtable *tb, unsigned size,
                             TString *head, TString *ts) {
  unsigned remaining;
  lua_assert(head != NULL);
  if (head == ts) head = ts->u.hnext;
  else {
    TString *prev = head;
    while (prev->u.hnext != ts) {
      prev = prev->u.hnext;
      lua_assert(prev != NULL);
    }
    __atomic_store_n(&prev->u.hnext, ts->u.hnext, __ATOMIC_RELEASE);
  }
  remaining = __atomic_sub_fetch(&tb->nuse, 1, __ATOMIC_RELAXED);
  if (size > LUA_STRING_INITIAL_SLOTS && remaining < size / 4 &&
      !__atomic_load_n(&G(L)->shrink_strings, __ATOMIC_RELAXED))
    __atomic_store_n(&G(L)->shrink_strings, 1, __ATOMIC_RELAXED);
  return head;
}

void luaS_remove (lua_State *L, TString *ts) {
  stringtable *tb = stringtableof(G(L), ts->hash);
  LuaStringIndex *index = tb->index;
  uintptr_t *bucket = bucketfor(index, ts->hash);
  lua_assert(!(*bucket & BUCKET_FLAGS));
  *bucket = cast(uintptr_t, unlinkshort(L, tb, index->size, buckethead(*bucket), ts));
}

luaAT_entry(, int, luaS_tryretire, (lua_State *L, TString *ts), (L, ts)) {
  stringtable *tb = stringtableof(G(L), ts->hash);
  unsigned size;
  uintptr_t observed;
  uintptr_t *bucket = probebucket(tb, ts->hash, &observed, &size);
  TString *head;
  int dead;
  if (bucket == NULL || !claimbucket(bucket, observed)) return SWEEP_RETRY;
  head = buckethead(observed);
  dead = isdead(G(L), obj2gco(ts));
  if (dead) head = unlinkshort(L, tb, size, head, ts);
  __atomic_store_n(bucket, cast(uintptr_t, head), __ATOMIC_RELEASE);
  return dead ? SWEEP_RETIRED : SWEEP_LIVE;
}


l_sinline int matches (const TString *ts, const char *str, size_t len,
                       unsigned hash) {
  return ts->hash == hash &&
         len == cast_uint(ts->shrlen) && luaS_samebytes(str, getshrstr(ts), len);
}

static TString *initshort (lua_State *L, void *memory, const char *str,
                            size_t len, unsigned hash) {
  GCObject *object = cast(GCObject *, memory);
  TString *result;
  object->tt = LUA_VSHRSTR;
  result = gco2ts(object);
  object->next = NULL;
  luaC_initmark(object, luaC_newmark(G(L)));
  result->hash = hash;
  result->extra = 0;
  copyshrstr(result, str, len);
  return result;
}

static void publishshort (lua_State *L, stringtable *tb, TString *ts) {
  __atomic_fetch_add(&tb->nuse, 1, __ATOMIC_RELAXED);
  luaC_publishshort(L, obj2gco(ts));
}

l_sinline void *cachedshortmemory (lua_State *L, size_t size) {
#if defined(HARDMEMTESTS)
  UNUSED(L); UNUSED(size);
  return NULL;
#else
  void *memory;
  if (!completestate(G(L))) return NULL;
  memory = luaM_cachedslot(L, size, 1);
  if (memory != NULL) {
    luaM_chargelocal(L, size);
    L->gc_check_pending = 1;
  }
  return memory;
#endif
}

l_sinline LUA_ARM_INLINE int shortindexfull (stringtable *tb, unsigned size) {
  return __atomic_load_n(&tb->nuse, __ATOMIC_RELAXED) >= size - size / 4;
}

static TString *tryinsertshort (lua_State *L, stringtable *tb,
                                 const char *str, size_t len, unsigned hash);

static TString *internshrstr (lua_State *L, const char *str, size_t len) {
  TString *ts;
  global_State *g = G(L);
  unsigned hash, size;
  stringtable *tb;
  LuaStringIndex *index;
  LuaObjectScope access;
  uintptr_t *bucket;
  TString *head, *fresh;
  if (len == 0) return &g->empty_string;
  if (len == 1) return &g->byte_strings[cast_byte(*str)];
  hash = luaS_hash(str, len, g->seed);
  tb = stringtableof(g, hash);
  ts = tryinsertshort(L, tb, str, len, hash);
  if (ts != NULL) return ts;
  luaA_beginlock(L, &tb->access, &access);
  index = tb->index;
  size = index->size;
  bucket = bucketfor(index, hash);
  head = buckethead(waitbucket(bucket));
  for (ts = head; ts != NULL; ts = ts->u.hnext) {
    if (matches(ts, str, len, hash)) {
      if (isdead(g, ts)) luaC_revive(g, obj2gco(ts));
      __atomic_store_n(bucket, cast(uintptr_t, head), __ATOMIC_RELEASE);
      luaC_tracepointer(L, ts);
      luaA_end(L, &access);
      return ts;
    }
  }
  __atomic_store_n(bucket, cast(uintptr_t, head), __ATOMIC_RELEASE);
  if (shortindexfull(tb, size) && size <= MAXSTRTB / 2)
    resizeindex(L, tb, size * 2, 0);
  fresh = initshort(L, luaM_newobject(L, LUA_TSTRING, sizestrshr(len)),
                     str, len, hash);
  /* The allocator can park and a prepend can win during that time.
  ** Recheck the bucket before enrolling our candidate. */
  bucket = bucketfor(tb->index, hash);
  head = buckethead(waitbucket(bucket));
  for (ts = head; ts != NULL; ts = ts->u.hnext)
    if (matches(ts, str, len, hash)) break;
  if (ts == NULL) {
    fresh->u.hnext = head;
    ts = head = fresh;
  }
  else if (isdead(g, ts)) luaC_revive(g, obj2gco(ts));
  __atomic_store_n(bucket, cast(uintptr_t, head), __ATOMIC_RELEASE);
  if (ts == fresh) publishshort(L, tb, ts);
  else luaC_tracepointer(L, ts);
  luaA_end(L, &access);
  if (ts != fresh) {
    LuaNativeRoot root;
    luaR_pushroot(L, &root);
    setsvalue(L, &root.value, ts);
    luaM_freemem(L, fresh, sizestrshr(len));
    luaR_poproot(L, &root);
  }
  return ts;
}



/*
** new string (with explicit length)
*/
static TString *copylong (lua_State *L, const char *str, size_t len, int result) {
  TString *ts = luaS_createlngstrobj(L, len, result);
  memcpy(getlngstr(ts), str, len);
  luaS_finishlongstr(ts);
  return ts;
}

TString *luaS_newlstr (lua_State *L, const char *str, size_t l) {
  if (l <= LUAI_MAXSHORTLEN) return internshrstr(L, str, l);
  return copylong(L, str, l, 0);
}


/* A set may contain results from either string constructor. The tag lets
** a C-string lookup use strcmp without accepting a cached binary prefix. */
enum { CACHE_BINARY = 1 };
_Static_assert(_Alignof(TString) > CACHE_BINARY, "string cache tag alignment");

/* Sample the bytes to match short results from different source buffers.
** The lookup always checks the complete length and contents. */
l_sinline unsigned shortstringset (const char *str, size_t len) {
  return (cast_uint(len) * 23u + cast_byte(str[0]) * 19u +
          cast_byte(str[len / 2]) * 7u + cast_byte(str[len - 1])) % STRCACHE_N;
}

l_sinline void resetentries (LuaStringCache *cache, uint64_t epoch) {
  memset(cache->entries, 0, sizeof(cache->entries));
  cache->recent = NULL;
  cache->epoch = epoch;
}

_Static_assert(_Alignof(LuaStringCache) >= _Alignof(LuaRegistryField),
               "registry field alignment");
_Static_assert((LUA_REGISTRY_FIELDS & (LUA_REGISTRY_FIELDS - 1)) == 0 &&
               (LUA_HOST_REGISTRY_FIELDS & (LUA_HOST_REGISTRY_FIELDS - 1)) == 0,
               "registry field counts must be powers of two");

static uintptr_t *stringcacherow (lua_State *L, unsigned set) {
  LuaStringCache *cache = L->strcache;
  if (l_unlikely(cache == NULL)) {
    /* Registered stacks perform host field lookups concurrently. Give
    ** each one the host hint capacity without enlarging ordinary stacks. */
    unsigned fields = L->callback_active ? LUA_HOST_REGISTRY_FIELDS
                                         : LUA_REGISTRY_FIELDS;
    cache = cast(LuaStringCache *, luaM_tryalloc(L, luaE_stringcachebytes(fields)));
    if (cache == NULL) return NULL;
    cache->epoch = 0;
    cache->pointer.epoch = 0;
    cache->native_string_epoch = 0;
    memset(cache->field_hints, 0, sizeof(cache->field_hints));
    cache->registry_mask = fields - 1;
    memset(luaE_registryfields(cache), 0, fields * sizeof(LuaRegistryField));
    memset(cache->chunks, 0, sizeof(cache->chunks));
#if LUA_MATCH_CACHE_SIZE
    memset(cache->matches, 0, sizeof(cache->matches));
#endif
    L->strcache = cache;
  }
  if (l_unlikely(cache->epoch != G(L)->strcache_epoch))
    resetentries(cache, G(L)->strcache_epoch);
  return cache->entries[set];
}

l_sinline void rememberstring (lua_State *L, unsigned set, TString *str,
                                int binary) {
  LuaStringCache *cache = L->strcache;
  /* Constructor allocation can expire the weak entries or discard the cache. */
  if (cache != NULL && cache->epoch == G(L)->strcache_epoch) {
    uintptr_t *row = cache->entries[set];
    int j;
    for (j = STRCACHE_M - 1; j > 0; j--)
      row[j] = row[j - 1];
    row[0] = cast(uintptr_t, str) | cast_uint(binary);
  }
}

l_sinline TString *cachedbytes (const uintptr_t *row, const char *str,
                                size_t len) {
  int j;
  lua_assert(len <= LUAI_MAXSHORTLEN);
  for (j = 0; j < STRCACHE_M; j++) {
    TString *ts = cast(TString *, row[j] & ~cast(uintptr_t, CACHE_BINARY));
    if (ts != NULL && cast_uint(ts->shrlen) == len &&
        luaS_samebytes(getshrstr(ts), str, len))
      return ts;
  }
  return NULL;
}

/* A bounded stack claim joins the cutoff that invalidates weak entries
** before sweep. The caller only uses this path outside concurrent marking. */
TString *luaS_trycachedshort (lua_State *L, const char *str, size_t len) {
  const LuaStringCache *cache = L->strcache;
  global_State *g = G(L);
  lua_assert(len <= LUAI_MAXSHORTLEN);
  if (len == 0) return &g->empty_string;
  if (len == 1) return &g->byte_strings[cast_byte(*str)];
  if (cache == NULL || cache->epoch != g->strcache_epoch) return NULL;
  return cachedbytes(cache->entries[shortstringset(str, len)], str, len);
}

TString *luaS_cachelstr (lua_State *L, const char *str, size_t len) {
  uintptr_t *row;
  TString *result;
  unsigned set;
  if (len > LUAI_MAXSHORTLEN) return copylong(L, str, len, 1);
  if (len <= 1) return internshrstr(L, str, len);
  set = shortstringset(str, len);
  row = stringcacherow(L, set);
  if (row != NULL && (result = cachedbytes(row, str, len)) != NULL) {
    luaC_tracepointer(L, result);
    return result;
  }
  result = luaS_newlstr(L, str, len);
  rememberstring(L, set, result, memchr(getshrstr(result), '\0', len) != NULL);
  return result;
}

/* Share the bounded chain walk across lookup and insertion, including
** the variants that hold a sweep claim. */
static __attribute__((noinline)) TString *scanshortbucket (
    TString *entry, const char *str, size_t len, unsigned hash,
    global_State *sweep, int *exhausted) {
  unsigned step;
  for (step = 0; entry != NULL && step < 8; step++) {
    if (matches(entry, str, len, hash)) {
      if (sweep != NULL && isdead(sweep, entry))
        luaC_revive(sweep, obj2gco(entry));
      return entry;
    }
    /* A claimed bucket excludes rehash and unlink. An optimistic reader
    ** may follow a newly published link and must acquire its payload. */
    entry = sweep != NULL ? entry->u.hnext
                          : __atomic_load_n(&entry->u.hnext, __ATOMIC_ACQUIRE);
  }
  *exhausted = entry == NULL;
  return NULL;
}

/* A live short key in a strong table is already interned. The storage
** ticket retains the node array. As in luaH_readsharedname, require an
** occupied slot and validate its layout before following the key. */
static __attribute__((noinline)) TString *residentkey (global_State *g,
    Table *table, const char *str, size_t len, unsigned hash) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  const Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  unsigned size, index, step;
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED ||
      (layout & (1 | LUA_TABLE_SPLIT_VALUES)) ||
      (cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG)) ||
      !luaC_strongtable(g, table)) return NULL;
  size = twoto(nodes->u.lsize);
  index = lmod(hash, size);
  for (step = 0; step < 4; step++) {
    const Node *node = nodes + index;
    int next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    unsigned following = index + cast_uint(next);
    /* Keep speculative addresses inside the retained image even if a
    ** concurrent layout change invalidates this link. */
    __builtin_prefetch(nodes + (following & (size - 1)));
    /* Slot zero carries the header. Elsewhere a hash mismatch saves
    ** a string load. A stale hint can only send us to the intern table. */
    if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) == ctb(LUA_VSHRSTR) &&
        (l_unlikely(index == 0) ||
         __atomic_load_n(&node->u.hashflags, __ATOMIC_RELAXED) ==
           cast_byte(hash >> 8))) {
      GCObject *key = __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE);
      lu_byte tag = __atomic_load_n(&node->u.tt_, __ATOMIC_ACQUIRE);
      if (!luaH_samelayout(table, layout)) return NULL;
      if (!tagisempty(tag) && matches(gco2ts(key), str, len, hash))
        return gco2ts(key);
    }
    if (!next) break;
    index = following;
    if (index >= size) break;
  }
  return NULL;
}

/* Share the fallback between counted and zero-terminated inputs. During
** sweep, claim the bucket so retirement cannot race with revival. */
static __attribute__((noinline)) TString *borrowbucket (
    lua_State *L, const char *str, size_t len, unsigned hash) {
  global_State *g = G(L);
  stringtable *tb = stringtableof(g, hash);
  uintptr_t *bucket, head;
  TString *result;
  int exhausted, sweeping;
  /* Sample before loading the head. Sweep may end during the probe. */
  sweeping = luaC_sweeping(L);
  bucket = probebucket(tb, hash, &head, NULL);
  if (bucket == NULL) return NULL;
  if (sweeping) {
    if (!claimbucket(bucket, head)) return NULL;
    result = scanshortbucket(buckethead(head), str, len, hash, g, &exhausted);
    __atomic_store_n(bucket, head, __ATOMIC_RELEASE);
  }
  else result = scanshortbucket(buckethead(head), str, len, hash, NULL, &exhausted);
  return result;
}

/* A native buffer can change on every call. Probe its current contents
** under a storage ticket, which retains the index through concurrent
** resizes. Only counted inputs need an embedded-zero check. */
l_sinline __attribute__((always_inline)) TString *borrowshort (
    lua_State *L, const char *str, size_t len, int cstring) {
  global_State *g = G(L);
  LuaStringCache *cache = L->strcache;
  unsigned hash, set;
  TString *result;
  if (cache == NULL) return NULL;
  lua_assert(len <= LUAI_MAXSHORTLEN);
  if (len <= 1) return luaS_trycachedshort(L, str, len);
  hash = luaS_hash(str, len, g->seed);
  /* The host's last parameterized read ends with a table access. Its
  ** weak observation cannot expire under this ticket. Borrow only the
  ** string. The next call must still resolve its own table and value. */
  if (L->host_cache && g->host_read.closure != NULL && g->host_read.parameter) {
    const LuaHostRead *trace = &g->host_read;
    lua_assert(trace->inputs > 0 && trace->input[trace->inputs - 1].table);
    result = residentkey(g, trace->input[trace->inputs - 1].table, str, len, hash);
  }
  else result = NULL;
  if (result == NULL) result = borrowbucket(L, str, len, hash);
  if (result != NULL) {
    if (cache->epoch != g->strcache_epoch)
      resetentries(cache, g->strcache_epoch);
    set = cstring ? point2uint(str) % STRCACHE_N : shortstringset(str, len);
    /* A new row suggests the source has moved. Overwriting the candidate
    ** on every mutation of a fixed buffer would require another cache
    ** line transfer without improving hits at that address. */
    if (cstring && cache->entries[set][0] == 0) cache->recent = result;
    rememberstring(L, set, result, !cstring && memchr(str, 0, len) != NULL);
  }
  return result;
}

TString *luaS_borrowshort (lua_State *L, const char *str, size_t len) {
  return borrowshort(L, str, len, 0);
}

/* A managed reader can borrow an interned key through the weak cutoff.
** During sweep, claim the bucket before examining its weak chain. */
luaAT_entry(static, TString *, tryinsertshort,
            (lua_State *L, stringtable *tb, const char *str, size_t len, unsigned hash),
            (L, tb, str, len, hash)) {
  unsigned size;
  uintptr_t *bucket;
  TString *head, *result;
  uintptr_t observed;
  int sweeping, exhausted = 0;
  if (luaW_iscollector(L)) return NULL;
  sweeping = luaC_sweeping(L);
  bucket = probebucket(tb, hash, &observed, &size);
  if (bucket == NULL) return NULL;
  head = buckethead(observed);
  if (sweeping) {
    if (!claimbucket(bucket, observed)) return NULL;
    result = scanshortbucket(head, str, len, hash, G(L), &exhausted);
  }
  else {
    result = scanshortbucket(head, str, len, hash, NULL, &exhausted);
    if (result != NULL) {
      luaC_tracepointer(L, result);
      return result;
    }
    if (!exhausted || shortindexfull(tb, size) ||
        !claimbucket(bucket, observed)) return NULL;
  }
  if (exhausted && (!sweeping || !shortindexfull(tb, size))) {
    void *memory = cachedshortmemory(L, sizestrshr(len));
    if (memory != NULL) {
      result = initshort(L, memory, str, len, hash);
      result->u.hnext = head;
      head = result;
    }
  }
  __atomic_store_n(bucket, cast(uintptr_t, head), __ATOMIC_RELEASE);
  if (result != NULL) {
    if (exhausted) publishshort(L, tb, result);
    else luaC_tracepointer(L, result);
  }
  return result;
}

/* A result can borrow or insert a canonical short string before needing
** the ordinary call frame for an allocation or index refill. */
static TString *tryresultshort (lua_State *L, const char *str, size_t len) {
  global_State *g = G(L);
  stringtable *tb;
  TString *result;
  unsigned hash, set;
  uintptr_t *row;
  if (len <= 1) return luaS_trycachedshort(L, str, len);
  set = shortstringset(str, len);
  row = L->strcache != NULL ? stringcacherow(L, set) : NULL;
  if (row != NULL && (result = cachedbytes(row, str, len)) != NULL) {
    luaC_tracepointer(L, result);
    return result;
  }
  hash = luaS_hash(str, len, g->seed);
  tb = stringtableof(g, hash);
  result = tryinsertshort(L, tb, str, len, hash);
  if (result != NULL && row != NULL) rememberstring(L, set, result, 1);
  return result;
}

TString *luaS_trycapture (lua_State *L, const char *str, size_t len) {
  GCObject *object;
  TString *result;
  if (len <= LUAI_MAXSHORTLEN) return tryresultshort(L, str, len);
  lua_assert(len <= LUA_NATIVE_WORK_SLICE);
  object = luaC_tryresultstring(L, sizestrreg(len), 0);
  if (object == NULL) return NULL;
  result = initlong(L, object, len);
  memcpy(getlngstr(result), str, len);
  return result;
}

/* The caller owns the arguments until it publishes the result. Use only
** existing allocation capacity, so construction cannot park or throw. */
TString *luaS_tryresultlstr (lua_State *L, const char *str, size_t len) {
  if (len > LUAI_MAXSHORTLEN) return luaS_trylongstr(L, str, len, NULL);
  return tryresultshort(L, str, len);
}

l_sinline TString *cachedname (const uintptr_t *row, const char *str,
                                size_t limit) {
  int j;
  for (j = 0; j < STRCACHE_M; j++) {
    uintptr_t entry = row[j];
    TString *ts = cast(TString *, entry & ~cast(uintptr_t, CACHE_BINARY));
    if (ts != NULL && !(entry & CACHE_BINARY) &&
        (limit == 0 || tsslen(ts) <= limit) && strcmp(str, getstr(ts)) == 0)
      return ts;
  }
  return NULL;
}

/* Under a storage ticket, measure a short C string once for both probes.
** Exact length and byte equality exclude binary prefixes even when the
** caller reuses one address for different strings. */
TString *luaS_borrowcstring (lua_State *L, const char *str) {
  const LuaStringCache *cache = L->strcache;
  unsigned set = point2uint(str) % STRCACHE_N;
  size_t len = 0;
  if (cache == NULL) return NULL;
  while (len <= LUAI_MAXSHORTLEN && str[len] != '\0') len++;
  if (cache->epoch == G(L)->strcache_epoch) {
    const uintptr_t *row = cache->entries[set];
    if (len > LUAI_MAXSHORTLEN)
      return cachedname(row, str, LUA_NATIVE_WORK_SLICE);
    if (row[0] != 0) {
      TString *result = cachedbytes(row, str, len);
      if (result != NULL) return result;
    }
    else {
      /* Warm a new address row when the same short input moved. */
      TString *recent = cache->recent;
      if (recent != NULL && cast_uint(recent->shrlen) == len &&
          luaS_samebytes(str, getshrstr(recent), len)) {
        rememberstring(L, set, recent, 0);
        return recent;
      }
    }
  }
  if (len > LUAI_MAXSHORTLEN) return NULL;
  return borrowshort(L, str, len, 1);
}

/* A C __index may cache the result using its key argument. The original
** string is rooted by the current frame. The byte address must match and
** its entire contents must be representable as a C string. */
TString *luaS_borrowfield (lua_State *L, const char *k) {
  StkId func = L->ci->func.p;
  if (L->top.p - func > 2 && ttisshrstring(s2v(func + 2))) {
    TString *name = tsvalue(s2v(func + 2));
    if (getshrstr(name) == k && !memchr(k, 0, name->shrlen)) return name;
  }
  return luaS_borrowcstring(L, k);
}

TString *luaS_new (lua_State *L, const char *str) {
  unsigned set = point2uint(str) % STRCACHE_N;
  uintptr_t *row = stringcacherow(L, set);
  TString *result;
  if (row != NULL && (result = cachedname(row, str, 0)) != NULL) {
    luaC_tracepointer(L, result);
    return result;
  }
  result = luaS_newlstr(L, str, strlen(str));
  rememberstring(L, set, result, 0);
  return result;
}


Udata *luaS_newudata (lua_State *L, size_t s, unsigned short nuvalue) {
  GCObject *object;
  if (l_unlikely(s > MAX_SIZE - udatamemoffset(nuvalue)))
    luaM_toobig(L);
  object = luaC_newuserdata(L, sizeudata(nuvalue, s), nuvalue <= 1);
  return luaS_inituserdata(L, object, s, nuvalue);
}


struct NewExt {
  ls_byte kind;
  const char *s;
   size_t len;
  TString *ts;  /* output */
};


static void f_newext (lua_State *L, void *ud) {
  struct NewExt *ne = cast(struct NewExt *, ud);
  size_t size = luaS_sizelngstr(0, ne->kind);
  ne->ts = createstrobj(L, size, LUA_VLNGSTR, G(L)->seed);
}


TString *luaS_newextlstr (lua_State *L,
	          const char *s, size_t len, lua_Alloc falloc, void *ud) {
  struct NewExt ne;
  if (!falloc) {
    ne.kind = LSTRFIX;
    f_newext(L, &ne);  /* just create header */
  }
  else {
    ne.kind = LSTRMEM;
    if (luaD_rawrunprotected(L, f_newext, &ne) != LUA_OK) {  /* mem. error? */
      luaAL_freeexternal(L, falloc, ud, cast_voidp(s), len + 1);
      luaM_error(L);  /* re-raise memory error */
    }
    ne.ts->storage.falloc = falloc;
    ne.ts->ud = ud;
  }
  ne.ts->shrlen = ne.kind;
  ne.ts->u.lnglen = len;
  ne.ts->contents = cast_charp(s);
  luaS_finishlongstr(ne.ts);
  return ne.ts;
}


/*
** Internalize short keys received in the ordinary string representation.
*/
TString *luaS_normstr (lua_State *L, TString *ts) {
  size_t len = tsslen(ts);
  if (len > LUAI_MAXSHORTLEN)
    return ts;  /* long string; keep the original */
  else {
    const char *str = getstr(ts);
    return internshrstr(L, str, len);
  }
}

