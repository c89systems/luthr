/*
** $Id: loadlib.c $
** Dynamic library loader for Lua
** See Copyright Notice in lua.h
**
** This module contains an implementation of loadlib for Unix systems
** that have dlfcn, an implementation for Windows, and a stub for other
** systems.
*/

#define loadlib_c
#define LUA_LIB

#include "lprefix.h"


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"

#include "lauxlib.h"
#include "lualib.h"
#include "llimits.h"
#include "lapi.h"
#include "laccess.h"
#include "lallocator.h"
#include "lauxowned.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "ldebug.h"
#include "ldo.h"
#include "lexec.h"
#include "lgc.h"
#include "lmem.h"
#include "lstring.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "ltask.h"
#include "lvm.h"


/*
** LUA_CSUBSEP is the character that replaces dots in submodule names
** when searching for a C loader.
** LUA_LSUBSEP is the character that replaces dots in submodule names
** when searching for a Lua loader.
*/
#if !defined(LUA_CSUBSEP)
#define LUA_CSUBSEP		LUA_DIRSEP
#endif

#if !defined(LUA_LSUBSEP)
#define LUA_LSUBSEP		LUA_DIRSEP
#endif


/* prefix for open functions in C libraries */
#define LUA_POF		"luaopen_"

/* separator for open functions in C libraries */
#define LUA_OFSEP	"_"


/*
** key for table in the registry that keeps handles
** for all loaded C libraries
*/
static const char *const CLIBS = "_CLIBS";

#define LIB_FAIL	"open"


#define setprogdir(L)           ((void)0)


/* cast void* to a Lua function */
#define cast_Lfunc(p)	cast(lua_CFunction, cast_func(p))


/*
** system-dependent functions
*/

/*
** unload library 'lib'
*/
static void lsys_unloadlib (void *lib);

/*
** load C library in file 'path'. If 'seeglb', load with all names in
** the library global.
** Returns the library; in case of error, returns NULL plus an
** error string in the stack.
*/
static void *lsys_load (lua_State *L, const char *path, int seeglb);

/*
** Try to find a function named 'sym' in library 'lib'.
** Returns the function; in case of error, returns NULL plus an
** error string in the stack.
*/
static lua_CFunction lsys_sym (lua_State *L, void *lib, const char *sym);




#if defined(LUA_USE_DLOPEN)	/* { */
/*
** {========================================================================
** This is an implementation of loadlib based on the dlfcn interface,
** which is available in all POSIX systems.
** =========================================================================
*/

#include <dlfcn.h>


static void lsys_unloadlib (void *lib) {
  dlclose(lib);
}


static void *lsys_load (lua_State *L, const char *path, int seeglb) {
  void *lib = dlopen(path, RTLD_NOW | (seeglb ? RTLD_GLOBAL : RTLD_LOCAL));
  if (l_unlikely(lib == NULL))
    lua_pushstring(L, dlerror());
  return lib;
}


static lua_CFunction lsys_sym (lua_State *L, void *lib, const char *sym) {
  lua_CFunction f = cast_Lfunc(dlsym(lib, sym));
  if (l_unlikely(f == NULL))
    lua_pushstring(L, dlerror());
  return f;
}

/* }====================================================== */



#elif defined(LUA_DL_DLL)	/* }{ */
/*
** {======================================================================
** This is an implementation of loadlib for Windows using native functions.
** =======================================================================
*/

#include <windows.h>


/*
** optional flags for LoadLibraryEx
*/
#if !defined(LUA_LLE_FLAGS)
#define LUA_LLE_FLAGS	0
#endif


#undef setprogdir


/*
** Replace in the path (on the top of the stack) any occurrence
** of LUA_EXEC_DIR with the executable's path.
*/
static void setprogdir (lua_State *L) {
  char buff[MAX_PATH + 1];
  char *lb;
  DWORD nsize = sizeof(buff)/sizeof(char);
  DWORD n = GetModuleFileNameA(NULL, buff, nsize);  /* get exec. name */
  if (n == 0 || n == nsize || (lb = strrchr(buff, '\\')) == NULL)
    luaL_error(L, "unable to get ModuleFileName");
  else {
    *lb = '\0';  /* cut name on the last '\\' to get the path */
    luaL_gsub(L, lua_tostring(L, -1), LUA_EXEC_DIR, buff);
    lua_remove(L, -2);  /* remove original string */
  }
}




static void pusherror (lua_State *L) {
  int error = GetLastError();
  char buffer[128];
  if (FormatMessageA(FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_FROM_SYSTEM,
      NULL, error, 0, buffer, sizeof(buffer)/sizeof(char), NULL))
    lua_pushstring(L, buffer);
  else
    lua_pushfstring(L, "system error %d\n", error);
}

static void lsys_unloadlib (void *lib) {
  FreeLibrary((HMODULE)lib);
}


static void *lsys_load (lua_State *L, const char *path, int seeglb) {
  HMODULE lib = LoadLibraryExA(path, NULL, LUA_LLE_FLAGS);
  (void)(seeglb);  /* not used: symbols are 'global' by default */
  if (lib == NULL) pusherror(L);
  return lib;
}


