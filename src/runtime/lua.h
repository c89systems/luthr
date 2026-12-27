/*
** $Id: lua.h $
** Lua - A Scripting Language
** Lua.org, PUC-Rio, Brazil (www.lua.org)
** See Copyright Notice at the end of this file
*/


#ifndef lua_h
#define lua_h

#include <stdarg.h>
#include <stddef.h>


#define LUA_COPYRIGHT	LUA_RELEASE " Copyright (C) 1994-2026 Lua.org, PUC-Rio"
#define LUA_AUTHORS	"R. Ierusalimschy, L. H. de Figueiredo, W. Celes"


#define LUA_VERSION_MAJOR_N	5
#define LUA_VERSION_MINOR_N	5
#define LUA_VERSION_RELEASE_N	1

#define LUA_VERSION_NUM  (LUA_VERSION_MAJOR_N * 100 + LUA_VERSION_MINOR_N)
#define LUA_VERSION_RELEASE_NUM  (LUA_VERSION_NUM * 100 + LUA_VERSION_RELEASE_N)


#include "luaconf.h"


/* mark for precompiled code ('<esc>Lua') */
#define LUA_SIGNATURE	"\x1bLua"

/* option for multiple returns in 'lua_pcall' and 'lua_call' */
#define LUA_MULTRET	(-1)


/*
** Pseudo-indices
** (The stack size is limited to INT_MAX/2; we keep some free empty
** space after that to help overflow detection.)
*/
#define LUA_REGISTRYINDEX	(-(INT_MAX/2 + 1000))
#define lua_upvalueindex(i)	(LUA_REGISTRYINDEX - (i))


/* thread status */
#define LUA_OK		0
#define LUA_YIELD	1
#define LUA_ERRRUN	2
#define LUA_ERRSYNTAX	3
#define LUA_ERRMEM	4
#define LUA_ERRERR	5


/** Opaque handle for one Lua stack in a VM. Serialize host access to each
 * stack. Keep child threads rooted while retaining a pointer to them. */
typedef struct lua_State lua_State;


/*
** basic types
*/
#define LUA_TNONE		(-1)

#define LUA_TNIL		0
#define LUA_TBOOLEAN		1
#define LUA_TLIGHTUSERDATA	2
#define LUA_TNUMBER		3
#define LUA_TSTRING		4
#define LUA_TTABLE		5
#define LUA_TFUNCTION		6
#define LUA_TUSERDATA		7
#define LUA_TTHREAD		8

#define LUA_NUMTYPES		9



/* minimum Lua stack available to a C function */
#define LUA_MINSTACK	20


/* predefined values in the registry */
/* index 1 is reserved for the reference mechanism */
#define LUA_RIDX_GLOBALS	2
#define LUA_RIDX_MAINTHREAD	3
#define LUA_RIDX_LAST		3


/** Lua floating-point number, configured as double. */
typedef LUA_NUMBER lua_Number;


/** Signed Lua integer, configured for 64 bits. */
typedef LUA_INTEGER lua_Integer;

/* unsigned integer type */
typedef LUA_UNSIGNED lua_Unsigned;

/* type for continuation-function contexts */
typedef LUA_KCONTEXT lua_KContext;


/** Receives arguments on the Lua stack and returns the number of results. */
typedef int (*lua_CFunction) (lua_State *L);

/** Continues a suspended C call with its status and saved context. */
typedef int (*lua_KFunction) (lua_State *L, int status, lua_KContext ctx);


/** Supplies bytes valid until the next reader call. Set *sz to their length.
 * Return NULL or set *sz to zero to signal end of input. */
typedef const char * (*lua_Reader) (lua_State *L, void *ud, size_t *sz);

/** Consume borrowed bytes. NULL data and zero size signal end of dump.
 * Return zero to continue or a nonzero status to stop. */
typedef int (*lua_Writer) (lua_State *L, const void *p, size_t sz, void *ud);


/** Free ptr and return NULL when nsize is zero. Otherwise allocate or
 * resize, returning NULL on failure without freeing the original. */
typedef void * (*lua_Alloc) (void *ud, void *ptr, size_t osize, size_t nsize);


