#include <lapi.h>
#include <lauxlib.h>
#include <lgc.h>
#include <lstate.h>
#include <lualib.h>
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

static unsigned records[3], unchanged;
static LuaAllocPage *watched_page;
static unsigned page_visits, full_visits;
static int inspecting;

struct slot_mark {
  uintptr_t header;
  lu_byte mark;
};

static void check_page_marks(lua_State *state, LuaAllocPage *page,
                             struct slot_mark *marks, int save) {
  size_t stride = sizeof(LuaAllocBlock) + page->blockbytes;
  size_t count = (luaMP_slotend(page) - LUA_ALLOC_PAGE_HEADER) / stride;
  for (size_t i = 0; i < count; i++) {
    LuaAllocBlock *cell =
        (LuaAllocBlock *)((char *)page + LUA_ALLOC_PAGE_HEADER + i * stride);
    uintptr_t header = luaMP_header(cell);
    if (save)
      marks[i].header = header;
    else
      require(marks[i].header == header);
    if (header & LUA_BLOCK_COLLECTABLE) {
      GCObject *object = (GCObject *)(cell + 1);
      require(!isdead(G(state), object));
      if (save)
        marks[i].mark = getmarked(object);
      else {
        require(marks[i].mark == getmarked(object));
        unchanged++;
      }
    }
  }
}

void __real_luaC_scansweep(lua_State *, LuaSweepWork *);
void __wrap_luaC_scansweep(lua_State *state, LuaSweepWork *work) {
  GCObject *objects[LUA_TRACE_BATCH], *links[LUA_TRACE_BATCH];
  lu_byte marks[LUA_TRACE_BATCH];
  struct slot_mark *page_marks = NULL;
  unsigned count = 0, i;
  if (watched_page != NULL && work->page == watched_page) {
    page_visits++;
    if (work->full_page && work->kind == SWEEP_YOUNG)
      full_visits++;
  }
  if (inspecting == 2 && work->phase == SWEEP_OBJECTS &&
      (work->kind == SWEEP_MAJOR || work->kind == SWEEP_OLD)) {
    if (work->page != NULL) {
      page_marks = malloc(work->page->bytes / sizeof(LuaAllocBlock) *
                          sizeof(*page_marks));
      require(page_marks != NULL);
      check_page_marks(state, work->page, page_marks, 1);
    } else {
      GCObject *object;
      for (object = work->next; object != NULL;
           object = luaC_allocnext(object)) {
        if (work->kind == SWEEP_OLD && object->tt == LUA_VTHREAD)
          continue; /* Threads enter their watched queue during conversion. */
        require(count < LUA_TRACE_BATCH && !isdead(G(state), object));
        objects[count] = object;
        links[count] = luaC_allocnext(object);
        marks[count++] = getmarked(object);
      }
    }
  }
  __real_luaC_scansweep(state, work);
  if (inspecting)
    records[work->kind] += work->count;
  if (page_marks != NULL) {
    check_page_marks(state, work->page, page_marks, 0);
    free(page_marks);
  }
  for (i = 0; i < count; i++) {
    require(getmarked(objects[i]) == marks[i]);
    require(luaC_allocnext(objects[i]) == links[i]);
    unchanged++;
  }
}

static void execute(lua_State *state, const char *source) {
  if (luaL_loadstring(state, source) != LUA_OK ||
      lua_pcall(state, 0, 0, 0) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(state, -1));
    abort();
  }
}

static void minor(lua_State *state) {
  unsigned steps = 0;
  do {
    lua_gc(state, LUA_GCSTEP, (size_t)0);
    require(++steps < 10000);
  } while (luaC_tracing(state) || luaC_sweeping(state));
}

static void reset(void) {
  memset(records, 0, sizeof(records));
  unchanged = 0;
}

static void live(lua_State *state, int generational) {
  if (generational)
    lua_gc(state, LUA_GCGEN);
  execute(state, "root={}; for i=1,2048 do root[i]={i} end");
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCCOLLECT);
  reset();
  inspecting = 2;
  lua_gc(state, LUA_GCCOLLECT);
  inspecting = 0;
  require(unchanged >= 2048);
  if (generational)
    require(records[SWEEP_MAJOR] == 0 && records[SWEEP_OLD] >= unchanged);
  else
    require(records[SWEEP_MAJOR] == unchanged);
  execute(state, "for i=1,2048 do assert(root[i][1]==i) end");
}

