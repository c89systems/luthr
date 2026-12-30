/*
** $Id: loslib.c $
** Standard Operating System library
** See Copyright Notice in lua.h
*/

#define loslib_c
#define LUA_LIB

#include "lprefix.h"


#include <errno.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lua.h"

#include "lauxlib.h"
#include "lualib.h"
#include "lprocess.h"
#include "lapi.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "lexec.h"
#include "lgc.h"
#include "llimits.h"
#include "lopcodes.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#if LUA_DATE_PROJECTION
#include "ldebug.h"
#include "ldo.h"
#include "lpolicy.h"
#include "ltask.h"
#endif


/*
** {==================================================================
** List of valid conversion specifiers for the 'strftime' function;
** options are grouped by length; group of length 2 start with '||'.
** ===================================================================
*/
#if !defined(LUA_STRFTIMEOPTIONS)	/* { */

#if defined(LUA_USE_WINDOWS)
#define LUA_STRFTIMEOPTIONS  "aAbBcdHIjmMpSUwWxXyYzZ%" \
    "||" "#c#x#d#H#I#j#m#M#S#U#w#W#y#Y"  /* two-char options */
#elif defined(LUA_USE_C89)  /* C89 (only 1-char options) */
#define LUA_STRFTIMEOPTIONS  "aAbBcdHIjmMpSUwWxXyYZ%"
#else  /* C99 specification */
#define LUA_STRFTIMEOPTIONS  "aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%" \
    "||" "EcECExEXEyEY" "OdOeOHOIOmOMOSOuOUOVOwOWOy"  /* two-char options */
#endif

#endif					/* } */
/* }================================================================== */


/*
** {==================================================================
** Configuration for time-related stuff
** ===================================================================
*/

/*
** type to represent time_t in Lua
*/
#if !defined(LUA_NUMTIME)	/* { */

#define l_timet			lua_Integer
#define l_pushtime(L,t)		lua_pushinteger(L,(lua_Integer)(t))
#define l_gettime(L,arg)	luaL_checkinteger(L, arg)

#else				/* }{ */

#define l_timet			lua_Number
#define l_pushtime(L,t)		lua_pushnumber(L,(lua_Number)(t))
#define l_gettime(L,arg)	luaL_checknumber(L, arg)

#endif				/* } */


#if !defined(l_gmtime)		/* { */
/*
** By default, Lua uses gmtime/localtime, except when POSIX is available,
** where it uses gmtime_r/localtime_r
*/

#if defined(LUA_USE_POSIX)	/* { */

#define l_gmtime(t,r)		gmtime_r(t,r)
#define l_localtime(t,r)	localtime_r(t,r)

#else				/* }{ */

/* ISO C definitions */
#define l_gmtime(t,r)		((void)(r)->tm_sec, gmtime(t))
#define l_localtime(t,r)	((void)(r)->tm_sec, localtime(t))

#endif				/* } */

#endif				/* } */

/* }================================================================== */


/*
** {==================================================================
** Configuration for 'tmpnam':
** By default, Lua uses tmpnam except when POSIX is available, where
** it uses mkstemp.
** ===================================================================
*/
#if !defined(lua_tmpnam)	/* { */

#if defined(LUA_USE_POSIX)	/* { */

#include <unistd.h>
#include <limits.h>
#include "lstate.h"
#include "ltask.h"

#define LUA_TMPNAMBUFSIZE	32

#if !defined(LUA_TMPNAMTEMPLATE)
#define LUA_TMPNAMTEMPLATE	"/tmp/lua_XXXXXX"
#endif

#define lua_tmpnam(b,e) { \
        strcpy(b, LUA_TMPNAMTEMPLATE); \
        e = mkstemp(b); \
        if (e != -1) close(e); \
        e = (e == -1); }

#else				/* }{ */

/* ISO C definitions */
#define LUA_TMPNAMBUFSIZE	L_tmpnam
#define lua_tmpnam(b,e)		{ e = (tmpnam(b) == NULL); }

#endif				/* } */

#endif				/* } */
/* }================================================================== */


#if !defined(l_system)
#if defined(LUA_USE_IOS)
/* Despite claiming to be ISO C, iOS does not implement 'system'. */
#define l_system(cmd) ((cmd) == NULL ? 0 : -1)
#else
#define l_system(cmd)	system(cmd)  /* default definition */
#endif
#endif


