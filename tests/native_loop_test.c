#include "laccess.h"
#include "lapi.h"
#include "lauxlib.h"
#include "ljit.h"
#include "lmempage.h"
#include "lscheduler.h"
#include "lstring.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "lualib.h"
#include "private/minor_step.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static unsigned executable_requests;
static int deny_execute;

static struct {
  lua_State *writer;
  Table *table;
  int claimed, request_poll;
  lua_Integer first, second;
} batch;

static struct {
  lua_State *writer;
  unsigned published;
  int installed;
} new_rows;
static unsigned nursery_batches, nursery_batch_polls, nursery_crossings;
static unsigned record_batches, nursery_record_batches;
static unsigned nursery_remembered_edits;
static lua_State *string_task;
static unsigned string_page_resets;

size_t __real_luaM_resetemptypage(lua_State *, LuaAllocPage *);
size_t __wrap_luaM_resetemptypage(lua_State *L, LuaAllocPage *page) {
  if (L == string_task && page->pool < LUA_ALLOC_TABLE_POOL)
    ++string_page_resets;
  return __real_luaM_resetemptypage(L, page);
}

static struct {
  lua_State *writer;
  lua_Integer missed, resumed;
} row_retry;

static struct {
  lua_State *reader;
  Table *marker;
  int ready, updated;
} captured_field;

enum { INTEGER_READ, INTEGER_WRITE_CLAIMED, INTEGER_WRITE_OPTIMISTIC };

static struct {
  lua_State *executor;
  Table *table;
  lua_Integer key;
  int mode, ready, changed;
} integer_page;

static const lua_Integer wide_integer = (lua_Integer)1 << 42;

LuaHashPart *__real_luaH_claimintegers(lua_State *, const LuaIntegerBorrow *);
LuaHashPart *__wrap_luaH_claimintegers(lua_State *L,
                                       const LuaIntegerBorrow *borrow) {
  LuaHashPart *part = __real_luaH_claimintegers(L, borrow);
  if (part != NULL && L == integer_page.executor &&
      integer_page.mode == INTEGER_WRITE_CLAIMED &&
      !__atomic_exchange_n(&integer_page.ready, 1, __ATOMIC_ACQ_REL)) {
    while (!luaA_lockwatched(&borrow->table->access))
      sched_yield();
  }
  return part;
}

uint64_t *__real_luaH_borrowintegers(Table *, lua_Integer, LuaIntegerBorrow *);
uint64_t *__wrap_luaH_borrowintegers(Table *table, lua_Integer key,
                                     LuaIntegerBorrow *borrow) {
  uint64_t *result = __real_luaH_borrowintegers(table, key, borrow);
  if (result != NULL && table == integer_page.table &&
      integer_page.mode != INTEGER_WRITE_CLAIMED &&
      !__atomic_load_n(&integer_page.ready, __ATOMIC_RELAXED)) {
    integer_page.key = key;
    __atomic_store_n(&integer_page.ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&integer_page.changed, __ATOMIC_ACQUIRE))
      sched_yield();
  }
  return result;
}

static void wait_for_field_change(lua_State *L, Table *table) {
  if (L == captured_field.reader && table == captured_field.marker &&
      !__atomic_exchange_n(&captured_field.ready, 1, __ATOMIC_ACQ_REL)) {
    while (!__atomic_load_n(&captured_field.updated, __ATOMIC_ACQUIRE))
      sched_yield();
  }
}

int __real_luaH_trygetloophash(lua_State *, Table *, TString *, TValue *,
                               lu_byte *, LuaNamedBorrow *);
int __wrap_luaH_trygetloophash(lua_State *L, Table *table, TString *key,
                               TValue *result, lu_byte *tag,
                               LuaNamedBorrow *borrow) {
  wait_for_field_change(L, table);
  return __real_luaH_trygetloophash(L, table, key, result, tag, borrow);
}

int __real_luaH_trygetsharedshortstr(lua_State *, Table *, TString *, TValue *,
                                    lu_byte *);
int __wrap_luaH_trygetsharedshortstr(lua_State *L, Table *table, TString *key,
                                    TValue *result, lu_byte *tag) {
  wait_for_field_change(L, table);
  return __real_luaH_trygetsharedshortstr(L, table, key, result, tag);
}

int __real_luaH_fillnewtables(lua_State *, Table *, lua_Integer, unsigned,
                              StkId, const LuaRecordFill *);
int __wrap_luaH_fillnewtables(lua_State *L, Table *table, lua_Integer key,
                              unsigned count, StkId result,
                              const LuaRecordFill *plan) {
  int added;
  if (L == row_retry.writer && key >= 4 && count >= 4) {
    if (row_retry.missed == 0) {
      row_retry.missed = key;
      return 0;
    }
    if (row_retry.resumed == 0)
      row_retry.resumed = key;
  }
  added = __real_luaH_fillnewtables(L, table, key, count, result, plan);
  if (plan != NULL && added > 1) {
    __atomic_fetch_add(&record_batches, 1, __ATOMIC_RELAXED);
    if (luaC_tasktable(table))
      __atomic_fetch_add(&nursery_record_batches, 1, __ATOMIC_RELAXED);
  }
  if (added > 0 && luaC_tasktable(table)) {
    const LuaAllocBlock *block =
        (const LuaAllocBlock *)getArrVal(table, key - 1)->gc - 1;
    LuaAllocPage *page = luaMP_page(block);
    __atomic_fetch_add(&nursery_batches, 1, __ATOMIC_RELAXED);
    if (L->poll_remaining == 1)
      __atomic_fetch_add(&nursery_batch_polls, 1, __ATOMIC_RELAXED);
    if (luaMP_slotindex(page, block) % 64 + (unsigned)added > 64)
      __atomic_fetch_add(&nursery_crossings, 1, __ATOMIC_RELAXED);
  }
  if (L == new_rows.writer && added > 1 &&
      !__atomic_load_n(&new_rows.published, __ATOMIC_RELAXED)) {
    __atomic_store_n(&new_rows.published, (unsigned)key + added - 1,
                     __ATOMIC_RELEASE);
    while (!__atomic_load_n(&new_rows.installed, __ATOMIC_ACQUIRE))
      sched_yield();
  }
  return added;
}

void __real_luaC_unbindtaskrow(lua_State *, LuaAllocPage *, Table *);
void __wrap_luaC_unbindtaskrow(lua_State *L, LuaAllocPage *page, Table *row) {
  unsigned slot = luaMP_slotindex(page, (const LuaAllocBlock *)row - 1);
  uint64_t *word = &luaMP_taskbits(page)->remembered[slot / 64];
  uint64_t bit = UINT64_C(1) << (slot % 64);
  int remembered = (*word & bit) && L->task_mark_scan == 0;
  __real_luaC_unbindtaskrow(L, page, row);
  if (L == row_retry.writer && remembered) {
    require((*word & bit) == 0 && row->next != NULL);
    __atomic_fetch_add(&nursery_remembered_edits, 1, __ATOMIC_RELAXED);
  }
}

static lua_Integer packed_value(Table *table, unsigned index) {
  return luaH_partintload(luaH_integercell(luaH_array(table), index));
}

static lua_State *capture_runner;
static unsigned capture_polls;

void __real_luaX_poll(lua_State *);
void __wrap_luaX_poll(lua_State *L) {
  if (L == capture_runner)
    ++capture_polls;
  if (L == batch.writer && batch.request_poll &&
      __atomic_load_n(&batch.claimed, __ATOMIC_ACQUIRE) == 1) {
    require(packed_value(batch.table, 0) == batch.first + 1);
    require(packed_value(batch.table, 1) == batch.second);
    __atomic_store_n(&batch.claimed, 2, __ATOMIC_RELEASE);
  }
  __real_luaX_poll(L);
}

LuaTableWriter *__real_luaH_claimwriter(lua_State *, Table *, const void *,
                                        uint64_t);
LuaTableWriter *__wrap_luaH_claimwriter(lua_State *L, Table *table,
                                        const void *slot, uint64_t layout) {
  LuaTableWriter *writer = __real_luaH_claimwriter(L, table, slot, layout);
  if (writer != NULL && L == batch.writer && table == batch.table &&
      !__atomic_load_n(&batch.claimed, __ATOMIC_RELAXED)) {
    __atomic_store_n(&batch.claimed, 1, __ATOMIC_RELEASE);
    if (batch.request_poll) {
      batch.first = packed_value(table, 0);
      batch.second = packed_value(table, 1);
      /* The successful store consumes one word. Poll before the next one. */
      L->poll_remaining = 2;
    } else {
      while (!luaA_lockwatched(&table->access))
        sched_yield();
    }
  }
  return writer;
}

int __real_mprotect(void *, size_t, int);
int __wrap_mprotect(void *memory, size_t bytes, int protection) {
  if (protection & PROT_EXEC) {
    require(!(protection & PROT_WRITE));
    __atomic_fetch_add(&executable_requests, 1, __ATOMIC_RELAXED);
    if (deny_execute) {
      errno = EPERM;
      return -1;
    }
  }
  return __real_mprotect(memory, bytes, protection);
}

static const char program[] =
    "return function(row, n, step)\n"
    "  local sum = 0\n"
    "  for i = -n, n, step do\n"
    "    row.balance = row.balance + i % 9\n"
    "    row.timestamp = (i * 10007) // 31\n"
    "    row.last = {value=i, doubled=i*2, tripled=i*3}\n"
    "    sum = sum + row.balance + row.timestamp + row.last.value\n"
    "    sum = sum + row.last.doubled + row.last.tripled\n"
    "  end\n"
    "  return sum\n"
    "end";

static const Proto *load_loop(lua_State *L) {
  const LClosure *closure;
  require(luaL_dostring(L, program) == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1);
  return closure->p;
}

static void row(lua_State *L, lua_Integer balance) {
  lua_createtable(L, 0, 3);
  lua_pushinteger(L, balance);
  lua_setfield(L, -2, "balance");
}

/* Work in integer units of 1/scale, including for the half-step fallback. */
static lua_Integer scaled_sum(lua_Integer n, lua_Integer scale) {
  lua_Integer balance = 0, sum = 0;
  lua_Integer period = 9 * scale, divisor = 31 * scale;
  for (lua_Integer i = -n * scale; i <= n * scale; i++) {
    lua_Integer mod = i % period, stamp = i * 10007;
    balance += mod < 0 ? mod + period : mod;
    sum += balance + scale * (stamp / divisor - (stamp % divisor < 0)) + 6 * i;
  }
  return sum;
}

static void run(lua_State *L, lua_Integer n) {
  lua_pushvalue(L, 1);
  row(L, 0);
  lua_pushinteger(L, n);
  lua_pushinteger(L, 1);
  require(lua_pcall(L, 3, 1, 0) == LUA_OK);
  require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == scaled_sum(n, 1));
  lua_pop(L, 1);
}

static void check_constant_remainders(lua_State *L) {
  const unsigned divisors[] = {3, 7, 10, 257, 32768, 65535, 65537};
  for (size_t j = 0; j < sizeof(divisors) / sizeof(divisors[0]); ++j) {
    unsigned d = divisors[j];
    lua_Integer limit = (lua_Integer)(UINT64_MAX / d + 1);
    lua_Integer multiple = (limit - 1) / d * d;
    const lua_Integer inputs[] = {
        LUA_MININTEGER, -(lua_Integer)d, -1,       0,         d - 1, d,
        d + 1,          multiple - 1,    multiple, limit - 1, limit, limit + 1,
        LUA_MAXINTEGER};
    char source[128];
    snprintf(
        source, sizeof(source),
        "return function(x) local r for i=1,257 do r=x%%%u end return r end",
        d);
    require(luaL_dostring(L, source) == LUA_OK);
    /* Reuse the same loop across both sides of the reciprocal bound. */
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
      lua_Integer expected = inputs[i] % d;
      if (expected < 0)
        expected += d;
      lua_pushvalue(L, -1);
      lua_pushinteger(L, inputs[i]);
      require(lua_pcall(L, 1, 1, 0) == LUA_OK);
      require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == expected);
      lua_pop(L, 1);
    }
    const LClosure *closure = lua_topointer(L, -1);
    require(closure && closure->p->sizeloops == 1);
    const LuaLoopSite *site = closure->p->loops;
    require(deny_execute ? site->entry == LUA_LOOP_UNAVAILABLE
                         : site->entry > LUA_LOOP_UNAVAILABLE);
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCCOLLECT);
}

static void observe_integer_step(lua_State *L, lua_Debug *debug) {
  require(L == capture_runner && debug->event == LUA_HOOKCOUNT);
}

/* Compare compiled blocks and scalar fallbacks against the same functions
 * with a count event on every instruction. Keep the intermediate dividend
 * visible, including the last iteration before a poll. */
static void check_integer_recurrences(lua_State *L) {
  const char *program =
      "local function indexed(x,lo,hi,step) "
      "  local t "
      "  for i=lo,hi,step do "
      "    t=x*2147483647; t=t+i; x=t%65535 "
      "  end return x,t end "
      "local function fixed(x,lo,hi,step,k) "
      "  local t "
      "  for i=lo,hi,step do t=x*71; t=k+t; x=t%257 end "
      "  return x,t end "
      "local function aliased(x,lo,hi,step) "
      "  for i=lo,hi,step do x=(x*41+x)%373 end return x end "
      "local function compare(f,...) "
      "  local x,t=f(...) "
      "  debug.sethook(function() end,'',1) "
      "  local y,u=f(...) "
      "  debug.sethook() "
      "  assert(x==y and t==u and math.type(x)==math.type(y) "
      "         and math.type(t)==math.type(u)) "
      "end "
      "compare(indexed,2147483647,0,5000,3) "
      "compare(fixed,77,5000,1,-2,2147483647) "
      "compare(aliased,87,1,800,1) "
      "for _,n in ipairs{0,1,31,32,33,63,64,65,255,256,257,1001} do "
      "  compare(indexed,n,1,n,1); compare(fixed,n,1,n,1,n+1) "
      "end "
      "for _,x in ipairs{math.mininteger,math.maxinteger,-1,2147483648,2.5} "
      "do compare(indexed,x,1,121,1); compare(fixed,42,1,137,1,x) end "
      "compare(indexed,123,-11,444,2) "
      "compare(indexed,321,710,10,-3) "
      "compare(indexed,0,2147483500,2147483800,1) "
      "compare(indexed,100,1,431,0.5) "
      "local mt={__mul=function(_,m) return m+7 end} "
      "compare(indexed,setmetatable({},mt),1,305,1) "
      "return indexed,fixed";
  require(luaL_dostring(L, program) == LUA_OK);
  /* Vary the entry budget around a whole block. Poll count and remaining
   * ticks must agree with single stepping across several poll intervals. */
  for (unsigned budget = 123; budget <= 142; ++budget) {
    unsigned polls = 0, left = 0;
    for (int trace = 1; trace >= 0; --trace) {
      lua_pushvalue(L, 1);
      lua_pushinteger(L, 31);
      lua_pushinteger(L, 9);
      lua_pushinteger(L, 2059);
      lua_pushinteger(L, 3);
      if (trace)
        lua_sethook(L, observe_integer_step, LUA_MASKCOUNT, 1);
      capture_runner = L;
      capture_polls = 0;
      L->poll_remaining = budget;
      require(lua_pcall(L, 4, 2, 0) == LUA_OK);
      capture_runner = NULL;
      if (trace) {
        polls = capture_polls;
        left = L->poll_remaining;
        lua_sethook(L, NULL, 0, 0);
      } else {
        require(polls > 1 && capture_polls == polls &&
                L->poll_remaining == left);
        require(lua_rawequal(L, -4, -2) && lua_rawequal(L, -3, -1));
        lua_pop(L, 4);
      }
    }
  }
  for (int i = 1; i <= 2; ++i) {
    const LClosure *closure = lua_topointer(L, i);
    require(closure && closure->p->sizeloops == 1);
    const LuaLoopSite *site = closure->p->loops;
    require(deny_execute ? site->entry == LUA_LOOP_UNAVAILABLE
                         : site->entry > LUA_LOOP_UNAVAILABLE);
  }
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
}

static void check_integer_trace(lua_State *L) {
  /* The count hook forces ordinary dispatch in the reference run. Exercise
   * both an early exit before the first back edge and repeated poll exits. */
  const char *program =
      "local divisor=4 "
      "local function reduce(x,n,stop) "
      "  local i,total=0,0 "
      "  while i<n do "
      "    local v=x+i "
      "    if i>=stop then break end "
      "    local q=v//divisor "
      "    total=total+q*7-(v//8); i=i+1 "
      "  end return total,i end "
      "local ticks=0 "
      "local function compare(x,n,stop) "
      "  local a,b=reduce(x,n,stop) "
      "  debug.sethook(function() ticks=ticks+1 end,'',29) "
      "  local c,d=reduce(x,n,stop) "
      "  debug.sethook() "
      "  assert(a==c and b==d and math.type(a)==math.type(c)) "
      "end "
      "compare(-91,20000,20000) "
      "assert(ticks>100) "
      "for _,d in ipairs{1,2,16,3,-7,-1,math.mininteger,math.maxinteger,2.5} "
      "do "
      "  divisor=d "
      "  compare(math.mininteger,120,0); compare(-35,120,1) "
      "  compare(math.maxinteger,1024,701); compare(-40,120,121) "
      "  compare(-40,0,1); compare(3.5,23,10) "
      "end "
      "divisor=0; local ok,msg=pcall(reduce,2,3,3) "
      "assert(not ok and msg:match('zero')) "
      "local calls=0 "
      "divisor=setmetatable({},{__idiv=function(v) "
      "  calls=calls+1; coroutine.yield(v); return v end}) "
      "local co=coroutine.create(function() return reduce(1,2,2) end) "
      "for i=1,2 do local ok,v=coroutine.resume(co); assert(ok and v==i) end "
      "local ok,total,i=coroutine.resume(co) "
      "assert(ok and total==21 and i==2 and calls==2) "
      "local alt=16; debug.upvaluejoin(reduce,1,function() return alt end,1) "
      "collectgarbage(); compare(-500,1000,994) "
      "local function descend(x) "
      "  local a,b=1,2 "
      "  while x>0 do a,b=b,-a; x=x-1 end return a,b end "
      "local a,b=descend(10001); assert(a==2 and b==-1) "
      "local count,total=0,0 "
      "while count<128 do count=count+1; total=total+128 end "
      "assert(count==128 and total==16384) "
      "return reduce,descend";
  require(luaL_dostring(L, program) == LUA_OK);
  for (int i = 1; i <= 2; i++) {
    const LClosure *closure = lua_topointer(L, i);
    require(closure && closure->p->sizeloops == 1);
    const LuaLoopSite *site = closure->p->loops;
    require(deny_execute ? site->entry == LUA_LOOP_UNAVAILABLE
                         : site->entry > LUA_LOOP_UNAVAILABLE);
  }
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
}

