/*
** $Id: ldblib.c $
** Interface from Lua to its debug API
** See Copyright Notice in lua.h
*/

#define ldblib_c
#define LUA_LIB

#include "lprefix.h"


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"

#include "lauxlib.h"
#include "lapi.h"
#include "lapiowned.h"
#include "lbuiltin.h"
#include "ldebug.h"
#include "ldo.h"
#include "lualib.h"
#include "llimits.h"
#include "lroots.h"
#include "lstring.h"
#include "ltask.h"
#include "ltable.h"


/*
** The hook table at registry[HOOKKEY] maps threads to their current
** hook function.
*/
#define HOOKKEY "_HOOKKEY"

static const char *const debugnames[LUA_DEBUG_KEYS] = {
  [LUA_DEBUG_SOURCE] = "source",
  [LUA_DEBUG_SHORT_SOURCE] = "short_src",
  [LUA_DEBUG_LINE_DEFINED] = "linedefined",
  [LUA_DEBUG_LAST_LINE_DEFINED] = "lastlinedefined",
  [LUA_DEBUG_WHAT] = "what",
  [LUA_DEBUG_CURRENT_LINE] = "currentline",
  [LUA_DEBUG_UPVALUES] = "nups",
  [LUA_DEBUG_PARAMETERS] = "nparams",
  [LUA_DEBUG_VARARG] = "isvararg",
  [LUA_DEBUG_NAME] = "name",
  [LUA_DEBUG_NAME_WHAT] = "namewhat",
  [LUA_DEBUG_FIRST_TRANSFER] = "ftransfer",
  [LUA_DEBUG_TRANSFER_COUNT] = "ntransfer",
  [LUA_DEBUG_TAIL_CALL] = "istailcall",
  [LUA_DEBUG_EXTRA_ARGS] = "extraargs",
  [LUA_DEBUG_ACTIVE_LINES] = "activelines",
  [LUA_DEBUG_FUNCTION] = "func",
  [LUA_DEBUG_HOOK_KEY] = HOOKKEY,
  [LUA_DEBUG_HOOK_CALL + LUA_HOOKCALL] = "call",
  [LUA_DEBUG_HOOK_CALL + LUA_HOOKRET] = "return",
  [LUA_DEBUG_HOOK_CALL + LUA_HOOKLINE] = "line",
  [LUA_DEBUG_HOOK_CALL + LUA_HOOKCOUNT] = "count",
  [LUA_DEBUG_HOOK_CALL + LUA_HOOKTAILCALL] = "tail call"
};

l_sinline TString *debugname (lua_State *L, unsigned index) {
  TString **root = &G(L)->debug_keys[index];
  TString *name = __atomic_load_n(root, __ATOMIC_ACQUIRE);
  /* C embedders can copy a hook or C function to another VM. */
  if (l_unlikely(name == NULL)) {
    luaS_anchorkey(L, root, debugnames[index]);
    name = __atomic_load_n(root, __ATOMIC_ACQUIRE);
  }
  return name;
}


/*
** If L1 != L, L1 can be in any state, and therefore there are no
** guarantees about its stack space; any push in L1 must be
** checked.
*/
static void checkstack (lua_State *L, lua_State *L1, int n) {
  if (l_unlikely(L != L1 && !lua_checkstack(L1, n)))
    luaL_error(L, "stack overflow");
}


static int db_getregistry (lua_State *L) {
  lua_pushvalue(L, LUA_REGISTRYINDEX);
  return 1;
}


static int db_getmetatable (lua_State *L) {
  luaL_checkany(L, 1);
  if (!lua_getmetatable(L, 1)) {
    lua_pushnil(L);  /* no metatable */
  }
  return 1;
}


static int db_setmetatable (lua_State *L) {
  int t = lua_type(L, 2);
  luaL_argexpected(L, t == LUA_TNIL || t == LUA_TTABLE, 2, "nil or table");
  lua_settop(L, 2);
  lua_setmetatable(L, 1);
  return 1;  /* return 1st argument */
}


