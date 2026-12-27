/* Shared checks for integer loops on the x86 and ARM emitters. */
#include "lopcodes.h"
#if defined(__linux__)
#include <unistd.h>
#endif

static LuaLoopCode scan_code;
static unsigned scan_finishes, scan_runs;

static unsigned probe_scan(LuaLoopFrame *frame) {
  unsigned words = frame->closure->p->loops->words;
  unsigned control = GETARG_A(frame->entry[words - 1]);
  lua_Integer before = ivalue(s2v(frame->base + control));
  unsigned resume = scan_code(frame);
  if (resume == words)
    scan_finishes++;
  /* A poll can hand the last iteration to the VM. Two consecutive
   * back edges prove the constructor ran even with its skip branch. */
  if (before - ivalue(s2v(frame->base + control)) >= 2)
    scan_runs++;
  return resume;
}

static void check_record_scan(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local function row(x) return {other=91,value=x} end "
                 "local rows={row(7),row(-0x80000000000000),"
                 "            row(0x7fffffffffffff),row(-3)} "
                 "local function scan(n) "
                 " local sum=0 "
                 " for i=1,n do sum=sum+rows[((i-1)&3)+1].value end "
                 " return sum end "
                 "return scan,function() "
                 " assert(scan(2048)==1536) "
                 " rows[2]=row(-5); rows[3]=row(1.5) "
                 " assert(scan(2048)==256) "
                 " rows[3]={value=10,other=2}; rows[2].value=3 "
                 " assert(scan(2048)==8704) "
                 " rows[2].value=nil; local hits=0 "
                 " setmetatable(rows[2],{__index=function(t,k) "
                 "   assert(t==rows[2] and k=='value'); hits=hits+1; return 5 "
                 " end}); collectgarbage('collect') "
                 " assert(scan(2048)==9728 and hits==512) "
                 "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  require(closure->p->loops->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied)
    require(closure->p->loops->allocation);
}

#if defined(__linux__)
typedef struct {
  lua_Alloc delegate;
  void *context, *code;
  size_t size;
} CodeAllocator;

static void *track_code(void *context, void *memory, size_t old, size_t size) {
  CodeAllocator *a = context;
  if (memory && memory == a->code) {
    require(old == a->size && size == 0);
    memset(memory, 0, old); /* the whole allocation must be writable again */
    a->code = NULL;
  }
  return a->delegate(a->context, memory, old, size);
}

static void check_code_storage(lua_State *L) {
  CodeAllocator a = {0};
  long page = sysconf(_SC_PAGESIZE);
  require(page > 0);
  a.delegate = lua_getallocf(L, &a.context);
  for (int custom = 0; custom <= 1; custom++) {
    if (custom) {
      lua_setallocf(L, track_code, &a);
      check_record_scan(L, 0);
    }
    const LClosure *closure = lua_topointer(L, 1);
    const LuaLoopSite *site = closure->p->loops;
    a.code = site->allocation;
    a.size = site->allocsize;
    require(site->entry % page == 0 && site->codesize % page == 0);
    require(a.size == site->codesize + (custom ? page - 1 : 0));
    require(site->entry >= (uintptr_t)a.code);
    require(site->entry - (uintptr_t)a.code <= a.size - site->codesize);
    /* A replacement allocator can also receive built-in allocations. */
    if (!custom)
      lua_setallocf(L, track_code, &a);
    lua_settop(L, 0);
    lua_gc(L, LUA_GCCOLLECT);
    require(a.code == NULL && G(L)->native_loop_bytes == 0);
    lua_setallocf(L, a.delegate, a.context);
  }
}
#endif