/* Vary the first poll across a full iteration, including the point where
 * a batch would consume every tick before the next instruction fetch. */
static void check_capture_polls(lua_State *L) {
  require(luaL_dostring(L,
                        "return function() local sum=0 "
                        "local function add(n) sum=sum+n end "
                        "for i=1,100 do add(i) end return sum end") == LUA_OK);
  for (unsigned budget = 64; budget < 80; ++budget) {
    lua_pushvalue(L, -1);
    L->poll_remaining = budget;
    capture_polls = 0;
    capture_runner = L;
    require(lua_pcall(L, 0, 1, 0) == LUA_OK);
    capture_runner = NULL;
    require(lua_tointeger(L, -1) == 5050);
    require(capture_polls > 0);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
}

static void check_closure_loop(lua_State *L) {
  require(luaL_dostring(L, "return function(n) local f, s = nil, 0 "
                           "for i=1,n do f=function() return 7 end s=s+i end "
                           "return s+f() end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, -1);
  require(closure && closure->p->sizeloops == 1);
  for (int i = 0; i < 2; ++i) {
    lua_pushvalue(L, -1);
    lua_pushinteger(L, 512);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    require(lua_tointeger(L, -1) == 131335);
    lua_pop(L, 1);
    lua_gc(L, LUA_GCCOLLECT);
  }
  require((closure->p->loops[0].codesize != 0) == !deny_execute);
  lua_pop(L, 1);
}

static void check_serial(lua_State *L) {
  const Proto *proto = load_loop(L);
  run(L, 700);
  if (deny_execute) {
    require(proto->loops[0].entry == LUA_LOOP_UNAVAILABLE);
    require(G(L)->native_loop_bytes == 0);
  } else {
    require(proto->loops[0].entry > LUA_LOOP_UNAVAILABLE);
    require(G(L)->native_loop_bytes == proto->loops[0].allocsize);
    require(luaL_dostring(
                L, "return function(walk) "
                   "  local calls = 0 "
                   "  local r = {balance=setmetatable({}, {__add=function(_,v) "
                   "    calls=calls+1; return v end})} "
                   "  local ticks = 0 "
                   "  debug.sethook(function() ticks=ticks+1 end, '', 27) "
                   "  local result = walk({balance=0}, 300, 0.5) "
                   "  debug.sethook() "
                   "  assert(ticks > 10) "
                   "  return walk(r, 700, 1), calls, result "
                   "end") == LUA_OK);
    lua_pushvalue(L, 1);
    require(lua_pcall(L, 1, 3, 0) == LUA_OK);
    require(lua_isinteger(L, -3) && lua_tointeger(L, -3) == scaled_sum(700, 1));
    require(lua_isinteger(L, -2) && lua_tointeger(L, -2) == 1);
    require(lua_type(L, -1) == LUA_TNUMBER && !lua_isinteger(L, -1));
    require(lua_tonumber(L, -1) == (lua_Number)scaled_sum(300, 2) / 2);
    lua_pop(L, 3);
  }
  require(executable_requests == 1);
  lua_settop(L, 0);
  /* Cover repeated budget exits, including descending loops and the
   * final iteration at the integer limit. Use a count hook as a reference. */
  require(luaL_dostring(L,
                        "local function sum(first,last,step,total) "
                        "  for i=first,last,step do total=total+i end "
                        "  return total end "
                        "assert(sum(1,10000,1,0)==50005000) "
                        "assert(sum(1,10000,-1,7)==7) "
                        "local n=math.maxinteger "
                        "assert(sum(n-2,n,1,0)==n-5) "
                        "local initial=setmetatable({}, {__add=function(_,v) "
                        "  assert(v==10000); return v end}) "
                        "local actual=sum(10000,-9,-3,initial) "
                        "local ticks=0 "
                        "debug.sethook(function() ticks=ticks+1 end,'',31) "
                        "local expected=sum(10000,-9,-3,0) "
                        "debug.sethook() "
                        "assert(actual==expected and ticks>10) "
                        "return sum") == LUA_OK);
  const LClosure *sum = lua_topointer(L, -1);
  require(sum != NULL && sum->p->sizeloops == 1);
  if (!deny_execute)
    require(sum->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
}

static void check_owned_row_fields(lua_State *L) {
  const LClosure *closure;
  lua_State *child;
  int results;
  require(luaL_dostring(
              L, "local function walk(rows, fallback, take) "
                 "  local sum = 0 "
                 "  for i = 1, 700 do "
                 "    local row = fallback "
                 "    if take then row = rows[i] end "
                 "    sum = sum + row.value "
                 "  end "
                 "  return sum "
                 "end "
                 "local rows = {} "
                 "for i = 1, 700 do rows[i] = {value=i, key=i} end "
                 "local fallback = {value=7} "
                 "assert(walk(rows, fallback, true) == 245350) "
                 "assert(walk(rows, fallback, false) == 4900) "
                 "local mt = {__index=function(t,k) "
                 "  assert(k=='value'); return t.scale*3 end} "
                 "local row = setmetatable({scale=2}, mt) "
                 "assert(walk(rows, row, false) == 4200) "
                 "mt.__index = function(t) return t.scale*4 end "
                 "assert(walk(rows, row, false) == 5600) "
                 "row.value = 9; assert(walk(rows, row, false) == 6300) "
                 "row.value = nil; mt.__index = {value=5} "
                 "assert(walk(rows, row, false) == 3500) "
                 "setmetatable(row, nil); "
                 "assert(not pcall(walk, rows, row, false)) "
                 "local array_misses, field_misses = 0, 0 "
                 "rows[317] = nil "
                 "setmetatable(rows, {__index=function(_, i) "
                 "  assert(i == 317); array_misses = array_misses + 1 "
                 "  return {value=i} "
                 "end}) "
                 "rows[653] = setmetatable({}, {__index=function(_, key) "
                 "  assert(key == 'value'); field_misses = field_misses + 1 "
                 "  return 653 "
                 "end}) "
                 "rows[700].value = 700.5 "
                 "collectgarbage('collect') "
                 "assert(walk(rows, fallback, true) == 245350.5) "
                 "assert(array_misses == 1 and field_misses == 1) "
                 "return walk, rows, fallback") == LUA_OK);
  closure = lua_topointer(L, 1);
  require(closure->p->sizeloops == 1 &&
          closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);

  /* The same compiled body must still work after the rows are shared. */
  child = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  lua_pushvalue(L, 3);
  lua_pushboolean(L, 1);
  lua_xmove(L, child, 4);
  require(lua_resume(child, L, 3, &results) == LUA_OK && results == 1);
  require(lua_tonumber(child, -1) == 245350.5);
}

static void init_scheduler(lua_State *L, LuaScheduler *scheduler,
                           unsigned slots) {
  LuaSchedulerConfig config = {.slots = slots,
                               .carriers = 2 * slots,
                               .native_limit = slots,
                               .callback_limit = slots};
  require(luaSC_init(L, scheduler, &config) == 0);
}

static void collect_results(lua_State *L, LuaScheduledTask *task, int wanted) {
  int status, results;
  int top = lua_gettop(L);
  luaSC_wait(task);
  require(luaSC_collect(L, task, &status, &results) == LUA_OK);
  require(status == LUA_OK && results == wanted &&
          lua_gettop(L) == top + wanted);
}

static void check_record_batches(lua_State *L) {
  enum { WIDTH = 2, ROWS = 4096 };
  LuaScheduler scheduler = {0};
  LuaScheduledTask tasks[WIDTH] = {0};
  lua_settop(L, 0);
  require(luaL_dostring(
              L,
              "return function(n, rows) "
              "  rows = rows or {} "
              "  for i=1,n do "
              "    rows[i]={key=i,value=i*0x4000000000000000,shift=i-7,tag=5} "
              "  end "
              "  local index={} "
              "  for i=1,n do if i%3~=0 then "
              "    index[i]={group=(i>>2)&31,ref=rows[i]} "
              "  end end "
              "  rows.index=index "
              "  return rows "
              "end") == LUA_OK);
  __atomic_store_n(&record_batches, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&nursery_record_batches, 0, __ATOMIC_RELAXED);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, ROWS);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(__atomic_load_n(&record_batches, __ATOMIC_RELAXED) > 0);
  require(luaL_loadstring(
              L,
              "local build = ... "
              "local writes = 0 "
              "local parent = setmetatable({}, {__newindex=function(t,i,v) "
              "  if i=='index' then rawset(t,i,v) return end "
              "  assert(v.key==i and v.shift==i-7) "
              "  writes=writes+1; rawset(t,i,v) "
              "end}) "
              "assert(build(128,parent)==parent and writes==128)") == LUA_OK);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  init_scheduler(L, &scheduler, WIDTH);
  for (unsigned i = 0; i < WIDTH; i++) {
    lua_State *child = lua_newthread(L);
    lua_pushvalue(L, 1);
    lua_xmove(L, child, 1);
    lua_pushinteger(child, ROWS);
    require(luaSC_submit(&scheduler, &tasks[i], child, 1) == 0);
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 0; i < WIDTH; i++) {
    collect_results(L, &tasks[i], 1);
  }
  require(luaSC_destroy(L, &scheduler) == 0);
  require(__atomic_load_n(&nursery_record_batches, __ATOMIC_RELAXED) > 0);

  /* Drop the prototype and retain only its constructed records. */
  lua_remove(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= WIDTH + 1; i++) {
    require(luaL_loadstring(
                L, "local rows,n = ... "
                   "assert(#rows == n and rows[1] ~= rows[2]) "
                   "for j=1,n do "
                   "  local row,entry=rows[j],rows.index[j] "
                   "  if j%3==0 then assert(entry==nil) else "
                   "    assert(entry.ref==row and entry.group==(j//4)%32) "
                   "  end "
                   "  assert(row.key==j and row.value==j*0x4000000000000000 "
                   "         and row.shift==j-7 and row.tag==5) "
                   "end "
                   "rows[1].value={rows[n]} "
                   "rows[n],rows.index[n]=nil,nil "
                   "collectgarbage('collect') "
                   "assert(rows[1].value[1].key==n)") == LUA_OK);
    lua_pushvalue(L, i);
    lua_pushinteger(L, ROWS);
    require(lua_pcall(L, 2, 0, 0) == LUA_OK);
  }
}

static unsigned hash_polls, hash_reinsertions;

static int reinsert_hash_field(lua_State *L) {
  require(strcmp(luaL_checkstring(L, 2), "selected") == 0);
  require(lua_rawgeti(L, 3, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 1);
  lua_pop(L, 1);
  lua_rawset(L, 1);
  hash_reinsertions++;
  return 0;
}

static int change_hash_layout(lua_State *L) {
  require(strcmp(luaL_checkstring(L, 2), "poll") == 0);
  if (++hash_polls == 128) {
    require(lua_getiuservalue(L, 1, 1) == LUA_TTABLE);
    require(lua_getfield(L, 3, "selected") == LUA_TTABLE);
    require(lua_rawgeti(L, 4, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 2);
    lua_settop(L, 3);
    for (int i = 1; i <= 256; ++i) {
      lua_pushinteger(L, i);
      lua_rawseti(L, 3, i);
    }
    lua_pushnil(L);
    lua_setfield(L, 3, "selected");
    lua_newtable(L);
    lua_pushcfunction(L, reinsert_hash_field);
    lua_setfield(L, -2, "__newindex");
    lua_setmetatable(L, 3);
    lua_gc(L, LUA_GCCOLLECT);
  }
  lua_pushboolean(L, 1);
  return 1;
}

static void check_shared_hash_loop(lua_State *L) {
  lua_State *child;
  const LClosure *closure;
  int results;
  lua_createtable(L, 0, 4);
  lua_pushboolean(L, 0);
  lua_setfield(L, 1, "selected");
  require(luaL_dostring(
              L, "return function(box) "
                 "  local key, first, second = 'selected', {1}, {2} "
                 "  return function(probe) "
                 "    for i=1,900 do "
                 "      box[key]=first; box[key]=second; local ok=probe.poll "
                 "    end "
                 "    return box[key][1] "
                 "  end "
                 "end") == LUA_OK);
  lua_pushvalue(L, 1);
  lua_call(L, 1, 1);
  closure = lua_topointer(L, 2);
  require(closure != NULL && closure->p->sizeloops == 1);
  child = lua_newthread(L);
  lua_pushvalue(L, 2);
  lua_xmove(L, child, 1);
  lua_newuserdatauv(child, 1, 1);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  require(lua_setiuservalue(child, 2, 1));
  lua_newtable(child);
  lua_pushcfunction(child, change_hash_layout);
  lua_setfield(child, -2, "__index");
  lua_setmetatable(child, 2);
  require(lua_resume(child, L, 1, &results) == LUA_OK && results == 1);
  require(lua_tointeger(child, -1) == 2);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(hash_polls == 900 && hash_reinsertions == 1);
  require(lua_rawgeti(L, 1, 256) == LUA_TNUMBER && lua_tointeger(L, -1) == 256);
}

static void check_shared_reload(lua_State *L) {
  int top = lua_gettop(L);
  require(luaL_dostring(
              L,
              "local function indexed(box, key, value)\n"
              "  local sum = 0\n"
              "  for i = 1, 900 do\n"
              "    box[key] = value\n"
              "    local read = box[key]\n"
              "    sum = sum + (read or 5)\n"
              "  end\n"
              "  return sum\n"
              "end\n"
              "local function named(box)\n"
              "  local sum = 0\n"
              "  for i = 1, 900 do\n"
              "    box.selected = 3\n"
              "    sum = sum + box.selected\n"
              "  end\n"
              "  return sum\n"
              "end\n"
              "local function branch(box, key, store)\n"
              "  local sum = 0\n"
              "  for i = 1, 900 do\n"
              "    if store then box[key] = 11 end\n"
              "    sum = sum + box[key]\n"
              "  end\n"
              "  return sum\n"
              "end\n"
              "local box = {}\n"
              "package.loaded.native_reload_test = box\n"
              "assert(indexed(box, 'selected', 7) == 6300)\n"
              "assert(indexed(box, 'selected', nil) == 4500)\n"
              "assert(named(box) == 2700)\n"
              "assert(branch(box, 'selected', false) == 2700)\n"
              "assert(branch(box, 'selected', true) == 9900)\n"
              "local seen, writes\n"
              "writes = 0\n"
              "local proxy = setmetatable({}, {\n"
              "  __newindex = function(_, _, v)\n"
              "    seen = v and v * 3; writes = writes + 1\n"
              "  end,\n"
              "  __index = function() return seen or 17 end\n"
              "})\n"
              "assert(indexed(proxy, 'selected', 7) == 18900)\n"
              "assert(indexed(proxy, 'selected', nil) == 15300)\n"
              "assert(named(proxy) == 8100 and writes == 2700)\n"
              "debug.sethook(function(_, line)\n"
              "  if line == 5 and debug.getinfo(2, 'f').func == indexed then\n"
              "    rawset(box, 'selected', 17)\n"
              "  end\n"
              "end, 'l')\n"
              "local hooked = indexed(box, 'selected', 7)\n"
              "debug.sethook()\n"
              "assert(hooked == 15300)\n"
              "package.loaded.native_reload_test = nil\n"
              "return indexed, named, branch") == LUA_OK);
  for (int i = 1; i <= 3; i++) {
    const LClosure *closure = lua_topointer(L, top + i);
    require(closure != NULL && closure->p->sizeloops == 1 &&
            closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  }
  lua_settop(L, top);
}

static void check_record_publication(lua_State *L) {
  int top = lua_gettop(L);
  const LClosure *closure;
  require(
      luaL_dostring(
          L,
          "local function publish(target, key, n, reading, enabled, data)\n"
          "  for i = 1, n do\n"
          "    target[key] = {seq=i, reading=reading, enabled=enabled, "
          "data=data}\n"
          "  end\n"
          "  return target[key]\n"
          "end\n"
          "local box = { sample = false }\n"
          "package.loaded.native_record_publication = box\n"
          "local first = publish(box, 'sample', 1024, -1.25, false, nil)\n"
          "local second = publish(box, 'sample', 512, 2.5, true, "
          "math.maxinteger)\n"
          "assert(first ~= second and second == box.sample)\n"
          "assert(first.seq == 1024 and first.reading == -1.25 "
          "and first.enabled == false and rawget(first, 'data') == nil)\n"
          "assert(second.seq == 512 and second.reading == 2.5 "
          "and second.enabled == true and second.data == math.maxinteger)\n"
          "local ref = {}\n"
          "local third = publish(box, 'sample', 512, 0, false, ref)\n"
          "local private = publish({}, 'sample', 512, -0.0, true, nil)\n"
          "collectgarbage('collect')\n"
          "assert(third.data == ref and third.seq == 512)\n"
          "assert(private.seq == 512 and 1 / private.reading == -math.huge)\n"
          "local last, writes = nil, 0\n"
          "local proxy = setmetatable({}, {\n"
          "  __newindex = function(_, key, row)\n"
          "    writes = writes + 1\n"
          "    assert(key == 'sample' and row ~= last and row.seq == writes "
          "and row.reading == 12 and row.enabled == false and row.data == "
          "nil)\n"
          "    last = row\n"
          "  end,\n"
          "  __index = function() return last end\n"
          "})\n"
          "package.loaded.native_record_publication = proxy\n"
          "assert(publish(proxy, 'sample', 512, 12, false, nil) == last "
          "and writes == 512)\n"
          "package.loaded.native_record_publication = nil\n"
          "return publish") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1 &&
          closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_settop(L, top);
}

static void *change_captured_field(void *thread) {
  lua_State *L = thread;
  int results;
  while (!__atomic_load_n(&captured_field.ready, __ATOMIC_ACQUIRE))
    sched_yield();
  require(lua_resume(L, NULL, 1, &results) == LUA_OK && results == 0);
  __atomic_store_n(&captured_field.updated, 1, __ATOMIC_RELEASE);
  return NULL;
}

enum field_loop {
  BOUNDED_FIELDS,
  READ_FIELDS,
  READ_ROWS,
  READ_RECORD_REF,
  READ_HASH_REF
};

/* The caller leaves the loop, writer and marker in slots 1 through 3.
 * Stop the reader between its source read and marker read. */
static void check_field_change(lua_State *L, enum field_loop loop, int mode) {
  enum { STEPS = 2048 };
  int results;
  pthread_t change;
  lua_Integer marked;
  lua_State *reader, *writer;
  const LClosure *closure;
  closure = lua_topointer(L, 1);
  require(closure != NULL && closure->p->sizeloops == 1);
  require((closure->p->loops[0].flags == LUA_LOOP_READ) ==
          (loop != BOUNDED_FIELDS));
  lua_pushvalue(L, 1);
  lua_pushinteger(L, STEPS);
  lua_call(L, 1, 2);
  require(lua_tointeger(L, -2) == STEPS && lua_tointeger(L, -1) == 0);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 2);
  reader = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, reader, 1);
  lua_pushinteger(reader, STEPS);
  writer = lua_newthread(L);
  lua_pushvalue(L, 2);
  lua_xmove(L, writer, 1);
  lua_pushinteger(writer, mode);
  captured_field.reader = reader;
  captured_field.marker = (Table *)lua_topointer(L, 3);
  __atomic_store_n(&captured_field.ready, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&captured_field.updated, 0, __ATOMIC_RELAXED);
  lua_gc(L, LUA_GCSTOP);
  require(pthread_create(&change, NULL, change_captured_field, writer) == 0);
  require(lua_resume(reader, L, 1, &results) == LUA_OK && results == 2);
  require(pthread_join(change, NULL) == 0);
  captured_field.reader = NULL;
  captured_field.marker = NULL;
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  marked = lua_tointeger(reader, -1);
  /* The iteration that observes the first marker already read its field. */
  require(marked > 1 && marked <= STEPS);
  /* Only the second row changes, on even iterations through STEPS. */
  lua_Integer changed = loop == READ_ROWS ? marked / 2 : marked - 1;
  require(lua_tointeger(reader, -2) == STEPS + changed * (mode - 1));
}

static int call_many(lua_State *L) {
  lua_Integer n = luaL_checkinteger(L, 3);
  for (lua_Integer i = 0; i < n; i++) {
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_call(L, 1, 0);
  }
  return 0;
}

/* A compiled SETUPVAL replaces the borrowed table with a number. The
 * next field read must dispatch to the number's __index immediately. */
static void check_integer_rebinding(lua_State *L) {
  const LClosure *overwrite;
  lua_settop(L, 0);
  require(luaL_loadstring(
              L,
              "local call_many=...; local source,marker,calls=0,{},0; "
              "marker.on=0; "
              "local function overwrite(n) calls=calls+1; source=n end "
              "local function scan(n) "
              "  local sum,seen,mask=0,0,{bit=1}; "
              "  for i=1,n do "
              "    sum=sum+source.value; seen=seen+(marker.on & mask.bit) "
              "  end; return sum,seen "
              "end "
              "local function update(n) "
              "  call_many(overwrite,n,1); assert(calls==401 and source==n); "
              "  marker.on=1 "
              "end "
              "call_many(overwrite,0,400); source={}; source.value=1; "
              "debug.setmetatable(0,{__index={value=2}}); "
              "return scan,update,marker,overwrite") == LUA_OK);
  lua_pushcfunction(L, call_many);
  lua_call(L, 1, 4);
  overwrite = lua_topointer(L, 4);
  require(overwrite->p->nativecall != NULL &&
          overwrite->p->nativecall->entry > LUA_LOOP_UNAVAILABLE);
  check_field_change(L, READ_FIELDS, 2);
  require(luaL_dostring(L, "debug.setmetatable(0,nil)") == LUA_OK);
}

static void check_captured_fields(lua_State *L, enum field_loop loop) {
  for (int mode = 2; mode <= (loop >= READ_RECORD_REF ? 5 : 4); mode++) {
    lua_settop(L, 0);
    require(luaL_loadstring(
                L, "local source,marker={},{}; source.value=1; marker.on=0; "
                   "local fallback={__index={value=3}}; "
                   "local replacement={value=4}; "
                   "local function scan(n) "
                   "  local sum,seen=0,0; "
                   "  for i=1,n do "
                   "    sum=sum+source.value; seen=seen+marker.on "
                   "  end; return sum,seen "
                   "end; "
                   "local function read(n) "
                   "  local sum,seen,mask=0,0,{bit=1}; "
                   "  for i=1,n do "
                   "    sum=sum+source.value; seen=seen+(marker.on & mask.bit) "
                   "  end; return sum,seen "
                   "end; "
                   "local function row() return {extra=0,value=1} end "
                   "local rows={row(),row()}; "
                   "local function records(n) "
                   "  local sum,seen=0,0; "
                   "  for i=1,n do "
                   "    sum=sum+rows[((i-1)&1)+1].value; seen=seen+marker.on "
                   "  end; return sum,seen "
                   "end; "
                   "local function references(n) "
                   "  local sum,seen=0,0; "
                   "  for i=1,n do "
                   "    sum=sum+(source.value.x & 7); seen=seen+marker.on "
                   "  end; return sum,seen "
                   "end; "
                   "local kind=...; if kind==2 then source=rows[2] end; "
                   "local nextvalue,grown=2,{x=5}; "
                   "if kind>=3 then "
                   "  if kind==3 then source={other=0,value={x=1}} "
                   "  else source.value={x=1} end; "
                   "  nextvalue={x=2}; fallback.__index.value={x=3}; "
                   "  replacement.value={x=4} "
                   "end; "
                   "local function update(mode) "
                   "  if mode==2 then source.value=nextvalue "
                   "  elseif mode==3 then "
                   "    source.value=nil; setmetatable(source,fallback) "
                   "  elseif mode==5 then source.extra=1; source.value=grown "
                   "  elseif kind==2 then rows[2]=replacement "
                   "  else source=replacement end; marker.on=1 "
                   "end; return kind>=3 and references or kind==2 and records "
                   "or kind==1 and read or scan,"
                   "update,marker") == LUA_OK);
    lua_pushinteger(L, loop);
    lua_call(L, 1, 3);
    check_field_change(L, loop, mode);
  }
}

static void *change_integer_page(void *thread) {
  lua_State *L = thread;
  while (!__atomic_load_n(&integer_page.ready, __ATOMIC_ACQUIRE))
    sched_yield();
  if (integer_page.mode != INTEGER_READ) {
    if (integer_page.mode == INTEGER_WRITE_OPTIMISTIC) {
      /* Retire the borrowed page, then change the key's assignment rules. */
      lua_pushinteger(L, wide_integer);
      lua_rawseti(L, 1, integer_page.key);
      lua_pushnil(L);
      lua_rawseti(L, 1, integer_page.key);
    }
    require(lua_setmetatable(L, 1));
  } else {
    lua_pushinteger(L, wide_integer);
    lua_rawseti(L, 1, integer_page.key);
  }
  __atomic_store_n(&integer_page.changed, 1, __ATOMIC_RELEASE);
  return NULL;
}

static void check_integer_page(lua_State *L, int mode) {
  enum { cells = 8192 };
  const lua_Integer first = -65536;
  const int storing = mode != INTEGER_READ;
  const char *program =
      storing ? "return function(t,first,n) for i=1,n do t[first+i]=i end end"
              : "return function(t,first,n) local sum=0; "
                "for i=1,n do sum=sum+t[first+i] end; return sum end";
  pthread_t changes;
  lua_State *executor, *mutator;
  int results;
  const LClosure *closure;
  lua_settop(L, 0);
  lua_newtable(L);
  for (int i = 1; i <= cells - storing; i++) {
    lua_pushinteger(L, 1);
    lua_rawseti(L, 1, first + i);
  }
  require(luaL_dostring(L, program) == LUA_OK);
  closure = lua_topointer(L, 2);
  require(closure != NULL && closure->p->sizeloops == 1);
  executor = lua_newthread(L);
  lua_pushvalue(L, 2);
  lua_pushvalue(L, 1);
  lua_xmove(L, executor, 2);
  lua_pushinteger(executor, first);
  lua_pushinteger(executor, cells);
  mutator = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, mutator, 1);
  if (storing) {
    require(luaL_dostring(L, "return {__newindex=function(t,k,v) "
                             "rawset(t,k,v+1) end}") == LUA_OK);
    lua_xmove(L, mutator, 1);
  }
  integer_page.executor = executor;
  integer_page.table = (Table *)lua_topointer(L, 1);
  integer_page.mode = mode;
  __atomic_store_n(&integer_page.ready, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&integer_page.changed, 0, __ATOMIC_RELAXED);
  lua_gc(L, LUA_GCSTOP);
  require(pthread_create(&changes, NULL, change_integer_page, mutator) == 0);
  require(lua_resume(executor, L, 3, &results) == LUA_OK);
  require(pthread_join(changes, NULL) == 0);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  integer_page.executor = NULL;
  integer_page.table = NULL;
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  if (storing) {
    require(results == 0);
    for (int i = 1; i <= cells; i++) {
      require(lua_rawgeti(L, 1, first + i) == LUA_TNUMBER);
      int intercepted = i == cells || (mode == INTEGER_WRITE_OPTIMISTIC &&
                                       first + i == integer_page.key);
      require(lua_tointeger(L, -1) == i + intercepted);
      lua_pop(L, 1);
    }
  } else {
    require(results == 1);
    require(lua_tointeger(executor, -1) == cells - 1 + wide_integer);
  }
}

enum {
  ARRAY_HEAD = 13,
  ARRAY_PREFIX = 2048,
  ARRAY_STEPS = 900,
  ARRAY_POLL = 50
};
static unsigned array_polls;

static int read_missing_array_head(lua_State *L) {
  require(lua_tointeger(L, 2) == ARRAY_HEAD);
  lua_pushinteger(L, 80);
  return 1;
}

static int change_array_layout(lua_State *L) {
  unsigned step = ++array_polls * ARRAY_POLL;
  if (step == 450) {
    require(lua_getiuservalue(L, 1, 1) == LUA_TTABLE);
    lua_pushliteral(L, "retained");
    lua_rawseti(L, -2, ARRAY_PREFIX + 450);
    lua_pushinteger(L, LUA_MININTEGER);
    lua_rawseti(L, -2, ARRAY_HEAD);
    lua_pushinteger(L, 400);
    lua_rawseti(L, -2, ARRAY_HEAD);
    lua_gc(L, LUA_GCCOLLECT);
  } else if (step == 600) {
    require(lua_getiuservalue(L, 1, 1) == LUA_TTABLE);
    lua_pushnil(L);
    lua_rawseti(L, -2, ARRAY_HEAD);
    lua_newtable(L);
    lua_pushcfunction(L, read_missing_array_head);
    lua_setfield(L, -2, "__index");
    require(lua_setmetatable(L, -2));
  }
  lua_pushboolean(L, 1);
  return 1;
}

static void check_shared_array_loop(lua_State *L) {
  lua_State *child;
  const LClosure *closure;
  int results;
  lua_createtable(L, ARRAY_PREFIX, 0);
  for (int i = 1; i <= ARRAY_PREFIX; ++i) {
    lua_pushinteger(L, i);
    lua_rawseti(L, 1, i);
  }
  require(luaL_dostring(L, "return function(box, head, tail, n, probe, seed) "
                           "  local sum, zero = 0, 0 "
                           "  for i=1,n do "
                           "    sum=sum+box[head]; box[head]=i "
                           "    box[tail+i]=seed+i "
                           "    if i%50==zero then local ok=probe.poll end "
                           "  end "
                           "  return sum "
                           "end") == LUA_OK);
  closure = lua_topointer(L, 2);
  require(closure != NULL && closure->p->sizeloops == 1);
  child = lua_newthread(L);
  lua_pushvalue(L, 2);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 2);
  lua_pushinteger(child, ARRAY_HEAD);
  lua_pushinteger(child, ARRAY_PREFIX);
  lua_pushinteger(child, ARRAY_STEPS);
  lua_newuserdatauv(child, 1, 1);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  require(lua_setiuservalue(child, -2, 1));
  lua_newtable(child);
  lua_pushcfunction(child, change_array_layout);
  lua_setfield(child, -2, "__index");
  require(lua_setmetatable(child, -2));
  lua_pushinteger(child, LUA_MAXINTEGER - 224);
  require(lua_resume(child, L, 6, &results) == LUA_OK && results == 1);
  require(lua_tointeger(child, -1) ==
          ARRAY_HEAD + ARRAY_STEPS * (ARRAY_STEPS - 1) / 2 - 50 - 520);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(array_polls == ARRAY_STEPS / ARRAY_POLL);
  /* Check every write across integer wrap and the callback's replacement. */
  for (int i = 1; i <= ARRAY_STEPS; ++i) {
    int type = lua_rawgeti(L, 1, ARRAY_PREFIX + i);
    if (i == 450)
      require(type == LUA_TSTRING &&
              strcmp(lua_tostring(L, -1), "retained") == 0);
    else {
      lua_Integer value =
          i <= 224 ? LUA_MAXINTEGER - (224 - i) : LUA_MININTEGER + (i - 225);
      require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == value);
    }
    lua_pop(L, 1);
  }
  require(lua_rawlen(L, 1) == ARRAY_PREFIX + ARRAY_STEPS);
}

static void *install_array_batch_metatable(void *thread) {
  lua_State *L = thread;
  while (!__atomic_load_n(&batch.claimed, __ATOMIC_ACQUIRE))
    sched_yield();
  require(lua_setmetatable(L, 1));
  return NULL;
}

static void check_array_batch(lua_State *L, int numeric_fill) {
  enum { cells = 1024, hole = 1000 };
  const char *fill = numeric_fill
                         ? "return function(t,n) for i=1,n do t[i]=i end end"
                         : "return function(t,n) for i=1,n do t[i]=i*2 end end";
  pthread_t setup;
  lua_State *writer, *layout;
  int results;
  lua_settop(L, 0);
  lua_createtable(L, cells, 0);
  for (int i = 1; i <= cells; ++i) {
    if (i == hole)
      continue;
    lua_pushinteger(L, 0);
    lua_rawseti(L, 1, i);
  }
  writer = lua_newthread(L);
  layout = lua_newthread(L);
  require(luaL_dostring(L, fill) == LUA_OK);
  lua_xmove(L, writer, 1);
  lua_pushvalue(L, 1);
  lua_xmove(L, writer, 1);
  lua_pushinteger(writer, cells);
  lua_pushvalue(L, 1);
  lua_xmove(L, layout, 1);
  require(luaL_dostring(L, "return {__newindex=function(t,k,v) "
                           "assert(k==1000); rawset(t,k,v+1) end}") == LUA_OK);
  lua_xmove(L, layout, 1);
  lua_gc(L, LUA_GCSTOP);
  batch.writer = writer;
  batch.table = (Table *)lua_topointer(L, 1);
  __atomic_store_n(&batch.claimed, 0, __ATOMIC_RELAXED);
  require(pthread_create(&setup, NULL, install_array_batch_metatable, layout) ==
          0);
  require(lua_resume(writer, L, 2, &results) == LUA_OK && results == 0);
  require(pthread_join(setup, NULL) == 0);
  batch.writer = NULL;
  batch.table = NULL;
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= cells; ++i) {
    require(lua_rawgeti(L, 1, i) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == i * (numeric_fill ? 1 : 2) + (i == hole));
    lua_pop(L, 1);
  }
  if (numeric_fill)
    return;

  lua_pushnil(L);
  require(lua_setmetatable(L, 1));
  writer = lua_newthread(L);
  require(luaL_dostring(L, "return function(t,n,a,b) "
                           "for i=1,n do t[a]=t[a]+1; t[b]=t[b]+1 end end") ==
          LUA_OK);
  lua_xmove(L, writer, 1);
  lua_pushvalue(L, 1);
  lua_xmove(L, writer, 1);
  lua_pushinteger(writer, cells);
  lua_pushinteger(writer, 1);
  lua_pushinteger(writer, 2);
  lua_gc(L, LUA_GCSTOP);
  batch.writer = writer;
  batch.table = (Table *)lua_topointer(L, 1);
  batch.request_poll = 1;
  __atomic_store_n(&batch.claimed, 0, __ATOMIC_RELAXED);
  require(lua_resume(writer, L, 4, &results) == LUA_OK && results == 0);
  require(__atomic_load_n(&batch.claimed, __ATOMIC_ACQUIRE) == 2);
  batch.writer = NULL;
  batch.table = NULL;
  lua_gc(L, LUA_GCRESTART);
  require(lua_rawgeti(L, 1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 2 + cells);
  lua_pop(L, 1);
  require(lua_rawgeti(L, 1, 2) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 4 + cells);
  lua_pop(L, 1);
}

static void *observe_new_rows(void *thread) {
  lua_State *L = thread;
  unsigned published;
  do {
    published = __atomic_load_n(&new_rows.published, __ATOMIC_ACQUIRE);
    if (published == 0)
      sched_yield();
  } while (published == 0);
  for (unsigned i = 1; i <= published; ++i) {
    require(lua_rawgeti(L, 1, i) == LUA_TTABLE);
    require(lua_rawlen(L, -1) == 0);
    lua_pop(L, 1);
  }
  require(lua_setmetatable(L, 1));
  __atomic_store_n(&new_rows.installed, 1, __ATOMIC_RELEASE);
  return NULL;
}

static void check_new_table_batch(lua_State *L) {
  enum { count = 768, occupied = 5 };
  pthread_t observer;
  lua_State *writer, *foreign;
  int results;
  unsigned published;
  lua_settop(L, 0);
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, count, 0);
  lua_pushinteger(L, -1);
  lua_rawseti(L, 1, occupied);
  writer = lua_newthread(L);
  foreign = lua_newthread(L);
  require(luaL_dostring(L, "return function(t,n) "
                           "for i=1,n do t[i]={} end end") == LUA_OK);
  lua_xmove(L, writer, 1);
  lua_pushvalue(L, 1);
  lua_xmove(L, writer, 1);
  lua_pushinteger(writer, count);
  lua_pushvalue(L, 1);
  lua_xmove(L, foreign, 1);
  require(luaL_dostring(L, "return {__newindex=function(t,k,v) "
                           "v[1]=k; rawset(t,k,v) end}") == LUA_OK);
  lua_xmove(L, foreign, 1);
  new_rows.writer = writer;
  require(pthread_create(&observer, NULL, observe_new_rows, foreign) == 0);
  require(lua_resume(writer, L, 2, &results) == LUA_OK && results == 0);
  require(pthread_join(observer, NULL) == 0);
  published = __atomic_load_n(&new_rows.published, __ATOMIC_RELAXED);
  require(published > 1 && published < count);
  new_rows.writer = NULL;
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawlen(L, 1) == count);
  lua_createtable(L, 0, count);
  int seen = lua_gettop(L);
  for (int i = 1; i <= count; ++i) {
    require(lua_rawgeti(L, 1, i) == LUA_TTABLE);
    lua_pushvalue(L, -1);
    require(lua_rawget(L, seen) == LUA_TNIL);
    lua_pop(L, 1);
    lua_pushvalue(L, -1);
    lua_pushboolean(L, 1);
    lua_rawset(L, seen);
    if ((unsigned)i <= published || i == occupied)
      require(lua_rawgeti(L, -1, 1) == LUA_TNIL);
    else {
      require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
      require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == i);
    }
    lua_pop(L, 2);
  }
  lua_pop(L, 1);
}