/** Receives a warning fragment. Nonzero tocont means more will follow. */
typedef void (*lua_WarnFunction) (void *ud, const char *msg, int tocont);


/** Debug record. Use lua_getinfo to fill selected fields. Strings are
 * borrowed from Lua. */
typedef struct lua_Debug lua_Debug;


/** Receives a borrowed debug record for one enabled hook event. */
typedef void (*lua_Hook) (lua_State *L, lua_Debug *ar);


/*
** generic extra include file
*/
#if defined(LUA_USER_H)
#include LUA_USER_H
#endif


/*
** RCS ident string
*/
extern const char lua_ident[];


/*
** state manipulation
*/
/** Creates a VM with the supplied allocator and hash seed, or returns NULL
 * on failure. Close it with lua_close(). */
LUA_API lua_State *(lua_newstate) (lua_Alloc f, void *ud, unsigned seed);
/** Closes the VM, runs its finalizers, and releases state memory. Retire
 * the scheduler and its handles first. */
LUA_API void       (lua_close) (lua_State *L);
/** Pushes a coroutine sharing the VM and returns its state. Keep a Lua
 * reference while the host uses it. Serialize access to each stack. */
LUA_API lua_State *(lua_newthread) (lua_State *L);
/** Resets a coroutine and closes pending to-be-closed variables. Pass NULL
 * for a host caller. Returns a Lua status and leaves any error on top. */
LUA_API int        (lua_closethread) (lua_State *L, lua_State *from);

/** Atomically replaces the VM-wide panic handler and returns the previous
 * handler. All coroutines share this setting. Returning from a panic
 * handler aborts the process. */
LUA_API lua_CFunction (lua_atpanic) (lua_State *L, lua_CFunction panicf);


/** Returns the Lua API version number. */
LUA_API lua_Number (lua_version) (lua_State *L);


/*
** basic stack manipulation
*/
/** Converts a relative stack index to one independent of the stack height. */
LUA_API int   (lua_absindex) (lua_State *L, int idx);
/** Returns the number of values on the Lua stack. */
LUA_API int   (lua_gettop) (lua_State *L);
/** Sets the stack height. Negative indices count from the top. Growth fills
 * with nil and shrinking can run close methods. */
LUA_API void  (lua_settop) (lua_State *L, int idx);
/** Pushes a copy of the value at the given index. */
LUA_API void  (lua_pushvalue) (lua_State *L, int idx);
/** Rotates stack values from the given index through the top. */
LUA_API void  (lua_rotate) (lua_State *L, int idx, int n);
/** Copies a value to an existing stack index, replacing its previous value. */
LUA_API void  (lua_copy) (lua_State *L, int fromidx, int toidx);
/** Ensures room for extra stack values and returns false if growth fails. */
LUA_API int   (lua_checkstack) (lua_State *L, int n);

/** Moves values from the source top to the destination top. Both threads
 * must share a VM. */
LUA_API void  (lua_xmove) (lua_State *from, lua_State *to, int n);


/*
** access functions (stack -> C)
*/

/** Tests for a number or a string convertible to a number. */
LUA_API int             (lua_isnumber) (lua_State *L, int idx);
/** Tests for a string or a number convertible to a string. */
LUA_API int             (lua_isstring) (lua_State *L, int idx);
/** Tests whether the value is a C function. */
LUA_API int             (lua_iscfunction) (lua_State *L, int idx);
/** Tests whether the value has Lua's integer subtype. */
LUA_API int             (lua_isinteger) (lua_State *L, int idx);
/** Tests for full or light userdata. */
LUA_API int             (lua_isuserdata) (lua_State *L, int idx);
/** Returns a Lua type tag, or LUA_TNONE for an acceptable index without a
 * value. */
LUA_API int             (lua_type) (lua_State *L, int idx);
/** Returns the static name of a Lua type tag. */
LUA_API const char     *(lua_typename) (lua_State *L, int tp);

/** Converts a number or numeric string. The optional isnum output reports
 * success. */
LUA_API lua_Number      (lua_tonumberx) (lua_State *L, int idx, int *isnum);
/** Converts a number or numeric string to an integer if exact. Returns
 * zero on failure. The optional isnum output reports success. */
LUA_API lua_Integer     (lua_tointegerx) (lua_State *L, int idx, int *isnum);
/** Returns false for nil, false, or an absent value and true for other
 * values. */