static void check_collision_scan(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_loadstring(
              L, "local keys,t=... "
                 "t[keys[1]]=false; for i=2,7 do t[keys[i]]=i end "
                 "local function scan(n) "
                 " local sum=0 "
                 " for i=0,n-1 do "
                 "  local v=t[keys[(i&7)+1]] "
                 "  if v then sum=sum+v elseif v==false then sum=sum+1 "
                 "  else sum=sum+11 end "
                 " end return sum end "
                 "return scan,function() "
                 " assert(scan(2048)==39*256) "
                 " local hits=0 "
                 " setmetatable(t,{__index=function(self,k) "
                 "   assert(self==t and k==keys[8]); hits=hits+1; return 12 "
                 " end}) "
                 " assert(scan(2048)==40*256 and hits==256) "
                 " setmetatable(t,nil); t[keys[6]]=nil "
                 " collectgarbage('collect') "
                 " assert(scan(2048)==44*256) "
                 " t[keys[6]]=60; assert(scan(2048)==93*256) "
                 " t[keys[1]]=19; assert(scan(2048)==111*256) "
                 "end") == LUA_OK);
  /* The first bucket starts with false and has four integer hits behind
   * it, forcing the last hit through general dispatch. The other bucket
   * has two hits and a miss within the probe limit. */
  lua_createtable(L, 8, 0);
  for (int i = 1, candidate = 0; i <= 8; ++candidate) {
    require(candidate < 4096);
    lua_pushfstring(L, "collision-%d", candidate);
    if ((tsvalue(s2v(L->top.p - 1))->hash & 7u) == (unsigned)(i > 5))
      lua_rawseti(L, 2, i++);
    else
      lua_pop(L, 1);
  }
  lua_createtable(L, 0, 8);
  lua_call(L, 2, 2);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  require(closure->p->loops->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied)
    require(closure->p->loops->allocation);
}

