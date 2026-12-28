/*
** $Id: lauxlib.h $
** Auxiliary functions for building Lua libraries
** See Copyright Notice in lua.h
*/


#ifndef lauxlib_h
#define lauxlib_h


#include <stddef.h>
#include <stdio.h>

#include "luaconf.h"
#include "lua.h"


/* global table */
#define LUA_GNAME	"_G"


/** Auxiliary byte buffer. Initialize with luaL_buffinit and finish with
 * luaL_pushresult. Buffer operations can use the Lua stack. */
typedef struct luaL_Buffer luaL_Buffer;


/* extra error code for 'luaL_loadfilex' */
#define LUA_ERRFILE     (LUA_ERRERR+1)


/* key, in the registry, for table of loaded modules */
#define LUA_LOADED_TABLE	"_LOADED"


/* key, in the registry, for table of preloaded loaders */
#define LUA_PRELOAD_TABLE	"_PRELOAD"


/** Name and function pair for luaL_setfuncs. End the array with a NULL name. */
typedef struct luaL_Reg {
  /** Registration name, or NULL to end the array. */
  const char *name;
  /** Function to register. NULL installs false for a named entry. */
  lua_CFunction func;
} luaL_Reg;


#define LUAL_NUMSIZES	(sizeof(lua_Integer)*16 + sizeof(lua_Number))

/** Checks the Lua version and numeric type sizes. Raises a Lua error on
 * mismatch. Use luaL_checkversion() to supply the build settings. */
LUALIB_API void (luaL_checkversion_) (lua_State *L, lua_Number ver, size_t sz);
#define luaL_checkversion(L)  \
	  luaL_checkversion_(L, LUA_VERSION_NUM, LUAL_NUMSIZES)

/** Pushes the named metatable field if present and returns its Lua type. */
LUALIB_API int (luaL_getmetafield) (lua_State *L, int obj, const char *e);
/** Calls the named metamethod with the object as argument and pushes its
 * result if present. */
LUALIB_API int (luaL_callmeta) (lua_State *L, int obj, const char *e);
/** Pushes the Lua string representation of a value, honoring __tostring,
 * and returns a borrowed pointer. */
LUALIB_API const char *(luaL_tolstring) (lua_State *L, int idx, size_t *len);
/** Raises an error for an invalid C function argument. */
LUALIB_API int (luaL_argerror) (lua_State *L, int arg, const char *extramsg);
/** Raises an argument error with the expected type name. */
LUALIB_API int (luaL_typeerror) (lua_State *L, int arg, const char *tname);
/** Checks a string-compatible argument and returns its borrowed bytes and
 * optional length. */
LUALIB_API const char *(luaL_checklstring) (lua_State *L, int arg,
                                                          size_t *l);
/** Reads a string-compatible argument, or uses the supplied default for nil
 * or omission. */
LUALIB_API const char *(luaL_optlstring) (lua_State *L, int arg,
                                          const char *def, size_t *l);
/** Checks and converts an argument to a Lua number. */
LUALIB_API lua_Number (luaL_checknumber) (lua_State *L, int arg);
/** Checks and converts a number argument, using the default for nil or
 * omission. */
LUALIB_API lua_Number (luaL_optnumber) (lua_State *L, int arg, lua_Number def);

/** Converts an argument to a lua_Integer or raises an argument error. */
LUALIB_API lua_Integer (luaL_checkinteger) (lua_State *L, int arg);
/** Checks and converts an integer argument, using the default for nil or
 * omission. */
LUALIB_API lua_Integer (luaL_optinteger) (lua_State *L, int arg,
                                          lua_Integer def);

/** Ensures stack space or raises a Lua error with the supplied context. */
LUALIB_API void (luaL_checkstack) (lua_State *L, int sz, const char *msg);
/** Raises an argument error unless the value has the requested Lua type. */
LUALIB_API void (luaL_checktype) (lua_State *L, int arg, int t);
/** Checks for a supplied argument. An explicit nil is accepted. */
LUALIB_API void (luaL_checkany) (lua_State *L, int arg);

/** Pushes the named registry metatable, creating it if needed. Returns true
 * on creation. */
LUALIB_API int   (luaL_newmetatable) (lua_State *L, const char *tname);
/** Sets the stack-top object's metatable from the named registry entry. */
LUALIB_API void  (luaL_setmetatable) (lua_State *L, const char *tname);
/** Returns userdata storage if its metatable matches the named registry
 * metatable, or NULL. */
LUALIB_API void *(luaL_testudata) (lua_State *L, int ud, const char *tname);
/** Checks userdata against the named registry metatable and returns its
 * storage. */
LUALIB_API void *(luaL_checkudata) (lua_State *L, int ud, const char *tname);

/** Pushes a source location prefix for the given call level. */
LUALIB_API void (luaL_where) (lua_State *L, int lvl);
/** Raises a formatted Lua error with source-location context. %I takes a
 * lua_Integer. */