static void modes(lua_State *state) {
  execute(state, "root={}; for i=1,2048 do root[i]={i} end");
  lua_gc(state, LUA_GCGEN);
  reset();
  inspecting = 1;
  lua_gc(state, LUA_GCCOLLECT);
  inspecting = 0;
  require(records[SWEEP_MAJOR] == 0 && records[SWEEP_OLD] >= 2048);
  reset();
  inspecting = 1;
  require(lua_gc(state, LUA_GCINC) == LUA_GCGEN);
  inspecting = 0;
  require(records[SWEEP_MAJOR] == 0 && records[SWEEP_OLD] == 0 &&
          records[SWEEP_YOUNG] == 0);
  reset();
  inspecting = 1;
  require(lua_gc(state, LUA_GCGEN) == LUA_GCINC);
  inspecting = 0;
  require(records[SWEEP_MAJOR] == 0 && records[SWEEP_OLD] >= 2048);
  execute(state, "for i=1,2048 do assert(root[i][1]==i) end");
}

static void mature_page(lua_State *state, int capacity) {
  GCObject *table;
  LuaAllocBlock *young;
  lua_gc(state, LUA_GCGEN);
  lua_gc(state, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  lua_createtable(state, capacity, 0);
  lua_pushinteger(state, 43);
  lua_rawseti(state, -2, 1);
  table = (GCObject *)lua_topointer(state, -1);
  lua_gc(state, LUA_GCCOLLECT);
  require(getage(table) == G_OLD);
  watched_page = luaMP_page((LuaAllocBlock *)table - 1);
  require(watched_page != NULL);
  page_visits = 0;
  minor(state);
  minor(state);
  require(page_visits == 0);
  lua_createtable(state, capacity, 0);
  young = (LuaAllocBlock *)lua_topointer(state, -1) - 1;
  require(luaMP_page(young) == watched_page);
  if (capacity == 1) {
    /* The page supports packed marks, but these tables use their headers. */
    unsigned group = luaMP_slotindex(watched_page, young) / 8;
    uint64_t detached = LUA_PAGE_MARK_LANES * LUA_PAGE_MARK_DETACHED;
    require(luaMP_leafmarks(watched_page) != NULL);
    require((luaMP_leafmarks(watched_page)[group] & detached) == detached);
  }
  lua_pop(state, 1);
  minor(state);
  require(page_visits == 1 && !(luaMP_header(young) & LUA_BLOCK_COLLECTABLE));
  watched_page = NULL;
  require(lua_rawgeti(state, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(state, -1) == 43);
  lua_pop(state, 2);
}

static unsigned interned(lua_State *state) {
  unsigned count = 0;
  for (unsigned i = 0; i < LUA_STRING_SHARDS; ++i)
    count += G(state)->strt[i].nuse;
  return count;
}

static void mature_string_page(lua_State *state) {
  lua_gc(state, LUA_GCGEN);
  lua_gc(state, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  const char *key = lua_pushliteral(state, "retained interned key");
  GCObject *root = (GCObject *)lua_topointer(state, -1);
  watched_page = luaMP_page((LuaAllocBlock *)root - 1);
  require(watched_page != NULL);
  lua_gc(state, LUA_GCCOLLECT);
  require(getage(root) == G_OLD);
  page_visits = 0;
  minor(state);
  require(page_visits == 0);

  watched_page = NULL;
  unsigned before = interned(state);
  for (unsigned pass = 0; pass < 3; pass++) {
    for (unsigned i = 0; i < 2048; i++) {
      char text[32];
      int n = snprintf(text, sizeof(text), "temporary%c%u", 0, i);
      lua_pushlstring(state, text, n);
      lua_pop(state, 1);
    }
    require(interned(state) == before + 2048);
    minor(state);
    require(interned(state) == before);
  }
  require(lua_pushliteral(state, "retained interned key") == key);
  require(lua_rawequal(state, 1, 2));
  lua_pushliteral(state, "released interned key");
  lua_gc(state, LUA_GCCOLLECT);
  require(strcmp(lua_tostring(state, 3), "released interned key") == 0);
  require(lua_pushliteral(state, "retained interned key") == key);
}

static void mature_userdata_page(lua_State *state, size_t size) {
  int *payload = lua_newuserdatauv(state, size, 1);
  *payload = 43;
  GCObject *object = (GCObject *)((char *)payload - udatamemoffset(1));
  LuaAllocBlock *old = (LuaAllocBlock *)object - 1;
  watched_page = luaMP_page(old);
  require(watched_page != NULL);
  require(luaMP_header(old) & LUA_BLOCK_COLLECTABLE);
  /* The page has no new births across consecutive major sweeps.
   * Entering generational mode must still visit and age its survivor. */
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCCOLLECT);
  require(lua_gc(state, LUA_GCGEN) == LUA_GCINC);
  lua_gc(state, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  require(getage(object) == G_OLD);
  page_visits = 0;
  minor(state);
  minor(state);
  require(page_visits == 0);

  void *temporary = lua_newuserdatauv(state, size, 1);
  LuaAllocBlock *young =
      (LuaAllocBlock *)((char *)temporary - udatamemoffset(1)) - 1;
  require(luaMP_page(young) == watched_page);
  lua_pop(state, 1);
  minor(state);
  require(page_visits == 1 && !(luaMP_header(young) & LUA_BLOCK_COLLECTABLE));
  watched_page = NULL;
  require(lua_topointer(state, -1) == payload);
  require(lua_touserdata(state, -1) == payload && *payload == 43);

  /* Fill the page with garbage and force the allocator onto another page.
   * The old payload must keep its page alive across both minor parities. */
  for (int pass = 0; pass < 2; pass++) {
    watched_page = luaMP_page(old);
    full_visits = 0;
    for (unsigned i = 0; i < watched_page->capacity; i++) {
      /* Mix both userdata layouts in the same class as the old survivor. */
      int values = i % 2;
      size_t bytes = size + udatamemoffset(1) - udatamemoffset(values);
      lua_newuserdatauv(state, bytes, values);
      require(lua_rawlen(state, -1) == bytes);
      lua_pop(state, 1);
    }
    minor(state);
    require(full_visits == 1);
    require(luaMP_header(old) & LUA_BLOCK_COLLECTABLE);
    require(lua_touserdata(state, -1) == payload && *payload == 43);
    watched_page = NULL;
  }

  /* An old userdata's uservalue can keep a new paged object alive. */
  lua_newuserdatauv(state, size, 1);
  void *child = lua_touserdata(state, -1);
  require(lua_setiuservalue(state, -2, 1));
  minor(state);
  minor(state);
  require(lua_getiuservalue(state, -1, 1) == LUA_TUSERDATA);
  require(lua_touserdata(state, -1) == child);
}

struct capped_allocator {
  lua_Alloc allocate;
  void *context;
  size_t limit;
  unsigned rejected;
};

static void *capped_alloc(void *user, void *block, size_t old, size_t size) {
  struct capped_allocator *alloc = user;
  if (block == NULL && size > alloc->limit) {
    alloc->rejected++;
    return NULL;
  }
  return alloc->allocate(alloc->context, block, old, size);
}

static void medium_userdata_fallback(lua_State *state) {
  const size_t size = 1730;
  struct capped_allocator alloc = {0};
  alloc.allocate = lua_getallocf(state, &alloc.context);
  alloc.limit = sizeudata(0, size) + sizeof(LuaAllocBlock);
  lua_setallocf(state, capped_alloc, &alloc);
  char *payload = lua_newuserdatauv(state, size, 0);
  LuaAllocBlock *block = (LuaAllocBlock *)(payload - udatamemoffset(0)) - 1;
  require(alloc.rejected != 0 && luaMP_page(block) == NULL);
  payload[size - 1] = 'x';
  lua_gc(state, LUA_GCCOLLECT);
  require(lua_touserdata(state, -1) == payload && payload[size - 1] == 'x');
  lua_pop(state, 1);
  lua_setallocf(state, alloc.allocate, alloc.context);
}

static void *release_string(void *context, void *pointer, size_t old,
                            size_t size) {
  unsigned *count = context;
  require(old == 65 && size == 0);
  (*count)++;
  free(pointer);
  return NULL;
}

static void string(lua_State *state, unsigned *count) {
  char *text = malloc(65);
  require(text != NULL);
  memset(text, 'x', 64);
  text[64] = '\0';
  lua_pushexternalstring(state, text, 64, release_string, count);
}

static void rotations(lua_State *state) {
  unsigned released = 0, retained = 0, i, j;
  execute(state, "anchor={}; weak=setmetatable({}, {__mode='v'}); "
                 "finalized=0; mt={__gc=function() finalized=finalized+1 end}");
  string(state, &retained);
  lua_setglobal(state, "kept");
  for (i = 0; i < 18; i++) {
    lua_gc(state, i % 3 == 0 ? LUA_GCINC : LUA_GCGEN);
    execute(state, "local n=#anchor+1; anchor[n]={n, function() return n end}; "
                   "weak[1]=setmetatable({}, mt)");
    string(state, &released);
    lua_pop(state, 1);
    lua_gc(state, LUA_GCCOLLECT);
    require(released == i + 1 && retained == 0);
    execute(state, "assert(weak[1]==nil and finalized==#anchor and #kept==64); "
                   "for i=1,#anchor do assert(anchor[i][1]==i and "
                   "anchor[i][2]()==i) end");
    if (i % 3 != 0) {
      for (j = 0; j < 8; j++) {
        execute(state, "anchor[1].young={#anchor}");
        minor(state);
        execute(state, "assert(anchor[1].young[1]==#anchor)");
        require(retained == 0);
      }
    }
  }
  lua_close(state);
  require(retained == 1);
}

static void weak_age(lua_State *state) {
  GCObject *weak;
  lua_gc(state, LUA_GCGEN);
  lua_gc(state, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  execute(state, "weak=setmetatable({}, {__mode='v'}); hold={}");
  lua_gc(state, LUA_GCCOLLECT);
  minor(state);
  execute(state, "hold[1]={17}; weak[1]=hold[1]");
  lua_getglobal(state, "weak");
  weak = (GCObject *)lua_topointer(state, -1);
  lua_pop(state, 1);
  minor(state);
  minor(state);
  lua_lock(state);
  require(getage(weak) == G_OLD && !isgray(weak));
  lua_unlock(state);
  execute(state, "assert(weak[1][1]==17); hold=nil");
  lua_gc(state, LUA_GCCOLLECT);
  execute(state, "assert(weak[1]==nil)");
}

int main(int argc, char **argv) {
  lua_State *state = luaL_newstate();
  require(state != NULL && argc == 2);
  /* Keep the small-object page available for the next allocation. Library
   * registration can fill that size class before this test starts. */
  if (strncmp(argv[1], "mature_", 7) != 0)
    luaL_openlibs(state);
  lua_gc(state, LUA_GCINC);
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCSTOP);
  if (strcmp(argv[1], "live") == 0 || strcmp(argv[1], "live_generational") == 0)
    live(state, strcmp(argv[1], "live_generational") == 0);
  else if (strcmp(argv[1], "modes") == 0)
    modes(state);
  else if (strcmp(argv[1], "mature_page") == 0) {
    mature_page(state, 4);
    mature_page(state, 1);
  } else if (strcmp(argv[1], "mature_string_page") == 0)
    mature_string_page(state);
  else if (strcmp(argv[1], "mature_userdata_page") == 0)
    mature_userdata_page(state, sizeof(int));
  else if (strcmp(argv[1], "mature_medium_userdata_page") == 0) {
    mature_userdata_page(state, 1136);
    medium_userdata_fallback(state);
  } else if (strcmp(argv[1], "rotations") == 0) {
    rotations(state);
    return 0;
  } else {
    require(strcmp(argv[1], "weak_age") == 0);
    weak_age(state);
  }
  lua_close(state);
  return 0;
}