static void check_index_fill(lua_State *L) {
  static const char source[] =
      "return function(t,a,b,s) for i=a,b,s do t[i]=i end end";
  lua_State *writer;
  int results;
  lua_settop(L, 0);
  require(luaL_dostring(L, source) == LUA_OK);
  writer = lua_newthread(L);
  lua_newtable(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, writer, 1);
  lua_pushvalue(L, 3);
  lua_xmove(L, writer, 1);
  lua_pushinteger(writer, 1);
  lua_pushinteger(writer, 8);
  lua_pushinteger(writer, 1);
  require(lua_resume(writer, L, 4, &results) == LUA_OK && results == 0);
  for (int i = 1; i <= 8; ++i) {
    require(lua_rawgeti(L, 3, i) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
  }
  require(luaL_dostring(L, "local t={0,0,{1},0,0,0}; "
                           "for i=1,#t do t[i]=i end; "
                           "for i=1,6 do assert(t[i]==i) end; "
                           "local r={x=7}; for i=1,8 do r[i]=i end; "
                           "assert(r.x==7 and r[8]==8)") == LUA_OK);
  require(luaL_dostring(
              L, "return setmetatable({[3]={}}, "
                 "{__newindex=function(t,k,v) rawset(t,k,-v) end})") == LUA_OK);
  lua_pushvalue(L, 1);
  lua_pushvalue(L, -2);
  lua_pushinteger(L, 7);
  lua_pushinteger(L, 1);
  lua_pushinteger(L, -2);
  require(lua_pcall(L, 4, 0, 0) == LUA_OK);
  require(lua_rawgeti(L, -1, 7) == LUA_TNUMBER && lua_tointeger(L, -1) == -7);
  lua_pop(L, 1);
  require(lua_rawgeti(L, -1, 3) == LUA_TNUMBER && lua_tointeger(L, -1) == 3);

  require(luaL_loadstring(L, "local t=...; "
                             "for i=1,65540 do t[i]=i end; "
                             "assert(rawlen(t)==65540); "
                             "for i=65540,65533,-1 do "
                             "  assert(t[i]==i); t[i]=nil; assert(#t==i-1) "
                             "end") == LUA_OK);
  lua_createtable(L, 65540, 0);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
}

static void *edit_shared_row(void *thread) {
  lua_State *L = thread;
  lua_Integer key = lua_tointeger(L, 2);
  lua_rawseti(L, 1, key);
  return NULL;
}

static int collect_private_rows(lua_State *L) {
  lua_Integer count = luaL_checkinteger(L, 2);
  for (lua_Integer i = 2; i <= count; i += 2) {
    const Table *row;
    LuaAllocPage *page;
    require(lua_rawgeti(L, 1, i) == LUA_TTABLE);
    row = lua_topointer(L, -1);
    page = luaA_ownerpage(__atomic_load_n(&row->sharing, __ATOMIC_ACQUIRE));
    if (page != NULL) {
      require(luaA_tableowner(row) == (uintptr_t)L);
      require(lua_gc(L, LUA_GCCOLLECT) == 0);
      require(!luaMP_taskprivate(page));
      require(luaA_tableowner(row) == (uintptr_t)L);
      return 0;
    }
    lua_pop(L, 1);
  }
  require(0);
  return 0;
}

static void check_published_run_edits(lua_State *L, int rows, int weak) {
  const Table *table = lua_topointer(L, rows);
  const uint64_t *cards = luaH_arraycards(table);
  unsigned kept = 0, replaced = 0;
  for (unsigned card = 0; card < luaH_arraycardcount(table->asize); ++card) {
    uint64_t stamp = __atomic_load_n(&cards[card], __ATOMIC_ACQUIRE);
    if (luaH_cardhasrun(stamp) && luaH_cardruncount(stamp) > 1) {
      kept = card * LUA_ARRAY_CARD_SLOTS + luaH_cardrunstart(stamp) + 1;
      replaced = kept + luaH_cardruncount(stamp) - 1;
      break;
    }
  }
  require(replaced != 0);
  require(lua_rawgeti(L, rows, replaced) == LUA_TTABLE);
  lua_rawseti(L, weak, 1);
  lua_newtable(L);
  lua_pushinteger(L, 73);
  lua_rawseti(L, -2, 1);
  lua_rawseti(L, rows, replaced);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, weak, 1) == LUA_TNIL);
  lua_pop(L, 1);
  require(lua_rawgeti(L, rows, replaced) == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 73);
  lua_pop(L, 1);

  require(lua_getmetatable(L, weak));
  require(lua_setmetatable(L, rows));
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, rows, kept) == LUA_TNIL);
  lua_pop(L, 1);
  lua_pushnil(L);
  require(lua_setmetatable(L, rows));
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, rows, replaced) == LUA_TTABLE);
  lua_pop(L, 1);
}