LUA_API int             (lua_toboolean) (lua_State *L, int idx);
/** Returns a Lua-owned string view and optional byte length, converting a
 * number in place. Keep the string rooted while using the pointer. */
LUA_API const char     *(lua_tolstring) (lua_State *L, int idx, size_t *len);
/** Returns the raw length of a string, table, or full userdata as a Lua
 * unsigned integer. */
LUA_API lua_Unsigned    (lua_rawlen) (lua_State *L, int idx);
/** Returns the underlying C function pointer, or NULL for other values. */
LUA_API lua_CFunction   (lua_tocfunction) (lua_State *L, int idx);
/** Returns the storage address of full userdata, the value of light
 * userdata, or NULL. */
LUA_API void	       *(lua_touserdata) (lua_State *L, int idx);
/** Returns the coroutine pointer, or NULL for another value type. */
LUA_API lua_State      *(lua_tothread) (lua_State *L, int idx);
/** Returns a value identity pointer for debugging or hashing. It cannot be
 * used to recover the Lua value. */
LUA_API const void     *(lua_topointer) (lua_State *L, int idx);


/*
** Comparison and arithmetic functions
*/

#define LUA_OPADD	0	/* ORDER TM, ORDER OP */
#define LUA_OPSUB	1
#define LUA_OPMUL	2
#define LUA_OPMOD	3
#define LUA_OPPOW	4
#define LUA_OPDIV	5
#define LUA_OPIDIV	6
#define LUA_OPBAND	7
#define LUA_OPBOR	8
#define LUA_OPBXOR	9
#define LUA_OPSHL	10
#define LUA_OPSHR	11
#define LUA_OPUNM	12
#define LUA_OPBNOT	13

/** Pops operands and pushes the result of the selected Lua arithmetic
 * operation, including metamethods. */
LUA_API void  (lua_arith) (lua_State *L, int op);

#define LUA_OPEQ	0
#define LUA_OPLT	1
#define LUA_OPLE	2

/** Tests Lua equality without invoking a metamethod. */
LUA_API int   (lua_rawequal) (lua_State *L, int idx1, int idx2);
/** Tests the selected Lua relation, including applicable metamethods. */
LUA_API int   (lua_compare) (lua_State *L, int idx1, int idx2, int op);


/*
** push functions (C -> stack)
*/
/** Pushes nil onto the Lua stack. */
LUA_API void        (lua_pushnil) (lua_State *L);
/** Pushes a Lua floating-point number. */
LUA_API void        (lua_pushnumber) (lua_State *L, lua_Number n);
/** Pushes a signed lua_Integer without converting through floating point. */
LUA_API void        (lua_pushinteger) (lua_State *L, lua_Integer n);
/** Copies len bytes onto the Lua stack as a string. The returned view is
 * Lua-owned. */
LUA_API const char *(lua_pushlstring) (lua_State *L, const char *s, size_t len);
/** Pushes a string backed by immutable bytes with a trailing NUL at s[len].
 * Keep them valid until Lua releases them. A supplied deallocator may run
 * during this call. */
LUA_API const char *(lua_pushexternalstring) (lua_State *L,
		const char *s, size_t len, lua_Alloc falloc, void *ud);
/** Copies a NUL-terminated string onto the stack. A NULL pointer pushes
 * nil. */
LUA_API const char *(lua_pushstring) (lua_State *L, const char *s);
/** Pushes the formatted string from a va_list. %I takes a lua_Integer. On
 * failure pushes an error message and returns NULL. */
LUA_API const char *(lua_pushvfstring) (lua_State *L, const char *fmt,
                                                      va_list argp);
/** Pushes and returns a string using Lua format specifiers. %I takes a
 * lua_Integer. */
LUA_API const char *(lua_pushfstring) (lua_State *L, const char *fmt, ...);
/** Pushes a C function with upvalues taken from the stack top, consuming
 * their initializers. */
LUA_API void  (lua_pushcclosure) (lua_State *L, lua_CFunction fn, int n);
/** Pushes false for zero and true for any other value. */
LUA_API void  (lua_pushboolean) (lua_State *L, int b);
/** Pushes a pointer value as light userdata. */
LUA_API void  (lua_pushlightuserdata) (lua_State *L, void *p);
/** Pushes this thread and returns true for the main thread. */
LUA_API int   (lua_pushthread) (lua_State *L);