static void check_index_pair(lua_State *L, int denied) {
  lua_settop(L, 0);
  /* The first branch jumps straight to the second GETTABLE. On the other
   * edge the second destination aliases the key from the first lookup. */
  require(
      luaL_dostring(
          L,
          "local keys={'a',3,'b',1} "
          "local values={5,7,9}; values.b=3 "
          "local function scan(n) "
          " local t,k=values,keys; local s=0 "
          " for i=0,n-1 do "
          "  local j=(i&3)+1 "
          "  s=s+t[j==1 and 2 or k[j]] "
          " end return s end "
          "return scan,function() "
          " assert(scan(2048)==24*512) "
          " local first,second=0,0 "
          " keys[2]=nil; values.b=nil "
          " setmetatable(keys,{__index=function(t,k) "
          "   assert(t==keys and k==2); first=first+1; return 1 end}) "
          " setmetatable(values,{__index=function(t,k) "
          "   assert(t==values and k=='b'); second=second+1; return 11 end}) "
          " assert(scan(2048)==28*512 and first==512 and second==512) "
          "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  require(closure->p->loops->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied)
    require(closure->p->loops->allocation);
}

/* Exercise both sides of a dependent read with a dynamic first key.
 * The second lookup can leave the loop with a non-integer, non-string
 * key. Its metamethod changes what the next iteration will read. */
static void check_pair_dispatch(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local keys={1, [0]='x', name=2} "
                 "local values={3,5,x=7} "
                 "local function scan(n,k) "
                 " local a,b=keys,values; local sum=0 "
                 " for i=1,n do sum=sum+(b[a[k]] & 15) end "
                 " return sum end "
                 "return scan,function() "
                 " assert(scan(2048,1)==3*2048) "
                 " assert(scan(2048,'name')==5*2048) "
                 " assert(scan(2048,0)==7*2048) "
                 " local hits=0; keys[1]=false "
                 " setmetatable(values,{__index=function(t,k) "
                 "   assert(t==values and k==false); hits=hits+1 "
                 "   keys[1]='x'; collectgarbage('collect'); return 11 end}) "
                 " assert(scan(2048,1)==11+7*2047 and hits==1) "
                 " keys.name=0; values[0]=13 "
                 " assert(scan(2048,'name')==13*2048) "
                 " keys.name=nil "
                 " setmetatable(keys,{__index=function(t,k) "
                 "   assert(t==keys and k=='name'); hits=hits+1 "
                 "   return coroutine.yield('missing') end}) "
                 " local co=coroutine.create(scan) "
                 " local ok,v=coroutine.resume(co,2048,'name') "
                 " assert(ok and v=='missing' and hits==2) "
                 " keys.name=1; values.x=9; collectgarbage('collect') "
                 " ok,v=coroutine.resume(co,'x') "
                 " assert(ok and v==9+3*2047 and hits==2) "
                 "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  require(closure->p->loops->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied)
    require(closure->p->loops->allocation);
}

static void check_scan_arithmetic(lua_State *L, int denied) {
  lua_settop(L, 0);
  /* The product wraps to 2 on the third row. The even path jumps to
   * the final add, bypassing the multiplication on the odd path. */
  require(
      luaL_dostring(L, "local data={1,-5,0x5555555555555556,0x100000002} "
                       "local function scan(n,weight) "
                       " local t=data; local s=17 "
                       " for i=0,n-1 do "
                       "  local v=t[(i&3)+1] "
                       "  local a=v*3+i; local b=a-weight; local c=a~b "
                       "  s=(s+(c|v))&65535 "
                       "  s=s+((i&1)==0 and 5 or v*3+i) "
                       " end return s end "
                       "return scan,function() "
                       " local hits=0 "
                       " local weight=setmetatable({},{__sub=function(a,b) "
                       "   hits=hits+1; return a-7 end}) "
                       " assert(scan(2048,7)==12884931089) "
                       " assert(scan(2048,7.0)==12884931089) "
                       " assert(scan(2048,weight)==12884931089 and hits==2048) "
                       " assert(scan(2048,7)==12884931089) "
                       "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  require(closure->p->loops->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied)
    require(closure->p->loops->allocation);
}

/* Compare immediate shifts with variable shifts in the interpreter.
 * Include the register boundary on ARMhf and Lua's zero result at 64. */
static void check_record_construction(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local function build(t,x,n) "
                 " for i=1,n do if i%5~=0 then "
                 "   t[i]={a=x>>1,b=x>>31,c=x>>32,d=x>>33,e=x>>63,f=x>>64,"
                 "         g=x<<1,h=x<<31,j=x<<32,k=x<<33,l=x<<63,m=x<<65,"
                 "         mask=(i>>0)&7} "
                 " end end end "
                 "local function run() "
                 " local x,t=-0x1234567887654321,{} "
                 " build(t,x,512) "
                 " collectgarbage('collect') "
                 " for i=1,512 do local r=t[i] "
                 "  if i%5==0 then assert(r==nil) else "
                 "   assert(r.mask==i%8) "
                 "   for key,n in pairs{a=1,b=31,c=32,d=33,e=63,f=64,"
                 "                      g=-1,h=-31,j=-32,k=-33,l=-63,m=-65} "
                 "   do assert(r[key]==x>>n) end "
                 "  end "
                 " end end "
                 "return build,run,function() "
                 " local shifts,writes=0,0 "
                 " local function count(_,n) shifts=shifts+1 return n end "
                 " local x=setmetatable({},{__shr=count,__shl=count}) "
                 " local t=setmetatable({},{__newindex=function(_,i,r) "
                 "  assert(r.a==1 and r.j==32 and r.mask==i%8) "
                 "  writes=writes+1 end}) "
                 " build(t,x,100); assert(shifts==12*80 and writes==80) "
                 "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  LuaLoopSite *site = closure->p->loops;
  lua_pushvalue(L, 2);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied) {
    uintptr_t entry = site->entry;
    require(site->allocation && entry > LUA_LOOP_UNAVAILABLE);
    scan_code = (LuaLoopCode)entry;
    scan_runs = 0;
    site->entry = (uintptr_t)probe_scan;
    lua_pushvalue(L, 2);
    require(lua_pcall(L, 0, 0, 0) == LUA_OK);
    site->entry = entry;
    require(scan_runs > 0);
  } else
    require(!site->allocation);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
}

/* The chunk leaves a scan and its driver on the stack. */
static void run_capture_check(lua_State *L, int denied) {
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  LuaLoopSite *site = closure->p->loops;
  require(site->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  if (!denied)
    require(site->allocation);
}

/* The paired lookup must not keep either weak value alive across GC. */
static void check_weak_pair(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(L, "local keys={1,'name'} "
                           "local values=setmetatable({},{__mode='v'}) "
                           "local function scan(n) "
                           " local k,t=keys,values; local sum=0 "
                           " for i=0,n-1 do "
                           "  local row=t[k[(i&1)+1]] "
                           "  if row then sum=sum+row.x end "
                           " end return sum end "
                           "return scan,function() "
                           " local a,b={x=2},{x=5}; values[1],values.name=a,b "
                           " assert(scan(2048)==7*1024) "
                           " a=nil; collectgarbage('collect') "
                           " assert(scan(2048)==5*1024 and values.name==b) "
                           " b=nil; collectgarbage('collect') "
                           " assert(scan(2048)==0) "
                           "end") == LUA_OK);
  run_capture_check(L, denied);
}

/* A proxy can switch targets or start calling Lua between reads. */
static void check_proxy_scan(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local marker,key={},'x' "
                 "local mt={__index={x=marker}} "
                 "local proxy=setmetatable({},mt) "
                 "local function scan(n) "
                 " local t,k,m=proxy,key,marker; local hits=0 "
                 " for i=1,n do "
                 "  if t.x==m and t[k]==m then hits=hits+(i&1) end "
                 " end return hits end "
                 "return scan,function() "
                 " assert(scan(2048)==1024) "
                 " mt.__index.x=false; assert(scan(512)==0) "
                 " local calls=0 "
                 " local other=setmetatable({},{__eq=function(a,b) "
                 "  calls=calls+1; return b==marker end}) "
                 " mt.__index={x=other} "
                 " assert(scan(512)==256 and calls==1024) "
                 " mt.__index=function(t,k) "
                 "  assert(t==proxy and k==key); coroutine.yield(k); return marker end "
                 " local co=coroutine.create(scan) "
                 " local ok,k=coroutine.resume(co,513); assert(ok and k==key) "
                 " mt.__index={x=marker}; collectgarbage('collect') "
                 " local done,n=coroutine.resume(co); assert(done and n==257) "
                 " proxy.x=false; assert(scan(512)==0) "
                 "end") == LUA_OK);
  run_capture_check(L, denied);
}

/* Replace a shared hash value across both compact integer boundaries.
 * The ordinary loop and the bitwise scan must discard revision bits and
 * follow the live slot through a resize, a wide value and deletion. */
static void check_compact_capture(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local t={}; t.x=1 "
                 "local function sum(n) local s=0 "
                 " for i=1,n do s=s+t.x end return s end "
                 "local function scan(n) local s=0 "
                 " for i=1,n do s=s+t.x+(i&1) end return s end "
                 "return sum,scan,function() "
                 " local function check(x) "
                 "  assert(sum(513)==513*x and scan(513)==513*x+257) end "
                 " local limit=1<<44 "
                 " for _,x in ipairs{0,-1,-limit,limit-1,limit,-limit-1,"
                 "                   math.mininteger,math.maxinteger,1.5,-37} do "
                 "  t.x=x; check(x) end "
                 " for i=1,24 do t['k'..i]=i end "
                 " t.x=-limit; collectgarbage('collect'); check(-limit) "
                 " local hits=0; t.x=nil "
                 " setmetatable(t,{__index=function() hits=hits+1; return 3 end}) "
                 " check(3); assert(hits==1026) "
                 " t.x=8; check(8); assert(hits==1026) "
                 "end") == LUA_OK);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 3));
  luaA_sharevalue(L, s2v(L->top.p - 2));
  luaX_unlockstate(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  for (int i = 1; i <= 2; i++) {
    const LClosure *closure = lua_topointer(L, i);
    require(closure && closure->p->sizeloops == 1);
    if (!denied)
      require(closure->p->loops->allocation);
  }
}