static int os_execute (lua_State *L) {
  const char *cmd = luaL_optstring(L, 1, NULL);
  int stat;
#if defined(LUA_USE_POSIX)
  LuaCallScope scope;
  int failure;
  /* The native permit itself may be occupied by an unrelated shell. */
  if (cmd != NULL && luaQ_cancelcleanupwait(L, 1)) {
    errno = ECANCELED;
    return luaL_execresult(L, -1);
  }
  luaQ_begincall(L, 0, &scope);
  luaQ_entercall(L, &scope);
  errno = 0;
  if (cmd == NULL || !luaPR_execute(L, cmd, &stat))
    stat = l_system(cmd);
  failure = errno;
  luaQ_leavecall(L, &scope);
  errno = failure;
#else
  errno = 0;
  stat = l_system(cmd);
#endif
  if (cmd != NULL)
    return luaL_execresult(L, stat);
  else {
    lua_pushboolean(L, stat);  /* true if there is a shell */
    return 1;
  }
}

#if defined(LUA_USE_POSIX)
static int os_sleep (lua_State *L) {
  lua_Integer ms = luaL_checkinteger(L, 1);
  LuaCallScope scope;
  int result;
  luaL_argcheck(L, ms >= 0 && ms <= INT_MAX, 1, "invalid milliseconds");
  if (luaQ_cancelcleanupwait(L, 0)) return 0;
  luaQ_begincall(L, 0, &scope);
  luaQ_entercall(L, &scope);
  result = luaQ_sleep(L, cast_int(ms));
  luaQ_leavecall(L, &scope);
  return result;
}
#endif


static int os_remove (lua_State *L) {
  const char *filename = luaL_checkstring(L, 1);
  errno = 0;
  return luaL_fileresult(L, remove(filename) == 0, filename);
}


static int os_rename (lua_State *L) {
  const char *fromname = luaL_checkstring(L, 1);
  const char *toname = luaL_checkstring(L, 2);
  errno = 0;
  return luaL_fileresult(L, rename(fromname, toname) == 0, NULL);
}


static int os_tmpname (lua_State *L) {
  char buff[LUA_TMPNAMBUFSIZE];
  int err;
  lua_tmpnam(buff, err);
  if (l_unlikely(err))
    return luaL_error(L, "unable to generate a unique filename");
  lua_pushstring(L, buff);
  return 1;
}


static int os_getenv (lua_State *L) {
  lua_pushstring(L, getenv(luaL_checkstring(L, 1)));  /* if NULL push nil */
  return 1;
}


static int os_clock (lua_State *L) {
  lua_pushnumber(L, ((lua_Number)clock())/(lua_Number)CLOCKS_PER_SEC);
  return 1;
}


/*
** {======================================================
** Time/Date operations
** { year=%Y, month=%m, day=%d, hour=%H, min=%M, sec=%S,
**   wday=%w+1, yday=%j, isdst=? }
** =======================================================
*/

/*
** About the overflow check: an overflow cannot occur when time
** is represented by a lua_Integer, because either lua_Integer is
** large enough to represent all int fields or it is not large enough
** to represent a time that cause a field to overflow.  However, if
** times are represented as doubles and lua_Integer is int, then the
** time 0x1.e1853b0d184f6p+55 would cause an overflow when adding 1900
** to compute the year.
*/
static lua_Integer dateinteger (lua_State *L, const char *key, int value,
                                 int delta) {
  #if (defined(LUA_NUMTIME) && LUA_MAXINTEGER <= INT_MAX)
    if (l_unlikely(value > LUA_MAXINTEGER - delta))
      luaL_error(L, "field '%s' is out-of-bound", key);
  #else
    UNUSED(L);
    UNUSED(key);
  #endif
  return (lua_Integer)value + delta;
}


static const char *const datenames[LUA_DATE_FIELDS] = {
  "year", "month", "day", "hour", "min", "sec", "yday", "wday", "isdst"
};


static unsigned datevalues (lua_State *L, const struct tm *stm, TValue *out) {
  static const int deltas[LUA_DATE_INTEGER_FIELDS] = {1900, 1, 0, 0, 0, 0, 1, 1};
  const int values[LUA_DATE_INTEGER_FIELDS] = {stm->tm_year, stm->tm_mon, stm->tm_mday,
    stm->tm_hour, stm->tm_min, stm->tm_sec, stm->tm_yday, stm->tm_wday};
  unsigned i;
  for (i = 0; i < LUA_DATE_INTEGER_FIELDS; i++)
    setivalue(&out[i], dateinteger(L, datenames[i], values[i], deltas[i]));
  if (stm->tm_isdst < 0) return LUA_DATE_INTEGER_FIELDS;
  if (stm->tm_isdst != 0) setbtvalue(&out[i]);
  else setbfvalue(&out[i]);
  return LUA_DATE_FIELDS;
}