static lua_CFunction lsys_sym (lua_State *L, void *lib, const char *sym) {
  lua_CFunction f = cast_Lfunc(GetProcAddress((HMODULE)lib, sym));
  if (f == NULL) pusherror(L);
  return f;
}

/* }====================================================== */


#else				/* }{ */
/*
** {======================================================
** Fallback for other systems
** =======================================================
*/

#undef LIB_FAIL
#define LIB_FAIL	"absent"


#define DLMSG	"dynamic libraries not enabled; check your Lua installation"


static void lsys_unloadlib (void *lib) {
  (void)(lib);  /* not used */
}


static void *lsys_load (lua_State *L, const char *path, int seeglb) {
  (void)(path); (void)(seeglb);  /* not used */
  lua_pushliteral(L, DLMSG);
  return NULL;
}


static lua_CFunction lsys_sym (lua_State *L, void *lib, const char *sym) {
  (void)(lib); (void)(sym);  /* not used */
  lua_pushliteral(L, DLMSG);
  return NULL;
}

/* }====================================================== */
#endif				/* } */


/*
** {==================================================================
** Set Paths
** ===================================================================
*/

/*
** LUA_PATH_VAR and LUA_CPATH_VAR are the names of the environment
** variables that Lua check to set its paths.
*/
#if !defined(LUA_PATH_VAR)
#define LUA_PATH_VAR    "LUA_PATH"
#endif

#if !defined(LUA_CPATH_VAR)
#define LUA_CPATH_VAR   "LUA_CPATH"
#endif



/*
** return registry.LUA_NOENV as a boolean
*/
static int noenv (lua_State *L) {
  int b;
  lua_getfield(L, LUA_REGISTRYINDEX, "LUA_NOENV");
  b = lua_toboolean(L, -1);
  lua_pop(L, 1);  /* remove value */
  return b;
}


/*
** Set a path. (If using the default path, assume it is a string
** literal in C and create it as an external string.)
*/
static void setpath (lua_State *L, const char *fieldname,
                                   const char *envname,
                                   const char *dft) {
  const char *dftmark;
  const char *nver = lua_pushfstring(L, "%s%s", envname, LUA_VERSUFFIX);
  const char *path = getenv(nver);  /* try versioned name */
  if (path == NULL)  /* no versioned environment variable? */
    path = getenv(envname);  /* try unversioned name */
  if (path == NULL || noenv(L))  /* no environment variable? */
    lua_pushexternalstring(L, dft, strlen(dft), NULL, NULL);  /* use default */
  else if ((dftmark = strstr(path, LUA_PATH_SEP LUA_PATH_SEP)) == NULL)
    lua_pushstring(L, path);  /* nothing to change */
  else {  /* path contains a ";;": insert default path in its place */
    size_t len = strlen(path);
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    if (path < dftmark) {  /* is there a prefix before ';;'? */
      luaL_addlstring(&b, path, ct_diff2sz(dftmark - path));  /* add it */
      luaL_addchar(&b, *LUA_PATH_SEP);
    }
    luaL_addstring(&b, dft);  /* add default */
    if (dftmark < path + len - 2) {  /* is there a suffix after ';;'? */
      luaL_addchar(&b, *LUA_PATH_SEP);
      luaL_addlstring(&b, dftmark + 2, ct_diff2sz((path + len - 2) - dftmark));
    }
    luaL_pushresult(&b);
  }
  setprogdir(L);
  lua_setfield(L, -3, fieldname);  /* package[fieldname] = path value */
  lua_pop(L, 1);  /* pop versioned variable name ('nver') */
}

/* }================================================================== */


/*
** Native functions and external-string allocators can outlive cache entries.
** Keep each successful load owned until ordinary objects have been reclaimed.
*/

typedef struct LuaCLib {
  struct LuaCLib *next;
  void *handle;
} LuaCLib;

typedef struct LuaCLibLoad {
  const char *path;
  void *handle;
  LuaCLib *owner;
} LuaCLibLoad;


/*
** return registry.CLIBS[path]
*/
static void *checkclib (lua_State *L, const char *path) {
  void *plib;
  lua_getfield(L, LUA_REGISTRYINDEX, CLIBS);
  if (!lua_istable(L, -1)) luaL_error(L, "native library cache is unavailable");
  lua_pushstring(L, path);
  lua_rawget(L, -2);
  plib = lua_touserdata(L, -1);  /* plib = CLIBS[path] */
  lua_pop(L, 2);  /* pop CLIBS table and 'plib' */
  return plib;
}


/*
** Run native shutdown code under the same admission as an external allocator.
*/
static void *freelib (void *ud, void *ptr, size_t osize, size_t nsize) {
  (void)ptr; (void)osize; (void)nsize;
  lsys_unloadlib(ud);
  return NULL;
}


void luaL_freeclibs (lua_State *L) {
  while (G(L)->clibs != NULL) {
    LuaCLib *entry = G(L)->clibs;
    G(L)->clibs = entry->next;
    luaAL_freeexternal(L, freelib, entry->handle, NULL, 0);
    luaM_free(L, entry);
  }
}


static void getregistryroot (lua_State *L, TString *field, LuaNativeRoot *result);