/* Two captures with the same name must observe independent bindings.
 * A third one exercises the ordinary read after both slots are occupied. */
static void check_captured_names(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L,
              "local a,b,c={value=3},{},{value=1}; b.value=5 "
              "local function scan(n) "
              " local sum=0 "
              " for i=1,n do sum=sum+(a.value & 7)+b.value+c.value end "
              " return sum end "
              "return scan,function() "
              " assert(scan(2048)==9*2048) "
              " a,b=b,a; b.value=9; c.value=2 "
              " assert(scan(2048)==16*2048) "
              " local hits=0; a.value=nil "
              " setmetatable(a,{__index=function(t,k) "
              "   assert(t==a and k=='value'); hits=hits+1 "
              "   if hits==1 then b={value=4}; collectgarbage('collect') end "
              "   return 10 end}) "
              " assert(scan(128)==8*128 and hits==128) "
              "end") == LUA_OK);
  run_capture_check(L, denied);
}

/* A false field is present. A deleted one can yield from __index,
 * change both receivers and resume in the middle of the iteration. */
static void check_capture_resume(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local flat,row={},{prefix=5,value=-3}; flat.value=false "
                 "local function scan(n) "
                 " local sum=0 "
                 " for i=1,n do "
                 "  if flat.value then sum=sum+1 end "
                 "  sum=sum+row.value+(i&1) "
                 " end return sum end "
                 "return scan,function() "
                 " assert(scan(2048)==-5120) "
                 " flat.value=true; row.value=1.5 "
                 " assert(scan(2048)==6144) "
                 " local hits=0; flat.value=nil "
                 " setmetatable(flat,{__index=function(t,k) "
                 "  assert(t==flat and k=='value'); hits=hits+1 "
                 "  return coroutine.yield('missing') end}) "
                 " local co=coroutine.create(scan) "
                 " local ok,v=coroutine.resume(co,2048) "
                 " assert(ok and v=='missing' and hits==1) "
                 " flat={value=false}; row={value=4} "
                 " collectgarbage('collect') "
                 " ok,v=coroutine.resume(co,true) "
                 " assert(ok and v==9217 and hits==1) "
                 "end") == LUA_OK);
  run_capture_check(L, denied);
}