static int db_getuservalue (lua_State *L) {
  int n = (int)luaL_optinteger(L, 2, 1);
  if (lua_type(L, 1) != LUA_TUSERDATA)
    luaL_pushfail(L);
  else if (lua_getiuservalue(L, 1, n) != LUA_TNONE) {
    lua_pushboolean(L, 1);
    return 2;
  }
  return 1;
}


static int db_setuservalue (lua_State *L) {
  int n = (int)luaL_optinteger(L, 3, 1);
  luaL_checktype(L, 1, LUA_TUSERDATA);
  luaL_checkany(L, 2);
  lua_settop(L, 2);
  if (!lua_setiuservalue(L, 1, n))
    luaL_pushfail(L);
  return 1;
}


/*
** Auxiliary function used by several library functions: check for
** an optional thread as function's first argument and set 'arg' with
** 1 if this argument is present (so that functions can skip it to
** access their other arguments)
*/
static lua_State *getthread (lua_State *L, int *arg) {
  if (lua_isthread(L, 1)) {
    *arg = 1;
    return lua_tothread(L, 1);
  }
  else {
    *arg = 0;
    return L;  /* function will operate over current thread */
  }
}


/* The new table and any function or line-table results stay on the owned
** stack while the record is filled. The field keys are rooted in the VM. */
static void setinfostring (lua_State *L, Table *t, unsigned name,
                           const char *bytes, size_t len) {
  LuaNativeRoot value;
  TValue key;
  if (bytes == NULL) return;
  luaR_pushroot(L, &value);
  setsvalue(L, &value.value, luaS_newlstr(L, bytes, len));
  setsvalue(L, &key, debugname(L, name));
  luaH_set(L, t, &key, &value.value);
  luaR_poproot(L, &value);
}

static void setinfointeger (lua_State *L, Table *t, unsigned name, int n) {
  TValue key, value;
  setsvalue(L, &key, debugname(L, name));
  setivalue(&value, n);
  luaH_set(L, t, &key, &value);
}

static void setinfoboolean (lua_State *L, Table *t, unsigned name, int b) {
  TValue key, value;
  setsvalue(L, &key, debugname(L, name));
  if (b) setbtvalue(&value);
  else setbfvalue(&value);
  luaH_set(L, t, &key, &value);
}

static void setinforesult (lua_State *L, Table *t, unsigned name,
                           int offset) {
  TValue key;
  setsvalue(L, &key, debugname(L, name));
  luaH_set(L, t, &key, s2v(L->top.p - offset));
}

static int inforesults (unsigned fields) {
  return ((fields & INFO_LINES) != 0) + ((fields & INFO_FUNCTION) != 0);
}