static void cacheclib (lua_State *L, void *ud) {
  LuaCLibLoad *load = cast(LuaCLibLoad *, ud);
  global_State *g = G(L);
  LuaNativeRoot table, key;
  TValue handle;
  load->owner = luaM_realloc_(L, NULL, 0, sizeof(LuaCLib));
  if (load->owner == NULL) luaM_error(L);
  load->owner->handle = load->handle;
  luaR_pushroot(L, &table);
  getregistryroot(L, luaS_new(L, CLIBS), &table);
  if (!ttistable(&table.value)) luaG_runerror(L, "native library cache is unavailable");
  luaR_pushroot(L, &key);
  setsvalue(L, &key.value, luaS_new(L, load->path));
  setpvalue(&handle, load->handle);
  luaH_set(L, hvalue(&table.value), &key.value, &handle);
  /* The owner was allocated before publication. Transfer it to the VM
  ** without allocating or calling Lua code after the cache write. */
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  load->owner->next = g->clibs;
  g->clibs = load->owner;
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaR_poproot(L, &key);
  luaR_poproot(L, &table);
}


static void addtoclib (lua_State *L, const char *path, void *plib) {
  LuaCLibLoad load = {path, plib, NULL};
  TStatus status;
  lua_lock(L);
  status = luaD_pcall(L, cacheclib, &load, savestack(L, L->top.p), 0);
  if (status != LUA_OK) {
    if (load.owner != NULL) luaM_free(L, load.owner);
    lua_unlock(L);
    lsys_unloadlib(plib);
    lua_lock(L);
    luaD_throw(L, status);
  }
  lua_unlock(L);
}


/* error codes for 'lookforfunc' */
#define ERRLIB		1
#define ERRFUNC		2

/*
** Look for a C function named 'sym' in a dynamically loaded library
** 'path'.
** First, check whether the library is already loaded; if not, try
** to load it.
** Then, if 'sym' is '*', return true (as library has been loaded).
** Otherwise, look for symbol 'sym' in the library and push a
** C function with that symbol.
** Return 0 with 'true' or a function in the stack; in case of
** errors, return an error code with an error message in the stack.
*/
static int lookforfunc (lua_State *L, const char *path, const char *sym) {
  void *reg = checkclib(L, path);  /* check loaded C libraries */
  if (reg == NULL) {  /* must load library? */
    reg = lsys_load(L, path, *sym == '*');  /* global symbols if 'sym'=='*' */
    if (reg == NULL) return ERRLIB;  /* unable to load library */
    addtoclib(L, path, reg);
  }
  if (*sym == '*') {  /* loading only library (no function)? */
    lua_pushboolean(L, 1);  /* return 'true' */
    return 0;  /* no errors */
  }
  else {
    lua_CFunction f = lsys_sym(L, reg, sym);
    if (f == NULL)
      return ERRFUNC;  /* unable to find function */
    lua_pushcfunction(L, f);  /* else create new function */
    return 0;  /* no errors */
  }
}


/* Registry lookup can run Lua and replace the symbol's stack slot.
** The caller retains the file name across all symbol lookups. */
static int loadsymbol (lua_State *L, const char *path, int index) {
  LuaNativeRoot symbol;
  size_t len;
  const char *name = luaL_rootstring(L, index, &symbol, &len);
  int stat = lookforfunc(L, path, name);
  return luaL_rootresult(L, &symbol, 1, stat);
}


static int ll_loadlib (lua_State *L) {
  LuaNativeRoot file;
  size_t len;
  const char *path = luaL_rootstring(L, 1, &file, &len);
  int stat = loadsymbol(L, path, 2);
  if (l_likely(stat == 0))
    return luaL_rootresult(L, &file, 1, 1);
  luaL_pushfail(L);
  lua_insert(L, -2);
  lua_pushstring(L, (stat == ERRLIB) ? LIB_FAIL : "init");
  return luaL_rootresult(L, &file, 1, 3);
}


/*
** {======================================================
** 'require' function
** =======================================================
*/


static int readable (const char *filename) {
  FILE *f = fopen(filename, "r");  /* try to open file */
  if (f == NULL) return 0;  /* open failed */
  fclose(f);
  return 1;
}


/*
** Get the next name in '*path' = 'name1;name2;name3;...', changing
** the ending ';' to '\0' to create a zero-terminated string. Return
** NULL when list ends.
*/
static const char *getnextfilename (char **path, char *end) {
  char *sep;
  char *name = *path;
  if (name == end)
    return NULL;  /* no more names */
  else if (*name == '\0') {  /* from previous iteration? */
    *name = *LUA_PATH_SEP;  /* restore separator */
    name++;  /* skip it */
  }
  sep = strchr(name, *LUA_PATH_SEP);  /* find next separator */
  if (sep == NULL)  /* separator not found? */
    sep = end;  /* name goes until the end */
  *sep = '\0';  /* finish file name */
  *path = sep;  /* will start next search from here */
  return name;
}


/*
** Given a path such as ";blabla.so;blublu.so", pushes the string
**
** no file 'blabla.so'
**	no file 'blublu.so'
*/
static void pusherrornotfound (lua_State *L, const char *path) {
  luaL_Buffer b;
  luaL_buffinit(L, &b);
  luaL_addstring(&b, "no file '");
  luaL_addgsub(&b, path, LUA_PATH_SEP, "'\n\tno file '");
  luaL_addstring(&b, "'");
  luaL_pushresult(&b);
}