/*
** get functions (Lua -> stack)
*/
/** Pushes the named global and returns its type tag. */
LUA_API int (lua_getglobal) (lua_State *L, const char *name);
/** Replaces the stack-top key with the indexed value, honoring __index.
 * Returns the result type. */
LUA_API int (lua_gettable) (lua_State *L, int idx);
/** Pushes a named field, honoring __index. Returns the result type. */
LUA_API int (lua_getfield) (lua_State *L, int idx, const char *k);
/** Pushes the value at an integer key, honoring __index. Returns the result
 * type. */
LUA_API int (lua_geti) (lua_State *L, int idx, lua_Integer n);
/** Replaces the stack-top key with the raw table value. Returns the result
 * type. */
LUA_API int (lua_rawget) (lua_State *L, int idx);
/** Pushes a raw integer-key table entry and returns its type tag. */
LUA_API int (lua_rawgeti) (lua_State *L, int idx, lua_Integer n);
/** Pushes a raw light-userdata-key table entry and returns its type tag. */
LUA_API int (lua_rawgetp) (lua_State *L, int idx, const void *p);

/** Pushes a new table with optional array and hash size hints. */
LUA_API void  (lua_createtable) (lua_State *L, int narr, int nrec);
/** Pushes full userdata with nuvalue slots initialized to nil and returns
 * the address of its uninitialized sz-byte payload. */
LUA_API void *(lua_newuserdatauv) (lua_State *L, size_t sz, int nuvalue);
/** Pushes the value's metatable and returns true if it has one. */
LUA_API int   (lua_getmetatable) (lua_State *L, int objindex);
/** Pushes a userdata user value and returns its type. A missing slot pushes
 * nil and returns LUA_TNONE. */
LUA_API int  (lua_getiuservalue) (lua_State *L, int idx, int n);


/*
** set functions (stack -> Lua)
*/
/** Pops a value and assigns it to the named global. */
LUA_API void  (lua_setglobal) (lua_State *L, const char *name);
/** Pops a key and value and assigns the table entry, honoring __newindex. */
LUA_API void  (lua_settable) (lua_State *L, int idx);
/** Pops a value and assigns the named field, honoring __newindex. */
LUA_API void  (lua_setfield) (lua_State *L, int idx, const char *k);
/** Pops a value and assigns the integer-key entry, honoring __newindex. */
LUA_API void  (lua_seti) (lua_State *L, int idx, lua_Integer n);
/** Pops a key and value and assigns the table entry directly. */
LUA_API void  (lua_rawset) (lua_State *L, int idx);
/** Pops a value and assigns the integer-key entry directly. */
LUA_API void  (lua_rawseti) (lua_State *L, int idx, lua_Integer n);
/** Pops a value and assigns the light-userdata-key entry directly. */
LUA_API void  (lua_rawsetp) (lua_State *L, int idx, const void *p);
/** Pops a metatable or nil and applies it to the indexed value. */
LUA_API int   (lua_setmetatable) (lua_State *L, int objindex);
/** Pops and sets the requested userdata user value. Returns false if the
 * slot is absent. */
LUA_API int   (lua_setiuservalue) (lua_State *L, int idx, int n);


/*
** 'load' and 'call' functions (load and run Lua code)
*/
/** Calls the function below the arguments, replacing both with results.
 * Errors propagate. Supply a continuation to allow yielding. */
LUA_API void  (lua_callk) (lua_State *L, int nargs, int nresults,
                           lua_KContext ctx, lua_KFunction k);
#define lua_call(L,n,r)		lua_callk(L, (n), (r), 0, NULL)

/** Calls the function below the arguments under protection. Returns LUA_OK
 * with results or an error status with the error on top. Supply a
 * continuation to allow yielding. */
LUA_API int   (lua_pcallk) (lua_State *L, int nargs, int nresults, int errfunc,
                            lua_KContext ctx, lua_KFunction k);
/** Calls under protection without a continuation. Pass zero for no message
 * handler. Returns LUA_OK with results or an error status with an error. */
