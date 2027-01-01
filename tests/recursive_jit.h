/* Included by both the ARM diagnostics and the native Linux tests. */
#include "lgc.h"
#include "ljit.h"
#include "lopcodes.h"
#include "lscheduler.h"
#include "ltable.h"

typedef struct {
  LuaLoopSite *site;
  uintptr_t code;
  unsigned completed, nested_exit, cached, retained;
  unsigned batched, contiguous, batch_exit, mixed, prebound, skipped, seeded;
} RecursiveProbe;

enum { recursive_sites = 5 };
static RecursiveProbe recursion[recursive_sites];

/* Walk build(n)'s result after publication. Every row, including the leaf,
 * must be a distinct live young slot. */
static void check_young_chain(lua_State *L, Table *row, size_t count) {
  while (count--) {
    require(row && row->sharing == (uintptr_t)L && !row->metatable);
    require(row->inline_bytes == 4 * sizeof(Value));
    LuaAllocBlock *block = (LuaAllocBlock *)row - 1;
    LuaAllocPage *page = luaMP_page(block);
    require(luaMP_taskprivate(page) && luaMP_rowowner(page) == L);
    unsigned slot = luaMP_slotindex(page, block);
    require(slot < page->virgin && page->virgin <= page->capacity);
    require(luaMP_slotblock(page, slot) == block);
    uint64_t bit = UINT64_C(1) << (slot % 64);
    require((page->trace_slots[slot / 64] & bit) != 0);
    require((luaMP_taskbits(page)->young[slot / 64] & bit) != 0);
    Table *next = NULL;
    for (unsigned i = 0; i < 4; ++i) {
      if (luaH_recordtag(row->arraydata, i) == ctb(LUA_VTABLE)) {
        require(!next);
        next = (Table *)luaH_inlinerecordvalues(row)[i].gc;
      }
    }
    if (next)
      require((luaC_tablestate(row) & NURSERY_TASK_EDGES) != 0);
    row = next;
  }
  require(!row);
}

/* With a single worker, interpose only at entry. More ticks than the entire
 * forward body and a return in the original frame prove that the generated
 * code completed at least one recursive call, including its continuation. */