/* Exercise both edges of all four signed immediate comparisons. The
 * assertion must observe a changed builtin even for a truthy argument. */
static void check_scan_bounds(lua_State *L, int denied) {
  lua_settop(L, 0);
  require(luaL_dostring(
              L, "local env={assert=assert} "
                 "local values={math.mininteger,-1,1,math.maxinteger} "
                 "local function scan(n,flag) "
                 " local t,check=values,env.assert "
                 " local sum=0 "
                 " for i=0,n-1 do "
                 "  local v=t[(i&3)+1] "
                 "  check(flag) "
                 "  if v < -1 then sum=sum+1 end "
                 "  if v <= -1 then sum=sum+2 end "
                 "  if v > 1 then sum=sum+4 end "
                 "  if v >= 1 then sum=sum+8 end "
                 " end "
                 " return sum "
                 "end "
                 "return scan,function() "
                 " assert(scan(2048,0)==25*512) "
                 " assert(scan(2048,'')==25*512) "
                 "end,function() "
                 " assert(not pcall(scan,1,false) and not pcall(scan,1,nil)) "
                 " env.assert=string.len "
                 " assert(not pcall(scan,1,true)) "
                 " local hits=0 "
                 " env.assert=function(x) assert(x==nil); hits=hits+1 "
                 "  if hits==1 then coroutine.yield('rebound') end end "
                 " local co=coroutine.create(scan) "
                 " local ok,v=coroutine.resume(co,16,nil) "
                 " assert(ok and v=='rebound' and hits==1) "
                 " ok,v=coroutine.resume(co) "
                 " assert(ok and v==100 and hits==16) "
                 " env.assert=assert "
                 " values[1]=-0.5 "
                 " assert(scan(4,true)==22) "
                 " local function compare() hits=hits+1; return false end "
                 " values[1]=setmetatable({},{__lt=compare,__le=compare}) "
                 " assert(scan(4,true)==22 and hits==20) "
                 "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  LuaLoopSite *site = closure->p->loops;
  require(site->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 3));
  luaX_unlockstate(L);
  lua_pushvalue(L, 2);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  uintptr_t entry = site->entry;
  if (!denied)
    require(site->allocation && entry > LUA_LOOP_UNAVAILABLE);
  if (entry > LUA_LOOP_UNAVAILABLE) {
    scan_code = (LuaLoopCode)entry;
    scan_runs = 0;
    site->entry = (uintptr_t)probe_scan;
    lua_pushvalue(L, 2);
    require(lua_pcall(L, 0, 0, 0) == LUA_OK);
    site->entry = entry;
    require(scan_runs > 0);
  }
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
}

static void check_read_scan(lua_State *L, int denied) {
  check_scan_bounds(L, denied);
  check_proxy_scan(L, denied);
  check_compact_capture(L, denied);
  check_captured_names(L, denied);
  check_capture_resume(L, denied);
  check_record_construction(L, denied);
  check_record_scan(L, denied);
#if defined(__linux__)
  if (!denied)
    check_code_storage(L);
#endif
  check_collision_scan(L, denied);
  check_index_pair(L, denied);
  check_pair_dispatch(L, denied);
  check_weak_pair(L, denied);
  check_scan_arithmetic(L, denied);
  lua_settop(L, 0);
  /* The ninth field exceeds the ARM emitter's eight capture hints. */
  require(luaL_dostring(L, "local t={a=1,b=2,c=3,d=4,e=5,f=6,g=7,h=8,i=9} "
                           "return function(n) local s=0 for j=1,n do "
                           " s=s+t.a+t.b+t.c+t.d+t.e+t.f+t.g+t.h+t.i "
                           "end return s end") == LUA_OK);
  const LClosure *many = lua_topointer(L, 1);
  require(many && many->p->sizeloops == 1);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 1));
  luaX_unlockstate(L);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, 2048);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 45 * 2048);
  if (!denied)
    require(many->p->loops->allocation);
  lua_settop(L, 0);
  /* The first two captures use the same name in a flat hash and a record.
   * Include overflow keys in both sets and revisit the original key. */
  require(
      luaL_dostring(
          L, "local t,u={},{x={p=4}}; t.x={p=1}; t.y=2; t.z=3; "
             "local a,b={x=5,y=6},{x=7,y=8}; local c={z=9,w=10,v=11}; "
             "return function(n) local s=0; local a,b,c=a,b,c; "
             " for j=1,n do "
             "  s=s+t.x.p+u.x.p+t.y+t.z+t.x.p+a.x+a.y+b.x+b.y+c.z+c.w+c.v+(a.x "
             "& 7) "
             " end return s end") == LUA_OK);
  const LClosure *mixed = lua_topointer(L, 1);
  require(mixed && mixed->p->sizeloops == 1);
  require(mixed->p->loops->flags == LUA_LOOP_READ);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 1));
  luaX_unlockstate(L);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, 2048);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 72 * 2048);
  if (!denied)
    require(mixed->p->loops->allocation);
  lua_settop(L, 0);
  /* Both edges of the last comparison are beyond the old mask width.
   * The second lookup overwrites its receiver even when a key is absent. */
  require(luaL_dostring(
              L,
              "local keys={'positive','negative','empty'} "
              "local values={positive=4,negative=-3} "
              "local function scan(n) "
              " local total=0 "
              " for i=1,n do "
              "  local v=values[keys[(i-1)%3+1]] "
              "  assert(i<=n and n>=i) "
              "  if v then "
              "   if v==-3 then total=total-1 else total=total+v end "
              "   assert(v%2==0 or v==-3) "
              "  else total=total+7 end "
              "  total=total+1+2+3+4+5+6+7+8+9+10 "
              "  if total%2==0 then total=total+2 end "
              " end return total "
              "end "
              "return scan, values, keys, function() "
              " for j=1,64 do assert(scan(6)==356) end "
              "end, function() "
              " local original,hits=assert,0 "
              " assert=function(v) hits=hits+1 return original(v) end "
              " local sum=scan(3) "
              " assert=original "
              " assert(sum==175 and hits==5) "
              " values.positive=3 "
              " local ok,msg=pcall(scan,1) "
              " assert(not ok and msg:find('assertion failed')) "
              " values.positive=4.0 "
              " setmetatable(values,{__index=function(t,k) "
              "   assert(t==values and k=='empty') hits=hits+1 return 2 end}) "
              " assert(scan(3)==172 and hits==6) "
              " keys[1]='negative' "
              " assert(scan(1)==56) "
              "end") == LUA_OK);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  LuaLoopSite *site = closure->p->loops;
  require(site->flags == LUA_LOOP_READ && site->words > 64);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 4));
  luaA_sharevalue(L, s2v(L->top.p - 3));
  luaX_unlockstate(L);
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushvalue(L, 4);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  uintptr_t entry = site->entry;
  if (denied) {
    require(!site->allocation);
#if LUA_PORTABLE_INTEGER_LOOPS
    require(entry == (uintptr_t)luaJ_readloop);
#else
    require(entry == LUA_LOOP_UNAVAILABLE);
#endif
  } else {
    require(site->codesize && site->allocation && entry > LUA_LOOP_UNAVAILABLE);
  }
  /* A complete return distinguishes a scan from one that falls back to
   * the interpreter on every successful assertion. */
  if (entry > LUA_LOOP_UNAVAILABLE) {
    scan_code = (LuaLoopCode)entry;
    scan_finishes = 0;
    site->entry = (uintptr_t)probe_scan;
    lua_pushvalue(L, 4);
    require(lua_pcall(L, 0, 0, 0) == LUA_OK);
    require(scan_finishes > 0);
    site->entry = entry;
  }
  lua_pushvalue(L, 5);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  lua_settop(L, 0);
}