static void pushinfotable (lua_State *L, unsigned fields, const lua_Debug *ar) {
  int lines = (fields & INFO_LINES) != 0;
  int extra = inforesults(fields);
  unsigned capacity = cast_uint(extra) +
    5u * ((fields & INFO_SOURCE) != 0) + ((fields & INFO_LINE) != 0) +
    3u * ((fields & INFO_UPVALUES) != 0) + 2u * ((fields & INFO_NAME) != 0) +
    2u * ((fields & INFO_TRANSFER) != 0) + 2u * ((fields & INFO_TAIL) != 0);
  Table *t;
  t = luaH_new(L, 0, capacity);
  sethvalue2s(L, L->top.p, t);
  api_incr_top(L);
  if (fields & INFO_SOURCE) {
    setinfostring(L, t, LUA_DEBUG_SOURCE, ar->source, ar->srclen);
    setinfostring(L, t, LUA_DEBUG_SHORT_SOURCE, ar->short_src,
                  strlen(ar->short_src));
    setinfointeger(L, t, LUA_DEBUG_LINE_DEFINED, ar->linedefined);
    setinfointeger(L, t, LUA_DEBUG_LAST_LINE_DEFINED, ar->lastlinedefined);
    setinfostring(L, t, LUA_DEBUG_WHAT, ar->what, strlen(ar->what));
  }
  if (fields & INFO_LINE)
    setinfointeger(L, t, LUA_DEBUG_CURRENT_LINE, ar->currentline);
  if (fields & INFO_UPVALUES) {
    setinfointeger(L, t, LUA_DEBUG_UPVALUES, ar->nups);
    setinfointeger(L, t, LUA_DEBUG_PARAMETERS, ar->nparams);
    setinfoboolean(L, t, LUA_DEBUG_VARARG, ar->isvararg);
  }
  if (fields & INFO_NAME) {
    if (ar->name != NULL)
      setinfostring(L, t, LUA_DEBUG_NAME, ar->name, strlen(ar->name));
    setinfostring(L, t, LUA_DEBUG_NAME_WHAT, ar->namewhat, strlen(ar->namewhat));
  }
  if (fields & INFO_TRANSFER) {
    setinfointeger(L, t, LUA_DEBUG_FIRST_TRANSFER, ar->ftransfer);
    setinfointeger(L, t, LUA_DEBUG_TRANSFER_COUNT, ar->ntransfer);
  }
  if (fields & INFO_TAIL) {
    setinfoboolean(L, t, LUA_DEBUG_TAIL_CALL, ar->istailcall);
    setinfointeger(L, t, LUA_DEBUG_EXTRA_ARGS, ar->extraargs);
  }
  /* The debug API returned the function (if any) before the line table. */
  if (lines) setinforesult(L, t, LUA_DEBUG_ACTIVE_LINES, 2);
  if (fields & INFO_FUNCTION) setinforesult(L, t, LUA_DEBUG_FUNCTION, 2 + lines);
  sethvalue2s(L, L->top.p - extra - 1, t);
  L->top.p -= extra;
  luaC_checkGC(L);
}


/* This projection cannot invoke code or allocate. Level zero names the
** builtin itself even though no C frame is needed for the inspection. */
int luaB_tryfunctionfield (lua_State *L, StkId func,
                           const Instruction *field) {
  CallInfo *caller = L->ci;
  const TValue *target = s2v(func + 1);
  const TValue *option = s2v(func + 2);
  int mask = gethookmask(L);
  if (L->poll_remaining <= 1 || L->policy != NULL ||
      (L->openupval != NULL && L->openupval->level >= savestack(L, func)) ||
      !checktag(s2v(func), LUA_VLCF) || fvalue(s2v(func)) != luaB_getinfo ||
      !ttisshrstring(option) || tsvalue(option)->shrlen != 1 ||
      getshrstr(tsvalue(option))[0] != 'f' ||
      (mask & (LUA_MASKLINE | LUA_MASKCOUNT)) || (L->allowhook && mask))
    return 0;
  if (ttisinteger(target)) {
    int level = cast_int(ivalue(target));
    if (level < 0) return 0;
    if (level == 0) target = s2v(func);
    else {
      CallInfo *ci = luaG_getstack(L, level - 1);
      if (ci == NULL) return 0;
      target = s2v(ci->func.p);
    }
  }
  else if (!ttisfunction(target)) return 0;
  setobj2s(L, func, target);
  L->top.p = func + 1;
  --L->poll_remaining;
  if (mask) L->oldpc = pcRel(field, ci_func(caller)->p);
  if (l_unlikely(luaTK_hasstops(L))) {
    caller->u.l.savedpc = field + 1;
    caller->u.l.rootpc = field;
    luaTK_checkstop(L);
  }
  return 1;
}