static unsigned probe_recursive(lua_State *L, StkId base,
                                LuaRecursiveFrame *frame) {
  LClosure *closure = frame->closure;
  LuaLoopSite *site = closure->p->loops;
  RecursiveProbe *probe = recursion;
  while (probe < recursion + recursive_sites && probe->site != site)
    probe++;
  require(probe < recursion + recursive_sites);
  CallInfo *root = L->ci;
  unsigned ticks = L->poll_remaining;
  const LuaTaskHeap *heap = &L->task_owner->heap;
  size_t before = heap->nursery_bytes;
  unsigned roots = heap->root_count;
  if (frame->batch.page) {
    require(!L->task_mark_scan && L->task_nursery == LUA_NURSERY_OPEN);
    require(frame->batch.count == 0 && frame->batch.limit > 0);
    require(luaMP_rowowner(frame->batch.page) == L);
    require(frame->batch.retained == closure->p->records->keys);
    probe->prebound++;
  }
  if (probe == &recursion[1] && frame->layout[0] && frame->layout[1]) {
    Table *row = hvalue(s2v(base));
    LuaRecordShape keys = luaH_recordshape(row->node);
    for (unsigned k = 0; k < 2; ++k) {
      require(frame->layout[k] == row->node);
      require(frame->index[k] < luaH_recordcount(keys));
      require(luaH_recordname(keys, frame->index[k]) ==
              tsvalue(&closure->p->k[k]));
    }
    probe->seeded++;
  }
  unsigned pc = ((LuaRecursiveCode)probe->code)(L, base, frame);
  require(pc < site->words && ticks >= L->poll_remaining);
  require(root == L->ci);
  if (frame->batch.retained)
    probe->retained++;
  if (probe == &recursion[4] && frame->batch.page && frame->cursor == root &&
      GET_OPCODE(closure->p->code[pc]) == OP_RETURN1 &&
      ivalue(s2v(base)) == 0) {
    require(frame->batch.count == 0 && heap->nursery_bytes == before);
    require(heap->root_count == roots);
    probe->skipped++;
  }
  /* build(n) produces exactly n+1 four-field records. Count the slots
   * already charged and the pending suffix before the VM takes over. */
  if (probe == recursion && frame->batch.page && frame->batch.count > 0) {
    size_t size = sizeof(Table) + 4 * sizeof(Value);
    size_t bytes = heap->nursery_bytes + frame->batch.count * size;
    require(frame->batch.size == size &&
            frame->batch.count < frame->batch.limit);
    require(bytes < heap->nursery_limit);
    if (frame->cursor != root)
      probe->batch_exit++;
    else if (GET_OPCODE(closure->p->code[pc]) == OP_RETURN1) {
      size_t count = (size_t)ivalue(s2v(base)) + 1;
      require(bytes - before == count * size);
      StkId result = base + GETARG_A(closure->p->code[pc]);
      require(ttistable(s2v(result)));
      LuaAllocPage *page = frame->batch.page;
      unsigned used = page->used;
      unsigned end = page->virgin;
      unsigned pending = frame->batch.count;
      if (frame->batch.cursor) {
        end += pending;
        require(end <= page->capacity);
        require(frame->batch.cursor == luaMP_slotblock(page, end));
        for (unsigned i = page->virgin; i < end; ++i) {
          uint64_t bit = UINT64_C(1) << (i % 64);
          require(!(page->trace_slots[i / 64] & bit));
          require(!(luaMP_taskbits(page)->young[i / 64] & bit));
        }
        probe->contiguous++;
      }
      luaC_endtablebatch(L, &frame->batch);
      require(!frame->batch.page && !frame->batch.cursor);
      require(heap->nursery_bytes == bytes && page->used == used + pending);
      require(page->virgin == end);
      if (end < page->capacity) {
        uint64_t bit = UINT64_C(1) << (end % 64);
        require(!(page->trace_slots[end / 64] & bit));
        require(!(luaMP_taskbits(page)->young[end / 64] & bit));
      }
      check_young_chain(L, hvalue(s2v(result)), count);
      probe->batched++;
    }
  }
  if (!LUA_RECURSIVE_FIELD_HINTS) {
    for (unsigned k = 0; k < LUA_RECURSIVE_HINTS; ++k)
      require(frame->layout[k] == NULL && frame->index[k] == 0);
  }
  else if (frame->layout[0] && frame->layout[1])
    probe->cached++;
  if (root != frame->cursor)
    probe->nested_exit++;
  else if (GET_OPCODE(closure->p->code[pc]) == OP_RETURN1 &&
           ticks - L->poll_remaining > site->words) {
    probe->completed++;
    if (probe == &recursion[4] && !ttisnumber(s2v(base + 1)))
      probe->mixed++;
  }
  return pc;
}

/* Exercise every tag position, including the last packed ARMhf slot.
 * The same source register alternates between numbers and barrier cases. */