LUALIB_API int (luaL_error) (lua_State *L, const char *fmt, ...);

/** Checks an argument against a NULL-terminated string list and returns the
 * matching index. */
LUALIB_API int (luaL_checkoption) (lua_State *L, int arg, const char *def,
                                   const char *const lst[]);

/** Pushes Lua file-operation results and returns their count. */
LUALIB_API int (luaL_fileresult) (lua_State *L, int stat, const char *fname);
/** Converts a process exit status into Lua results and returns their count. */
LUALIB_API int (luaL_execresult) (lua_State *L, int stat);

/** Runs the standard Lua allocator for an allocation, resize, or free
 * request. */
LUALIB_API void *(luaL_alloc) (void *ud, void *ptr, size_t osize,
                                                    size_t nsize);


/* predefined references */
#define LUA_NOREF       (-2)
#define LUA_REFNIL      (-1)

/** Pops the stack-top value into a table and returns its integer reference. */
LUALIB_API int (luaL_ref) (lua_State *L, int t);
/** Releases a reference in the table that owns it. */
LUALIB_API void (luaL_unref) (lua_State *L, int t, int ref);

/** Loads a file without executing it. NULL filename reads standard input.
 * Pushes the compiled function or an error and returns a Lua status. */
LUALIB_API int (luaL_loadfilex) (lua_State *L, const char *filename,
                                               const char *mode);

#define luaL_loadfile(L,f)	luaL_loadfilex(L,f,NULL)

/** Loads a byte buffer without executing it. Pushes the compiled function
 * or an error and returns a Lua status. */
LUALIB_API int (luaL_loadbufferx) (lua_State *L, const char *buff, size_t sz,
                                   const char *name, const char *mode);
/** Loads a NUL-terminated string without executing it. Pushes the compiled
 * function or an error and returns a Lua status. */
LUALIB_API int (luaL_loadstring) (lua_State *L, const char *s);

/** Creates a VM with the standard allocator, or returns NULL on failure.
 * Close it with lua_close(). */
LUALIB_API lua_State *(luaL_newstate) (void);

/** Returns a seed suitable for initializing Lua string hashing. */
LUALIB_API unsigned (luaL_makeseed) (lua_State *L);

/** Evaluates the Lua length operation and requires an integer result. */
LUALIB_API lua_Integer (luaL_len) (lua_State *L, int idx);

/** Appends a string with every literal pattern occurrence replaced.
 * An empty pattern matches once at each byte boundary, including both ends. */
LUALIB_API void (luaL_addgsub) (luaL_Buffer *b, const char *s,
                                     const char *p, const char *r);
/** Pushes the result of the same literal substitution as luaL_addgsub
 * and returns its bytes. */
LUALIB_API const char *(luaL_gsub) (lua_State *L, const char *s,
                                    const char *p, const char *r);

/** Registers functions in the table below the upvalue initializers and pops
 * those initializers. An entry with a NULL name ends the list. A named
 * entry with a NULL function installs false. */
LUALIB_API void (luaL_setfuncs) (lua_State *L, const luaL_Reg *l, int nup);

/** Pushes a named subtable and returns true if it existed. Otherwise
 * creates and stores a new table and returns false. */
LUALIB_API int (luaL_getsubtable) (lua_State *L, int idx, const char *fname);

/** Pushes a traceback for the selected thread, optionally prefixed by a
 * message. */
LUALIB_API void (luaL_traceback) (lua_State *L, lua_State *L1,
                                  const char *msg, int level);

/** Loads a module through its opener if needed and pushes its cached value. */
LUALIB_API void (luaL_requiref) (lua_State *L, const char *modname,
                                 lua_CFunction openf, int glb);

/*
** ===============================================================
** some useful macros
** ===============================================================
*/


#define luaL_newlibtable(L,l)	\
  lua_createtable(L, 0, sizeof(l)/sizeof((l)[0]) - 1)

#define luaL_newlib(L,l)  \
  (luaL_checkversion(L), luaL_newlibtable(L,l), luaL_setfuncs(L,l,0))

#define luaL_argcheck(L, cond,arg,extramsg)	\
	((void)(luai_likely(cond) || luaL_argerror(L, (arg), (extramsg))))

#define luaL_argexpected(L,cond,arg,tname)	\
	((void)(luai_likely(cond) || luaL_typeerror(L, (arg), (tname))))

#define luaL_checkstring(L,n)	(luaL_checklstring(L, (n), NULL))
#define luaL_optstring(L,n,d)	(luaL_optlstring(L, (n), (d), NULL))

#define luaL_typename(L,i)	lua_typename(L, lua_type(L,(i)))

#define luaL_dofile(L, fn) \
	(luaL_loadfile(L, fn) || lua_pcall(L, 0, LUA_MULTRET, 0))