static const char *searchpath (lua_State *L, const char *name,
                                             const char *path,
                                             const char *sep,
                                             const char *dirsep) {
  luaL_Buffer buff;
  char *pathname;  /* path with name inserted */
  char *endpathname;  /* its end */
  const char *filename;
  /* separator is non-empty and appears in 'name'? */
  if (*sep != '\0' && strchr(name, *sep) != NULL)
    name = luaL_gsub(L, name, sep, dirsep);  /* replace it by 'dirsep' */
  luaL_buffinit(L, &buff);
  /* add path to the buffer, replacing marks ('?') with the file name */
  luaL_addgsub(&buff, path, LUA_PATH_MARK, name);
  luaL_addchar(&buff, '\0');
  pathname = luaL_buffaddr(&buff);  /* writable list of file names */
  endpathname = pathname + luaL_bufflen(&buff) - 1;
  while ((filename = getnextfilename(&pathname, endpathname)) != NULL) {
    if (readable(filename))  /* does file exist and is readable? */
      return lua_pushstring(L, filename);  /* save and return name */
  }
  luaL_pushresult(&buff);  /* push path to create error message */
  pusherrornotfound(L, lua_tostring(L, -1));  /* create error message */
  return NULL;  /* not found */
}


static int ll_searchpath (lua_State *L) {
  const char *f = searchpath(L, luaL_checkstring(L, 1),
                                luaL_checkstring(L, 2),
                                luaL_optstring(L, 3, "."),
                                luaL_optstring(L, 4, LUA_DIRSEP));
  if (f != NULL) return 1;
  else {  /* error message is on top of the stack */
    luaL_pushfail(L);
    lua_insert(L, -2);
    return 2;  /* return fail + error message */
  }
}


/*
** Try to find a load function for module 'modname' at file 'filename'.
** First, change '.' to '_' in 'modname'; then, if 'modname' has
** the form X-Y (that is, it has an "ignore mark"), build a function
** name "luaopen_X" and look for it. (For compatibility, if that
** fails, it also tries "luaopen_Y".) If there is no ignore mark,
** look for a function named "luaopen_modname".
*/
static int loadfunc (lua_State *L, const char *filename, const char *modname) {
  LuaNativeRoot normalized;
  size_t len;
  const char *mark;
  int stat;
  luaL_gsub(L, modname, ".", LUA_OFSEP);
  modname = luaL_rootstring(L, lua_gettop(L), &normalized, &len);
  mark = strchr(modname, *LUA_IGMARK);
  if (mark) {
    const char *prefix = lua_pushlstring(L, modname, ct_diff2sz(mark - modname));
    lua_pushfstring(L, LUA_POF"%s", prefix);
    stat = loadsymbol(L, filename, lua_gettop(L));
    if (stat != ERRFUNC) return luaL_rootresult(L, &normalized, 1, stat);
    modname = mark + 1;  /* try old-style name */
  }
  lua_pushfstring(L, LUA_POF"%s", modname);
  stat = loadsymbol(L, filename, lua_gettop(L));
  return luaL_rootresult(L, &normalized, 1, stat);
}


typedef enum { SEARCH_LUA, SEARCH_C, SEARCH_CROOT } FileSearch;

/* Both package path lookup and loading can call Lua. Keep the original
** module name and selected file alive independently of visible slots. */
static int searchfile (lua_State *L, FileSearch kind) {
  LuaNativeRoot roots[2];
  size_t len;
  const char *name = luaL_rootstring(L, 1, &roots[0], &len);
  const char *field = kind == SEARCH_LUA ? "path" : "cpath";
  const char *sep = kind == SEARCH_LUA ? LUA_LSUBSEP : LUA_CSUBSEP;
  const char *dot = kind == SEARCH_CROOT ? strchr(name, '.') : NULL;
  const char *path, *filename, *stem = name;
  int stat;
  if (kind == SEARCH_CROOT && dot == NULL)
    return luaL_rootresult(L, roots, 1, 0);
  lua_getfield(L, lua_upvalueindex(1), field);
  path = lua_tostring(L, -1);
  if (l_unlikely(path == NULL))
    return luaL_error(L, "'package.%s' must be a string", field);
  if (dot != NULL) stem = lua_pushlstring(L, name, ct_diff2sz(dot - name));
  if (searchpath(L, stem, path, ".", sep) == NULL)
    return luaL_rootresult(L, roots, 1, 1);  /* file not found */
  filename = luaL_rootstring(L, lua_gettop(L), &roots[1], &len);
  if (kind == SEARCH_LUA)
    stat = luaL_loadfilex(L, filename, "bt");
  else {
    stat = loadfunc(L, filename, name);
    if (kind == SEARCH_CROOT && stat == ERRFUNC) {
      lua_pushfstring(L, "no module '%s' in file '%s'", name, filename);
      return luaL_rootresult(L, roots, 2, 1);
    }
  }
  if (l_unlikely(stat != 0))
    return luaL_error(L, "error loading module '%s' from file '%s':\n\t%s",
                      name, filename, lua_tostring(L, -1));
  lua_pushstring(L, filename);  /* second argument to the module */
  return luaL_rootresult(L, roots, 2, 2);
}