static void check_record_fields(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(L, "local function fill(n,v) "
                           " local row={a=n,b=n+1,c=n+2,d=v} "
                           " if n>0 then local sub=fill(n-1,v) end "
                           " return row end "
                           "local function shifted(v) return {d=v,c=1,b=2,a=3} end "
                           "local function read(row,n) "
                           " local v=row.d "
                           " if n>0 then v=read(row,n-1) end "
                           " return v end "
                           "local function selectfield(r,take) "
                           " if take then local first=r.a end "
                           " if r.b then r=r.next end "
                           " if not r.c then return r.a end "
                           " return r.c+selectfield(r.next,take) end "
                           "local function across(r,child) "
                           " local a=r.a "
                           " if child then local v=across(child,nil) end "
                           " return r.len end "
                           "local function build(n,v,replace) "
                           " local row={a=v+1} "
                           " local b=v+2 if replace then b=replace end "
                           " row.b=b "
                           " if n>0 then row.next=build(n-1,v,replace) end "
                           " return row end "
                           "local leaf={a=3,b=false,c=nil} "
                           "local head={a=1,b=false,c=2,next=leaf} "
                           "collectgarbage('collect') "
                           "for i=1,100 do assert(read(fill(4,i),4)==i) "
                           " assert(read(shifted(-i),4)==-i) "
                           " assert(selectfield(head,true)==5) "
                           " assert(across(leaf,leaf)==nil) "
                           " assert(build(2,i,false).next.b==i+2) end "
                           "return fill,read,selectfield,"
                           "across,build") == LUA_OK);
  for (int i = 1; i <= 5; ++i) {
    const LClosure *f = lua_topointer(L, i);
    LuaLoopSite *site = f->p->loops;
    require(site && site->flags == LUA_CALL_RECURSIVE);
    if (denied)
      require(site->entry == LUA_LOOP_UNAVAILABLE);
    else
      require(site->codesize && site->entry > LUA_LOOP_UNAVAILABLE);
  }
  require(luaL_loadstring(
              L, "local fill,read,selectfield,across,build=... "
                 /* A skipped read and a receiver overwritten by its own
                  * field must both retain the non-table error path. */
                 "assert(not pcall(selectfield,42,false)) "
                 "assert(not pcall(selectfield,{b=0,next=false},true)) "
                 "assert(selectfield({b='',next={a=7}},true)==7) "
                 /* String indexing uses __index before the self call.
                  * Its continuation cannot assume r was a table. */
                 "assert(across('abc',{})==string.len) "
                 "local marker={} "
                 "local t=build(2,1.25,marker) "
                 "collectgarbage('collect') "
                 "assert(t.a==2.25 and t.next.b==marker) "
                 "assert(build(0,math.maxinteger,false).a==math.mininteger) "
                 "local adds=0 "
                 "local operand=setmetatable({},{__add=function() "
                 " adds=adds+1 return marker end}) "
                 "t=build(1,operand,false) "
                 "assert(t.a==marker and t.next.b==marker and adds==4) "
                 "assert(read({d='single'},4)=='single') "
                 "assert(read({d=11,b=22,c=33,a=44},4)==11) "
                 "assert(read({a=11,b=22,c=33,x=44},4)==nil) "
                 "collectgarbage('collect') "
                 "for _,v in ipairs{math.maxinteger,1.25,math.mininteger,"
                 "                  false,assert,{},'string',-3.5} do "
                 " local row=fill(4,v) "
                 " assert(row.a==4 and row.b==5 and row.c==6 and row.d==v) "
                 " assert(read(row,4)==v) "
                 "end "
                 "local row=fill(4,nil) "
                 "assert(read(row,4)==nil) "
                 "local hits=0 "
                 "setmetatable(row,{__index=function(t,k) "
                 " assert(t==row and k=='d') hits=hits+1 return hits end}) "
                 "assert(read(row,4)==5 and hits==5)") == LUA_OK);
  lua_insert(L, 1);
  require(lua_pcall(L, 5, 0, 0) == LUA_OK);
  lua_settop(L, 0);
}

/* A branch into the middle of the expression must retain its entry.
 * The final floating constant must see the wrapped integer product. */
static void check_arithmetic_chains(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(L, "local function chain(n,x,y) "
                           " if n>0 then local sub=chain(n-1,x,y) end "
                           " return ((x+y)*3-500)*5+1000-1 end "
                           "local function join(n,x,take) "
                           " if take then x=x*2 end "
                           " x=x+1 "
                           " if n>0 then local sub=join(n-1,x,take) end "
                           " return x*2+1.5 end "
                           "local function wide(n,x) "
                           " if n>0 then local sub=wide(n-1,x) end "
                           " return (x*(-2147483648)+2147483647)"
                           "        *4294967297-2147483649 end "
                           "collectgarbage('collect') "
                           "for i=1,100 do "
                           " assert(chain(3,i,1)==15*(i+1)-1501) "
                           " wide(3,i) "
                           " assert(join(3,i,true)==4*i+3.5) end "
                           "return chain,join,wide") == LUA_OK);
  for (int i = 1; i <= 3; ++i) {
    const LClosure *f = lua_topointer(L, i);
    LuaLoopSite *site = f->p->loops;
    require(site && site->flags == LUA_CALL_RECURSIVE);
    require(denied ? site->entry == LUA_LOOP_UNAVAILABLE
                   : site->entry > LUA_LOOP_UNAVAILABLE);
  }
  require(luaL_loadstring(
              L,
              "local chain,join,wide=... "
              "for _,x in ipairs{math.maxinteger,math.mininteger,0,1.25,"
              "                   0x1.0000000000001p53} do "
              " for _,y in ipairs{1,-0.75} do "
              "  local expected=((x+y)*3-500)*5+1000-1 "
              "  local got=chain(3,x,y) "
              "  assert(got==expected and math.type(got)==math.type(expected)) "
              " end "
              " local expected=(x*(-2147483648)+2147483647)"
              "                *4294967297-2147483649 "
              " assert(wide(3,x)==expected) end "
              "assert(join(2,7,false)==17.5) "
              "assert(join(2,math.maxinteger,false)==1.5) "
              "local hits=0 "
              "local x=setmetatable({},{__add=function() "
              " hits=hits+1 return 2 end}) "
              "assert(chain(3,x,4)==-1471 and hits==4) "
              "assert(not pcall(chain,2,1,false))") == LUA_OK);
  lua_insert(L, 1);
  require(lua_pcall(L, 3, 0, 0) == LUA_OK);
  lua_settop(L, 0);
}

