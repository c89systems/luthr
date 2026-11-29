/*
** $Id: lbaselib.c $
** Basic library
** See Copyright Notice in lua.h
*/

#define lbaselib_c
#define LUA_LIB

#include "lprefix.h"


#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"

#include "lauxlib.h"
#include "lualib.h"
#include "lfunc.h"
#include "llimits.h"
#include "lexec.h"
#include "lcontrol.h"
#include "lpolicy.h"
#include "lapi.h"
#include "lauxowned.h"
#include "lbuiltin.h"
#include "lvm.h"
#include "lzio.h"


static int luaB_print (lua_State *L) {
  int n = lua_gettop(L);  /* number of arguments */
  int i;
  for (i = 1; i <= n; i++) {  /* for each argument */
    size_t l;
    const char *s = luaL_tolstring(L, i, &l);  /* convert it to string */
    if (i > 1)  /* not the first element? */
      lua_writestring("\t", 1);  /* add a tab before it */
    lua_writestring(s, l);  /* print it */
    lua_pop(L, 1);  /* pop result */
  }
  lua_writeline();
  return 0;
}


/*
** Creates a warning with all given arguments.
** Check first for errors; otherwise an error may interrupt
** the composition of a warning, leaving it unfinished.
*/
static int luaB_warn (lua_State *L) {
  int n = lua_gettop(L);  /* number of arguments */
  int i;
  luaL_checkstring(L, 1);  /* at least one argument */
  for (i = 2; i <= n; i++)
    luaL_checkstring(L, i);  /* make sure all arguments are strings */
  for (i = 1; i < n; i++)  /* compose warning */
    lua_warning(L, lua_tostring(L, i), 1);
  lua_warning(L, lua_tostring(L, n), 0);  /* close warning */
  return 0;
}


#define SPACECHARS	" \f\n\r\t\v"

static const char *b_str2int (const char *s, unsigned base, lua_Integer *pn) {
  lua_Unsigned n = 0;
  int neg = 0;
  s += strspn(s, SPACECHARS);  /* skip initial spaces */
  if (*s == '-') { s++; neg = 1; }  /* handle sign */
  else if (*s == '+') s++;
  if (!isalnum(cast_uchar(*s)))  /* no digit? */
    return NULL;
  do {
    unsigned digit = cast_uint(isdigit(cast_uchar(*s))
                               ? *s - '0'
                               : (toupper(cast_uchar(*s)) - 'A') + 10);
    if (digit >= base) return NULL;  /* invalid numeral */
    n = n * base + digit;
    s++;
  } while (isalnum(cast_uchar(*s)));
  s += strspn(s, SPACECHARS);  /* skip trailing spaces */
  *pn = (lua_Integer)((neg) ? (0u - n) : n);
  return s;
}


int luaB_tonumber (lua_State *L) {
  if (lua_isnoneornil(L, 2)) {  /* standard conversion? */
    if (lua_type(L, 1) == LUA_TNUMBER) {  /* already a number? */
      lua_settop(L, 1);  /* yes; return it */
      return 1;
    }
    else {
      size_t l;
      const char *s = lua_tolstring(L, 1, &l);
      if (s != NULL && lua_stringtonumber(L, s) == l + 1)
        return 1;  /* successful conversion to number */
      /* else not a number */
      luaL_checkany(L, 1);  /* (but there must be some parameter) */
    }
  }
  else {
    size_t l;
    const char *s;
    lua_Integer n = 0;  /* to avoid warnings */
    lua_Integer base = luaL_checkinteger(L, 2);
    luaL_checktype(L, 1, LUA_TSTRING);  /* no numbers as strings */
    s = lua_tolstring(L, 1, &l);
    luaL_argcheck(L, 2 <= base && base <= 36, 2, "base out of range");
    if (b_str2int(s, cast_uint(base), &n) == s + l) {
      lua_pushinteger(L, n);
      return 1;
    }  /* else not a number */
  }  /* else not a number */
  luaL_pushfail(L);  /* not a number */
  return 1;
}