/* A same-thread inspection can remain in the VM's stack ownership. Keep the
** actual C frame visible for level zero, caller lookup, allocation and unwind. */
int luaB_trygetinfo (lua_State *L, StkId func, unsigned status) {
  CallInfo *next = L->ci->next;
  StkId argument = func + 1;
  const TValue *target;
  CallInfo *ci = NULL;
  lua_Debug ar;
  unsigned fields;
  const char *options = "flnSrtu";
  if (next == NULL || L->stack_last.p - L->top.p <= LUA_MINSTACK ||
      L->resume_with_parent || luaW_ownsheap(L) ||
      (L->allowhook && (gethookmask(L) & LUA_MASKCALL)))
    return 0;
  if (argument == L->top.p) return 0;
  if (ttisthread(s2v(argument))) {
    if (thvalue(s2v(argument)) != L || ++argument == L->top.p) return 0;
  }
  target = s2v(argument);
  if (!ttisfunction(target) && !ttisinteger(target)) return 0;
  if (argument + 1 < L->top.p && !ttisnil(s2v(argument + 1))) {
    const TValue *option = s2v(argument + 1);
    if (!ttisstring(option)) return 0;
    options = getstr(tsvalue(option));
  }
  fields = luaG_infofields(options);
  if (fields & INFO_INVALID) return 0;
  luaD_initframe(L, next, func, status | CIST_C, L->top.p + LUA_MINSTACK);
  if (ttisinteger(target)) {
    ci = luaG_getstack(L, cast_int(ivalue(target)));
    if (ci == NULL) {
      setnilvalue2s(L->top.p);
      api_incr_top(L);
      return 1;
    }
    target = NULL;
  }
  luaG_info(L, fields, &ar, ci, target);
  pushinfotable(L, fields, &ar);
  return 1;
}


/*
** Inspect the selected frame and build the result while owning the
** stack. When inspecting another thread, use the API to move values
** between the stacks and acquire them separately.
*/
int luaB_getinfo (lua_State *L) {
  lua_Debug ar;
  CallInfo *ci = NULL;
  const TValue *func = NULL;
  int arg, byfunction, level = 0;
  unsigned fields;
  lua_State *L1 = getthread(L, &arg);
  const char *options = luaL_optstring(L, arg+2, "flnSrtu");
  checkstack(L, L1, 3);
  luaL_argcheck(L, options[0] != '>', arg + 2, "invalid option '>'");
  byfunction = lua_isfunction(L, arg + 1);
  if (!byfunction)
    level = (int)luaL_checkinteger(L, arg + 1);
  else if (L != L1) {
    lua_pushvalue(L, arg + 1);
    lua_xmove(L, L1, 1);
  }
  fields = luaG_infofields(options);
  lua_lock(L1);
  if (byfunction) {
    if (L == L1)
      func = s2v(L->ci->func.p + arg + 1);
    else {
      L1->top.p--;
      func = s2v(L1->top.p);
    }
  }
  else {
    ci = luaG_getstack(L1, level);
    if (ci == NULL) {
      lua_unlock(L1);
      luaL_pushfail(L);
      return 1;
    }
  }
  luaG_info(L1, fields, &ar, ci, func);
  if (fields & INFO_INVALID) {
    lua_unlock(L1);
    return luaL_argerror(L, arg+2, "invalid option");
  }
  if (L != L1) {
    int extra = inforesults(fields);
    lua_unlock(L1);
    if (extra != 0)
      lua_xmove(L1, L, extra);
    lua_lock(L);
  }
  pushinfotable(L, fields, &ar);
  lua_unlock(L);
  return 1;
}


static int db_getlocal (lua_State *L) {
  int arg;
  lua_State *L1 = getthread(L, &arg);
  int nvar = (int)luaL_checkinteger(L, arg + 2);  /* local-variable index */
  if (lua_isfunction(L, arg + 1)) {  /* function argument? */
    lua_pushvalue(L, arg + 1);  /* push function */
    lua_pushstring(L, lua_getlocal(L, NULL, nvar));  /* push local name */
    return 1;  /* return only name (there is no value) */
  }
  else {  /* stack-level argument */
    lua_Debug ar;
    const char *name;
    int level = (int)luaL_checkinteger(L, arg + 1);
    if (l_unlikely(!lua_getstack(L1, level, &ar)))  /* out of range? */
      return luaL_argerror(L, arg+1, "level out of range");
    checkstack(L, L1, 1);
    name = lua_getlocal(L1, &ar, nvar);
    if (name) {
      lua_xmove(L1, L, 1);  /* move local value */
      lua_pushstring(L, name);  /* push name */
      lua_rotate(L, -2, 1);  /* re-order */
      return 2;
    }
    else {
      luaL_pushfail(L);  /* no name (nor value) */
      return 1;
    }
  }
}