/* Compare the live Lua stack at each poll with an interpreted run. The
 * two recursive call sites have continuations of different lengths.
 * The arithmetic chain after the second return still costs three ticks. */
typedef struct {
  const Instruction *pc[12];
  unsigned depth, remaining, interval;
} RecursivePoll;

static LuaRecursiveCode poll_entry;
static unsigned tight_returns, parent_returns, parent_exits;

static unsigned probe_recursive_poll(lua_State *L, StkId base,
                                     LuaRecursiveFrame *frame) {
  const Proto *p = frame->closure->p;
  unsigned before = L->poll_remaining;
  int resumed = frame->cursor != L->ci;
  unsigned pc = poll_entry(L, base, frame);
  require(pc < (unsigned)p->sizecode);
  require(L->poll_remaining > 0 && L->poll_remaining <= before);
  if (resumed) {
    if (frame->cursor != L->ci)
      ++parent_exits;
    else if (GET_OPCODE(p->code[pc]) == OP_RETURN1)
      ++parent_returns;
  }
  if (frame->cursor == L->ci && GET_OPCODE(p->code[pc]) == OP_RETURN1 &&
      before - L->poll_remaining > (unsigned)p->sizecode &&
      L->poll_remaining < (unsigned)p->sizecode / 2)
    ++tight_returns;
  return pc;
}

static void save_recursive_poll(lua_State *L, void *context) {
  RecursivePoll *sample = context;
  if (sample->interval) {
    L->poll_remaining = sample->interval;
    sample->interval = 0;
    return;
  }
  require(sample->depth == 0);
  for (CallInfo *ci = L->ci; isLua(ci); ci = ci->previous) {
    require(sample->depth < 12);
    sample->pc[sample->depth++] = ci->u.l.savedpc;
  }
}

static RecursivePoll run_recursive_poll(lua_State *L, unsigned ticks,
                                        unsigned interval) {
  RecursivePoll sample = {.interval = interval};
  lua_pushvalue(L, 2);
  lua_pushvalue(L, 1);
  L->state_poll = save_recursive_poll;
  L->state_poll_context = &sample;
  L->poll_remaining = ticks;
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  sample.remaining = L->poll_remaining;
  L->state_poll = NULL;
  L->state_poll_context = NULL;
  require(lua_tointeger(L, -1) == 6);
  lua_pop(L, 1);
  return sample;
}

static void check_recursive_polls(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(L, "local function fib(n) "
                           " if n<=1 then return n end "
                           " return fib(n-1)+fib(n-2)+7-7 end "
                           "local function run(f) return f(5)+1 end "
                           "for i=1,100 do assert(run(fib)==6) end "
                           "assert(fib(0.5)==0.5) "
                           "local a,b=fib(5) assert(a==5 and b==nil) "
                           "return fib,run") == LUA_OK);
  const LClosure *f = lua_topointer(L, 1);
  LuaLoopSite *site = f->p->loops;
  require(site && site->flags == LUA_CALL_RECURSIVE);
  uintptr_t entry = site->entry;
  require(denied ? entry == LUA_LOOP_UNAVAILABLE
                 : entry > LUA_LOOP_UNAVAILABLE);
  if (!denied)
    poll_entry = (LuaRecursiveCode)entry;
  tight_returns = parent_returns = parent_exits = 0;
  unsigned deepest = 0;
  unsigned saved = L->poll_remaining;
  /* Observe either the first poll or a second one during recovery. */
  for (unsigned pass = 0; pass < 2; ++pass) {
    unsigned interval = pass ? 30 : 0;
    for (unsigned ticks = 1; ticks <= 256; ++ticks) {
      site->entry = LUA_LOOP_UNAVAILABLE;
      RecursivePoll reference = run_recursive_poll(L, ticks, interval);
      site->entry = denied ? entry : (uintptr_t)probe_recursive_poll;
      RecursivePoll actual = run_recursive_poll(L, ticks, interval);
      require(reference.remaining == actual.remaining);
      require(reference.depth == actual.depth);
      for (unsigned i = 0; i < reference.depth; ++i)
        require(reference.pc[i] == actual.pc[i]);
      if (actual.depth > deepest)
        deepest = actual.depth;
      if (!actual.depth)
        break;
    }
  }
  site->entry = entry;
  require(deepest == 6);
  require(denied ? tight_returns == 0 : tight_returns > 0);
  require(denied ? parent_returns == 0 : parent_returns > 0);
  require(denied ? parent_exits == 0 : parent_exits > 0);
  L->poll_remaining = saved;
  lua_settop(L, 0);
}