static int searcher_Lua (lua_State *L) { return searchfile(L, SEARCH_LUA); }
static int searcher_C (lua_State *L) { return searchfile(L, SEARCH_C); }
static int searcher_Croot (lua_State *L) { return searchfile(L, SEARCH_CROOT); }


static TString *packagekey (lua_State *L, unsigned index) {
  return __atomic_load_n(&G(L)->package_keys[index], __ATOMIC_ACQUIRE);
}

static void initpackagekeys (lua_State *L) {
  static const char *const names[LUA_PACKAGE_KEYS] = {
    [LUA_PACKAGE_LOADED] = LUA_LOADED_TABLE,
    [LUA_PACKAGE_PRELOAD] = LUA_PRELOAD_TABLE,
    [LUA_PACKAGE_SEARCHERS] = "searchers",
    [LUA_PACKAGE_PRELOAD_ORIGIN] = ":preload:"
  };
  unsigned i;
  lua_lock(L);
  for (i = 0; i < LUA_PACKAGE_KEYS; i++)
    luaS_anchorkey(L, &G(L)->package_keys[i], names[i]);
  lua_unlock(L);
}

/* These lookups use private snapshots, not debug-visible stack temporaries.
** The caller owns the state; slow paths retain the ordinary metamethod rules. */
static void getroot (lua_State *L, const LuaNativeRoot *object,
                     TValue *key, LuaNativeRoot *result) {
  lu_byte tag;
  luaV_fastget(&object->value, key, &result->value, luaH_get, tag);
  if (luaV_needsindex(tag)) {
    setnilvalue2s(L->top.p);
    api_incr_top(L);
    luaV_finishget(L, &object->value, key, L->top.p - 1);
    luaR_setroot(L, result, s2v(L->top.p - 1));
    L->top.p--;
  }
}

static void getfieldroot (lua_State *L, const LuaNativeRoot *object,
                          TString *field, LuaNativeRoot *result) {
  TValue key;
  setsvalue(L, &key, field);  /* the VM retains all package keys */
  getroot(L, object, &key, result);
}

static void setroot (lua_State *L, const LuaNativeRoot *object,
                     LuaNativeRoot *key, LuaNativeRoot *value) {
  luaV_settable(L, &object->value, &key->value, &value->value);
}

static void getregistryroot (lua_State *L, TString *field,
                             LuaNativeRoot *result) {
  LuaNativeRoot registry;
  luaR_pushroot(L, &registry);
  luaA_getregistry(L, &registry);
  getfieldroot(L, &registry, field, result);
  luaR_poproot(L, &registry);
}

static void pushroot (lua_State *L, const LuaNativeRoot *root) {
  setobj2s(L, L->top.p, &root->value);
  api_incr_top(L);
}

static void poproots (lua_State *L, LuaNativeRoot *roots, unsigned count) {
  while (count != 0)
    luaR_poproot(L, &roots[--count]);
}

/* The searcher and the cache use C-string keys. The loader still receives
** the original Lua name, including any bytes after an embedded zero. */
static TString *modulekey (lua_State *L, const LuaNativeRoot *name,
                           size_t len) {
  TString *string = tsvalue(&name->value);
  const char *bytes = getstr(string);
  if (strisinterned(string) && memchr(bytes, '\0', len) == NULL)
    return string;
  return luaS_new(L, bytes);
}

static int searcher_preload (lua_State *L) {
  LuaNativeRoot roots[4];  /* original name, C-string key, preload, result */
  size_t len;
  const char *name;
  unsigned index;
  lua_lock(L);
  name = luaL_ownedrootstring(L, 1, &roots[0], &len);
  for (index = 1; index < 4; ++index) luaR_pushroot(L, &roots[index]);
  setsvalue(L, &roots[1].value, modulekey(L, &roots[0], len));
  getregistryroot(L, packagekey(L, LUA_PACKAGE_PRELOAD), &roots[2]);
  getroot(L, &roots[2], &roots[1].value, &roots[3]);
  if (ttisnil(&roots[3].value)) {
    lua_unlock(L);
    lua_pushfstring(L, "no field package.preload['%s']", name);
    return luaL_rootresult(L, roots, 4, 1);
  }
  pushroot(L, &roots[3]);
  setsvalue2s(L, L->top.p, packagekey(L, LUA_PACKAGE_PRELOAD_ORIGIN));
  api_incr_top(L);
  luaC_checkGC(L);
  poproots(L, roots, 4);
  lua_unlock(L);
  return 2;
}


/* Only the key, selected cache, loader data and result must survive the
** loader call. The other roots protect a search that can park or run Lua. */
enum { RKEY, RLOADED, RDATA, RVALUE, LOADER_ROOTS,
       RNAME = LOADER_ROOTS, RPACKAGE, RSEARCHERS, RLOADER, REQUIRE_ROOTS };