static int luaB_error (lua_State *L) {
  StkId top;
  int level = 1;
  lua_lock(L);
  top = L->ci->func.p + 2;  /* leave just the error object */
  if (L->top.p > top && !ttisnil(s2v(top))) {
    lua_Integer depth;
    if (l_unlikely(!tointeger(s2v(top), &depth))) {
      lua_unlock(L);
      depth = luaL_checkinteger(L, 2);  /* preserve argument diagnostics */
      lua_lock(L);
      top = L->ci->func.p + 2;
    }
    level = cast_int(depth);
  }
  if (L->top.p < top) setnilvalue2s(top - 1);
  else if (L->top.p > top && L->tbclist.p >= top)
    top = luaF_close(L, top, CLOSEKTOP, 0);
  L->top.p = top;
  if (level > 0 && ttisstring(s2v(top - 1))) {
    lua_unlock(L);
    luaL_where(L, level);   /* add extra information */
    lua_pushvalue(L, 1);
    lua_concat(L, 2);
    lua_lock(L);
  }
  luaA_error(L);
}


static int luaB_getmetatable (lua_State *L) {
  luaL_checkany(L, 1);
  if (!lua_getmetatable(L, 1)) {
    lua_pushnil(L);
    return 1;  /* no metatable */
  }
  luaL_getmetafield(L, 1, "__metatable");
  return 1;  /* returns either __metatable field (if present) or metatable */
}


static int luaB_setmetatable (lua_State *L) {
  int t = lua_type(L, 2);
  luaL_checktype(L, 1, LUA_TTABLE);
  luaL_argexpected(L, t == LUA_TNIL || t == LUA_TTABLE, 2, "nil or table");
  if (l_unlikely(luaL_getmetafield(L, 1, "__metatable") != LUA_TNIL))
    return luaL_error(L, "cannot change a protected metatable");
  lua_settop(L, 2);
  lua_setmetatable(L, 1);
  return 1;
}


int luaB_rawequal (lua_State *L) {
  luaL_checkany(L, 1);
  luaL_checkany(L, 2);
  lua_pushboolean(L, lua_rawequal(L, 1, 2));
  return 1;
}


static int luaB_rawlen (lua_State *L) {
  int t = lua_type(L, 1);
  luaL_argexpected(L, t == LUA_TTABLE || t == LUA_TSTRING, 1,
                      "table or string");
  lua_pushinteger(L, l_castU2S(lua_rawlen(L, 1)));
  return 1;
}


int luaB_rawget (lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  luaL_checkany(L, 2);
  lua_settop(L, 2);
  lua_rawget(L, 1);
  return 1;
}

static int luaB_rawset (lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  luaL_checkany(L, 2);
  luaL_checkany(L, 3);
  lua_settop(L, 3);
  lua_rawset(L, 1);
  return 1;
}


static int pushmode (lua_State *L, int oldmode) {
  if (oldmode == -1)
    luaL_pushfail(L);  /* invalid call to 'lua_gc' */
  else
    lua_pushstring(L, (oldmode == LUA_GCINC) ? "incremental"
                                             : "generational");
  return 1;
}


/*
** check whether call to 'lua_gc' was valid (not inside a finalizer)
*/
#define checkvalres(res) { if (res == -1) break; }

static int luaB_collectgarbage (lua_State *L) {
  static const char *const opts[] = {"stop", "restart", "collect",
    "count", "step", "isrunning", "generational", "incremental",
    "param", NULL};
  static const char optsnum[] = {LUA_GCSTOP, LUA_GCRESTART, LUA_GCCOLLECT,
    LUA_GCCOUNT, LUA_GCSTEP, LUA_GCISRUNNING, LUA_GCGEN, LUA_GCINC,
    LUA_GCPARAM};
  int o = optsnum[luaL_checkoption(L, 1, "collect", opts)];
  switch (o) {
    case LUA_GCCOUNT: {
      int k = lua_gc(L, o);
      int b = lua_gc(L, LUA_GCCOUNTB);
      checkvalres(k);
      lua_pushnumber(L, (lua_Number)k + ((lua_Number)b/1024));
      return 1;
    }
    case LUA_GCSTEP: {
      lua_Integer n = luaL_optinteger(L, 2, 0);
      int res = lua_gc(L, o, cast_sizet(n));
      checkvalres(res);
      lua_pushboolean(L, res);
      return 1;
    }
    case LUA_GCISRUNNING: {
      int res = lua_gc(L, o);
      checkvalres(res);
      lua_pushboolean(L, res);
      return 1;
    }
    case LUA_GCGEN: {
      return pushmode(L, lua_gc(L, o));
    }
    case LUA_GCINC: {
      return pushmode(L, lua_gc(L, o));
    }
    case LUA_GCPARAM: {
      static const char *const params[] = {
        "minormul", "majorminor", "minormajor",
        "pause", "stepmul", "stepsize", NULL};
      static const char pnum[] = {
        LUA_GCPMINORMUL, LUA_GCPMAJORMINOR, LUA_GCPMINORMAJOR,
        LUA_GCPPAUSE, LUA_GCPSTEPMUL, LUA_GCPSTEPSIZE};
      int p = pnum[luaL_checkoption(L, 2, NULL, params)];
      lua_Integer value = luaL_optinteger(L, 3, -1);
      lua_pushinteger(L, lua_gc(L, o, p, (int)value));
      return 1;
    }
    default: {
      int res = lua_gc(L, o);
      checkvalres(res);
      lua_pushinteger(L, res);
      return 1;
    }
  }
  luaL_pushfail(L);  /* invalid call (inside a finalizer) */
  return 1;
}