static int db_setlocal (lua_State *L) {
  int arg;
  const char *name;
  lua_State *L1 = getthread(L, &arg);
  lua_Debug ar;
  int level = (int)luaL_checkinteger(L, arg + 1);
  int nvar = (int)luaL_checkinteger(L, arg + 2);
  if (l_unlikely(!lua_getstack(L1, level, &ar)))  /* out of range? */
    return luaL_argerror(L, arg+1, "level out of range");
  luaL_checkany(L, arg+3);
  lua_settop(L, arg+3);
  checkstack(L, L1, 1);
  lua_xmove(L, L1, 1);
  name = lua_setlocal(L1, &ar, nvar);
  if (name == NULL)
    lua_pop(L1, 1);  /* pop value (if not popped by 'lua_setlocal') */
  lua_pushstring(L, name);
  return 1;
}


/*
** get (if 'get' is true) or set an upvalue from a closure
*/
static int auxupvalue (lua_State *L, int get) {
  const char *name;
  int n = (int)luaL_checkinteger(L, 2);  /* upvalue index */
  luaL_checktype(L, 1, LUA_TFUNCTION);  /* closure */
  name = get ? lua_getupvalue(L, 1, n) : lua_setupvalue(L, 1, n);
  if (name == NULL) return 0;
  lua_pushstring(L, name);
  lua_insert(L, -(get+1));  /* no-op if get is false */
  return get + 1;
}


static int db_getupvalue (lua_State *L) {
  return auxupvalue(L, 1);
}


static int db_setupvalue (lua_State *L) {
  luaL_checkany(L, 3);
  return auxupvalue(L, 0);
}


/*
** Check whether a given upvalue from a given closure exists and
** returns its index
*/
static void *checkupval (lua_State *L, int argf, int argnup, int *pnup) {
  void *id;
  int nup = (int)luaL_checkinteger(L, argnup);  /* upvalue index */
  luaL_checktype(L, argf, LUA_TFUNCTION);  /* closure */
  id = lua_upvalueid(L, argf, nup);
  if (pnup) {
    luaL_argcheck(L, id != NULL, argnup, "invalid upvalue index");
    *pnup = nup;
  }
  return id;
}


static int db_upvalueid (lua_State *L) {
  void *id = checkupval(L, 1, 2, NULL);
  if (id != NULL)
    lua_pushlightuserdata(L, id);
  else
    luaL_pushfail(L);
  return 1;
}


static int db_upvaluejoin (lua_State *L) {
  int n1, n2;
  checkupval(L, 1, 2, &n1);
  checkupval(L, 3, 4, &n2);
  luaL_argcheck(L, !lua_iscfunction(L, 1), 1, "Lua function expected");
  luaL_argcheck(L, !lua_iscfunction(L, 3), 3, "Lua function expected");
  lua_upvaluejoin(L, 1, n1, 3, n2);
  return 0;
}