#if !defined(HARDSTACKTESTS)
/* Probe the live package and preload tables without parking or invoking
** metamethods. A miss leaves the stack untouched for the rooted search.
** The caller has already checked the single interned argument. */
static LUA_ARM_FORCE_INLINE int trypreload (lua_State *L, TString *key,
                                            TValue *loader) {
  CClosure *require;
  TValue package, searchers, searcher, preload;
  lu_byte tag;
  if (gethookmask(L) || getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      L->ci->next == NULL || L->stack_last.p - L->top.p <= LUA_MINSTACK + 2 ||
      L->policy != NULL || luaTK_hasstops(L) || luaW_ownsheap(L) || luaC_tracing(L) ||
      !ttisCclosure(s2v(L->ci->func.p))) return 0;
  require = clCvalue(s2v(L->ci->func.p));
  if (require->nupvalues == 0 ||
      !luaA_readslot(&require->sequence, &require->upvalue[0], &package) ||
      !ttistable(&package) ||
      !luaH_trygetshortstr(L, hvalue(&package), packagekey(L, LUA_PACKAGE_SEARCHERS),
                           &searchers, &tag) || tagisempty(tag) || !ttistable(&searchers) ||
      !luaH_trygetint(L, hvalue(&searchers), 1, &searcher, &tag) || tagisempty(tag) ||
      !ttisCclosure(&searcher) || !clCvalue(&searcher)->managed ||
      clCvalue(&searcher)->f != searcher_preload ||
      !luaA_readpackageregistry(L, LUA_PACKAGE_PRELOAD, &preload) ||
      !ttistable(&preload) ||
      !luaH_trygetshortslot(L, hvalue(&preload), key, loader, &tag,
                            &L->preload_slot) ||
      tagisempty(tag) || !ttisfunction(loader))
    return 0;
  luaC_condGC(L, return 0, (void)0);
  luaD_checknativestack(L);
  return 1;
}
#endif

/* Calls to arbitrary searchers and diagnostic construction use the live
** rooted searcher table. The caller has already sampled the first entry. */
static void __attribute__((noinline)) searchloaders (
    lua_State *L, LuaNativeRoot *roots, const char *name, int top) {
  lua_Unsigned i = 1;
  unsigned work = 0;
  int hasmessage = 0;
  luaL_Buffer msg;  /* to build error message */
  for (;;) {
    if (l_unlikely(ttisnil(&roots[RLOADER].value) || i > LUA_MAXINTEGER)) {
      lua_unlock(L);
      if (!hasmessage) luaL_error(L, "module '%s' not found:", name);
      luaL_buffsub(&msg, 2);  /* remove last prefix */
      luaL_pushresult(&msg);  /* create error message */
      luaL_error(L, "module '%s' not found:%s", name, lua_tostring(L, -1));
    }
    pushroot(L, &roots[RLOADER]);
    pushroot(L, &roots[RKEY]);
    luaD_callnoyield(L, L->top.p - 2, 2);
    luaR_setroot(L, &roots[RLOADER], s2v(L->top.p - 2));
    luaR_setroot(L, &roots[RDATA], s2v(L->top.p - 1));
    L->top.p -= 2;
    if (ttisfunction(&roots[RLOADER].value)) {
      if (hasmessage) {
        lua_unlock(L);
        lua_settop(L, top);  /* close the message buffer */
        lua_lock(L);
      }
      return;
    }
    lua_unlock(L);
    if (ttisstring(&roots[RLOADER].value) || cvt2str(&roots[RLOADER].value)) {
      size_t len;
      const char *s = luaL_roottostring(L, &roots[RLOADER], &len);
      if (!hasmessage) {
        luaL_buffinit(L, &msg);
        luaL_addstring(&msg, "\n\t");
        hasmessage = 1;
      }
      while (len != 0) {
        size_t chunk = len < 1024u ? len : 1024u;
        luaL_addlstring(&msg, s, chunk);
        s += chunk; len -= chunk;
        luaQ_workn(L, &work, chunk);
      }
      luaL_addstring(&msg, "\n\t");  /* prefix for next message */
    }
    luaQ_work(L, &work);
    lua_lock(L);
    i++;
    if (tagisempty(luaH_getint(L, hvalue(&roots[RSEARCHERS].value),
                               cast(lua_Integer, i), &roots[RLOADER].value)))
      setnilvalue(&roots[RLOADER].value);
  }
}

/* Take the caller's stack ownership through a successful search. */
static LUA_ARM_FORCE_INLINE void findloader (lua_State *L, LuaNativeRoot *roots,
                                           const char *name) {
  int top = cast_int(L->top.p - (L->ci->func.p + 1));
  getfieldroot(L, &roots[RPACKAGE], packagekey(L, LUA_PACKAGE_SEARCHERS),
               &roots[RSEARCHERS]);
  if (l_unlikely(!ttistable(&roots[RSEARCHERS].value))) {
    lua_unlock(L);
    luaL_error(L, "'package.searchers' must be a table");
  }
  if (tagisempty(luaH_getint(L, hvalue(&roots[RSEARCHERS].value), 1,
                             &roots[RLOADER].value)))
    setnilvalue(&roots[RLOADER].value);
  searchloaders(L, roots, name, top);
}