static int luaB_type (lua_State *L) {
  int t = lua_type(L, 1);
  luaL_argcheck(L, t != LUA_TNONE, 1, "value expected");
  lua_pushstring(L, lua_typename(L, t));
  return 1;
}

LUAI_DDEF lua_CFunction const luaB_leafentry[LUA_LEAF_COUNT] = {
  [LUA_LEAF_ASSERT] = luaB_assert,
  [LUA_LEAF_TYPE] = luaB_type,
  [LUA_LEAF_STRSUB] = luaB_strsub,
  [LUA_LEAF_STRBYTE] = luaB_strbyte,
  [LUA_LEAF_NEXT] = luaB_next,
  [LUA_LEAF_SELECT] = luaB_select,
  [LUA_LEAF_RAWGET] = luaB_rawget,
  [LUA_LEAF_RAWEQUAL] = luaB_rawequal,
  [LUA_LEAF_TONUMBER] = luaB_tonumber,
  [LUA_LEAF_YIELD] = luaB_yield,
  [LUA_LEAF_UTF8LEN] = luaB_utf8len,
  [LUA_LEAF_STRLEN] = luaB_strlen,
  [LUA_LEAF_MATHTOINTEGER] = luaB_mathtointeger,
  [LUA_LEAF_STRFIND] = luaB_strfind,
  [LUA_LEAF_STRMATCH] = luaB_strmatch,
#define LUA_NUMERIC_ENTRY(name, expression) \
  [LUA_LEAF_MATH_##name] = luaB_math##name,
  LUA_NUMERIC_FUNCTIONS(LUA_NUMERIC_ENTRY)
#undef LUA_NUMERIC_ENTRY
  [LUA_LEAF_STRFORMAT] = luaB_strformat,
  [LUA_LEAF_OSDIFFTIME] = luaB_osdifftime,
  [LUA_LEAF_STRPACK] = luaB_strpack,
  [LUA_LEAF_STRUNPACK] = luaB_strunpack,
};

int luaB_leafindex (lua_CFunction f) {
  int i;
  for (i = 0; i < LUA_LEAF_COUNT; i++) {
    if (luaB_leafentry[i] == f) return i;
  }
  return -1;
}


int luaB_next (lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  lua_settop(L, 2);  /* create a 2nd argument if there isn't one */
  if (lua_next(L, 1))
    return 2;
  else {
    lua_pushnil(L);
    return 1;
  }
}


static int pairscont (lua_State *L, int status, lua_KContext k) {
  (void)L; (void)status; (void)k;  /* unused */
  return 4;  /* __pairs did all the work, just return its results */
}

static int luaB_pairs (lua_State *L) {
  luaL_checkany(L, 1);
  if (luaL_getmetafield(L, 1, "__pairs") == LUA_TNIL) {  /* no metamethod? */
    luaQ_pushmanaged(L, luaB_next, 0);  /* will return generator and */
    lua_pushvalue(L, 1);  /* state */
    lua_pushnil(L);  /* initial value */
    lua_pushnil(L);  /* to-be-closed object */
  }
  else {
    lua_pushvalue(L, 1);  /* argument 'self' to metamethod */
    lua_callk(L, 1, 4, 0, pairscont);  /* get 4 values from metamethod */
  }
  return 4;
}


/*
** Traversal function for 'ipairs'
*/
static int ipairsaux (lua_State *L) {
  lua_Integer i = luaL_checkinteger(L, 2);
  i = luaL_intop(+, i, 1);
  lua_pushinteger(L, i);
  return (lua_geti(L, 1, i) == LUA_TNIL) ? 1 : 2;
}


/*
** 'ipairs' function. Returns 'ipairsaux', given "table", 0.
** (The given "table" may not be a table.)
*/
static int luaB_ipairs (lua_State *L) {
  luaL_checkany(L, 1);
  luaQ_pushmanaged(L, ipairsaux, 0);  /* iteration function */
  lua_pushvalue(L, 1);  /* state */
  lua_pushinteger(L, 0);  /* initial value */
  return 3;
}


static int load_aux (lua_State *L, int status, LuaNativeRoot *env) {
  if (l_likely(status == LUA_OK)) {
    if (env != NULL) {  /* explicit environment, including nil */
      luaL_pushrooted(L, env);
      if (!lua_setupvalue(L, -2, 1))  /* set it as 1st upvalue */
        lua_pop(L, 1);  /* remove 'env' if not used by previous call */
    }
    return 1;
  }
  else {  /* error (message is on top of the stack) */
    luaL_pushfail(L);
    lua_insert(L, -2);  /* put before error message */
    return 2;  /* return fail plus error message */
  }
}


static const char *loadstringarg (lua_State *L, int arg,
                                  LuaNativeRoot *root, size_t *len) {
  if (!ttisstring(&root->value) && !cvt2str(&root->value))
    luaL_typeerror(L, arg, "string");
  return luaL_roottostring(L, root, len);
}


static int luaB_loadfile (lua_State *L) {
  LuaNativeRoot roots[3];  /* filename, mode, environment */
  const char *fname = NULL, *mode = NULL;
  size_t ignored;
  int env = !lua_isnone(L, 3), status;
  unsigned index;
  for (index = 0; index < 3; ++index)
    luaL_rootarg(L, cast_int(index + 1), &roots[index]);
  if (!ttisnil(&roots[0].value))
    fname = loadstringarg(L, 1, &roots[0], &ignored);
  if (!ttisnil(&roots[1].value)) {
    mode = loadstringarg(L, 2, &roots[1], &ignored);
    luaL_argcheck(L, strchr(mode, 'B') == NULL, 2, "invalid mode");
  }
  status = luaL_loadfilex(L, fname, mode);
  status = load_aux(L, status, env ? &roots[2] : NULL);
  return luaL_rootresult(L, roots, 3, status);
}


/*
** {======================================================
** Generic Read function
** =======================================================
*/


/*
** Reader for generic 'load' function.
*/
typedef struct LoadReader {
  LuaNativeRoot *function;
  LuaNativeRoot *chunk;
} LoadReader;

static const char *generic_reader (lua_State *L, void *ud, size_t *size) {
  LoadReader *reader = cast(LoadReader *, ud);
  luaL_checkstack(L, 2, "too many nested functions");
  luaL_pushrooted(L, reader->function);
  lua_call(L, 0, 1);  /* call it */
  lua_lock(L);
  luaR_setroot(L, reader->chunk, s2v(L->top.p - 1));
  L->top.p--;
  lua_unlock(L);
  if (ttisnil(&reader->chunk->value)) {
    *size = 0;
    return NULL;
  }
  else if (l_unlikely(!ttisstring(&reader->chunk->value) &&
                     !cvt2str(&reader->chunk->value)))
    luaL_error(L, "reader function must return a string");
  return luaL_roottostring(L, reader->chunk, size);
}

static const char *loadownedstring (lua_State *L, int arg, LuaNativeRoot *root,
                                   size_t *len) {
  TValue *value = &root->value;
  if (!ttisstring(value)) {
    if (l_unlikely(!cvt2str(value))) {
      lua_unlock(L);
      luaL_typeerror(L, arg, "string");
      return NULL;  /* error always throws */
    }
    luaO_tostring(L, value);
  }
  return getlstr(tsvalue(value), *len);
}

static int luaB_load (lua_State *L) {
  LuaNativeRoot roots[5];  /* input/reader, name, mode, env, current fragment */
  LoadReader reader;
  ZIO z;
  int status, string, nargs, nroots = 4;
  int index;
  size_t l = 0;
  const char *s = NULL, *mode = NULL, *chunkname;
  lua_lock(L);
  nargs = cast_int(L->top.p - L->ci->func.p - 1);
  for (index = 0; index < nroots; ++index) {
    luaR_pushroot(L, &roots[index]);
    if (index < nargs)
      luaR_setroot(L, &roots[index], s2v(L->ci->func.p + index + 1));
  }
  string = ttisstring(&roots[0].value) || cvt2str(&roots[0].value);
  if (string) s = loadownedstring(L, 1, &roots[0], &l);
  if (!ttisnil(&roots[2].value)) {
    size_t ignored;
    mode = loadownedstring(L, 3, &roots[2], &ignored);
    if (l_unlikely(strchr(mode, 'B') != NULL)) {
      lua_unlock(L);
      return luaL_argerror(L, 3, "invalid mode");
    }
  }
  chunkname = string ? s : "=(load)";
  if (!ttisnil(&roots[1].value)) {
    size_t ignored;
    chunkname = loadownedstring(L, 2, &roots[1], &ignored);
  }
  if (string) {
    luaZ_initbytes(L, &z, s, l);
  }
  else {  /* loading from a reader function */
    if (l_unlikely(!ttisfunction(&roots[0].value))) {
      lua_unlock(L);
      return luaL_typeerror(L, 1, "function");
    }
    luaR_pushroot(L, &roots[4]);
    nroots++;
    reader.function = &roots[0]; reader.chunk = &roots[4];
    luaZ_init(L, &z, generic_reader, &reader, 1);
  }
  status = luaA_load(L, &z, chunkname, mode, nargs >= 4 ? &roots[3] : NULL);
  if (l_unlikely(status != LUA_OK)) {
    setobjs2s(L, L->top.p, L->top.p - 1);  /* make room before the error */
    setnilvalue(s2v(L->top.p - 1));
    api_incr_top(L);
  }
  while (nroots != 0) luaR_poproot(L, &roots[--nroots]);
  lua_unlock(L);
  return status == LUA_OK ? 1 : 2;
}

/* }====================================================== */


static int dofilecont (lua_State *L, int d1, lua_KContext d2) {
  (void)d1;  (void)d2;  /* only to match 'lua_Kfunction' prototype */
  return lua_gettop(L) - 1;
}


static int luaB_dofile (lua_State *L) {
  LuaNativeRoot filename;
  size_t ignored;
  luaL_rootarg(L, 1, &filename);
  if (!ttisnil(&filename.value))
    (void)loadstringarg(L, 1, &filename, &ignored);
  lua_settop(L, 1);
  /* Only reading/compiling the file occupies an ordinary native activation. */
  lua_pushcfunction(L, luaB_loadfile);
  luaL_pushrooted(L, &filename);
  lua_pushliteral(L, "bt");
  lua_call(L, 2, 2);
  if (l_unlikely(lua_isnil(L, -2)))
    return lua_error(L);
  lua_pop(L, 1);  /* discard the padded second result */
  (void)luaL_rootresult(L, &filename, 1, 0);  /* no native roots across yield */
  lua_callk(L, 0, LUA_MULTRET, 0, dofilecont);
  return dofilecont(L, 0, 0);
}


int luaB_assert (lua_State *L) {
  if (l_likely(lua_toboolean(L, 1)))  /* condition is true? */
    return lua_gettop(L);  /* return all arguments */
  else {  /* error */
    luaL_checkany(L, 1);  /* there must be a condition */
    lua_remove(L, 1);  /* remove it */
    lua_pushliteral(L, "assertion failed!");  /* default message */
    lua_settop(L, 1);  /* leave only message (default if no other one) */
    return luaB_error(L);  /* call 'error' */
  }
}


int luaB_select (lua_State *L) {
  int n = lua_gettop(L);
  if (lua_type(L, 1) == LUA_TSTRING && *lua_tostring(L, 1) == '#') {
    lua_pushinteger(L, n-1);
    return 1;
  }
  else {
    lua_Integer i = luaB_selectindex(luaL_checkinteger(L, 1), n);
    luaL_argcheck(L, 1 <= i, 1, "index out of range");
    return n - (int)i;
  }
}


/*
** The protected call leaves the result flag before its results or error.
** The error handler and original function are outside the returned range.
*/
l_sinline int protectedresults (lua_State *L, int status, lua_KContext extra) {
  luaCP_checklimit(L);
  if (l_unlikely(status != LUA_OK && status != LUA_YIELD)) {  /* error? */
    api_check(L, L->ci->top.p - L->top.p >= 2, "stack overflow");
    setbfvalue(s2v(L->top.p));
    setobjs2s(L, L->top.p + 1, L->top.p - 1);
    L->top.p += 2;
    return 2;  /* return false, msg */
  }
  return cast_int(L->top.p - (L->ci->func.p + 1)) - cast_int(extra);
}

static int finishpcall (lua_State *L, int status, lua_KContext extra) {
  int results;
  lua_lock(L);
  results = protectedresults(L, status, extra);
  lua_unlock(L);
  return results;
}

int luaB_finishprotected (lua_State *L, lua_KFunction continuation,
                          TStatus status, lua_KContext extra) {
  if (continuation != finishpcall) return -1;
  return protectedresults(L, APIstatus(status), extra);
}

static int pcallowned (lua_State *L, int checkscalar) {
  StkId base = L->ci->func.p + 1, slot;
  int nargs = cast_int(L->top.p - base) - 1;
  TStatus status;
  api_check(L, L->top.p < L->ci->top.p, "stack overflow");
  for (slot = L->top.p; slot > base; slot--)
    setobjs2s(L, slot, slot - 1);
  setbtvalue(s2v(base));
  api_incr_top(L);
  status = luaA_pcall(L, nargs, LUA_MULTRET, 0, 0, finishpcall, checkscalar);
  return protectedresults(L, APIstatus(status), 0);
}


/*
** Keep the handler and original function below the protected call.
** The continuation can return the flag and results directly above them.
*/
static int xpcallowned (lua_State *L, int checkscalar) {
  StkId base = L->ci->func.p + 1, slot;
  int nargs = cast_int(L->top.p - base) - 2;
  TStatus status;
  api_check(L, L->ci->top.p - L->top.p >= 2, "stack overflow");
  for (slot = L->top.p; slot > base + 2; slot--)
    setobjs2s(L, slot + 1, slot - 1);
  setbtvalue(s2v(base + 2));
  setobjs2s(L, base + 3, base);
  L->top.p += 2;
  status = luaA_pcall(L, nargs, LUA_MULTRET, 2, 2, finishpcall, checkscalar);
  return protectedresults(L, APIstatus(status), 2);
}

int luaB_pcall (lua_State *L) {
  int results;
  lua_lock(L);
  if (l_unlikely(L->top.p == L->ci->func.p + 1)) {
    lua_unlock(L);
    return luaL_argerror(L, 1, "value expected");
  }
  results = pcallowned(L, 1);
  lua_unlock(L);
  return results;
}

int luaB_xpcall (lua_State *L) {
  int results;
  StkId base;
  lua_lock(L);
  base = L->ci->func.p + 1;
  if (l_unlikely(L->top.p - base < 2 || !ttisfunction(s2v(base + 1)))) {
    lua_unlock(L);
    return luaL_typeerror(L, 2, "function");
  }
  results = xpcallowned(L, 1);
  lua_unlock(L);
  return results;
}

int luaB_protectedowned (lua_State *L, int handler) {
  /* The VM already tried the scalar body before building this frame. */
  return handler ? xpcallowned(L, 0) : pcallowned(L, 0);
}


static int luaB_tostring (lua_State *L) {
  luaL_checkany(L, 1);
  luaL_tolstring(L, 1, NULL);
  return 1;
}


static const luaL_Reg base_funcs[] = {
  {"assert", luaB_assert},
  {"collectgarbage", luaB_collectgarbage},
  {"dofile", luaB_dofile},
  {"error", luaB_error},
  {"getmetatable", luaB_getmetatable},
  {"ipairs", luaB_ipairs},
  {"loadfile", luaB_loadfile},
  {"load", luaB_load},
  {"next", luaB_next},
  {"pairs", luaB_pairs},
  {"pcall", luaB_pcall},
  {"print", luaB_print},
  {"warn", luaB_warn},
  {"rawequal", luaB_rawequal},
  {"rawlen", luaB_rawlen},
  {"rawget", luaB_rawget},
  {"rawset", luaB_rawset},
  {"select", luaB_select},
  {"setmetatable", luaB_setmetatable},
  {"tonumber", luaB_tonumber},
  {"tostring", luaB_tostring},
  {"type", luaB_type},
  {"xpcall", luaB_xpcall},
  /* placeholders */
  {LUA_GNAME, NULL},
  {"_VERSION", NULL},
  {NULL, NULL}
};


LUAMOD_API int luaopen_base (lua_State *L) {
  const luaL_Reg *entry;
  /* open lib into global table */
  lua_pushglobaltable(L);
  for (entry = base_funcs; entry->name != NULL; ++entry) {
    if (entry->func == NULL)
      lua_pushboolean(L, 0);
    else if (entry->func == luaB_print || entry->func == luaB_loadfile)
      lua_pushcfunction(L, entry->func);  /* opaque I/O/reader paths */
    else
      luaQ_pushmanaged(L, entry->func, 0);
    lua_setfield(L, -2, entry->name);
  }
  /* set global _G */
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, LUA_GNAME);
  /* set global _VERSION */
  lua_pushliteral(L, LUA_VERSION);
  lua_setfield(L, -2, "_VERSION");
  return 1;
}