#define lua_pcall(L,n,r,f)	lua_pcallk(L, (n), (r), (f), 0, NULL)

/** Loads a chunk incrementally from the reader. Returns a Lua status and
 * pushes the compiled function on success or an error on failure. */
LUA_API int   (lua_load) (lua_State *L, lua_Reader reader, void *dt,
                          const char *chunkname, const char *mode);

/** Writes the Lua function on top as bytecode in chunks. The function stays
 * on the stack. A nonzero writer result stops the dump and is returned to
 * the caller. */
LUA_API int (lua_dump) (lua_State *L, lua_Writer writer, void *data, int strip);


/*
** coroutine functions
*/
/** Yields a coroutine with stack results and an optional continuation for
 * resumption. */
LUA_API int  (lua_yieldk)     (lua_State *L, int nresults, lua_KContext ctx,
                               lua_KFunction k);
/** Starts a coroutine with a function below its arguments or resumes it
 * with arguments alone. Pass NULL for a host caller. On LUA_YIELD or
 * LUA_OK, nres counts yielded or final values. On error the error object is
 * on top. */
LUA_API int  (lua_resume)     (lua_State *L, lua_State *from, int narg,
                               int *nres);
/** Returns the current Lua status of the thread. */
LUA_API int  (lua_status)     (lua_State *L);
/** Tests whether the current thread can yield. */
LUA_API int (lua_isyieldable) (lua_State *L);

#define lua_yield(L,n)		lua_yieldk(L, (n), 0, NULL)


/*
** Warning-related functions
*/
/** Installs a warning callback and its context. */
LUA_API void (lua_setwarnf) (lua_State *L, lua_WarnFunction f, void *ud);
/** Emits a warning fragment. A nonzero continuation flag joins the next
 * fragment to it. */
LUA_API void (lua_warning)  (lua_State *L, const char *msg, int tocont);


/*
** garbage-collection options
*/

#define LUA_GCSTOP		0
#define LUA_GCRESTART		1
#define LUA_GCCOLLECT		2
#define LUA_GCCOUNT		3
#define LUA_GCCOUNTB		4
#define LUA_GCSTEP		5
#define LUA_GCISRUNNING		6
#define LUA_GCGEN		7
#define LUA_GCINC		8
#define LUA_GCPARAM		9


/*
** garbage-collection parameters
*/
/* parameters for generational mode */
#define LUA_GCPMINORMUL		0  /* control minor collections */
#define LUA_GCPMAJORMINOR	1  /* control shift major->minor */
#define LUA_GCPMINORMAJOR	2  /* control shift minor->major */

/* parameters for incremental mode */
#define LUA_GCPPAUSE		3  /* size of pause between successive GCs */
#define LUA_GCPSTEPMUL		4  /* GC "speed" */
#define LUA_GCPSTEPSIZE		5  /* GC granularity */

/* number of parameters */
#define LUA_GCPN		6


/** Controls garbage collection. LUA_GCSTEP takes a size_t byte count.
 * LUA_GCPARAM takes two ints for the parameter and value. A negative value
 * queries the current setting. */
LUA_API int (lua_gc) (lua_State *L, int what, ...);


/*
** miscellaneous functions
*/

/** Raises the value on top of the stack as a Lua error. */
LUA_API int   (lua_error) (lua_State *L);

/** Pops the current key. Pushes the next key and value and returns true, or
 * returns false at the end. Start with nil and preserve the key between
 * calls. */
LUA_API int   (lua_next) (lua_State *L, int idx);

/** Replaces the requested number of stack values with their Lua
 * concatenation. */
LUA_API void  (lua_concat) (lua_State *L, int n);
/** Pushes the Lua length of the indexed value, honoring __len. */
LUA_API void  (lua_len)    (lua_State *L, int idx);

#define LUA_N2SBUFFSZ	64
/** Writes to a buffer of at least LUA_N2SBUFFSZ bytes. Returns the length
 * including the trailing NUL, or zero for a non-number. */
LUA_API unsigned  (lua_numbertocstring) (lua_State *L, int idx, char *buff);
/** Parses a NUL-terminated number. On success pushes it and returns the
 * byte count including the NUL. Returns zero on failure. */
