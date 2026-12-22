/* Shared checks for read loops on the x86 and ARM emitters. */
static LuaLoopCode scan_code;
static unsigned scan_finishes;

static unsigned probe_scan(LuaLoopFrame *frame) {
  unsigned resume = scan_code(frame);
  if (resume == frame->closure->p->loops->words)
    scan_finishes++;
  return resume;
}

static void check_read_scan(lua_State *L, int denied) {
  lua_settop(L, 0);
  /* The ninth field exceeds the ARM emitter's eight capture hints. */
  require(luaL_dostring(
              L, "local t={a=1,b=2,c=3,d=4,e=5,f=6,g=7,h=8,i=9} "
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
  if (!denied) require(many->p->loops->allocation);
  lua_settop(L, 0);
  /* Repeat names across different receivers and captured tables. Include
   * overflow keys in both sets and revisit the original key afterwards. */
  require(luaL_dostring(
              L, "local t,u={},{}; t.x=1; t.y=2; t.z=3; u.x=4; "
                 "local a,b={x=5,y=6},{x=7,y=8}; local c={z=9,w=10,v=11}; "
                 "return function(n) local s=0; local a,b,c=a,b,c; "
                 " for j=1,n do "
                 "  s=s+t.x+t.y+t.z+u.x+t.x+a.x+a.y+b.x+b.y+c.z+c.w+c.v+(a.x & 7) "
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
  if (!denied) require(mixed->p->loops->allocation);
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