/* Consult the actual registry on every call. A raw lookup that would
** need a metamethod or a wait is completed by the ordinary rooted path. */
static LUA_ARM_FORCE_INLINE int tryloaded (lua_State *L, TString *module, TValue *loaded,
                       TValue *value) {
  lu_byte tag;
  if (!luaA_readpackageregistry(L, LUA_PACKAGE_LOADED, loaded) ||
      !ttistable(loaded))
    return 0;
  return luaH_trygetshortslot(L, hvalue(loaded), module, value, &tag,
                               &L->require_slot) && !luaV_needsindex(tag);
}


/* Resolve the result from the same loaded table, even when the loader
** changed the registry. A committed publication must never be repeated. */
static void finishmodule (lua_State *L, LuaNativeRoot *roots) {
  LuaNativeRoot *loaded = &roots[RLOADED], *key = &roots[RKEY];
  LuaNativeRoot *result = &roots[RVALUE];
  int stored = 0;
  if (!ttisnil(&result->value)) {
    if (ttistable(&loaded->value) && ttisshrstring(&key->value))
      stored = luaH_trysetshortslotread(L, hvalue(&loaded->value),
                                        tsvalue(&key->value), &result->value,
                                        L->require_slot);
    if (stored == 0) setroot(L, loaded, key, result);
  }
  if (stored <= 0) getroot(L, loaded, &key->value, result);
  if (ttisnil(&result->value)) {
    setbtvalue(&result->value);
    setroot(L, loaded, key, result);
  }
}


/* A general search can call Lua, wait for a shared table, or convert the
** argument. Keep its extra roots in the caller until require returns. */
static int __attribute__((noinline)) searchmodule (
    lua_State *L, LuaNativeRoot *roots, const TValue *loaded) {
  TValue package;
  size_t len;
  unsigned index;
  const char *name;
  name = luaL_ownedrootstring(L, 1, &roots[RNAME], &len);
  if (L->top.p != L->ci->func.p + 2) {
    lua_unlock(L);
    lua_settop(L, 1);
    lua_lock(L);
  }
  for (index = RNAME + 1; index < REQUIRE_ROOTS; ++index)
    luaR_pushroot(L, &roots[index]);
  if (loaded != NULL) {
    /* The probe used the interned name and no operation has parked since. */
    luaR_copyroot(L, &roots[RKEY], &roots[RNAME].value);
    luaR_copyroot(L, &roots[RLOADED], loaded);
  }
  else
    setsvalue(L, &roots[RKEY].value, modulekey(L, &roots[RNAME], len));
  if (ttisCclosure(s2v(L->ci->func.p))) {
    CClosure *function = clCvalue(s2v(L->ci->func.p));
    if (function->nupvalues >= 1) {
      if (luaA_readslot(&function->sequence, &function->upvalue[0], &package))
        luaR_setroot(L, &roots[RPACKAGE], &package);
      else {
        LuaObjectScope scope;
        luaA_begin(L, obj2gco(function), &scope);
        luaR_setroot(L, &roots[RPACKAGE], &function->upvalue[0]);
        luaA_end(L, &scope);
      }
    }
  }
  if (loaded == NULL) {
    getregistryroot(L, packagekey(L, LUA_PACKAGE_LOADED), &roots[RLOADED]);
    getroot(L, &roots[RLOADED], &roots[RKEY].value, &roots[RVALUE]);
  }
  if (!l_isfalse(&roots[RVALUE].value)) return 0;
  findloader(L, roots, name);
  pushroot(L, &roots[RLOADER]);
  pushroot(L, &roots[RNAME]);
  return 1;
}


/* A miss keeps the particular loaded table selected by the first probe
** alive across the searcher and loader calls. */
luaAT_entry(static __attribute__((noinline)), int, loadmodule,
            (lua_State *L, const TValue *loaded), (L, loaded)) {
  LuaNativeRoot roots[REQUIRE_ROOTS];
  unsigned index, count = LOADER_ROOTS;
#if !defined(HARDSTACKTESTS)
  TValue loader;
  TValue *argument = s2v(L->ci->func.p + 1);
#endif
  for (index = 0; index < count; ++index) luaR_pushroot(L, &roots[index]);
#if !defined(HARDSTACKTESTS)
  if (loaded != NULL && trypreload(L, tsvalue(argument), &loader)) {
    luaR_copyroot(L, &roots[RKEY], argument);
    luaR_copyroot(L, &roots[RLOADED], loaded);
    setsvalue(L, &roots[RDATA].value, packagekey(L, LUA_PACKAGE_PRELOAD_ORIGIN));
    setobj2s(L, L->top.p, &loader);
    api_incr_top(L);
    pushroot(L, &roots[RKEY]);
  }
  else
#endif
  {
    count = REQUIRE_ROOTS;
    if (!searchmodule(L, roots, loaded)) {
      pushroot(L, &roots[RVALUE]);
      poproots(L, roots, count);
      return 1;
    }
  }
  pushroot(L, &roots[RDATA]);
  luaD_callnoyield(L, L->top.p - 3, 1);
  luaR_setroot(L, &roots[RVALUE], s2v(L->top.p - 1));
  L->top.p--;
  finishmodule(L, roots);
  pushroot(L, &roots[RVALUE]);
  pushroot(L, &roots[RDATA]);
  poproots(L, roots, count);
  return 2;
}