LUA_API size_t  (lua_stringtonumber) (lua_State *L, const char *s);

/** Returns the VM allocator and optionally its context. */
LUA_API lua_Alloc (lua_getallocf) (lua_State *L, void **ud);
/** Sets the VM allocator and context. The new allocator must handle
 * existing allocations. */
LUA_API void      (lua_setallocf) (lua_State *L, lua_Alloc f, void *ud);

/** Marks a stack slot for closing when it leaves scope. */
LUA_API void (lua_toclose) (lua_State *L, int idx);
/** Runs the close method for a marked slot and clears the slot. */
LUA_API void (lua_closeslot) (lua_State *L, int idx);


/*
** {==============================================================
** some useful macros
** ===============================================================
*/

/** Per-thread storage copied from the main thread at creation. The owning
 * runtime facade reserves this storage on the VMs it creates. */
#define lua_getextraspace(L)	((void *)((char *)(L) - LUA_EXTRASPACE))

#define lua_tonumber(L,i)	lua_tonumberx(L,(i),NULL)
#define lua_tointeger(L,i)	lua_tointegerx(L,(i),NULL)

#define lua_pop(L,n)		lua_settop(L, -(n)-1)

#define lua_newtable(L)		lua_createtable(L, 0, 0)

#define lua_register(L,n,f) (lua_pushcfunction(L, (f)), lua_setglobal(L, (n)))

#define lua_pushcfunction(L,f)	lua_pushcclosure(L, (f), 0)

#define lua_isfunction(L,n)	(lua_type(L, (n)) == LUA_TFUNCTION)
#define lua_istable(L,n)	(lua_type(L, (n)) == LUA_TTABLE)
#define lua_islightuserdata(L,n)	(lua_type(L, (n)) == LUA_TLIGHTUSERDATA)
#define lua_isnil(L,n)		(lua_type(L, (n)) == LUA_TNIL)
#define lua_isboolean(L,n)	(lua_type(L, (n)) == LUA_TBOOLEAN)
#define lua_isthread(L,n)	(lua_type(L, (n)) == LUA_TTHREAD)
#define lua_isnone(L,n)		(lua_type(L, (n)) == LUA_TNONE)
#define lua_isnoneornil(L, n)	(lua_type(L, (n)) <= 0)

#define lua_pushliteral(L, s)	lua_pushstring(L, "" s)

#define lua_pushglobaltable(L)  \
	((void)lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_GLOBALS))

#define lua_tostring(L,i)	lua_tolstring(L, (i), NULL)


#define lua_insert(L,idx)	lua_rotate(L, (idx), 1)

#define lua_remove(L,idx)	(lua_rotate(L, (idx), -1), lua_pop(L, 1))

#define lua_replace(L,idx)	(lua_copy(L, -1, (idx)), lua_pop(L, 1))

/* }============================================================== */


/*
** {==============================================================
** compatibility macros
** ===============================================================
*/

#define lua_newuserdata(L,s)	lua_newuserdatauv(L,s,1)
#define lua_getuservalue(L,idx)	lua_getiuservalue(L,idx,1)
#define lua_setuservalue(L,idx)	lua_setiuservalue(L,idx,1)

#define lua_resetthread(L)	lua_closethread(L,NULL)

/* }============================================================== */

/*
** {======================================================================
** Debug API
** =======================================================================
*/


/*
** Event codes
*/
#define LUA_HOOKCALL	0
#define LUA_HOOKRET	1
#define LUA_HOOKLINE	2
#define LUA_HOOKCOUNT	3
#define LUA_HOOKTAILCALL 4


/*
** Event masks
*/
#define LUA_MASKCALL	(1 << LUA_HOOKCALL)
#define LUA_MASKRET	(1 << LUA_HOOKRET)
#define LUA_MASKLINE	(1 << LUA_HOOKLINE)
#define LUA_MASKCOUNT	(1 << LUA_HOOKCOUNT)


/** Fills a debug record for the requested stack level and reports whether
 * it exists. */
LUA_API int (lua_getstack) (lua_State *L, int level, lua_Debug *ar);
/** Fills selected debug fields for a frame or function. Some options push
 * values on the stack. */