static void check_private_table_batch(lua_State *L) {
  enum { count = 4096, edit_limit = count * 3 / 4 };
  LuaScheduler scheduler = {0};
  LuaScheduledTask task = {0};
  lua_State *worker, *writers[2];
  pthread_t edits[2];
  LuaAllocPage *previous_page = NULL;
  const LuaAllocBlock *dead_slot;
  const Table *shared_first;
  int status, results, page_row = 0, weak_row = 0, later_row = 0, rows, weak;
  int previous_row = 0, older_row = 0, scalar_row = 0;
  lua_settop(L, 0);
  require(luaL_dostring(L, "return function(n,collect) "
                           "local rows={}; "
                           "for first=1,n,96 do "
                           "local last=math.min(first+95,n); "
                           "for i=first,last do rows[i]={} end; "
                           "for i=first,math.min(last,n*3//4),2 do "
                           "rows[i][1]={i} end; "
                           "for i=first+1,math.min(last,n*3//4),2 do "
                           "rows[i][1]=i end end; "
                           "collect(rows,n); "
                           "return rows end") == LUA_OK);
  init_scheduler(L, &scheduler, 1);
  worker = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, worker, 1);
  lua_pushinteger(worker, count);
  lua_pushcfunction(worker, collect_private_rows);
  __atomic_store_n(&nursery_batches, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&nursery_batch_polls, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&nursery_crossings, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&nursery_remembered_edits, 0, __ATOMIC_RELAXED);
  row_retry.writer = worker;
  row_retry.missed = row_retry.resumed = 0;
  require(luaSC_submit(&scheduler, &task, worker, 2) == 0);
  luaSC_wait(&task);
  row_retry.writer = NULL;
  require(luaSC_collect(L, &task, &status, &results) == LUA_OK);
  require(status == LUA_OK && results == 1 && lua_rawlen(L, -1) == count);
  require(__atomic_load_n(&nursery_batches, __ATOMIC_RELAXED) > 0);
  require(__atomic_load_n(&nursery_batch_polls, __ATOMIC_RELAXED) > 0);
  require(__atomic_load_n(&nursery_crossings, __ATOMIC_RELAXED) > 0);
  require(__atomic_load_n(&nursery_remembered_edits, __ATOMIC_RELAXED) > 0);
  require(row_retry.missed > 0 && row_retry.resumed == row_retry.missed + 1);
  rows = lua_gettop(L);
  for (int i = 1; i <= count; ++i) {
    const Table *row;
    LuaAllocPage *page;
    require(lua_rawgeti(L, rows, i) == LUA_TTABLE);
    row = lua_topointer(L, -1);
    page = luaA_ownerpage(__atomic_load_n(&row->sharing, __ATOMIC_ACQUIRE));
    if (i <= edit_limit && (i & 1) != 0) {
      require(page == NULL);
      require(lua_rawgeti(L, -1, 1) == LUA_TTABLE);
      require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER &&
              lua_tointeger(L, -1) == i);
      lua_pop(L, 2);
    } else if (i <= edit_limit) {
      require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER &&
              lua_tointeger(L, -1) == i);
      lua_pop(L, 1);
      if (page != NULL) {
        require(luaH_array(row) == luaH_firstarray(row));
        require(luaA_tableowner(row) == LUA_OBJECT_SHARED);
        scalar_row = i;
      }
    } else {
      require(lua_rawlen(L, -1) == 0);
      page = luaA_ownerpage(__atomic_load_n(&row->sharing, __ATOMIC_ACQUIRE));
      if (page != NULL) {
        require(!luaMP_taskprivate(page) && luaMP_rowowner(page) == NULL);
        require(luaA_tableowner(row) == LUA_OBJECT_SHARED);
        if (page == previous_page && older_row != 0) {
          page_row = i;
          weak_row = previous_row;
          later_row = older_row;
        }
        older_row = page == previous_page ? previous_row : 0;
        previous_page = page;
        previous_row = i;
      }
    }
    lua_pop(L, 1);
  }
  require(page_row != 0 && weak_row != 0 && later_row != 0 && scalar_row != 0);
  lua_newtable(L);
  weak = lua_gettop(L);
  lua_newtable(L);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  require(lua_setmetatable(L, weak));
  require(lua_rawgeti(L, rows, weak_row) == LUA_TTABLE);
  dead_slot = (const LuaAllocBlock *)lua_topointer(L, -1) - 1;
  lua_rawseti(L, weak, 1);
  lua_pushnil(L);
  lua_rawseti(L, rows, weak_row);

  for (int i = 0; i < 2; ++i) {
    writers[i] = lua_newthread(L);
    require(lua_rawgeti(L, rows, scalar_row) == LUA_TTABLE);
    lua_xmove(L, writers[i], 1);
    lua_pushinteger(writers[i], i + 1);
    lua_newtable(writers[i]);
    lua_pushinteger(writers[i], i + 1);
    lua_rawseti(writers[i], -2, 1);
  }
  for (int i = 0; i < 2; ++i)
    require(pthread_create(&edits[i], NULL, edit_shared_row, writers[i]) == 0);
  for (int i = 0; i < 2; ++i)
    require(pthread_join(edits[i], NULL) == 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, weak, 1) == LUA_TNIL);
  require(!(luaMP_header(dead_slot) & LUA_BLOCK_COLLECTABLE));
  lua_pop(L, 1);
  require(lua_rawgeti(L, rows, scalar_row) == LUA_TTABLE);
  for (int i = 1; i <= 2; ++i) {
    require(lua_rawgeti(L, -1, i) == LUA_TTABLE);
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == i);
    lua_pop(L, 2);
  }
  lua_pop(L, 1);
  require(lua_rawgeti(L, rows, page_row) == LUA_TTABLE);
  shared_first = lua_topointer(L, -1);
  lua_xmove(L, writers[0], 1);
  lua_replace(writers[0], 1);
  lua_pushinteger(writers[0], LUA_MININTEGER);
  lua_rawseti(writers[0], 1, 1);
  require(lua_rawgeti(L, rows, page_row) == LUA_TTABLE);
  require(luaH_array(shared_first) == luaH_firstarray(shared_first));
  require(lua_rawlen(L, -1) == 1);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER &&
          lua_tointeger(L, -1) == LUA_MININTEGER);
  lua_pop(L, 2);
  /* Weak reachability must release a page slot even when its neighbors
   * survive. Neither the intervening major nor the minor collections
   * need to transfer this leaf's mark into its header. */
  require(lua_rawgeti(L, rows, later_row) == LUA_TTABLE);
  dead_slot = (const LuaAllocBlock *)lua_topointer(L, -1) - 1;
  {
    LuaAllocPage *page = luaMP_page(dead_slot);
    GCObject *leaf = (GCObject *)(dead_slot + 1);
    unsigned slot = luaMP_slotindex(page, dead_slot);
    require(__atomic_load_n(&leaf->marked, __ATOMIC_RELAXED) ==
            LUA_TASK_PAGE_MARK);
    if (luaC_kind(G(L)) == KGC_GENMINOR) {
      GCObject *owner = (GCObject *)lua_topointer(L, rows);
      uint64_t age = (uint64_t)AGEBITS << ((slot % 8) * 8);
      /* Put this adopted leaf in the next young cohort. Leave the array as
       * its only root so both minor traces discover it through the page. */
      lua_pop(L, 1);
      lua_gc(L, LUA_GCSTOP);
      lua_gc(L, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
      lua_lock(L);
      __atomic_fetch_and(&luaMP_leafmarks(page)[slot / 8], ~age,
                         __ATOMIC_RELAXED);
      luaMP_young(page, G(L)->sweep_plan.epoch + 1);
      luaC_noteyoung(G(L));
      luaC_syncbarrier(L, owner, leaf);
      lua_unlock(L);
      require(minor_step(L) == 0);
      require(getage(leaf) == G_SURVIVAL);
      require(__atomic_load_n(&leaf->marked, __ATOMIC_RELAXED) ==
              LUA_TASK_PAGE_MARK);
      require(minor_step(L) == 0);
      require(getage(leaf) == G_OLD);
      require(__atomic_load_n(&leaf->marked, __ATOMIC_RELAXED) ==
              LUA_TASK_PAGE_MARK);
      lua_gc(L, LUA_GCRESTART);
      require(lua_rawgeti(L, rows, later_row) == LUA_TTABLE);
    }
  }
  lua_rawseti(L, weak, 1);
  lua_pushnil(L);
  lua_rawseti(L, rows, later_row);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, weak, 1) == LUA_TNIL);
  require(!(luaMP_header(dead_slot) & LUA_BLOCK_COLLECTABLE));
  lua_pop(L, 1);
  check_published_run_edits(L, rows, weak);
  require(luaSC_destroy(L, &scheduler) == 0);
}