/*
** Call hook function registered at hook table for the current
** thread (if there is one)
*/
void luaB_runhook (lua_State *L, lua_Debug *ar) {
  TValue binding;
  TValue key;
  const TValue *hooks;
  lu_byte tag;
  /* Cache only the registry binding. A miss can invoke __index and
  ** the thread's entry in the weak hook table can change on every call. */
  if (luaA_readregistryfield(L, HOOKKEY, &binding)) {
    luaC_tracevalue(L, &binding);
    setobj2s(L, L->top.p, &binding);
    api_incr_top(L);
  }
  else {
    LuaNativeRoot registry;
    luaR_pushroot(L, &registry);
    luaA_getregistry(L, &registry);
    luaC_tracevalue(L, &registry.value);
    luaA_pushstringfield(L, &registry.value, debugname(L, LUA_DEBUG_HOOK_KEY));
    luaR_poproot(L, &registry);
  }
  hooks = s2v(L->top.p - 1);
  api_check(L, ttistable(hooks), "table expected");
  setthvalue(L, &key, L);
  tag = luaH_get(L, hvalue(hooks), &key, s2v(L->top.p));
  if (novariant(tag) == LUA_TFUNCTION) {
    api_incr_top(L);
    setsvalue2s(L, L->top.p, debugname(L, LUA_DEBUG_HOOK_CALL + ar->event));
    api_incr_top(L);
    if (ar->currentline >= 0) {
      setivalue(s2v(L->top.p), ar->currentline);
    }
    else setnilvalue2s(L->top.p);
    api_incr_top(L);
    luaD_callnoyield(L, L->top.p - 3, 0);
  }
}

void luaB_debughook (lua_State *L, lua_Debug *ar) {
  lua_lock(L);
  luaB_runhook(L, ar);
  lua_unlock(L);
}

/*
** Convert a string mask (for 'sethook') into a bit mask
*/
static int makemask (const char *smask, int count) {
  int mask = 0;
  if (strchr(smask, 'c')) mask |= LUA_MASKCALL;
  if (strchr(smask, 'r')) mask |= LUA_MASKRET;
  if (strchr(smask, 'l')) mask |= LUA_MASKLINE;
  if (count > 0) mask |= LUA_MASKCOUNT;
  return mask;
}


/*
** Convert a bit mask (for 'gethook') into a string mask
*/
static char *unmakemask (int mask, char *smask) {
  int i = 0;
  if (mask & LUA_MASKCALL) smask[i++] = 'c';
  if (mask & LUA_MASKRET) smask[i++] = 'r';
  if (mask & LUA_MASKLINE) smask[i++] = 'l';
  smask[i] = '\0';
  return smask;
}


static void weakhooktable (lua_State *L) {
  lua_pushliteral(L, "k");
  lua_setfield(L, -2, "__mode");
  lua_pushvalue(L, -1);
  lua_setmetatable(L, -2);
}

static int installhooktable (lua_State *L) {
  LuaNativeRoot registry, candidate;
  int installed = 0;
  lua_lock(L);
  luaR_pushroot(L, &registry);
  luaA_getregistry(L, &registry);
  if (ttistable(&registry.value)) {
    TString *name;
    luaR_pushroot(L, &candidate);
    luaR_setroot(L, &candidate, s2v(L->top.p - 1));
    name = debugname(L, LUA_DEBUG_HOOK_KEY);
    installed = luaA_installsubtable(L, &registry.value, name, &candidate);
    if (installed) setobj2s(L, L->top.p - 1, &candidate.value);
    luaR_poproot(L, &candidate);
  }
  luaR_poproot(L, &registry);
  lua_unlock(L);
  return installed;
}

static void pushhooktable (lua_State *L) {
  if (lua_getfield(L, LUA_REGISTRYINDEX, HOOKKEY) == LUA_TTABLE) return;
  lua_pop(L, 1);
  lua_newtable(L);
  weakhooktable(L);
  if (installhooktable(L)) return;
  /* A registry metamethod receives the new, still-empty table. Initialize
  ** weak keys after the assignment, as for ordinary Lua library hooks. */
  lua_pop(L, 1);
  lua_newtable(L);
  lua_pushvalue(L, -1);
  lua_setfield(L, LUA_REGISTRYINDEX, HOOKKEY);
  weakhooktable(L);
}