static void check_recursive(lua_State *L, int denied) {
  check_arithmetic_chains(L, denied);
  check_recursive_polls(L, denied);
  check_record_fields(L, denied);
  LuaSchedulerConfig config = {
      .slots = 1, .carriers = 2, .native_limit = 1, .callback_limit = 1};
  LuaScheduler scheduler = {0};
  LuaScheduledTask task = {0};
  int status, results;
  lua_settop(L, 0);
  /* Active tracing suppresses native entry. Warm all bodies together
   * after completing the previous collection. */
  require(
      luaL_dostring(L, "local function build(n) "
                       " local row={number=n,kind='row',active=false} "
                       " if n>0 then row.link=build(n-1) end "
                       " return row end "
                       "local function fold(row) "
                       " if not row.link then return row.number end "
                       " return row.number+fold(row.link) end "
                       "local function wrap(n, payload) "
                       " local link={number=n, payload=payload} "
                       " local row={head=link} "
                       " if n>0 then row.more=wrap(n-1,payload) end "
                       " return row end "
                       "local current=1 "
                       "local function relay(n) "
                       " if n<=0 then return current end "
                       " local v=relay(n-1) return v end "
                       "local function attach(n,v) "
                       " if n<=0 then return v end "
                       " local row={n=n} "
                       " row.child=attach(n-1,v) "
                       " return row end "
                       "collectgarbage('collect') "
                       "for i=1,100 do "
                       " assert(fold(build(8))==36) "
                       " assert(wrap(5,nil).head.number==5) "
                       " current=i assert(relay(8)==i) "
                       " assert(attach(2,i).child.child==i) end "
                       "return build,fold,wrap,relay,attach,function() "
                       " local marker={} "
                       " for _,v in ipairs{marker,fold,false,13,-1.25} do "
                       "   local t "
                       "   for i=1,64 do t=attach(12,v) "
                       "     assert(rawequal(attach(0,v),v)) end "
                       "   collectgarbage('collect') "
                       "   for n=12,1,-1 do assert(t.n==n) t=t.child end "
                       "   assert(rawequal(t,v)) "
                       " end "
                       " for i=1,16 do "
                       "   for _,v in ipairs{math.maxinteger,marker,false,"
                       "                     math.mininteger,-3.25,17} do "
                       "     current=v assert(rawequal(relay(8),v)) "
                       "   end "
                       " end "
                       " current=nil assert(relay(8)==nil) "
                       " local chain "
                       " for i=1,100 do chain=wrap(12,fold) end "
                       " local empty=wrap(2,nil) "
                       " assert(rawget(empty.more.head,'payload')==nil) "
                       " local mixed={number=1} "
                       " for i=2,24 do "
                       "   if i%2==0 then mixed={link=mixed,number=i} "
                       "   else mixed={number=i,link=mixed} end "
                       " end "
                       " assert(fold(mixed)==300) "
                       " mixed.link.number=1.5 "
                       " assert(fold(mixed)==278.5) "
                       " local function single(n) "
                       "   local t={v=n} "
                       "   if n>0 then t.v=single(n-1) end "
                       "   return t end "
                       " local function pair(n) "
                       "   local t={n=n} "
                       "   if n>0 then t.v=pair(n-1) end "
                       "   return t end "
                       " local function triple(n) "
                       "   local t={n=n,x=n+1} "
                       "   if n>0 then t.v=triple(n-1) end "
                       "   return t end "
                       " local a,b,c "
                       " for i=1,100 do "
                       "   a,b,c=single(35),pair(35),triple(35) "
                       " end "
                       " collectgarbage('collect') "
                       " for i=35,0,-1 do "
                       "   assert(b.n==i and c.n==i and c.x==i+1) "
                       "   a,b,c=a.v,b.v,c.v "
                       " end "
                       " assert(a==0 and b==nil and c==nil) "
                       " local held "
                       " for i=1,900 do local t=build(19) "
                       "   assert(fold(t)==190) "
                       "   local leaf=t "
                       "   while leaf.link do leaf=leaf.link end "
                       "   assert(leaf.kind=='row' and leaf.active==false) "
                       "   assert(leaf.number==0 and rawget(leaf,'link')==nil) "
                       "   local count=0 "
                       "   for _ in pairs(leaf) do count=count+1 end "
                       "   assert(count==3) "
                       "   if i==1 then held=t end "
                       " end "
                       " collectgarbage('collect') "
                       " for i=12,0,-1 do "
                       "   assert(chain.head.number==i) "
                       "   assert(chain.head.payload==fold) "
                       "   chain=chain.more "
                       " end "
                       " assert(chain==nil) "
                       " assert(fold(held)==190) "
                       " assert(held.kind=='row' and held.active==false) "
                       " local tail=held "
                       " while tail.link do tail=tail.link end "
                       " local hits=0 "
                       " setmetatable(tail,{__index=function(t,k) "
                       "   assert(t==tail and k=='link') "
                       "   hits=hits+1 return nil end}) "
                       " assert(fold(held)==190 and hits==1) "
                       " held.extra=held.link "
                       " assert(held.extra.number==18) "
                       " local deep=build(512) "
                       " assert(fold(deep)==131328) "
                       " return held end") == LUA_OK);
  for (int i = 0; i < recursive_sites; ++i) {
    const LClosure *f = lua_topointer(L, i + 1);
    LuaLoopSite *site = f->p->loops;
    require(site && site->flags == LUA_CALL_RECURSIVE);
    if (denied) {
      require(site->entry == LUA_LOOP_UNAVAILABLE && !site->allocation);
    } else {
      require(site->codesize && site->entry > LUA_LOOP_UNAVAILABLE);
      recursion[i] = (RecursiveProbe){.site = site, .code = site->entry};
      site->entry = (uintptr_t)probe_recursive;
    }
  }
  require(luaSC_init(L, &scheduler, &config) == 0);
  lua_State *child = lua_newthread(L);
  lua_pushvalue(L, recursive_sites + 1);
  lua_xmove(L, child, 1);
  require(luaSC_submit(&scheduler, &task, child, 0) == 0);
  lua_pop(L, 1);
  luaSC_wait(&task);
  require(luaSC_collect(L, &task, &status, &results) == LUA_OK);
  require(status == LUA_OK && results == 1);
  require(luaSC_destroy(L, &scheduler) == 0);
  if (!denied) {
    require(recursion[0].retained > 0);
    require(recursion[0].prebound > 0);
    require(recursion[0].batched > 0);
    require(recursion[0].contiguous > 0);
    require(recursion[0].batch_exit > 0);
    require((recursion[1].cached > 0) == LUA_RECURSIVE_FIELD_HINTS);
    require((recursion[1].seeded > 0) == LUA_RECURSIVE_FIELD_HINTS);
    require((recursion[1].site->fields != 0) == LUA_RECURSIVE_FIELD_HINTS);
    require(recursion[2].retained > 0);
    require(recursion[4].mixed > 0);
    require(recursion[4].skipped > 0);
    for (int i = 0; i < recursive_sites; ++i) {
      recursion[i].site->entry = recursion[i].code;
      require(recursion[i].completed > 0);
      if (i < 2)
        require(recursion[i].nested_exit > 0);
    }
  }
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushvalue(L, 2);
  lua_pushvalue(L, recursive_sites + 2);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 190);
  lua_settop(L, 0);
  /* Two continuations with live values across the second call. Rebinding
   * to another instance of the same prototype must exit at the first CALL.
   * The replacement can suspend, collect and resume after that call. */
  require(
      luaL_dostring(
          L,
          "local function make(seed) "
          " local function f(n) "
          "   if n<=1 then return seed end "
          "   return f(n-1)+f(n-2) end "
          " return f,function(other) f=other end end "
          "local f,bind=make(2) "
          "for i=1,100 do assert(f(8)==68) end "
          "local g=make(3) bind(g) assert(f(8)==102) "
          "local effects=0 "
          "bind(function(n) effects=effects+1; return coroutine.yield(n) end) "
          "local co=coroutine.create(f) "
          "local ok,n=coroutine.resume(co,5) assert(ok and n==4) "
          "collectgarbage('collect') "
          "ok,n=coroutine.resume(co,7) assert(ok and n==3) "
          "ok,n=coroutine.resume(co,8) assert(ok and n==15 and effects==2) "
          "bind(f) assert(f(8)==68)") == LUA_OK);
}