static void check_loop_constructors(lua_State *L) {
  int top = lua_gettop(L);
  const LClosure *closure;
  require(luaL_dostring(
              L,
              "local function run(box, payload, n)\n"
              "  local sum = 0\n"
              "  for i = 1, n do\n"
              "    local next = i + 1\n"
              "    box.count = box.count + 1\n"
              "    if i % 2 == 0 then\n"
              "      box.left = { first = next, second = i }\n"
              "    end\n"
              "    box.right = { number = i, data = payload }\n"
              "    sum = sum + box.left.first + box.right.number\n"
              "  end\n"
              "  return sum\n"
              "end\n"
              "local box = { count = 0, left = {first = 1}, right = false }\n"
              "package.loaded.native_loop_box = box\n"
              "local function check(payload, n)\n"
              "  local before = box.count\n"
              "  box.left = {first = 1}\n"
              "  assert(run(box, payload, n) == n*(n+1) + n//2)\n"
              "  assert(box.count == before + n)\n"
              "  assert(box.left.first == n+1 and box.left.second == n)\n"
              "  assert(box.right.number == n and box.right.data == payload)\n"
              "end\n"
              "check(math.maxinteger, 4096)\n"
              "local retained = box.right\n"
              "check({}, 1024)\n"
              "collectgarbage('collect')\n"
              "assert(retained.data == math.maxinteger)\n"
              "box.extra = true\n"
              "check(nil, 1024)\n"
              "local hits = 0\n"
              "debug.sethook(function() hits = hits+1 end, '', 3)\n"
              "check(false, 32)\n"
              "debug.sethook()\n"
              "assert(hits > 32)\n"
              "package.loaded.native_loop_box = nil\n"
              "return run") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1 &&
          closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_settop(L, top);
}

static void check_mixed_table_loop(lua_State *L) {
  const LClosure *closure;
  require(
      luaL_dostring(
          L,
          "local function make(value, _ENV) "
          "  return function(box, key, expected, n) "
          "    for i=1,n do "
          "      box[key]=value "
          "      local observed=box[key] "
          "      assert(observed==expected or observed==nil) "
          "      box[key]=nil "
          "    end "
          "    return n "
          "  end "
          "end "
          "local builtin=assert "
          "local env={assert=builtin} "
          "local box, value, alternate, key = {}, {}, {}, 'field' "
          "local run=make(value, env) "
          "assert(run(box,key,value,800)==800 and box[key]==nil) "
          "assert(make(nil,env)(box,key,value,800)==800) "
          "local comparisons=0 "
          "setmetatable(value,{__eq=function(a,b) "
          "  assert(rawequal(a,value) and rawequal(b,alternate)) "
          "  comparisons=comparisons+1 "
          "  if comparisons==13 then return coroutine.yield('eq') end "
          "  return true "
          "end}) "
          "local co=coroutine.create(run) "
          "local ok, result=coroutine.resume(co,box,key,alternate,300) "
          "assert(ok and result=='eq' and rawequal(box[key],value)) "
          "ok,result=coroutine.resume(co,true) "
          "assert(ok and result==300 and comparisons==300 and box[key]==nil) "
          "ok,result=pcall(run,box,key,false,20) "
          "assert(not ok and result:match('assertion failed')) "
          "assert(rawequal(box[key],value)) "
          "local calls=0 "
          "env.assert=function(flag) "
          "  calls=calls+1; builtin(flag) "
          "  if calls==1 then coroutine.yield('rebound') end "
          "end "
          "co=coroutine.create(run) "
          "ok,result=coroutine.resume(co,box,key,value,300) "
          "assert(ok and result=='rebound' and rawequal(box[key],value)) "
          "ok,result=coroutine.resume(co) "
          "assert(ok and result==300 and calls==300 and box[key]==nil) "
          "env.assert=builtin "
          "local events=0 "
          "debug.sethook(function() events=events+1 end, '', 3) "
          "result=run(box,key,value,20) "
          "debug.sethook() "
          "assert(result==20 and events>20) "
          "return run") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
}

static void check_parallel(lua_State *L) {
  enum { WIDTH = 4, WORK = 24000 };
  LuaScheduler scheduler = {0};
  LuaScheduledTask tasks[WIDTH] = {0};
  const Proto *proto = load_loop(L);
  init_scheduler(L, &scheduler, WIDTH);
  for (unsigned i = 0; i < WIDTH; i++) {
    lua_State *child = lua_newthread(L);
    lua_pushvalue(L, 1);
    lua_xmove(L, child, 1);
    row(child, 0);
    lua_pushinteger(child, WORK);
    lua_pushinteger(child, 1);
    require(luaSC_submit(&scheduler, &tasks[i], child, 3) == 0);
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 0; i < WIDTH; i++) {
    collect_results(L, &tasks[i], 1);
    require(lua_isinteger(L, -1) &&
            lua_tointeger(L, -1) == scaled_sum(WORK, 1));
    lua_pop(L, 1);
  }
  require(executable_requests == 1);
  require(proto->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(luaSC_destroy(L, &scheduler) == 0);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
}

static void check_scan_hints(lua_State *L) {
  enum { WIDTH = 3, WORK = 768 };
  LuaScheduler scheduler = {0};
  const LClosure *scan;
  require(luaL_dostring(
              L, "local one,two,three = {x=6},{x=7},{x=8} "
                 "local row, data = {a=1,b=2,c=3,d=4,e=5}, {} "
                 "for i=1,768 do data[i]=i end "
                 "local function scan(row, data, n) "
                 "  local sum=0 "
                 "  for i=1,n do "
                 "    sum=sum+row.a+row.b+row.c+row.d+row.e "
                 "           +one.x+two.x+three.x+data[i] "
                 "  end "
                 "  return sum "
                 "end "
                 "local function replace() "
                 "  one,two,three = {x=60},{x=70},{x=80} "
                 "  row.a,row.b,row.c,row.d,row.e = 10,20,30,40,50 "
                 "  for i=1,768 do data[i]=2*i end "
                 "end "
                 "return scan, row, data, replace") == LUA_OK);
  scan = lua_topointer(L, 1);
  require(scan != NULL && scan->p->sizeloops == 1);
  init_scheduler(L, &scheduler, WIDTH);
  for (int pass = 0; pass < 2; ++pass) {
    LuaScheduledTask tasks[WIDTH] = {0};
    int total = WORK * (pass == 0 ? 36 : 360) +
                WORK * (WORK + 1) / (pass == 0 ? 2 : 1);
    for (unsigned i = 0; i < WIDTH; ++i) {
      lua_State *child = lua_newthread(L);
      lua_pushvalue(L, 1);
      lua_pushvalue(L, 2);
      lua_pushvalue(L, 3);
      lua_xmove(L, child, 3);
      lua_pushinteger(child, WORK);
      require(luaSC_submit(&scheduler, &tasks[i], child, 3) == 0);
      lua_pop(L, 1);
    }
    for (unsigned i = 0; i < WIDTH; ++i) {
      collect_results(L, &tasks[i], 1);
      require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == total);
      lua_pop(L, 1);
    }
    if (pass == 0) {
      lua_pushvalue(L, 4);
      require(lua_pcall(L, 0, 0, 0) == LUA_OK);
      lua_gc(L, LUA_GCCOLLECT);
    }
  }
  require(scan->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(luaSC_destroy(L, &scheduler) == 0);
  lua_pop(L, 4);
}

static void check_indexed_loops(lua_State *L) {
  enum { WIDTH = 4, WORK = 6000 };
  LuaScheduler scheduler = {0};
  LuaScheduledTask tasks[WIDTH] = {0};
  const LClosure *indexed, *negate;
  require(luaL_dostring(
              L, "local function indexed(rows, offset, n) "
                 "  for i=1,n do rows[-(offset+i)] = i end "
                 "  local sum = 0 "
                 "  for i=1,n do sum = sum + rows[-(offset+i)] end "
                 "  return sum "
                 "end "
                 "local function negate(value) "
                 "  local result, sum = nil, 0 "
                 "  for i=1,700 do result = -value; sum = sum + i end "
                 "  assert(sum == 245350) "
                 "  return result "
                 "end "
                 "assert(indexed({}, 0, 700) == 245350) "
                 "local writes = 0 "
                 "local proxy = setmetatable({}, {__newindex=function(t,k,v) "
                 "  writes = writes + 1; rawset(t,k,v) "
                 "end}) "
                 "assert(indexed(proxy, 0, 700) == 245350 and writes == 700) "
                 "assert(negate(math.mininteger) == math.mininteger) "
                 "assert(1/negate(0.0) == -math.huge) "
                 "local calls = 0 "
                 "local value = setmetatable({}, {__unm=function() "
                 "  calls = calls + 1; return 19 "
                 "end}) "
                 "assert(negate(value) == 19 and calls == 700) "
                 "return indexed, negate") == LUA_OK);
  indexed = lua_topointer(L, 1);
  negate = lua_topointer(L, 2);
  require(indexed->p->sizeloops == 2 && negate->p->sizeloops == 1);
  require(indexed->p->loops[0].entry > LUA_LOOP_UNAVAILABLE &&
          indexed->p->loops[1].entry > LUA_LOOP_UNAVAILABLE &&
          negate->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 1);
  lua_newtable(L);
  init_scheduler(L, &scheduler, WIDTH);
  for (unsigned i = 0; i < WIDTH; ++i) {
    lua_State *child = lua_newthread(L);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_xmove(L, child, 2);
    lua_pushinteger(child, i * WORK);
    lua_pushinteger(child, WORK);
    require(luaSC_submit(&scheduler, &tasks[i], child, 3) == 0);
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 0; i < WIDTH; ++i) {
    collect_results(L, &tasks[i], 1);
    require(lua_tointeger(L, -1) == WORK * (WORK + 1) / 2);
    lua_pop(L, 1);
  }
  for (int i = 0; i < WIDTH * WORK; ++i) {
    require(lua_rawgeti(L, 2, -1 - i) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == i % WORK + 1);
    lua_pop(L, 1);
  }
  require(luaL_dostring(
              L,
              "return function(rows) "
              "  local payload = {77} "
              "  rows[-17] = payload "
              "  collectgarbage('collect') "
              "  assert(rawequal(rows[-17.0], payload) and rows[-17][1] == 77) "
              "  rows[-17] = 17 "
              "  rows[0] = 3 "
              "  assert(rows[-17] == 17 and rows[0] == 3) "
              "  rows[0] = nil "
              "  local reads, writes = 0, 0 "
              "  setmetatable(rows, { "
              "    __index=function(_, k) "
              "      assert(k == 0); reads=reads+1; return 8 "
              "    end, "
              "    __newindex=function(t, k, v) "
              "      assert(k == 0); writes=writes+1; rawset(t, k, v) "
              "    end "
              "  }) "
              "  assert(rows[0] == 8) "
              "  rows[0] = 9 "
              "  assert(rows[0] == 9 and reads == 1 and writes == 1) "
              "end") == LUA_OK);
  lua_pushvalue(L, 2);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  require(luaSC_destroy(L, &scheduler) == 0);
}

static void check_cancel(lua_State *L) {
  LuaScheduler scheduler = {0};
  LuaScheduledTask task = {0};
  const Proto *proto = load_loop(L);
  lua_State *child;
  int status, results, started;
  run(L, 700);
  require(proto->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  init_scheduler(L, &scheduler, 1);
  row(L, 0);
  child = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  lua_xmove(L, child, 2);
  lua_pushinteger(child, 100000000);
  lua_pushinteger(child, 1);
  require(luaSC_submit(&scheduler, &task, child, 3) == 0);
  lua_pop(L, 1);
  do {
    started = lua_getfield(L, 2, "timestamp") == LUA_TNUMBER;
    lua_pop(L, 1);
    if (!started)
      sched_yield();
  } while (!started);
  require(luaTK_requeststop(&task.root) == LUA_OK);
  luaSC_wait(&task);
  require(luaSC_collect(L, &task, &status, &results) == LUA_OK);
  require(status == LUA_ERRRUN && results == 1 && task.root.stop_delivered);
  require(lua_type(L, -1) == LUA_TSTRING &&
          strcmp(lua_tostring(L, -1), "task stopped") == 0);
  require(luaSC_destroy(L, &scheduler) == 0);
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
}

static unsigned field_calls, field_ticks;

static void count_field_instructions(lua_State *L, lua_Debug *debug) {
  (void)L;
  (void)debug;
  field_ticks++;
}

static int resume_field(lua_State *L, int status, lua_KContext value) {
  require(status == LUA_YIELD);
  lua_pushinteger(L, (lua_Integer)value);
  return 1;
}

static int userdata_field(lua_State *L) {
  const int *value = lua_touserdata(L, 1);
  require(value != NULL && strcmp(lua_tostring(L, 2), "amount") == 0);
  field_calls++;
  if (field_calls == 200) {
    lua_Debug caller;
    require(lua_getstack(L, 1, &caller));
    require(lua_getinfo(L, "l", &caller) && caller.currentline == 4);
    require(lua_checkstack(L, 2048));
  }
  if (field_calls == 317) {
    lua_pushinteger(L, field_calls);
    return lua_yieldk(L, 1, (lua_KContext)*value, resume_field);
  }
  if (field_calls == 419)
    lua_sethook(L, count_field_instructions, LUA_MASKCOUNT, 1);
  lua_pushinteger(L, *value);
  return 1;
}

static int replacement_field(lua_State *L) {
  lua_pushinteger(L, 3);
  lua_pushinteger(L, 99);
  return 2;
}

static unsigned method_calls;

static int next_method(lua_State *L) {
  require(lua_touserdata(L, 1) != NULL || lua_istable(L, 1));
  require(lua_tointeger(L, 2) == (lua_Integer)++method_calls);
  lua_pushinteger(L, 3);
  return 1;
}

static int first_method(lua_State *L) {
  require(lua_touserdata(L, 1) != NULL);
  require(lua_tointeger(L, 2) == (lua_Integer)++method_calls);
  if (method_calls == 257) {
    require(lua_getmetatable(L, 1));
    lua_newtable(L);
    lua_pushcfunction(L, next_method);
    lua_setfield(L, -2, "step");
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
    lua_gc(L, LUA_GCCOLLECT);
  }
  lua_pushinteger(L, 2);
  return 1;
}

static int method_lookup(lua_State *L) {
  require(lua_touserdata(L, 1) != NULL);
  require(strcmp(luaL_checkstring(L, 2), "step") == 0);
  lua_pushcfunction(L, next_method);
  return 1;
}

static void check_guarded_bindings(lua_State *L) {
  LuaLoopBindings bindings = {0};
  LuaLoopFrame frame = {.thread = L, .bindings = &bindings};
  TString *key;
  Table *table;
  lua_createtable(L, 0, 2);
  lua_pushcfunction(L, first_method);
  lua_setfield(L, -2, "step");
  lua_lock(L);
  table = hvalue(s2v(L->top.p - 1));
  luaA_share(L, obj2gco(table));
  key = luaS_newliteral(L, "step");
  for (int method = 0; method <= 1; method++) {
    TValue function;
    const LuaLoopBinding *binding = method ? &bindings.method : &bindings.capture;
    frame.access = LUA_LOOP_GUARDED;
    require(luaD_loopbinding(&frame, table, key, &function, method));
    require(fvalue(&function) == first_method);
    require((binding->table != 0) == LUA_LOOP_BINDING_HINTS);
    require((frame.access == LUA_LOOP_GUARDED) == LUA_LOOP_BINDING_HINTS);
  }
  lua_unlock(L);
  lua_pushcfunction(L, next_method);
  lua_setfield(L, -2, "step");
  lua_lock(L);
  for (int method = 0; method <= 1; method++) {
    TValue function;
    const LuaLoopBinding *binding = method ? &bindings.method : &bindings.capture;
    require(!luaH_callcurrent(G(L), binding, table));
    frame.access = LUA_LOOP_GUARDED;
    require(luaD_loopbinding(&frame, table, key, &function, method));
    require(fvalue(&function) == next_method);
  }
  lua_unlock(L);
  lua_pop(L, 1);
}

static void check_native_methods(lua_State *L) {
  LuaScheduler scheduler = {0};
  const LClosure *loop;

  require(luaL_dostring(L, "return function(object) "
                           "local sum=0; for i=1,600 do "
                           "  sum=sum+object:step(i) "
                           "end; return sum end") == LUA_OK);
  loop = lua_topointer(L, 1);
  require(loop != NULL && loop->p->sizeloops == 1);
  lua_newuserdatauv(L, 1, 0);
  lua_newtable(L);
  lua_pushcfunction(L, first_method);
  lua_setfield(L, -2, "step");
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, 2));
  lua_newtable(L);
  lua_pushcfunction(L, next_method);
  lua_setfield(L, -2, "step");
  init_scheduler(L, &scheduler, 1);

  for (int mode = 0; mode < 4; mode++) {
    LuaScheduledTask task = {0};
    lua_State *child = lua_newthread(L);
    if (mode == 1) {
      require(lua_getmetatable(L, 2));
      lua_pushcfunction(L, method_lookup);
      lua_setfield(L, -2, "__index");
      lua_pop(L, 1);
    } else if (mode == 3) {
      /* Replace both the binding and the method, then let first_method
       * redirect __index to a different table during the compiled loop. */
      lua_newtable(L);
      luaQ_pushmanaged(L, first_method, 0);
      lua_setfield(L, -2, "step");
      lua_pushvalue(L, -1);
      lua_setfield(L, -2, "__index");
      require(lua_setmetatable(L, 2));
    }
    method_calls = 0;
    lua_pushvalue(L, 1);
    lua_pushvalue(L, mode == 2 ? 3 : 2);
    lua_xmove(L, child, 2);
    require(luaSC_submit(&scheduler, &task, child, 1) == 0);
    lua_pop(L, 1);
    collect_results(L, &task, 1);
    require(method_calls == 600);
    require(lua_tointeger(L, -1) ==
            (mode == 0 || mode == 3 ? 1800 - 257 : 1800));
    require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
    lua_pop(L, 1);
  }
  require(luaSC_destroy(L, &scheduler) == 0);
}

static int replace_userdata_field(lua_State *L) {
  require(lua_getmetatable(L, 1));
  lua_pushcfunction(L, replacement_field);
  lua_setfield(L, -2, "__index");
  lua_pushinteger(L, 2);
  return 1;
}

static int replace_userdata_metatable(lua_State *L) {
  lua_createtable(L, 0, 32);
  lua_pushcfunction(L, replacement_field);
  lua_setfield(L, -2, "__index");
  lua_pushboolean(L, 1);
  lua_setfield(L, -2, "unrelated");
  require(lua_setmetatable(L, 1));
  lua_pushinteger(L, 2);
  return 1;
}

static int userdata_reference(lua_State *L) {
  require(lua_getiuservalue(L, 1, 1) == LUA_TTABLE);
  field_calls++;
  return 1;
}

static int resize_field_metatable(lua_State *L) {
  static char extra_keys[32];
  int amount = (++field_calls & 1) != 0;
  require(strcmp(luaL_checkstring(L, 2), amount ? "amount" : "count") == 0);
  if (field_calls == 130) {
    require(lua_getmetatable(L, 1));
    for (unsigned i = 0; i < sizeof(extra_keys); ++i) {
      lua_pushinteger(L, i);
      lua_rawsetp(L, -2, &extra_keys[i]);
    }
    lua_gc(L, LUA_GCCOLLECT);
  } else if (field_calls == 258) {
    require(lua_getmetatable(L, 1));
    lua_newtable(L);
    lua_pushinteger(L, 7);
    lua_setfield(L, -2, "amount");
    lua_pushinteger(L, 11);
    lua_setfield(L, -2, "count");
    lua_setfield(L, -2, "__index");
  }
  lua_pushinteger(L, amount ? 2 : 4);
  return 1;
}

static int changing_native_row(lua_State *L) {
  int i = (int)luaL_checkinteger(L, 1);
  require(i == (int)++field_calls);
  lua_createtable(L, 0, 2);
  lua_pushinteger(L, i);
  lua_setfield(L, -2, "amount");
  if (i == 210) {
    /* Move the fields out of the original inline hash. */
    for (int j = 0; j < 40; ++j) {
      lua_pushfstring(L, "item%d", j);
      lua_pushinteger(L, j);
      lua_rawset(L, -3);
    }
    lua_gc(L, LUA_GCCOLLECT);
  } else if (i == 430) {
    lua_pushnil(L);
    lua_setfield(L, -2, "amount");
    lua_createtable(L, 0, 1);
    lua_createtable(L, 0, 1);
    lua_pushinteger(L, i + 1);
    lua_setfield(L, -2, "amount");
    lua_setfield(L, -2, "__index");
    require(lua_setmetatable(L, -2));
  }
  return 1;
}

static void check_native_fields(lua_State *L) {
  const LClosure *closure;
  lua_State *child;
  int *value, results;
  require(luaL_dostring(L, "return function(row, n)\n"
                           "  local sum = 0\n"
                           "  for i = 1, n do\n"
                           "    sum = sum + row.amount\n"
                           "  end\n"
                           "  return sum\n"
                           "end") == LUA_OK);
  closure = lua_topointer(L, 1);
  require(closure != NULL && closure->p->sizeloops == 1);
  lua_pushvalue(L, 1);
  lua_newtable(L);
  lua_pushinteger(L, 2);
  lua_setfield(L, -2, "amount");
  lua_pushinteger(L, 700);
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 1400);
  lua_pop(L, 1);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);

  child = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  value = lua_newuserdatauv(child, sizeof(*value), 0);
  *value = 3;
  lua_newtable(child);
  lua_pushcfunction(child, userdata_field);
  lua_setfield(child, -2, "__index");
  require(lua_setmetatable(child, -2));
  lua_pushinteger(child, 700);
  require(lua_resume(child, L, 2, &results) == LUA_YIELD);
  require(results == 1 && lua_tointeger(child, -1) == 317);
  lua_pop(child, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_resume(child, L, 0, &results) == LUA_OK);
  require(results == 1 && lua_tointeger(child, -1) == 2100);
  require(field_calls == 700 && field_ticks > 200);

  lua_pushvalue(L, 1);
  lua_newuserdatauv(L, 1, 0);
  lua_newtable(L);
  lua_pushcfunction(L, replace_userdata_field);
  lua_setfield(L, -2, "__index");
  lua_newtable(L);
  lua_pushliteral(L, "kv");
  lua_setfield(L, -2, "__mode");
  require(lua_setmetatable(L, -2));
  require(lua_setmetatable(L, -2));
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushinteger(L, 100);
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 299);

  lua_pushvalue(L, 1);
  lua_newuserdatauv(L, 1, 0);
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, replace_userdata_metatable);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  lua_pushinteger(L, 100);
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 299);

  /* A table read after a native result must resume at the table read,
     retaining the returned value and the already executed C call. */
  field_calls = 0;
  require(luaL_dostring(L, "return function(row) "
                           "local sum = 0; for i = 1, 700 do "
                           "sum = sum + row.reference.amount end; return sum "
                           "end") == LUA_OK);
  lua_newuserdatauv(L, 1, 1);
  lua_createtable(L, 0, 1);
  lua_pushinteger(L, 3);
  lua_setfield(L, -2, "amount");
  require(lua_setiuservalue(L, -2, 1));
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, userdata_reference);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 2100 && field_calls == 700);

  /* The field result can overwrite the receiver. Neither a layout
     change nor an __index miss may repeat the producer. */
  field_calls = 0;
  require(luaL_dostring(L, "return function(make) "
                           "local sum = 0; for i = 1, 700 do "
                           "sum = sum + make(i).amount end; return sum "
                           "end") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure && closure->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  lua_pushcfunction(L, changing_native_row);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(field_calls == 700 && lua_tointeger(L, -1) == 700 * 701 / 2 + 1);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 2);

  field_calls = 0;
  require(luaL_dostring(L, "return function(row) "
                           "local sum = 0; for i = 1, 700 do "
                           "sum = sum + row.amount + row.count end; return sum "
                           "end") == LUA_OK);
  closure = lua_topointer(L, -1);
  lua_pushvalue(L, -1);
  lua_newuserdatauv(L, 1, 0);
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, resize_field_metatable);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(field_calls == 258 && lua_tointeger(L, -1) == 129 * 6 + 571 * 18);

  /* The two reads share a binding cache but use distinct metatables.
     The second method returns an extra value that must be discarded. */
  field_calls = 0;
  require(luaL_dostring(L, "return function(a,b) "
                           "local sum=0; for i=1,150 do "
                           "sum=sum+a.amount+b.amount end; return sum end") ==
          LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure && closure->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  value = lua_newuserdatauv(L, sizeof(*value), 0);
  *value = 7;
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, userdata_field);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  lua_newuserdatauv(L, 1, 0);
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, replacement_field);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(field_calls == 150 && lua_tointeger(L, -1) == 1500);
  lua_pop(L, 2);
}