l_sinline LUA_ARM_INLINE int requirelookup (lua_State *L, StkId argument,
                              TValue *loaded, TValue *value) {
  if (L->top.p == argument + 1 && ttisshrstring(s2v(argument))) {
    TString *module = tsvalue(s2v(argument));
    return memchr(getshrstr(module), '\0', module->shrlen) == NULL &&
           tryloaded(L, module, loaded, value);
  }
  return 0;
}

l_sinline int returnmodule (lua_State *L, const TValue *value) {
  setobj2s(L, L->top.p, value);
  api_incr_top(L);
  return 1;
}

luaAT_entry(, int, luaB_require, (lua_State *L), (L)) {
  TValue loaded, value;
  int n;
  lua_lock(L);
  if (requirelookup(L, L->ci->func.p + 1, &loaded, &value))
    n = l_isfalse(&value) ? loadmodule(L, &loaded) : returnmodule(L, &value);
  else n = loadmodule(L, NULL);
  lua_unlock(L);
  return n;
}

#if !defined(HARDSTACKTESTS)
luaAT_entry(static __attribute__((noinline)), int, loadmoduleframe,
            (lua_State *L, StkId func, unsigned status, const TValue *loaded),
            (L, func, status, loaded)) {
  LuaCallScope scope;
  int n;
  luaD_initframe(L, L->ci->next, func, status | CIST_C,
                 L->top.p + LUA_MINSTACK);
  luaQ_begincall(L, 1, &scope);
  luaQ_entercall(L, &scope);
  n = loadmodule(L, loaded);
  luaQ_leavecall(L, &scope);
  return n;
}

/* A hit only needs stack ownership. On a miss enter the managed scope
** once, keeping the result of the lookup across the loader call. */
luaAT_entry(, int, luaB_tryrequire,
            (lua_State *L, StkId func, unsigned status), (L, func, status)) {
  TValue loaded, value;
  if (L->ci->next == NULL || L->stack_last.p - L->top.p <= LUA_MINSTACK ||
      gethookmask(L) || luaW_ownsheap(L) ||
      !requirelookup(L, func + 1, &loaded, &value) || gethookmask(L))
    return -1;
  if (l_isfalse(&value)) return loadmoduleframe(L, func, status, &loaded);
  setobj2s(L, L->top.p, &value);
  L->top.p++;
  return LUA_REQUIRE_HIT;
}
#endif

/* }====================================================== */




static const luaL_Reg pk_funcs[] = {
  {"loadlib", ll_loadlib},
  {"searchpath", ll_searchpath},
  /* placeholders */
  {"preload", NULL},
  {"cpath", NULL},
  {"path", NULL},
  {"searchers", NULL},
  {"loaded", NULL},
  {NULL, NULL}
};


static void createsearcherstable (lua_State *L) {
  static const lua_CFunction searchers[] = {
    searcher_preload,
    searcher_Lua,
    searcher_C,
    searcher_Croot,
    NULL
  };
  int i;
  /* create 'searchers' table */
  lua_createtable(L, sizeof(searchers)/sizeof(searchers[0]) - 1, 0);
  /* fill it with predefined searchers */
  for (i=0; searchers[i] != NULL; i++) {
    lua_pushvalue(L, -2);  /* set 'package' as upvalue for all searchers */
    if (searchers[i] == searcher_preload)
      luaQ_pushmanaged(L, searchers[i], 1);
    else lua_pushcclosure(L, searchers[i], 1);
    lua_rawseti(L, -2, i+1);
  }
  lua_setfield(L, -2, "searchers");  /* put it in field 'searchers' */
}


LUAMOD_API int luaopen_package (lua_State *L) {
  int preloaded;
  initpackagekeys(L);
  luaL_getsubtable(L, LUA_REGISTRYINDEX, CLIBS);  /* create CLIBS table */
  lua_pop(L, 1);  /* will not use it now */
  luaL_newlib(L, pk_funcs);  /* create 'package' table */
  createsearcherstable(L);
  /* set paths */
  setpath(L, "path", LUA_PATH_VAR, LUA_PATH_DEFAULT);
  setpath(L, "cpath", LUA_CPATH_VAR, LUA_CPATH_DEFAULT);
  /* store config information */
  lua_pushliteral(L, LUA_DIRSEP "\n" LUA_PATH_SEP "\n" LUA_PATH_MARK "\n"
                     LUA_EXEC_DIR "\n" LUA_IGMARK "\n");
  lua_setfield(L, -2, "config");
  /* set field 'loaded' */
  luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
  lua_setfield(L, -2, "loaded");
  /* set field 'preload' */
  luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
  lua_pushliteral(L, "luthr");
  preloaded = lua_rawget(L, -2);
  lua_pop(L, 1);
  if (preloaded == LUA_TNIL) {
    lua_pushliteral(L, "luthr");
    luaQ_pushmanaged(L, luaB_openluthr, 0);
    lua_rawset(L, -3);
  }
  lua_setfield(L, -2, "preload");
  lua_pushglobaltable(L);
  lua_pushvalue(L, -2);  /* set 'package' as upvalue for next lib */
  luaQ_pushmanaged(L, luaB_require, 1);
  lua_setfield(L, -2, "require");
  lua_pop(L, 1);  /* pop global table */
  return 1;  /* return 'package' table */
}