static int db_sethook (lua_State *L) {
  int arg, mask, count;
  lua_Hook func;
  lua_State *L1 = getthread(L, &arg);
  if (lua_isnoneornil(L, arg+1)) {  /* no hook? */
    lua_settop(L, arg+1);
    func = NULL; mask = 0; count = 0;  /* turn off hooks */
  }
  else {
    const char *smask = luaL_checkstring(L, arg+2);
    luaL_checktype(L, arg+1, LUA_TFUNCTION);
    count = (int)luaL_optinteger(L, arg + 3, 0);
    func = luaB_debughook; mask = makemask(smask, count);
  }
  pushhooktable(L);
  checkstack(L, L1, 1);
  lua_pushthread(L1); lua_xmove(L1, L, 1);  /* key (thread) */
  lua_pushvalue(L, arg + 1);  /* value (hook function) */
  lua_rawset(L, -3);  /* hooktable[L1] = new Lua hook */
  lua_sethook(L1, func, mask, count);
  return 0;
}


static int db_gethook (lua_State *L) {
  int arg;
  lua_State *L1 = getthread(L, &arg);
  char buff[5];
  int mask = lua_gethookmask(L1);
  lua_Hook hook = lua_gethook(L1);
  if (hook == NULL) {  /* no hook? */
    luaL_pushfail(L);
    return 1;
  }
  else if (hook != luaB_debughook)  /* external hook? */
    lua_pushliteral(L, "external hook");
  else {  /* hook table must exist */
    lua_getfield(L, LUA_REGISTRYINDEX, HOOKKEY);
    checkstack(L, L1, 1);
    lua_pushthread(L1); lua_xmove(L1, L, 1);
    lua_rawget(L, -2);   /* 1st result = hooktable[L1] */
    lua_remove(L, -2);  /* remove hook table */
  }
  lua_pushstring(L, unmakemask(mask, buff));  /* 2nd result = mask */
  lua_pushinteger(L, lua_gethookcount(L1));  /* 3rd result = count */
  return 3;
}


static int db_debug (lua_State *L) {
  for (;;) {
    char buffer[250];
    lua_writestringerror("%s", "lua_debug> ");
    if (fgets(buffer, sizeof(buffer), stdin) == NULL ||
        strcmp(buffer, "cont\n") == 0)
      return 0;
    if (luaL_loadbufferx(L, buffer, strlen(buffer), "=(debug command)", "t") ||
        lua_pcall(L, 0, 0, 0))
      lua_writestringerror("%s\n", luaL_tolstring(L, -1, NULL));
    lua_settop(L, 0);  /* remove eventual returns */
  }
}


static int db_traceback (lua_State *L) {
  int arg;
  lua_State *L1 = getthread(L, &arg);
  const char *msg = lua_tostring(L, arg + 1);
  if (msg == NULL && !lua_isnoneornil(L, arg + 1))  /* non-string 'msg'? */
    lua_pushvalue(L, arg + 1);  /* return it untouched */
  else {
    int level = (int)luaL_optinteger(L, arg + 2, (L == L1) ? 1 : 0);
    luaL_traceback(L, L1, msg, level);
  }
  return 1;
}


static const luaL_Reg dblib[] = {
  {"debug", db_debug},
  {"getuservalue", db_getuservalue},
  {"gethook", db_gethook},
  {"getinfo", luaB_getinfo},
  {"getlocal", db_getlocal},
  {"getregistry", db_getregistry},
  {"getmetatable", db_getmetatable},
  {"getupvalue", db_getupvalue},
  {"upvaluejoin", db_upvaluejoin},
  {"upvalueid", db_upvalueid},
  {"setuservalue", db_setuservalue},
  {"sethook", db_sethook},
  {"setlocal", db_setlocal},
  {"setmetatable", db_setmetatable},
  {"setupvalue", db_setupvalue},
  {"traceback", db_traceback},
  {NULL, NULL}
};


LUAMOD_API int luaopen_debug (lua_State *L) {
  unsigned i;
  lua_lock(L);
  for (i = 0; i < LUA_DEBUG_KEYS; i++)
    luaS_anchorkey(L, &G(L)->debug_keys[i], debugnames[i]);
  lua_unlock(L);
  luaL_newlib(L, dblib);
  return 1;
}