enum { APPEND_BLOCK_AT = 160, APPEND_RACE_ROUNDS = 64 };
static unsigned append_calls, append_stage;
static pthread_barrier_t append_race;

static void wait_for_append_stage(unsigned stage) {
  while (__atomic_load_n(&append_stage, __ATOMIC_ACQUIRE) != stage)
    sched_yield();
}

static void meet(pthread_barrier_t *barrier) {
  int status = pthread_barrier_wait(barrier);
  require(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
}

static int wait_for_foreign_stack(lua_State *L) {
  require(lua_checkstack(L, 2));
  require(lua_gettop(L) == 2);
  __atomic_store_n(&append_stage, 1, __ATOMIC_RELEASE);
  wait_for_append_stage(2);
  require(lua_gettop(L) == 3);
  lua_pushinteger(L, 7);
  __atomic_store_n(&append_stage, 3, __ATOMIC_RELEASE);
  wait_for_append_stage(4);
  return 1;
}

static int raise_from_native(lua_State *L) {
  require(lua_gettop(L) == 3 && lua_tointeger(L, 3) == 19);
  lua_pushinteger(L, 23);
  return lua_error(L);
}

static int blocking_field_result(lua_State *L) {
  ++append_calls;
  if (append_calls == APPEND_BLOCK_AT + APPEND_RACE_ROUNDS + 2)
    require(lua_type(L, 3) == LUA_TNONE);
  if (append_calls < APPEND_BLOCK_AT) {
    require(lua_gettop(L) == 2);
    lua_pushinteger(L, 3);
    require(lua_gettop(L) == 3);
    return 1;
  }
  if (append_calls == APPEND_BLOCK_AT) {
    lua_pushcfunction(L, wait_for_foreign_stack);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  } else {
    if (append_calls > APPEND_BLOCK_AT &&
        append_calls <= APPEND_BLOCK_AT + APPEND_RACE_ROUNDS) {
      lua_Integer first, second;
      meet(&append_race);
      if (append_calls & 1)
        lua_pushinteger(L, 7);
      else
        lua_pushnumber(L, 7.0);
      meet(&append_race);
      require(lua_gettop(L) == 4);
      first = lua_tointeger(L, 3);
      second = lua_tointeger(L, 4);
      require((first == 7 && second == 9) || (first == 9 && second == 7));
      int own = first == 7 ? 3 : 4;
      require(lua_isinteger(L, first == 7 ? 4 : 3));
      require(lua_type(L, own) == LUA_TNUMBER &&
              lua_isinteger(L, own) == (int)(append_calls & 1));
    }
    if (append_calls == APPEND_BLOCK_AT + APPEND_RACE_ROUNDS + 1) {
      /* A nested call can publish more arguments than the outer method. */
      lua_pushcfunction(L, raise_from_native);
      lua_pushvalue(L, 1);
      lua_pushvalue(L, 2);
      lua_pushinteger(L, 19);
      require(lua_pcall(L, 3, 0, 0) == LUA_ERRRUN);
      require(lua_tointeger(L, 3) == 23 && lua_tointeger(L, -1) == 23);
      lua_pop(L, 1);
      require(lua_gettop(L) == 2 && lua_type(L, 3) == LUA_TNONE);
    }
    lua_pushinteger(L, 3);
  }
  return 1;
}

static int repeat_native_appends(lua_State *L) {
  lua_Integer sum = 0;
  for (unsigned i = 0; i < 700; i++) {
    blocking_field_result(L);
    sum += lua_tointeger(L, -1);
    lua_settop(L, 2);
  }
  lua_pushinteger(L, sum);
  return 1;
}

static void check_native_append(lua_State *L, int standalone) {
  LuaScheduler scheduler = {0};
  LuaScheduledTask task = {0};
  lua_State *child;
  const LClosure *closure;
  const char *program =
      standalone ? "return function(probe) local sum=probe(1,2); return sum end"
                 : "return function(row) "
                   "  local sum = 0; for i = 1, 700 do "
                   "    sum = sum + row.amount "
                   "  end; return sum "
                   "end";
  require(luaL_dostring(L, program) == LUA_OK);
  closure = lua_topointer(L, 1);
  child = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  if (standalone)
    lua_pushcfunction(child, repeat_native_appends);
  else {
    lua_newuserdatauv(child, 1, 0);
    lua_newtable(child);
    lua_pushcfunction(child, blocking_field_result);
    lua_setfield(child, -2, "__index");
    require(lua_setmetatable(child, -2));
  }
  require(pthread_barrier_init(&append_race, NULL, 2) == 0);
  init_scheduler(L, &scheduler, 1);
  require(luaSC_submit(&scheduler, &task, child, 1) == 0);

  wait_for_append_stage(1);
  if (!standalone)
    require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(lua_gettop(child) == 2 && lua_checkstack(child, 8192));
  lua_pushliteral(child, "foreign root");
  lua_gc(L, LUA_GCCOLLECT);
  require(strcmp(lua_tostring(child, -1), "foreign root") == 0);
  __atomic_store_n(&append_stage, 2, __ATOMIC_RELEASE);

  wait_for_append_stage(3);
  require(lua_gettop(child) == 4 && lua_tointeger(child, -1) == 7);
  lua_pushinteger(child, 53);
  lua_replace(child, -2);
  lua_gc(L, LUA_GCCOLLECT);
  __atomic_store_n(&append_stage, 4, __ATOMIC_RELEASE);
  for (unsigned round = 0; round < APPEND_RACE_ROUNDS; round++) {
    meet(&append_race);
    lua_pushinteger(child, 9);
    if (round % 8 == 0)
      lua_gc(L, LUA_GCCOLLECT);
    meet(&append_race);
  }

  collect_results(L, &task, 1);
  require(append_calls == 700);
  require(lua_tointeger(L, -1) == 699 * 3 + 53);
  require(luaSC_destroy(L, &scheduler) == 0);
  require(pthread_barrier_destroy(&append_race) == 0);
}

static int finish_loop_call(lua_State *L, int status, lua_KContext value) {
  require(status == LUA_OK || status == LUA_YIELD);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, (lua_Integer)value);
  lua_call(L, 1, 0);
  return 0;
}

static int loop_call(lua_State *L) {
  lua_Integer value = luaL_checkinteger(L, 2);
  require(lua_gettop(L) == 6 && lua_isboolean(L, 3) && lua_toboolean(L, 3));
  require(strcmp(luaL_checkstring(L, 4), "literal") == 0);
  require(lua_type(L, 5) == LUA_TBOOLEAN && !lua_toboolean(L, 5));
  require(lua_tointeger(L, 6) == 8);
  if (value == 317 && lua_isyieldable(L)) {
    lua_pushinteger(L, value);
    return lua_yieldk(L, 1, (lua_KContext)value, finish_loop_call);
  }
  return finish_loop_call(L, LUA_OK, (lua_KContext)value);
}

static unsigned width_calls;

static int loop_argument_width(lua_State *L) {
  int width = (int)(width_calls++ % 3);
  require(lua_gettop(L) == (width == 0 ? 9 : width));
  require(lua_isinteger(L, 1) &&
          lua_tointeger(L, 1) == (width_calls - 1) / 3 + 1);
  if (width != 1)
    require(lua_isinteger(L, 2) && lua_tointeger(L, 2) == 2);
  if (width == 0) {
    require(strcmp(luaL_checkstring(L, 3), "short") == 0);
    require(lua_type(L, 4) == LUA_TBOOLEAN && !lua_toboolean(L, 4));
    require(lua_type(L, 5) == LUA_TNUMBER && lua_tonumber(L, 5) == 1.5);
    require(strcmp(luaL_checkstring(L, 6),
                   "a long literal argument across an opaque native call") ==
            0);
    for (int i = 7; i <= 9; ++i)
      require(lua_isinteger(L, i) && lua_tointeger(L, i) == i);
    lua_settop(L, 1);
  }
  require(lua_type(L, 8) == LUA_TNONE);
  return 0;
}

static int branch_choice;
static unsigned branch_calls;

static int loop_argument_branch(lua_State *L) {
  require(lua_gettop(L) == 6);
  ++branch_calls;
  require(lua_isinteger(L, 1) && lua_tointeger(L, 1) == branch_calls);
  require(lua_isinteger(L, 3) && lua_tointeger(L, 3) == 17);
  require(lua_isboolean(L, 6) && lua_toboolean(L, 6) == branch_choice);
  if (branch_choice)
    require(strcmp(luaL_checkstring(L, 2), "selected") == 0);
  else
    require(lua_type(L, 2) == LUA_TBOOLEAN && !lua_toboolean(L, 2));
  require(lua_isboolean(L, 4) && lua_toboolean(L, 4) &&
          strcmp(luaL_checkstring(L, 5), "suffix") == 0);
  return 0;
}

typedef struct ArgumentProbe {
  lua_Integer start;
  unsigned calls;
} ArgumentProbe;

static unsigned argument_stage, argument_calls;
static int alter_argument;

static int observe_loop_arguments(lua_State *L) {
  int isnumber;
  int altered = alter_argument && ++argument_calls == 400;
  lua_Integer value;
  if (altered) {
    __atomic_store_n(&argument_stage, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&argument_stage, __ATOMIC_ACQUIRE) != 2)
      sched_yield();
  }
  value = lua_tointegerx(L, 3, &isnumber);
  ArgumentProbe *probe = lua_touserdata(L, 1);
  require(probe != NULL && lua_type(L, 1) == LUA_TUSERDATA);
  require(isnumber && lua_isinteger(L, 3));
  ++probe->calls;
  require((lua_Unsigned)value ==
          (altered ? 31 : (lua_Unsigned)probe->start + probe->calls));
  require(strcmp(luaL_checkstring(L, 2), "marker") == 0);
  require(lua_isboolean(L, 4) && lua_toboolean(L, 4));
  require(lua_isinteger(L, 5) && lua_tointeger(L, 5) == 17);
  if (probe->calls == 450) {
    lua_pushinteger(L, 31);
    lua_replace(L, 2);
    require(lua_type(L, 2) == LUA_TNUMBER && lua_tointeger(L, 2) == 31);
  }
  return 0;
}

static void check_native_argument_values(lua_State *L, int literals) {
  const lua_Integer bound = (lua_Integer)1 << 56;
  const lua_Integer starts[] = {-bound - 350, bound - 350,
                                LUA_MAXINTEGER - 350};
  LuaScheduler scheduler = {0};
  const LClosure *closure;
  int where;

  require(
      luaL_dostring(
          L,
          literals
              ? "return function(check, object, start) "
                "for i=1,700 do check(object,'marker',start+i,true,17) end end"
              : "return function(check, object, start, marker, flag, number) "
                "for i=1,700 do check(object,marker,start+i,flag,number) end "
                "end") == LUA_OK);
  where = lua_gettop(L);
  closure = lua_topointer(L, where);
  require(closure != NULL && closure->p->sizeloops == 1);
  init_scheduler(L, &scheduler, 1);
  for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i) {
    LuaScheduledTask task = {0};
    lua_State *child = lua_newthread(L);
    ArgumentProbe *probe;
    lua_pushvalue(L, where);
    lua_xmove(L, child, 1);
    lua_pushcfunction(child, observe_loop_arguments);
    probe = lua_newuserdatauv(child, sizeof(*probe), i == 0 ? 0 : 2);
    *probe = (ArgumentProbe){starts[i], 0};
    lua_pushvalue(child, -1);
    lua_xmove(child, L, 1);
    lua_pushinteger(child, starts[i]);
    if (!literals) {
      lua_pushliteral(child, "marker");
      lua_pushboolean(child, 1);
      lua_pushinteger(child, 17);
    }
    alter_argument = !literals && i == 1;
    argument_calls = 0;
    __atomic_store_n(&argument_stage, 0, __ATOMIC_RELAXED);
    require(luaSC_submit(&scheduler, &task, child, literals ? 3 : 6) == 0);
    if (alter_argument) {
      while (__atomic_load_n(&argument_stage, __ATOMIC_ACQUIRE) != 1)
        sched_yield();
      require(lua_gettop(child) == 5 &&
              lua_tointeger(child, 3) == starts[i] + 400);
      require(lua_checkstack(child, 512));
      lua_pushinteger(child, 31);
      lua_replace(child, 3);
      lua_gc(L, LUA_GCCOLLECT);
      __atomic_store_n(&argument_stage, 2, __ATOMIC_RELEASE);
    }
    collect_results(L, &task, 0);
    require(probe->calls == 700);
    lua_pop(L, 2);
  }
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(luaSC_destroy(L, &scheduler) == 0);
  lua_pop(L, 1);
}

static unsigned prefix_calls;

static int check_userdata_prefix(lua_State *L) {
  unsigned turn = prefix_calls++ / 3 + 1;
  unsigned site = (prefix_calls - 1) % 3;
  int *first = lua_touserdata(L, 1);
  int *second = lua_touserdata(L, site == 0 ? 3 : 2);
  require(first && second && *first == (site == 1 ? 2 : 1) &&
          *second == (site == 1 ? 1 : 2));
  if (site == 0) {
    /* The prefix stops at argument two or four. Slot nine is always live
       on the ordinary stack, beyond the published argument range. */
    if (turn % 2)
      require(lua_touserdata(L, 2) == first);
    else
      require(strcmp(luaL_checkstring(L, 2), "marker") == 0);
    require(lua_tointeger(L, 4) == turn && lua_tointeger(L, 9) == turn);
    require(lua_touserdata(L, 7) == first && lua_touserdata(L, 8) == second);
    lua_pushinteger(L, 42);
    lua_replace(L, 1);
    require(lua_touserdata(L, 1) == NULL && lua_tointeger(L, 1) == 42);
  } else {
    require(lua_type(L, 8) == LUA_TNONE);
    if (site == 1)
      require(lua_type(L, 3) == LUA_TNONE);
    else
      require(lua_tointeger(L, 3) == turn);
  }
  return 0;
}

static void check_native_userdata_prefix(lua_State *L) {
  require(luaL_dostring(L, "return function(call,a,b) "
                           "local x,y=a,'marker' "
                           "for i=1,700 do "
                           "call(a,x,b,i,a,b,a,b,i); call(b,a); call(a,b,i); "
                           "x,y=y,x end end") == LUA_OK);
  const LClosure *loop = lua_topointer(L, -1);
  require(loop != NULL && loop->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  lua_pushcfunction(L, check_userdata_prefix);
  *(int *)lua_newuserdatauv(L, sizeof(int), 0) = 1;
  *(int *)lua_newuserdatauv(L, sizeof(int), 2) = 2;
  prefix_calls = 0;
  require(lua_pcall(L, 3, 0, 0) == LUA_OK);
  require(prefix_calls == 2100 &&
          loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 1);
}

static unsigned result_calls;

static int resume_loop_result(lua_State *L, int status,
                              lua_KContext iteration) {
  require(status == LUA_YIELD);
  lua_pushinteger(L, (lua_Integer)iteration + 1);
  return 1;
}

static int produce_loop_results(lua_State *L) {
  int count = (int)luaL_checkinteger(L, 1);
  lua_Integer iteration = luaL_checkinteger(L, 2);
  result_calls++;
  if (iteration == 257)
    require(lua_checkstack(L, 256));
  if (iteration == 401) {
    if (count == -1) {
      lua_pushnil(L);
      lua_pushliteral(L, "native result rejected");
      return 2;
    }
    if (count == -2) {
      lua_pushinteger(L, iteration);
      return lua_yieldk(L, 1, (lua_KContext)iteration, resume_loop_result);
    }
  }
  if (count < 0)
    count = 1;
  require(lua_checkstack(L, count + 1));
  for (int i = 1; i <= count; i++) {
    if (i == count && count > LUA_MINSTACK) {
      lua_createtable(L, 0, 1);
      lua_pushinteger(L, iteration + i);
      lua_setfield(L, -2, "value");
      break;
    }
    lua_pushinteger(L, iteration + i);
  }
  return count;
}

static int consume_loop_results(lua_State *L) {
  int count = lua_gettop(L) - 1;
  lua_Integer iteration = luaL_checkinteger(L, 1);
  if (iteration == 353 && count > LUA_MINSTACK)
    lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= count; i++) {
    if (i == count && count > LUA_MINSTACK) {
      require(lua_getfield(L, i + 1, "value") == LUA_TNUMBER);
      require(lua_tointeger(L, -1) == iteration + i);
      lua_pop(L, 1);
    } else {
      require(lua_tointeger(L, i + 1) == iteration + i);
    }
  }
  lua_pushinteger(L, count);
  lua_pushinteger(L, iteration + count);
  return 2;
}

static void push_loop_callback(lua_State *L, lua_CFunction fn, int managed) {
  if (managed)
    luaQ_pushmanaged(L, fn, 0);
  else
    lua_pushcfunction(L, fn);
}