LUA_API int (lua_getinfo) (lua_State *L, const char *what, lua_Debug *ar);
/** Pushes a frame local and returns its name, or NULL if absent. With a
 * NULL debug record, queries only a parameter name of the function on top. */
LUA_API const char *(lua_getlocal) (lua_State *L, const lua_Debug *ar, int n);
/** Sets a frame local from the stack top and returns its name when found. */
LUA_API const char *(lua_setlocal) (lua_State *L, const lua_Debug *ar, int n);
/** Pushes a closure's upvalue and returns its name when found. */
LUA_API const char *(lua_getupvalue) (lua_State *L, int funcindex, int n);
/** Sets a closure upvalue from the stack top and returns its name when
 * found. */
LUA_API const char *(lua_setupvalue) (lua_State *L, int funcindex, int n);

/** Returns the identity token of a closure's upvalue. */
LUA_API void *(lua_upvalueid) (lua_State *L, int fidx, int n);
/** Makes two Lua closure upvalue entries refer to the same binding. */
LUA_API void  (lua_upvaluejoin) (lua_State *L, int fidx1, int n1,
                                               int fidx2, int n2);

/** Sets a thread's debug hook, event mask, and instruction count interval. */
LUA_API void (lua_sethook) (lua_State *L, lua_Hook func, int mask, int count);
/** Returns the thread's current debug hook. */
LUA_API lua_Hook (lua_gethook) (lua_State *L);
/** Returns the debug event mask for the current hook. */
LUA_API int (lua_gethookmask) (lua_State *L);
/** Returns the instruction interval for count hook events. */
LUA_API int (lua_gethookcount) (lua_State *L);


struct lua_Debug {
  /** Hook event that triggered this call. */
  int event;
  /** Inferred function name, or NULL if unknown (n). */
  const char *name;
  /** How Lua inferred the name, or the empty string (n). */
  const char *namewhat;
  /** Function kind such as Lua, C or main (S). */
  const char *what;
  /** Source descriptor, which can contain embedded zeros (S). */
  const char *source;
  /** Length of source in bytes (S). */
  size_t srclen;
  /** Current source line, or -1 if unavailable (l). */
  int currentline;
  /** First line of the function definition (S). */
  int linedefined;
  /** Last line of the function definition (S). */
  int lastlinedefined;
  /** Number of upvalues (u). */
  unsigned char nups;
  /** Number of fixed parameters (u). */
  unsigned char nparams;
  /** Nonzero for a variadic function (u). */
  char isvararg;
  /** Arguments added by the chain of __call metamethods (t). */
  unsigned char extraargs;
  /** Nonzero if called through a tail call (t). */
  char istailcall;
  /** Index of the first transferred argument or result (r). */
  int ftransfer;
  /** Number of transferred values (r). */
  int ntransfer;
  /** Printable source identifier for diagnostics (S). */
  char short_src[LUA_IDSIZE];
  /** Private frame pointer. Leave unchanged. */
  struct CallInfo *i_ci;
};

/* }====================================================================== */


#define LUAI_TOSTRAUX(x)	#x
#define LUAI_TOSTR(x)		LUAI_TOSTRAUX(x)

#define LUA_VERSION_MAJOR	LUAI_TOSTR(LUA_VERSION_MAJOR_N)
#define LUA_VERSION_MINOR	LUAI_TOSTR(LUA_VERSION_MINOR_N)
#define LUA_VERSION_RELEASE	LUAI_TOSTR(LUA_VERSION_RELEASE_N)

#define LUA_VERSION	"Lua " LUA_VERSION_MAJOR "." LUA_VERSION_MINOR
#define LUA_RELEASE	LUA_VERSION "." LUA_VERSION_RELEASE


/******************************************************************************
* Copyright (C) 1994-2026 Lua.org, PUC-Rio.
*
* Permission is hereby granted, free of charge, to any person obtaining
* a copy of this software and associated documentation files (the
* "Software"), to deal in the Software without restriction, including
* without limitation the rights to use, copy, modify, merge, publish,
* distribute, sublicense, and/or sell copies of the Software, and to
* permit persons to whom the Software is furnished to do so, subject to
* the following conditions:
*
* The above copyright notice and this permission notice shall be
* included in all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
******************************************************************************/


#endif