/* Normalize an existing user table through ordinary assignment semantics. */
static void setallfields (lua_State *L, const struct tm *stm) {
  TValue values[LUA_DATE_FIELDS];
  unsigned i, count = datevalues(L, stm, values);
  for (i = 0; i < LUA_DATE_INTEGER_FIELDS; i++) {
    lua_pushinteger(L, ivalue(&values[i]));
    lua_setfield(L, -2, datenames[i]);
  }
  if (count == LUA_DATE_FIELDS) {
    lua_pushboolean(L, ttistrue(&values[LUA_DATE_INTEGER_FIELDS]));
    lua_setfield(L, -2, datenames[LUA_DATE_INTEGER_FIELDS]);
  }
}

/* The library roots its keys for the lifetime of the VM. Initialize the
** private hash before exposing the result on the stack. */
l_sinline void putdatetable (lua_State *L, TValue *values, unsigned count) {
  Table *date = luaH_newfields(L, G(L)->date_keys,
                   G(L)->date_fields[count == LUA_DATE_FIELDS], values, count);
  sethvalue2s(L, L->top.p, date);
  api_incr_top(L);
  luaC_checkGC(L);
}

static void pushdatetable (lua_State *L, const struct tm *stm) {
  TValue values[LUA_DATE_FIELDS];
  unsigned count = datevalues(L, stm, values);
  lua_lock(L);
  putdatetable(L, values, count);
  lua_unlock(L);
}


static int getboolfield (lua_State *L, const char *key) {
  int res;
  res = (lua_getfield(L, -1, key) == LUA_TNIL) ? -1 : lua_toboolean(L, -1);
  lua_pop(L, 1);
  return res;
}


static int getfield (lua_State *L, const char *key, int d, int delta) {
  int isnum;
  int t = lua_getfield(L, -1, key);  /* get field and its type */
  lua_Integer res = lua_tointegerx(L, -1, &isnum);
  if (!isnum) {  /* field is not an integer? */
    if (l_unlikely(t != LUA_TNIL))  /* some other value? */
      return luaL_error(L, "field '%s' is not an integer", key);
    else if (l_unlikely(d < 0))  /* absent field; no default? */
      return luaL_error(L, "field '%s' missing in date table", key);
    res = d;
  }
  else {
    if (!(res >= 0 ? res - delta <= INT_MAX : INT_MIN + delta <= res))
      return luaL_error(L, "field '%s' is out-of-bound", key);
    res -= delta;
  }
  lua_pop(L, 1);
  return (int)res;
}


static const char *checkoption (lua_State *L, const char *conv,
                                size_t convlen, char *buff) {
  const char *option = LUA_STRFTIMEOPTIONS;
  unsigned oplen = 1;  /* length of options being checked */
  for (; *option != '\0' && oplen <= convlen; option += oplen) {
    if (*option == '|')  /* next block? */
      oplen++;  /* will check options with next length (+1) */
    else if (memcmp(conv, option, oplen) == 0) {  /* match? */
      memcpy(buff, conv, oplen);  /* copy valid option to buffer */
      buff[oplen] = '\0';
      return conv + oplen;  /* return next item */
    }
  }
  luaL_argerror(L, 1,
    lua_pushfstring(L, "invalid conversion specifier '%%%s'", conv));
  return conv;  /* to avoid warnings */
}


static time_t l_checktime (lua_State *L, int arg) {
  l_timet t = l_gettime(L, arg);
  luaL_argcheck(L, (time_t)t == t, arg, "time out-of-bounds");
  return (time_t)t;
}


/* maximum size for an individual 'strftime' item */
#define SIZETIMEFMT	250


static int os_date (lua_State *L) {
  size_t slen;
  const char *s = luaL_optlstring(L, 1, "%c", &slen);
  time_t t = luaL_opt(L, l_checktime, 2, time(NULL));
  const char *se = s + slen;  /* 's' end */
  struct tm tmr, *stm;
  if (*s == '!') {  /* UTC? */
    stm = l_gmtime(&t, &tmr);
    s++;  /* skip '!' */
  }
  else
    stm = l_localtime(&t, &tmr);
  if (stm == NULL)  /* invalid date? */
    return luaL_error(L,
                 "date result cannot be represented in this installation");
  if (strcmp(s, "*t") == 0) {
    pushdatetable(L, stm);
  }
  else {
    char cc[4];  /* buffer for individual conversion specifiers */
    luaL_Buffer b;
    cc[0] = '%';
    luaL_buffinit(L, &b);
    while (s < se) {
      if (*s != '%')  /* not a conversion specifier? */
        luaL_addchar(&b, *s++);
      else {
        size_t reslen;
        char *buff = luaL_prepbuffsize(&b, SIZETIMEFMT);
        s++;  /* skip '%' */
        /* copy specifier to 'cc' */
        s = checkoption(L, s, ct_diff2sz(se - s), cc + 1);
        reslen = strftime(buff, SIZETIMEFMT, cc, stm);
        luaL_addsize(&b, reslen);
      }
    }
    luaL_pushresult(&b);
  }
  return 1;
}