static void check_loop_results(lua_State *L, int managed) {
  static const int widths[] = {0, 1, 3, LUA_MINSTACK, LUA_MINSTACK + 5};
  static const lua_Integer series = 600 * 601 / 2;
  const LClosure *loop;
  lua_State *child;
  int results;
  require(luaL_dostring(L, "return function(produce,consume,branch,count) "
                           "local total = 0 "
                           "for i=1,600 do "
                           "  if branch then "
                           "    local a,b = consume(i,produce(count,i)) "
                           "    total = total+a+(b or 0) "
                           "  else "
                           "    local first,second = produce(count,i) "
                           "    total = total+(second or i) "
                           "  end "
                           "end "
                           "return total end") == LUA_OK);
  loop = lua_topointer(L, 1);
  require(loop != NULL && loop->p->sizeloops == 1);
  for (unsigned w = 0; w < sizeof(widths) / sizeof(*widths); w++) {
    int width = widths[w];
    for (int consumer = 0; consumer < 4; consumer++) {
      lua_Integer expected = series + 1200 * width;
      result_calls = 0;
      lua_pushvalue(L, 1);
      push_loop_callback(L, produce_loop_results, managed);
      if (consumer == 1) {
        require(luaL_dostring(L, "return function(i,...) "
                                 "local n = select('#',...) "
                                 "for j=1,n do "
                                 "  local v=select(j,...) "
                                 "  if type(v)=='table' then v=v.value end "
                                 "  assert(v == i+j) "
                                 "end "
                                 "return n,i+n end") == LUA_OK);
      } else if (consumer == 2) {
        lua_getglobal(L, "assert");
        expected = width == 0 ? series : 2 * series + 600;
      } else if (consumer == 3) {
        lua_pushnil(L);
        expected = series + (width >= 2 ? 1200 : 0);
      } else {
        push_loop_callback(L, consume_loop_results, managed);
      }
      lua_pushboolean(L, consumer != 3);
      lua_pushinteger(L, width);
      require(lua_pcall(L, 4, 1, 0) == LUA_OK);
      require(result_calls == 600 && lua_tointeger(L, -1) == expected);
      lua_pop(L, 1);
    }
  }
  require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);

  child = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  push_loop_callback(child, produce_loop_results, managed);
  push_loop_callback(child, consume_loop_results, managed);
  lua_pushboolean(child, 1);
  lua_pushinteger(child, -2);
  result_calls = 0;
  require(lua_resume(child, L, 4, &results) == LUA_YIELD);
  require(results == 1 && lua_tointeger(child, -1) == 401);
  lua_pop(child, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_resume(child, L, 0, &results) == LUA_OK);
  require(results == 1 && lua_tointeger(child, -1) == series + 1200);
  require(result_calls == 600);
  lua_pop(L, 1);

  require(luaL_dostring(L,
                        "return function(produce,count) "
                        "local sum = 0 "
                        "for i=1,600 do sum=sum+assert(produce(count,i)) end "
                        "return sum end") == LUA_OK);
  loop = lua_topointer(L, -1);
  require(loop != NULL && loop->p->sizeloops == 1);
  /* Only the first value survives, including after a stack move or
     a fallback for an oversized result list. */
  for (unsigned w = 1; w < sizeof(widths) / sizeof(*widths); w++) {
    lua_pushvalue(L, -1);
    push_loop_callback(L, produce_loop_results, managed);
    lua_pushinteger(L, widths[w]);
    result_calls = 0;
    require(lua_pcall(L, 2, 1, 0) == LUA_OK);
    require(result_calls == 600 && lua_tointeger(L, -1) == series + 600);
    lua_pop(L, 1);
  }
  lua_pushvalue(L, -1);
  push_loop_callback(L, produce_loop_results, managed);
  lua_pushinteger(L, -1);
  result_calls = 0;
  require(lua_pcall(L, 2, 1, 0) == LUA_ERRRUN);
  require(result_calls == 401 && lua_isstring(L, -1));
  require(strstr(lua_tostring(L, -1), "native result rejected") != NULL);
  require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
}

static int argument_count(lua_State *L) {
  int count = lua_gettop(L);
  if (count == 0) {
    require(lua_isnone(L, 1) && lua_isnone(L, 2));
  } else {
    require(count == 2 && lua_isinteger(L, 1));
    require(lua_tointeger(L, 2) == lua_tointeger(L, 1) + 1);
  }
  lua_pushinteger(L, count);
  return 1;
}

static int unary_results(lua_State *L) {
  lua_Integer value = luaL_checkinteger(L, 1);
  require(lua_gettop(L) == 1 && lua_isnone(L, 2));
  ++result_calls;
  if (value == 257) {
    require(lua_checkstack(L, 512));
    lua_pushcfunction(L, produce_loop_results);
    lua_pushinteger(L, 3);
    lua_pushinteger(L, value);
    require(lua_pcall(L, 2, 3, 0) == LUA_OK);
    require(lua_tointeger(L, 4) == value + 3);
    return 3;
  }
  if (value % 3 == 0)
    return 0;
  if (value % 3 == 1)
    return 1;
  lua_pushinteger(L, -value);
  return 2;
}

/* Reuse the compiled call site with different kinds of callees. A C
 * function can move the stack, return no values or leave extras. */
static void check_single_result(lua_State *L) {
  const LClosure *loop;
  lua_Integer expected = 1; /* the nested call returns 258 instead of 257 */
  for (int i = 1; i <= 600; i++)
    if (i % 3 != 0)
      expected += i;
  require(luaL_dostring(L, "return function(f) local sum = 0 "
                           "for i=1,600 do local v=f(i) "
                           "if v then sum=sum+v end end return sum end") ==
          LUA_OK);
  loop = lua_topointer(L, -1);
  require(loop != NULL && loop->p->sizeloops == 1);
  for (int pass = 0; pass < 3; pass++) {
    lua_pushvalue(L, -1);
    result_calls = 0;
    if (pass == 1)
      require(luaL_dostring(L, "return function(i) return i+1 end") == LUA_OK);
    else
      lua_pushcfunction(L, unary_results);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    require(lua_tointeger(L, -1) == (pass == 1 ? 600 * 603 / 2 : expected));
    require(result_calls == (pass == 1 ? 0u : 601u));
    require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);

  /* The second call must not inherit either argument from the first. */
  require(luaL_dostring(L, "return function(f) local sum = 0 "
                           "for i=1,600 do sum=sum+f(i,i+1)+f() end "
                           "return sum end") == LUA_OK);
  loop = lua_topointer(L, -1);
  require(loop != NULL && loop->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  lua_pushcfunction(L, argument_count);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 1200);
  require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 2);
}

/* A native producer can spend the budget reserved by its caller. The VM
 * must poll before the consumer without dropping or replaying results. */
static int poll_on_return(lua_State *L) {
  lua_Integer i = luaL_checkinteger(L, 1);
  ++result_calls;
  require(i == result_calls);
  lua_pushinteger(L, i + 1);
  if (i == 257) {
    lua_lock(L);
    capture_runner = L;
    capture_polls = 0;
    L->poll_remaining = 1;
    lua_unlock(L);
  }
  return 2;
}

static int consume_after_poll(lua_State *L) {
  lua_Integer i = luaL_checkinteger(L, 1);
  require(lua_gettop(L) == 2 && lua_tointeger(L, 2) == i + 1);
  if (i == 257) {
    require(capture_runner == L && capture_polls > 0);
    capture_runner = NULL;
  }
  return 1;
}

static void check_return_poll(lua_State *L) {
  require(luaL_dostring(L, "return function(f,g) local sum=0 "
                           "for i=1,600 do sum=sum+g(f(i)) end "
                           "return sum end") == LUA_OK);
  const LClosure *loop = lua_topointer(L, -1);
  require(loop && loop->p->sizeloops == 1);
  result_calls = 0;
  lua_pushvalue(L, -1);
  lua_pushcfunction(L, poll_on_return);
  lua_pushcfunction(L, consume_after_poll);
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 600 * 603 / 2);
  require(capture_runner == NULL && result_calls == 600);
  require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 2);
}

static unsigned replacement_calls;

static int replacement_check(lua_State *L) {
  require(lua_gettop(L) == 1);
  require(luaL_checkinteger(L, 1) == 402 + replacement_calls);
  ++replacement_calls;
  return 0;
}

static int check_open_arguments(lua_State *L) {
  int iteration = 402 + (int)replacement_calls++;
  int count = iteration % 4;
  require(lua_gettop(L) == count);
  for (int i = 1; i <= count; ++i)
    require(luaL_checkinteger(L, i) == iteration + i);
  return 0;
}

static int produce_check_value(lua_State *L) {
  int iteration = (int)luaL_checkinteger(L, 1);
  int mode = (int)luaL_checkinteger(L, 2);
  ++result_calls;
  require(result_calls == (unsigned)iteration);
  if (iteration == 401) {
    switch (mode) {
    case 0:
      return 0;
    case 1:
      lua_pushboolean(L, 0);
      return 1;
    case 2:
      lua_pushnil(L);
      lua_pushliteral(L, "rejected pair");
      return 2;
    case 3:
      lua_pushcfunction(L, replacement_check);
      lua_setglobal(L, "check");
      break;
    case 4:
      return lua_yieldk(L, 0, iteration, resume_loop_result);
    case 5:
      require(lua_checkstack(L, 1024));
      lua_pushcfunction(L, check_open_arguments);
      lua_setglobal(L, "check");
      break;
    case 6:
      lua_sethook(L, count_field_instructions, LUA_MASKCOUNT, 1);
      break;
    }
  }
  if (mode == 5 && iteration > 401) {
    int count = iteration % 4;
    for (int i = 1; i <= count; ++i)
      lua_pushinteger(L, iteration + i);
    return count;
  }
  lua_pushinteger(L, iteration);
  return 1;
}

static void check_discarded_results(lua_State *L) {
  const LClosure *loop;
  require(luaL_dostring(L, "return function(produce,mode) "
                           "for i=1,600 do check(produce(i,mode)) end end") ==
          LUA_OK);
  loop = lua_topointer(L, -1);
  require(loop != NULL && loop->p->sizeloops == 1);
  for (int mode = 0; mode <= 6; ++mode) {
    int results, status;
    lua_State *child = lua_newthread(L);
    lua_getglobal(L, "assert");
    lua_setglobal(L, "check");
    lua_pushvalue(L, -2);
    lua_xmove(L, child, 1);
    lua_pushcfunction(child, produce_check_value);
    lua_pushinteger(child, mode);
    field_ticks = result_calls = replacement_calls = 0;
    status = lua_resume(child, L, 2, &results);
    if (mode == 4) {
      require(status == LUA_YIELD && results == 0 && result_calls == 401);
      lua_gc(L, LUA_GCCOLLECT);
      status = lua_resume(child, L, 0, &results);
    }
    if (mode < 3) {
      require(status == LUA_ERRRUN && result_calls == 401);
      static const char *const errors[] = {
          "value expected", "assertion failed!", "rejected pair"};
      require(lua_type(child, -1) == LUA_TSTRING);
      require(strstr(lua_tostring(child, -1), errors[mode]) != NULL);
    } else {
      require(status == LUA_OK && results == 0 && result_calls == 600);
    }
    /* The callee for iteration 401 was loaded before the replacement. */
    require(replacement_calls == (mode == 3 || mode == 5 ? 199u : 0u));
    if (mode == 6) {
      require(field_ticks != 0);
      lua_sethook(child, NULL, 0, 0);
    }
    require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
    lua_pop(L, 1);
  }
  lua_pushnil(L);
  lua_setglobal(L, "check");
  lua_pop(L, 1);
}

static void check_native_results(lua_State *L) {
  check_discarded_results(L);
  check_return_poll(L);
  check_single_result(L);
  check_loop_results(L, 0);
  lua_settop(L, 0);
  check_loop_results(L, 1);
}

static int produce_native_string(lua_State *L) {
  unsigned number = (unsigned)luaL_checkinteger(L, 1);
  char data[82];
  size_t size = 80 + number % 3;
  memset(data, 'x', size);
  data[0] = (char)(number & 255u);
  lua_pushlstring(L, data, size);
  return 1;
}

static void check_native_string_pages(lua_State *L, int scheduled) {
  LuaScheduler scheduler = {0};
  LuaScheduledTask task = {0};
  int results, sink;
  lua_State *child;
  lua_newtable(L);
  sink = lua_gettop(L);
  child = lua_newthread(L);
  require(luaL_loadstring(child, "local produce,sink=...; "
                                 "local first=produce(17); "
                                 "local small=string.pack('<I4', 123456); "
                                 "for i=1,16000 do "
                                 "  local s=produce(i); "
                                 "  assert(#s==80+i%3 and s:byte()==i%256); "
                                 "  local p=string.pack('<I4', i); "
                                 "  assert(string.unpack('<I4', p)==i); "
                                 "end; "
                                 "assert(#first==82 and first:byte()==17); "
                                 "assert(string.unpack('<I4', small)==123456); "
                                 "sink.first=first; sink.small=small; "
                                 "return first") == LUA_OK);
  lua_pushcfunction(child, produce_native_string);
  lua_pushvalue(L, sink);
  lua_xmove(L, child, 1);
  if (scheduled) {
    string_task = child;
    string_page_resets = 0;
    init_scheduler(L, &scheduler, 1);
    require(luaSC_submit(&scheduler, &task, child, 2) == 0);
    lua_pop(L, 1);
    collect_results(L, &task, 1);
    require(string_page_resets != 0);
    string_task = NULL;
  } else {
    require(lua_resume(child, L, 2, &results) == LUA_OK && results == 1);
    lua_xmove(child, L, 1);
    lua_remove(L, -2);
  }
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_getfield(L, sink, "first") == LUA_TSTRING);
  require(lua_rawequal(L, -1, -2));
  require(lua_rawlen(L, -1) == 82 && lua_tostring(L, -1)[0] == 17);
  require(lua_getfield(L, sink, "small") == LUA_TSTRING);
  require(lua_rawlen(L, -1) == 4 &&
          memcmp(lua_tostring(L, -1), "\x40\xe2\x01\x00", 4) == 0);
  lua_settop(L, sink - 1);
  if (scheduled)
    require(luaSC_destroy(L, &scheduler) == 0);
}

static int install_loop_hook(lua_State *L) {
  require(luaL_checkinteger(L, 1) == (lua_Integer)++field_calls);
  if (field_calls == 257) {
    lua_Debug caller;
    require(lua_getstack(L, 1, &caller));
    require(lua_getinfo(L, "l", &caller) && caller.currentline == 3);
    require(lua_checkstack(L, 2048));
    lua_sethook(L, count_field_instructions, LUA_MASKCOUNT, 1);
  }
  return 0;
}

