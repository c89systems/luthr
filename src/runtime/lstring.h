/*
** $Id: lstring.h $
** String table (keep all strings handled by Lua)
** See Copyright Notice in lua.h
*/

#ifndef lstring_h
#define lstring_h

#include <string.h>

#include "lgc.h"
#include "lobject.h"
#include "lstate.h"


/*
** Memory-allocation error message must be preallocated (it cannot
** be created after memory is exhausted)
*/
#define MEMERRMSG       "not enough memory"


/*
** Maximum length for short strings, that is, strings that are
** internalized. (Cannot be smaller than reserved words or tags for
** metamethods, as these strings must be internalized;
** #("function") = 8, #("__newindex") = 10.)
*/
#if !defined(LUAI_MAXSHORTLEN)
#define LUAI_MAXSHORTLEN	40
#endif

LUAI_FUNC unsigned luaS_hash (const char *str, size_t len, unsigned seed);

/* Mix aligned buffer addresses with the 32-bit golden ratio multiplier.
** The high half of the scaled product selects a row for any cache size.
** The address is only a hint. Callers must still compare the bytes. */
l_sinline unsigned luaS_cstringset (const char *str) {
  uint32_t hash = point2uint(str) * UINT32_C(0x9e3779b9);
  return cast_uint((cast(uint64_t, hash) * STRCACHE_N) >> 32);
}

/* Fixed-size comparisons let the compiler inline short cache probes.
** The ends can overlap, but neither read extends past the input. */
l_sinline int luaS_samebytes (const char *a, const char *b, size_t len) {
  if (len >= 4 && len <= 8)
    return memcmp(a, b, 4) == 0 && memcmp(a + len - 4, b + len - 4, 4) == 0;
  if (len > 8 && len <= 16)
    return memcmp(a, b, 8) == 0 && memcmp(a + len - 8, b + len - 8, 8) == 0;
  if (len >= 2 && len < 4)
    return memcmp(a, b, 2) == 0 && memcmp(a + len - 2, b + len - 2, 2) == 0;
  return memcmp(a, b, len) == 0;
}


/*
** Size of a short TString: Size of the header plus space for the string
** itself (including final '\0').
*/
#define sizestrshr(l)  \
	(offsetof(TString, contents) + ((l) + 1) * sizeof(char))
/* Inline long strings keep their immutable hash seed immediately before
** the bytes. On 32-bit hosts the seed fits in the last header word. */
#define LUA_STRING_PREFIX (offsetof(TString, contents) + sizeof(char *))
#define REGULAR_STRING_HEADER (LUA_STRING_PREFIX + sizeof(unsigned int))
#define sizestrreg(l) (REGULAR_STRING_HEADER + (l) + 1)

#if UINTPTR_MAX == UINT32_MAX
_Static_assert(offsetof(TString, seed) == LUA_STRING_PREFIX,
               "inline seed must follow the contents pointer");
#else
_Static_assert(sizeof(TString) == LUA_STRING_PREFIX,
               "inline seed must follow the string header");
#endif

/* Bound construction and concatenation with the largest string header. */
_Static_assert(sizeof(LuaOwnedString) >= REGULAR_STRING_HEADER,
               "inline string header exceeds the string size bound");


#define luaS_newliteral(L, s)	(luaS_newlstr(L, "" s, \
                                 (sizeof(s)/sizeof(char))-1))


/* Only fixed short strings have a classification. Keywords store their
** token offset. Cached metamethod names carry the table flag to clear. */
enum { LUA_METHOD_NAME = 0x80 };
#define luaS_methodname(tm) cast_byte(LUA_METHOD_NAME | (1u << (tm)))
#define isreserved(s) \
  (strisinterned(s) && (s)->extra != 0 && (s)->extra < LUA_METHOD_NAME)


/*
** equality for short strings, which are always internalized
*/
#define eqshrstr(a,b)	check_exp((a)->tt == LUA_VSHRSTR, (a) == (b))


LUAI_FUNC unsigned luaS_computelonghash (TString *ts);

l_sinline unsigned luaS_hashlongstr (TString *ts) {
  unsigned hash = __atomic_load_n(&ts->hash, __ATOMIC_RELAXED);
  lua_assert(ts->tt == LUA_VLNGSTR);
  return l_unlikely(hash == 0) ? luaS_computelonghash(ts) : hash;
}

LUAI_FUNC void luaS_finishlongstr (TString *ts);
LUAI_FUNC void luaS_buildlongstr (lua_State *L, TString *ts, const char *src,
                                  unsigned *work);
LUAI_FUNC int luaS_eqstr (TString *a, TString *b);
LUAI_FUNC void luaS_shrink (lua_State *L);
LUAI_FUNC void luaS_freeindex (lua_State *L, LuaStringIndex *index);
LUAI_FUNC unsigned luaS_indexsize (const stringtable *table);
LUAI_FUNC void luaS_clearcache (global_State *g);
LUAI_FUNC void luaS_init (lua_State *L);
LUAI_FUNC void luaS_remove (lua_State *L, TString *ts);
LUAI_FUNC int luaS_tryretire (lua_State *L, TString *ts);
LUAI_FUNC Udata *luaS_newudata (lua_State *L, size_t s,
                                              unsigned short nuvalue);
LUAI_FUNC TString *luaS_newlstr (lua_State *L, const char *str, size_t l);
LUAI_FUNC TString *luaS_cachelstr (lua_State *L, const char *str, size_t len);
LUAI_FUNC TString *luaS_tryresultlstr (lua_State *L, const char *str, size_t len);
LUAI_FUNC TString *luaS_borrowshort (lua_State *L, const char *str, size_t len);
LUAI_FUNC TString *luaS_trycachedshort (lua_State *L, const char *str, size_t len);
/* A managed matcher can reuse or allocate a capture without parking. */
LUAI_FUNC TString *luaS_trycapture (lua_State *L, const char *str, size_t len);
LUAI_FUNC TString *luaS_trylongstr (lua_State *L, const char *str, size_t len,
                                    int *fresh);
LUAI_FUNC void luaS_recyclelongstr (lua_State *L, TString *string);

/* A set may contain results from either string constructor. The tag lets
** a C-string lookup use strcmp without accepting a cached binary prefix. */
enum { LUA_CACHE_BINARY = 1 };
_Static_assert(_Alignof(TString) > LUA_CACHE_BINARY, "string cache tag alignment");

LUAI_FUNC TString *luaS_borrowcstring (lua_State *L, const char *str);
LUAI_FUNC TString *luaS_borrowfield (lua_State *L, const char *k);
LUAI_FUNC TString *luaS_new (lua_State *L, const char *str);
/* Initialize a permanent string root while holding managed stack access. */
LUAI_FUNC void luaS_anchorkey (lua_State *L, TString **root, const char *name);
LUAI_FUNC TString *luaS_createlngstrobj (lua_State *L, size_t l, int result);
LUAI_FUNC TString *luaS_newextlstr (lua_State *L,
		const char *s, size_t len, lua_Alloc falloc, void *ud);
LUAI_FUNC size_t luaS_sizelngstr (size_t len, int kind);
LUAI_FUNC TString *luaS_normstr (lua_State *L, TString *ts);

l_sinline size_t luaS_size (const TString *ts) {
  return strisshr(ts) ? sizestrshr(cast_uint(ts->shrlen))
                      : luaS_sizelngstr(ts->u.lnglen, ts->shrlen);
}

#endif