#if LUA_DATE_PROJECTION
int luaB_datefieldname (const TString *name) {
  unsigned index;
  const char *bytes = getshrstr(name);
  for (index = 0; index < LUA_DATE_FIELDS; index++) {
    size_t length = strlen(datenames[index]);
    if (cast_sizet(name->shrlen) == length &&
        memcmp(bytes, datenames[index], length) == 0)
      return 1;
  }
  return 0;
}

int luaB_trydatefield (lua_State *L, StkId func, const TString *name,
                       const Instruction *field) {
#if !defined(LUA_NUMTIME)
  CallInfo *caller = L->ci;
  const TValue *format = s2v(func + 1), *time = s2v(func + 2);
  NativeStackContext *context;
  const char *bytes;
  time_t timestamp;
  struct tm storage, *date;
  TValue values[LUA_DATE_FIELDS];
  unsigned index, count;
  int utc;
  if (!checktag(s2v(func), LUA_VLCF) || fvalue(s2v(func)) != os_date ||
      L->poll_remaining <= 1 || L->policy != NULL || gethookmask(L) ||
      luaTK_hasstops(L) ||
      (L->openupval != NULL && L->openupval->level >= savestack(L, func)) ||
      !ttisshrstring(format) || !ttisinteger(time)) return 0;
  bytes = getshrstr(tsvalue(format));
  utc = tsvalue(format)->shrlen == 3 && memcmp(bytes, "!*t", 3) == 0;
  if (!utc && (tsvalue(format)->shrlen != 2 || memcmp(bytes, "*t", 2) != 0))
    return 0;
  timestamp = cast(time_t, ivalue(time));
  if (timestamp != ivalue(time)) return 0;
  for (index = 0; index < LUA_DATE_FIELDS && G(L)->date_keys[index] != name; ++index)
    ;
  if (index == LUA_DATE_FIELDS) return 0;
  caller->u.l.rootpc = field - 1;
  caller->u.l.savedpc = field;
  L->top.p = func + 3;
  context = luaW_trynativeframe(L, func, 1 + 1);
  if (context == NULL) return 0;
  /* The real C frame makes both arguments visible and releases managed
  ** capacity while the libc time-zone code can block. */
  date = utc ? l_gmtime(&timestamp, &storage) : l_localtime(&timestamp, &storage);
  if (date == NULL)
    return luaL_error(L, "date result cannot be represented in this installation");
  luaW_returnnative(L, NULL, context);
  count = datevalues(L, date, values);
  func = L->ci->func.p;
  if (L->ci->callstatus != (CIST_C | (1 + 1)) || gethookmask(L) ||
      L->policy != NULL || L->task_nursery_pending || luaTK_hasstops(L) ||
      L->poll_remaining <= 1 ||
      (L->openupval != NULL && L->openupval->level >= savestack(L, func))) {
    putdatetable(L, values, count);
    luaD_poscall(L, L->ci, 1);
    if (L->task_nursery_pending && L->native_depth == 0 && isLua(L->ci))
      L->poll_remaining = 1;
    return LUA_DATE_RETURNED_TABLE;
  }
  if (index < count) { setobj2s(L, func, &values[index]); }
  else setnilvalue2s(func);
  L->top.p = func + 1;
  L->ci = caller;
  --L->poll_remaining;
  if (l_unlikely(luaTK_hasstops(L))) luaTK_deliverstop(L);
  if (l_unlikely(L->policy != NULL)) luaCP_checklimit(L);
  return LUA_DATE_RETURNED_FIELD;
#else
  UNUSED(L); UNUSED(func); UNUSED(name); UNUSED(field);
  return 0;
#endif
}
#endif