static void check_native_calls(lua_State *L) {
  static const lua_Integer expected_sum = 700 * 701 / 2;
  const LClosure *closure;
  lua_State *child;
  int results;
  require(
      luaL_dostring(L, "return function(call) "
                       "local sum = 0; "
                       "local function add(n) sum = sum + n end; "
                       "for i=1,700 do call(add,i,true,'literal',false,8) end; "
                       "return sum end") == LUA_OK);
  closure = lua_topointer(L, 1);
  require(closure != NULL && closure->p->sizeloops == 1);
  lua_pushvalue(L, 1);
  lua_pushcfunction(L, loop_call);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == expected_sum);
  lua_pop(L, 1);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);

  lua_pushvalue(L, 1);
  require(
      luaL_dostring(
          L,
          "return function(add,i,ok,s,no,n) "
          "assert(ok and s=='literal' and no==false and n==8); add(i) end") ==
      LUA_OK);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == expected_sum);
  lua_pop(L, 1);

  child = lua_newthread(L);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  lua_pushcfunction(child, loop_call);
  require(lua_resume(child, L, 1, &results) == LUA_YIELD);
  require(results == 1 && lua_tointeger(child, -1) == 317);
  lua_pop(child, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_resume(child, L, 0, &results) == LUA_OK);
  require(results == 1 && lua_tointeger(child, -1) == expected_sum);

  require(
      luaL_dostring(L, "return function(check) "
                       "for i=1,700 do "
                       "  check(i,2,'short',false,1.5,"
                       "'a long literal argument across an opaque native call',"
                       "7,8,9); check(i); check(i,2) "
                       "end end") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  lua_pushcfunction(L, loop_argument_width);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  require(width_calls == 2100 &&
          closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);

  require(luaL_dostring(
              L, "return function(check,choose) "
                 "for i=1,700 do "
                 "  check(i,choose and 'selected',17,true,'suffix',choose) "
                 "end end") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1);
  for (int choose = 0; choose <= 1; ++choose) {
    lua_pushvalue(L, -1);
    branch_choice = choose;
    branch_calls = 0;
    lua_pushcfunction(L, loop_argument_branch);
    lua_pushboolean(L, choose);
    require(lua_pcall(L, 2, 0, 0) == LUA_OK);
    require(branch_calls == 700);
    require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  }

  require(luaL_dostring(L, "return function(call)\n"
                           "for i=1,700 do\n"
                           "  call(i)\n"
                           "end end") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  luaQ_pushmanaged(L, install_loop_hook, 0);
  field_ticks = field_calls = 0;
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  lua_sethook(L, NULL, 0, 0);
  require(closure->p->loops[0].entry > LUA_LOOP_UNAVAILABLE &&
          field_calls == 700 && field_ticks != 0);
}

static void check_first_resume_loop(lua_State *L) {
  require(luaL_dostring(L,
                        "local create,resume=coroutine.create,coroutine.resume "
                        "local function twice(i) return i*2 end "
                        "return function() local sum=0 "
                        "for i=1,700 do "
                        "  local ok,n=resume(create(twice),i) "
                        "  if not ok then error(n) end "
                        "  sum=sum+n "
                        "end return sum end") == LUA_OK);
  const LClosure *loop = lua_topointer(L, -1);
  require(loop != NULL && loop->p->sizeloops == 1);
  lua_pushvalue(L, -1);
  require(lua_pcall(L, 0, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 490700);
  require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 1);
  /* The loop creates a distinct coroutine on every iteration. With
   * collection stopped, scalar first resume needs no extra frames
   * beyond the coroutine's initial inline allocation. */
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  size_t before = 1024u * (size_t)lua_gc(L, LUA_GCCOUNT) +
                  (size_t)lua_gc(L, LUA_GCCOUNTB);
  require(lua_pcall(L, 0, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 490700);
  size_t after = 1024u * (size_t)lua_gc(L, LUA_GCCOUNT) +
                 (size_t)lua_gc(L, LUA_GCCOUNTB);
  lua_gc(L, LUA_GCRESTART);
  require(after <= before + 700 * luaE_inlinebytes(luaE_managedcapacity()));
  lua_pop(L, 1);
}

static void check_lua_calls(lua_State *L) {
  const LClosure *loop, *callee;
  require(
      luaL_dostring(
          L,
          "local count, sum = 0, 0; "
          "local function add(value) count=count+1; sum=sum+value end; "
          "local function repeat_add(value,n) "
          "  local step=add; for i=1,n do step(value) end end; "
          "repeat_add(3,700); assert(count==700 and sum==2100); "
          "local handled=0; "
          "local alternate=setmetatable({}, {__add=function(a,b) "
          "  handled=handled+1; return a+5 end}); "
          "repeat_add(alternate,10); "
          "assert(count==710 and sum==2150 and handled==10); "
          "local failure={}; "
          "local bad=setmetatable({}, {__add=function() error(failure) end}); "
          "local ok,result=pcall(repeat_add,bad,1); "
          "assert(not ok and result==failure and count==711 and sum==2150); "
          "collectgarbage('collect'); "
          "local hooks=0; debug.sethook(function() "
          "  if debug.getinfo(2,'f').func==add then hooks=hooks+1 end "
          "end,'c'); repeat_add(4,10); debug.sethook(); "
          "assert(count==721 and sum==2190 and hooks==10); "
          "return repeat_add,add") == LUA_OK);
  loop = lua_topointer(L, 1);
  callee = lua_topointer(L, 2);
  require(loop != NULL && loop->p->sizeloops == 1);
  require(loop->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  require(callee != NULL && callee->p->nativecall != NULL);
  require(callee->p->nativecall->entry > LUA_LOOP_UNAVAILABLE);
}

static int protected_result(lua_State *L) {
  int status = lua_pcall(L, 1, 1, 0);
  lua_pushboolean(L, status == LUA_OK);
  return 2;
}

static void check_callback_arithmetic(lua_State *L) {
  const LClosure *closure;
  lua_pushcfunction(L, protected_result);
  lua_setglobal(L, "protected_result");
  require(luaL_dostring(
              L,
              "local function eval(t) return t.x*t.y-t.z end; "
              "local row={x=4,y=5,z=3}; "
              "for i=1,400 do "
              "  local v,ok=protected_result(eval,row); "
              "  assert(ok and v==17 and math.type(v)=='integer') "
              "end; "
              "row.x=math.maxinteger; row.y=2; "
              "assert(protected_result(eval,row)==-5); "
              "row.x=2.25; row.z=1; assert(protected_result(eval,row)==3.5); "
              "local calls,marker=0,{}; "
              "local mt={__mul=function(a,b) calls=calls+1; return 20 end, "
              "          __sub=function(a,b) calls=calls+1; return a-8 end}; "
              "row.x=setmetatable({},mt); row.z=row.x; "
              "assert(protected_result(eval,row)==12 and calls==2); "
              "row.z=nil; row.x=10; "
              "setmetatable(row,{__index=function(t,k) "
              "  calls=calls+1; collectgarbage(); return 4 end}); "
              "assert(protected_result(eval,row)==16 and calls==3); "
              "row.z=setmetatable({}, {__sub=function() "
              "  calls=calls+1; error(marker,0) end}); "
              "local v,ok=protected_result(eval,row); "
              "assert(not ok and v==marker and calls==4); "
              "row.z=2; assert(protected_result(eval,row)==18); "
              "local function affine(x) return x*3-x end; "
              "for i=1,200 do "
              "  assert(protected_result(affine,i)==2*i); "
              "  assert(protected_result(affine,0.25)==0.5) "
              "end; "
              "local v,ok=protected_result(affine,{}); "
              "assert(not ok and type(v)=='string'); "
              "assert(protected_result(affine,math.maxinteger)==-2); "
              "return eval") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure && closure->p->nativecall);
  require(closure->p->nativecall->entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 1);
}

static void check_native_callbacks(lua_State *L) {
  const LClosure *closure;
  lua_gc(L, LUA_GCINC);
  check_callback_arithmetic(L);
  lua_gc(L, LUA_GCGEN);
  check_callback_arithmetic(L);
  lua_pushcfunction(L, call_many);
  lua_setglobal(L, "call_many");
  require(luaL_dostring(
              L,
              "local total,calls,sample=0,0,nil; "
              "function record(chunk) "
              "  total=total+#chunk; calls=calls+1; "
              "  if sample==nil then sample=chunk end "
              "end; "
              "call_many(record,'abc',400); "
              "assert(total==1200 and calls==400 and sample=='abc'); "
              "sample=nil; collectgarbage('collect'); "
              "call_many(record,'xyz',10); "
              "assert(total==1230 and calls==410 and sample=='xyz'); "
              "local next=setmetatable({}, {__len=function() return 7 end}); "
              "sample=nil; call_many(record,next,10); "
              "assert(total==1300 and calls==420 and rawequal(sample,next)); "
              "total,calls=math.maxinteger,math.maxinteger; "
              "call_many(record,'x',2); "
              "assert(total==math.mininteger+1 and calls==math.mininteger+1); "
              "sample=nil; local long=('x'):rep(80); "
              "call_many(record,long,2); "
              "assert(total==math.mininteger+161 and calls==math.mininteger+3 "
              "       and sample==long)") == LUA_OK);
  require(lua_getglobal(L, "record") == LUA_TFUNCTION);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->nativecall != NULL);
  require(closure->p->nativecall->entry > LUA_LOOP_UNAVAILABLE);
  require(luaL_dostring(L,
                        "collectgarbage('stop'); "
                        "local value, calls = 0, 0; "
                        "function overwrite(nextvalue) "
                        "  calls=calls+1; value=nextvalue "
                        "end; "
                        "call_many(overwrite, 31, 400); "
                        "local weak=setmetatable({}, {__mode='v'}); "
                        "do local old={}; value=old; weak[1]=old end; "
                        "call_many(overwrite, 41, 1); "
                        "collectgarbage('collect'); "
                        "assert(value==41 and calls==401 and weak[1]==nil)") ==
          LUA_OK);
}

static void check_native_capture_values(lua_State *L) {
  const LClosure *closure;
  lua_pushcfunction(L, call_many);
  lua_setglobal(L, "call_many");
  require(luaL_dostring(
              L,
              "local target,hits=41,0; "
              "local function compare(value) "
              "  if value==target then hits=hits+1 end "
              "end; "
              "local function check(value,match,n) "
              "  n=n or 1; local before=hits; "
              "  call_many(compare,value,n); "
              "  assert(hits==before+(match and n or 0)) "
              "end; "
              "check(41,true,400); check(42,false); check(41.0,true); "
              "target=math.mininteger; check(math.mininteger,true); "
              "target='short'; check('short',true); check('other',false); "
              "target=('x'):rep(80); check(target,true); "
              "check(('x'):rep(80),true); check(('y'):rep(80),false); "
              "target=('x'):rep(4096); check(target,true); "
              "check(('x'):rep(4096),true); check(('y'):rep(4096),false); "
              "target=-0.0; check(0.0,true); target=0/0; check(target,false); "
              "local calls=0; local mt={__eq=function() "
              "  calls=calls+1; return true end}; "
              "target=setmetatable({},mt); check(target,true); "
              "check(setmetatable({},mt),true); assert(calls==1); "
              "local joined='joined'; local function cell() return joined end; "
              "debug.upvaluejoin(compare,1,cell,1); "
              "collectgarbage('collect'); check('joined',true); "
              "return compare") == LUA_OK);
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->nativecall != NULL);
  require(closure->p->nativecall->entry > LUA_LOOP_UNAVAILABLE);
  lua_pop(L, 1);
}

static pthread_barrier_t string_copy_barrier;

static int call_with_native_strings(lua_State *L) {
  const char *retained = NULL;
  char data[80];
  char expected[sizeof(data)];
  int mode = (int)luaL_checkinteger(L, 2);
  enum { LOCAL_COPY, RETURN_VALUE, FOREIGN_COPY, KEEP = 240 };
  lua_settop(L, 3); /* reserve a stack slot for an escaping argument */
  memset(data, 'x', sizeof(data));
  for (int i = 1; i <= 600; i++) {
    data[0] = (char)(i % 128);
    data[1] = (char)(i / 128);
    lua_pushvalue(L, 1);
    lua_pushlstring(L, data, sizeof(data));
    if (i == KEEP) {
      memcpy(expected, data, sizeof(data));
      if (mode == LOCAL_COPY)
        lua_copy(L, -1, 3);
      else if (mode == FOREIGN_COPY) {
        meet(&string_copy_barrier);
        meet(&string_copy_barrier);
      }
    }
    lua_call(L, 1, mode == RETURN_VALUE);
    if (mode == RETURN_VALUE) {
      if (i == KEEP)
        lua_copy(L, -1, 3);
      lua_pop(L, 1);
    }
    if (i == KEEP) {
      size_t size;
      retained = lua_tolstring(L, 3, &size);
      require(retained != NULL && size == sizeof(expected));
    }
    if (retained != NULL)
      require(memcmp(retained, expected, sizeof(expected)) == 0);
  }
  return 1;
}

static void check_native_string_lifetime(lua_State *L) {
  static const char script[] =
      "local driver,foreign=...; local keep,total=nil,0; "
      "local function record(s) "
      "  total=total+#s; if keep==nil then keep=s end "
      "end; "
      "local function echo(s) "
      "  total=total+#s; return s "
      "end; "
      "local saved={driver(record,0)}; "
      "collectgarbage('collect'); saved[2]=driver(echo,1); "
      "if foreign then saved[3]=driver(record,2) end; "
      "assert(keep:byte(1)==1 and keep:byte(2)==0); "
      "assert(total==(foreign and 1800 or 1200)*80); "
      "for _,s in ipairs(saved) do "
      "  assert(#s==80 and s:byte(1)==112 "
      "         and s:byte(2)==1 and s==saved[1]) "
      "end; return true";
  LuaScheduler scheduler = {0};
  LuaScheduledTask task = {0};
  lua_State *child;
  require(luaL_loadstring(L, script) == LUA_OK);
  lua_pushcfunction(L, call_with_native_strings);
  lua_pushboolean(L, 0);
  require(lua_pcall(L, 2, 1, 0) == LUA_OK && lua_toboolean(L, -1));
  lua_pop(L, 1);

  child = lua_newthread(L);
  require(pthread_barrier_init(&string_copy_barrier, NULL, 2) == 0);
  require(luaL_loadstring(child, script) == LUA_OK);
  lua_pushcfunction(child, call_with_native_strings);
  lua_pushboolean(child, 1);
  init_scheduler(L, &scheduler, 1);
  require(luaSC_submit(&scheduler, &task, child, 2) == 0);
  lua_pop(L, 1);
  meet(&string_copy_barrier);
  lua_copy(child, -1, 3);
  lua_gc(L, LUA_GCCOLLECT);
  meet(&string_copy_barrier);
  collect_results(L, &task, 1);
  require(lua_toboolean(L, -1));
  lua_pop(L, 1);
  require(luaSC_destroy(L, &scheduler) == 0);
  require(pthread_barrier_destroy(&string_copy_barrier) == 0);
}

static pthread_barrier_t capture_start;

static int start_capture_race(lua_State *L) {
  (void)L;
  meet(&capture_start);
  return 0;
}

static void check_native_capture_race(lua_State *L, int joining) {
  LuaScheduler scheduler = {0};
  LuaScheduledTask tasks[2] = {0};
  const LClosure *callback;
  static const char writing_script[] =
      "local value,calls=41,0; "
      "local function overwrite(n) calls=calls+1; value=n end; "
      "call_many(overwrite,41,400); "
      "return function(native) "
      "  start_capture_race(); "
      "  if native then "
      "    call_many(overwrite,41,4000); assert(calls==4400) "
      "  else "
      "    local marker={}; "
      "    for i=1,4000 do "
      "      value=marker; local seen=value; "
      "      assert(rawequal(seen,marker) or seen==41) "
      "    end "
      "  end; return 51 "
      "end, overwrite";
  static const char joining_script[] =
      "local value,integer,marker,seen=41,41,{},0; "
      "local function read() "
      "  local current=value; assert(current==integer or current==marker); "
      "  seen=seen+1 "
      "end; "
      "local function original() return value end; "
      "local function alternate() return marker end; "
      "call_many(read,false,400); "
      "return function(native) "
      "  start_capture_race(); "
      "  if native then "
      "    call_many(read,false,4000); assert(seen==4400) "
      "  else "
      "    for i=1,4000 do "
      "      value=marker; debug.upvaluejoin(read,1,alternate,1); "
      "      value=integer; debug.upvaluejoin(read,1,original,1) "
      "    end "
      "  end; return 51 "
      "end, read";
  static const char trace_script[] =
      "local value,other=41,41.0 "
      "local function read(n) "
      "  local i=0 "
      "  while i<n do "
      "    if value~=41 then break end "
      "    i=i+1 "
      "  end return i "
      "end "
      "local function original() return value end "
      "local function alternate() return other end "
      "assert(read(400)==400) "
      "return function(reader) "
      "  start_capture_race() "
      "  if reader then assert(read(50000)==50000) "
      "  else "
      "    for i=1,2000 do "
      "      value=41.0; debug.upvaluejoin(read,1,alternate,1) "
      "      value=41; debug.upvaluejoin(read,1,original,1) "
      "    end "
      "  end return 51 "
      "end, read";
  static const char recursive_script[] =
      "local value,marker=41,{} "
      "local function read(n) "
      "  if n<=0 then return value end "
      "  local v=read(n-1) return v end "
      "local function original() return value end "
      "local function alternate() return marker end "
      "for i=1,100 do assert(read(6)==41) end "
      "return function(reader) "
      "  start_capture_race() "
      "  if reader then "
      "    for i=1,4000 do "
      "      local v=read(6) assert(v==41 or rawequal(v,marker)) "
      "    end "
      "  else "
      "    for i=1,2000 do "
      "      value=marker debug.upvaluejoin(read,1,alternate,1) "
      "      value=41 debug.upvaluejoin(read,1,original,1) "
      "    end "
      "  end return 51 "
      "end,read";
  const char *scripts[] = {writing_script, joining_script, trace_script,
                           recursive_script};
  const char *script = scripts[joining];
  require(pthread_barrier_init(&capture_start, NULL, 3) == 0);
  lua_pushcfunction(L, start_capture_race);
  lua_setglobal(L, "start_capture_race");
  lua_pushcfunction(L, call_many);
  lua_setglobal(L, "call_many");
  require(luaL_dostring(L, script) == LUA_OK);
  callback = lua_topointer(L, 2);
  require(callback != NULL);
  if (joining >= 2) {
    require(callback->p->sizeloops == 1);
    if (joining == 3)
      require(callback->p->loops[0].flags == LUA_CALL_RECURSIVE);
    require(callback->p->loops[0].entry > LUA_LOOP_UNAVAILABLE);
  } else {
    require(callback->p->nativecall != NULL);
    require(callback->p->nativecall->entry > LUA_LOOP_UNAVAILABLE);
  }
  init_scheduler(L, &scheduler, 2);
  for (unsigned i = 0; i < 2; i++) {
    lua_State *child = lua_newthread(L);
    lua_pushvalue(L, 1);
    lua_xmove(L, child, 1);
    lua_pushboolean(child, i == 0);
    require(luaSC_submit(&scheduler, &tasks[i], child, 1) == 0);
    lua_pop(L, 1);
  }
  start_capture_race(L);
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 0; i < 2; i++) {
    collect_results(L, &tasks[i], 1);
    require(lua_tointeger(L, -1) == 51);
    lua_pop(L, 1);
  }
  require(luaSC_destroy(L, &scheduler) == 0);
  require(pthread_barrier_destroy(&capture_start) == 0);
  lua_settop(L, 0);
}

#include "read_jit.h"
#include "recursive_jit.h"

static int collector_case(lua_State *L, const char *name, const char *prefix) {
  size_t n = strlen(prefix);
  if (strncmp(name, prefix, n) != 0)
    return 0;
  if (strcmp(name + n, "incremental") == 0)
    lua_gc(L, LUA_GCINC);
  else if (strcmp(name + n, "generational") == 0)
    lua_gc(L, LUA_GCGEN);
  else
    return 0;
  return 1;
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  require(argc == 2 && L != NULL);
  luaL_openlibs(L);
  deny_execute = strcmp(argv[1], "denied") == 0;
  if (collector_case(L, argv[1], "")) {
    check_parallel(L);
  } else if (strcmp(argv[1], "cancel") == 0) {
    check_cancel(L);
  } else if (strcmp(argv[1], "native_fields") == 0) {
    check_native_fields(L);
  } else if (collector_case(L, argv[1], "owned_row_fields_")) {
    check_owned_row_fields(L);
    check_record_batches(L);
  } else if (collector_case(L, argv[1], "shared_hash_")) {
    check_shared_hash_loop(L);
    check_shared_reload(L);
    check_record_publication(L);
    check_captured_fields(L, BOUNDED_FIELDS);
    check_captured_fields(L, READ_FIELDS);
    check_captured_fields(L, READ_ROWS);
    check_captured_fields(L, READ_RECORD_REF);
    check_captured_fields(L, READ_HASH_REF);
    check_integer_rebinding(L);
    check_integer_page(L, INTEGER_WRITE_CLAIMED);
    check_integer_page(L, INTEGER_WRITE_OPTIMISTIC);
    check_integer_page(L, INTEGER_READ);
  } else if (collector_case(L, argv[1], "shared_array_")) {
    check_shared_array_loop(L);
    check_array_batch(L, 1);
    check_array_batch(L, 0);
    check_new_table_batch(L);
    check_index_fill(L);
    check_private_table_batch(L);
  } else if (collector_case(L, argv[1], "mixed_table_")) {
    check_loop_constructors(L);
    check_mixed_table_loop(L);
  } else if (collector_case(L, argv[1], "scan_hints_")) {
    check_scan_hints(L);
  } else if (collector_case(L, argv[1], "indexed_")) {
    check_indexed_loops(L);
  } else if (collector_case(L, argv[1], "native_append_")) {
    check_native_append(L, 0);
  } else if (collector_case(L, argv[1], "native_owner_")) {
    check_native_append(L, 1);
  } else if (strcmp(argv[1], "native_callbacks") == 0) {
    check_native_callbacks(L);
  } else if (strcmp(argv[1], "native_capture_race") == 0) {
    check_native_capture_race(L, 0);
  } else if (collector_case(L, argv[1], "native_capture_reads_")) {
    check_native_capture_values(L);
    check_native_capture_race(L, 1);
    check_native_capture_race(L, 2);
    check_native_capture_race(L, 3);
  } else if (strcmp(argv[1], "native_calls") == 0) {
    check_native_calls(L);
    check_native_argument_values(L, 1);
    check_native_argument_values(L, 0);
    check_native_userdata_prefix(L);
  } else if (collector_case(L, argv[1], "lua_calls_")) {
    check_first_resume_loop(L);
    check_lua_calls(L);
  } else if (collector_case(L, argv[1], "native_results_")) {
    check_native_results(L);
    check_native_string_pages(L, 0);
    check_native_string_pages(L, 1);
    check_native_string_lifetime(L);
  } else if (collector_case(L, argv[1], "native_methods_")) {
    check_native_methods(L);
    check_guarded_bindings(L);
  } else {
    require(deny_execute || strcmp(argv[1], "serial") == 0);
    check_serial(L);
    check_constant_remainders(L);
    check_integer_recurrences(L);
    check_integer_trace(L);
    check_closure_loop(L);
    check_capture_polls(L);
    check_recursive(L, deny_execute);
    check_read_scan(L, deny_execute);
  }
  lua_close(L);
  return 0;
}