#define luaL_dostring(L, s) \
	(luaL_loadstring(L, s) || lua_pcall(L, 0, LUA_MULTRET, 0))

#define luaL_getmetatable(L,n)	(lua_getfield(L, LUA_REGISTRYINDEX, (n)))

#define luaL_opt(L,f,n,d)	(lua_isnoneornil(L,(n)) ? (d) : f(L,(n)))

#define luaL_loadbuffer(L,s,sz,n)	luaL_loadbufferx(L,s,sz,n,NULL)


/*
** Perform arithmetic operations on lua_Integer values with wrap-around
** semantics, as the Lua core does.
*/
#define luaL_intop(op,v1,v2)  \
	((lua_Integer)((lua_Unsigned)(v1) op (lua_Unsigned)(v2)))


/* push the value used to represent failure/error */
#if defined(LUA_FAILISFALSE)
#define luaL_pushfail(L)	lua_pushboolean(L, 0)
#else
#define luaL_pushfail(L)	lua_pushnil(L)
#endif



/*
** {======================================================
** Generic Buffer manipulation
** =======================================================
*/

struct luaL_Buffer {
  /** Current data pointer. Growth may invalidate it. */
  char *b;
  /** Current capacity in bytes. */
  size_t size;
  /** Number of bytes in use. */
  size_t n;
  /** State used by the buffer. */
  lua_State *L;
  union {
    LUAI_MAXALIGN;  /* ensure maximum alignment for buffer */
    char b[LUAL_BUFFERSIZE];  /* initial buffer */
  } init;
};


#define luaL_bufflen(bf)	((bf)->n)
#define luaL_buffaddr(bf)	((bf)->b)


#define luaL_addchar(B,c) \
  ((void)((B)->n < (B)->size || luaL_prepbuffsize((B), 1)), \
   ((B)->b[(B)->n++] = (c)))

#define luaL_addsize(B,s)	((B)->n += (s))

#define luaL_buffsub(B,s)	((B)->n -= (s))

/** Initializes a Lua auxiliary string buffer. */
LUALIB_API void (luaL_buffinit) (lua_State *L, luaL_Buffer *B);
/** Reserves writable buffer space. Commit written bytes with
 * luaL_addsize(). */
LUALIB_API char *(luaL_prepbuffsize) (luaL_Buffer *B, size_t sz);
/** Appends a sized byte string to the auxiliary buffer. */
LUALIB_API void (luaL_addlstring) (luaL_Buffer *B, const char *s, size_t l);
/** Appends a NUL-terminated string to the auxiliary buffer. */
LUALIB_API void (luaL_addstring) (luaL_Buffer *B, const char *s);
/** Pops the stack-top string and appends it to the auxiliary buffer. */
LUALIB_API void (luaL_addvalue) (luaL_Buffer *B);
/** Finishes the auxiliary buffer and pushes the resulting Lua string. */
LUALIB_API void (luaL_pushresult) (luaL_Buffer *B);
/** Commits the final written bytes, finishes the buffer, and pushes the
 * string. */
LUALIB_API void (luaL_pushresultsize) (luaL_Buffer *B, size_t sz);
/** Initializes an auxiliary buffer and reserves writable space. */
LUALIB_API char *(luaL_buffinitsize) (lua_State *L, luaL_Buffer *B, size_t sz);

#define luaL_prepbuffer(B)	luaL_prepbuffsize(B, LUAL_BUFFERSIZE)

/* }====================================================== */



/*
** {======================================================
** File handles for IO library
** =======================================================
*/

/*
** A file handle is a userdata with metatable 'LUA_FILEHANDLE' and
** initial structure 'luaL_Stream' (it may contain other fields
** after that initial structure).
*/

#define LUA_FILEHANDLE          "FILE*"


/** Initial fields of a standard I/O file handle. */
typedef struct luaL_Stream {
  /** Underlying stream. May be NULL during creation. */
  FILE *f;
  /** Close function, or NULL after closing. */
  lua_CFunction closef;
} luaL_Stream;

/* }====================================================== */


/*
** {============================================================
** Compatibility with deprecated conversions
** =============================================================
*/
#if defined(LUA_COMPAT_APIINTCASTS)

#define luaL_checkunsigned(L,a)	((lua_Unsigned)luaL_checkinteger(L,a))
#define luaL_optunsigned(L,a,d)	\
	((lua_Unsigned)luaL_optinteger(L,a,(lua_Integer)(d)))

#define luaL_checkint(L,n)	((int)luaL_checkinteger(L, (n)))
#define luaL_optint(L,n,d)	((int)luaL_optinteger(L, (n), (d)))

#define luaL_checklong(L,n)	((long)luaL_checkinteger(L, (n)))
#define luaL_optlong(L,n,d)	((long)luaL_optinteger(L, (n), (d)))

#endif
/* }============================================================ */



#endif