static int os_time (lua_State *L) {
  time_t t;
  if (lua_isnoneornil(L, 1))  /* called without args? */
    t = time(NULL);  /* get current time */
  else {
    struct tm ts;
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_settop(L, 1);  /* make sure table is at the top */
    ts.tm_year = getfield(L, "year", -1, 1900);
    ts.tm_mon = getfield(L, "month", -1, 1);
    ts.tm_mday = getfield(L, "day", -1, 0);
    ts.tm_hour = getfield(L, "hour", 12, 0);
    ts.tm_min = getfield(L, "min", 0, 0);
    ts.tm_sec = getfield(L, "sec", 0, 0);
    ts.tm_isdst = getboolfield(L, "isdst");
    t = mktime(&ts);
    setallfields(L, &ts);  /* update fields with normalized values */
  }
  if (t != (time_t)(l_timet)t || t == (time_t)(-1))
    return luaL_error(L,
                  "time result cannot be represented in this installation");
  l_pushtime(L, t);
  return 1;
}


int luaB_osdifftime (lua_State *L) {
  time_t t1 = l_checktime(L, 1);
  time_t t2 = l_checktime(L, 2);
  lua_pushnumber(L, (lua_Number)difftime(t1, t2));
  return 1;
}


int luaB_leafdifftime (const TValue *first, const TValue *second,
                       TValue *result) {
#if !defined(LUA_NUMTIME)
  if (ttisinteger(first) && ttisinteger(second)) {
    lua_Integer a = ivalue(first), b = ivalue(second);
    time_t t1 = (time_t)a, t2 = (time_t)b;
    if (t1 == a && t2 == b) {
      setfltvalue(result, (lua_Number)difftime(t1, t2));
      return 1;
    }
  }
#else
  UNUSED(first);
  UNUSED(second);
  UNUSED(result);
#endif
  return -1;
}

/* }====================================================== */


static int os_setlocale (lua_State *L) {
  static const int cat[] = {LC_ALL, LC_COLLATE, LC_CTYPE, LC_MONETARY,
                      LC_NUMERIC, LC_TIME};
  static const char *const catnames[] = {"all", "collate", "ctype", "monetary",
     "numeric", "time", NULL};
  const char *l = luaL_optstring(L, 1, NULL);
  int op = luaL_checkoption(L, 2, "all", catnames);
  lua_pushstring(L, setlocale(cat[op], l));
  return 1;
}


static int os_exit (lua_State *L) {
  int status;
  int close = lua_toboolean(L, 2);
  if (lua_isboolean(L, 1))
    status = (lua_toboolean(L, 1) ? EXIT_SUCCESS : EXIT_FAILURE);
  else
    status = (int)luaL_optinteger(L, 1, EXIT_SUCCESS);
#if defined(LUA_USE_POSIX)
  {
    LuaExecution *execution = luaQ_current();
    if (execution != NULL && execution->scheduler != NULL) {
      /* Workers cannot close their scheduler. The CLI owner can close an
      ** explicit group once it has collected all of the task handles. */
      if (close && G(L)->cli_interrupt != NULL)
        luaQ_requestcliexit(L, status);
      luaPR_exit(L, status);
    }
  }
  if (!close) luaPR_exit(L, status);
#endif
  if (close) {
    /* Closing the VM retires this call permanently. */
    (void)luaW_suspendapi();
    lua_close(L);
  }
  if (L) exit(status);  /* 'if' to avoid warnings for unreachable 'return' */
  return 0;
}


static const luaL_Reg syslib[] = {
  {"clock",     os_clock},
  {"date",      os_date},
#if !defined(LUA_USE_POSIX)
  {"execute",   os_execute},
#endif
  {"getenv",    os_getenv},
  {"remove",    os_remove},
  {"rename",    os_rename},
  {"setlocale", os_setlocale},
  {"time",      os_time},
  {"tmpname",   os_tmpname},
  {NULL, NULL}
};

/* }====================================================== */



LUAMOD_API int luaopen_os (lua_State *L) {
  unsigned i;
  lua_lock(L);
  for (i = 0; i < LUA_DATE_FIELDS; i++)
    luaS_anchorkey(L, &G(L)->date_keys[i], datenames[i]);
  luaH_planfields(G(L)->date_keys, G(L)->date_fields[0], LUA_DATE_INTEGER_FIELDS);
  luaH_planfields(G(L)->date_keys, G(L)->date_fields[1], LUA_DATE_FIELDS);
  lua_unlock(L);
  luaL_newlib(L, syslib);
#if defined(LUA_USE_POSIX)
  luaQ_pushmanaged(L, os_execute, 0);
  lua_setfield(L, -2, "execute");
  luaQ_pushmanaged(L, os_sleep, 0);
  lua_setfield(L, -2, "sleep");
#endif
  luaQ_pushmanaged(L, luaB_osdifftime, 0);
  lua_setfield(L, -2, "difftime");
  luaQ_pushmanaged(L, os_exit, 0);
  lua_setfield(L, -2, "exit");
  return 1;
}

