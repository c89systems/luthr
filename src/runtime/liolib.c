/*
** $Id: liolib.c $
** Standard I/O (and system) library
** See Copyright Notice in lua.h
*/

#define liolib_c
#define LUA_LIB

#include "lprefix.h"


#include <ctype.h>
#include <errno.h>
#include <locale.h>
#if defined(__linux__)
#include <sched.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(LUTHR_STDIO_READPTR)
#include <stdio_ext.h>
#endif

#include "lua.h"

#include "lapiowned.h"
#include "lauxlib.h"
#include "lauxowned.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "ldebug.h"
#include "llimits.h"
#include "lprocess.h"
#include "lstackapi.h"
#include "ltask.h"
#include "lualib.h"

#if defined(LUA_USE_POSIX) && \
    (defined(__GLIBC__) || defined(LUTHR_STDIO_READPTR) || defined(__APPLE__))
#define LUA_BUFFERED_LINES 1
#if defined(__linux__)
#define LUA_FENCED_LINES 1
#endif
#endif

/*
** Change this macro to accept other modes for 'fopen' besides
** the standard ones.
*/
#if !defined(l_checkmode)

/* accepted extensions to 'mode' in 'fopen' */
#if !defined(L_MODEEXT)
#define L_MODEEXT	"b"
#endif

/* Check whether 'mode' matches '[rwa]%+?[L_MODEEXT]*' */
static int l_checkmode (const char *mode) {
  return (*mode != '\0' && strchr("rwa", *(mode++)) != NULL &&
         (*mode != '+' || ((void)(++mode), 1)) &&  /* skip if char is '+' */
         (strspn(mode, L_MODEEXT) == strlen(mode)));  /* check extensions */
}

#endif

/*
** {======================================================
** l_popen spawns a new process connected to the current
** one through the file streams.
** =======================================================
*/

#if !defined(l_popen)		/* { */

#if defined(LUA_USE_POSIX)	/* { */

#define l_popen(L,c,m)		(fflush(NULL), luaPR_popen(c,m))
#define l_pclose(L,file)	(pclose(file))

#elif defined(LUA_USE_WINDOWS)	/* }{ */

#define l_popen(L,c,m)		(_popen(c,m))
#define l_pclose(L,file)	(_pclose(file))

#if !defined(l_checkmodep)
/* Windows accepts "[rw][bt]?" as valid modes */
#define l_checkmodep(m)	((m[0] == 'r' || m[0] == 'w') && \
  (m[1] == '\0' || ((m[1] == 'b' || m[1] == 't') && m[2] == '\0')))
#endif

#else				/* }{ */

/* ISO C definitions */
#define l_popen(L,c,m)  \
	  ((void)c, (void)m, \
	  luaL_error(L, "'popen' not supported"), \
	  (FILE*)0)
#define l_pclose(L,file)		((void)L, (void)file, -1)

#endif				/* } */

#endif				/* } */


#if !defined(l_checkmodep)
/* By default, Lua accepts only "r" or "w" as valid modes */
#define l_checkmodep(m)        ((m[0] == 'r' || m[0] == 'w') && m[1] == '\0')
#endif

/* }====================================================== */


#if !defined(l_getc)		/* { */

#if defined(LUA_USE_POSIX)
#define l_getc(f)		getc_unlocked(f)
#define l_lockfile(f)		flockfile(f)
#define l_unlockfile(f)		funlockfile(f)
#else
#define l_getc(f)		getc(f)
#define l_lockfile(f)		((void)0)
#define l_unlockfile(f)		((void)0)
#endif

#endif				/* } */


/*
** {======================================================
** l_fseek: configuration for longer offsets
** =======================================================
*/

#if !defined(l_fseek)		/* { */

#if defined(LUA_USE_POSIX) || defined(LUA_USE_OFF_T)	/* { */

#include <sys/types.h>

#define l_fseek(f,o,w)		fseeko(f,o,w)
#define l_ftell(f)		ftello(f)
#define l_seeknum		off_t

#elif defined(LUA_USE_WINDOWS) && !defined(_CRTIMP_TYPEINFO) \
   && defined(_MSC_VER) && (_MSC_VER >= 1400)	/* }{ */

/* Windows (but not DDK) and Visual C++ 2005 or higher */
#define l_fseek(f,o,w)		_fseeki64(f,o,w)
#define l_ftell(f)		_ftelli64(f)
#define l_seeknum		__int64

#else				/* }{ */

/* ISO C definitions */
#define l_fseek(f,o,w)		fseek(f,o,w)
#define l_ftell(f)		ftell(f)
#define l_seeknum		long

#endif				/* } */

#endif				/* } */

/* }====================================================== */



#define IO_PREFIX	"_IO_"
#define IOPREF_LEN	(sizeof(IO_PREFIX)/sizeof(char) - 1)
#define IO_INPUT	(IO_PREFIX "input")
#define IO_OUTPUT	(IO_PREFIX "output")


typedef luaL_Stream LStream;


#define tolstream(L)	((LStream *)luaL_checkudata(L, 1, LUA_FILEHANDLE))

#define isclosed(p)	(__atomic_load_n(&(p)->closef, __ATOMIC_ACQUIRE) == NULL)
#define FILE_CLOSING  (UINT_MAX - UINT_MAX / 2u)
#if defined(LUA_FENCED_LINES)
#define FILE_PROBED   (FILE_CLOSING / 2u)
#define FILE_USERS    (FILE_PROBED - 1u)
#else
#define FILE_USERS    (FILE_CLOSING - 1u)
#endif


typedef struct LuaFileLease {
  struct LuaFileLease *previous;
  NativeStackContext *context;
  lua_State *thread;
  Udata *object;
  lua_CFunction close;
} LuaFileLease;


luaAT_entry(static, void, releasefile, (LuaFileLease *lease), (lease)) {
  NativeStackContext *context = lease->context;
  unsigned users;
  lua_assert(context->file_leases == lease);
  context->file_leases = lease->previous;
  /* The closer acquires the drained count before closing the stream. */
  users = __atomic_fetch_sub(&lease->object->file_users, 1, __ATOMIC_RELEASE);
  if (l_unlikely((users & (FILE_CLOSING | FILE_USERS)) == FILE_CLOSING + 1u)) {
    LuaWorld *world = &G(lease->thread)->world;
    int saved = errno;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    luaQ_wake(&world->changed, &world->waiters);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    errno = saved;
  }
}


void luaIO_unwind (NativeStackContext *context, LuaFileLease *boundary) {
  while (context->file_leases != boundary) releasefile(context->file_leases);
}


/* A native root retains the userdata. This lease separately retains its
** stream while a concurrent close waits outside managed execution. */
luaAT_entry(static, FILE *, borrowfile,
    (lua_State *L, Udata *object, LuaFileLease *lease, NativeStackContext *context),
    (L, object, lease, context)) {
  LStream *stream = cast(LStream *, getudatamem(object));
  unsigned users = __atomic_load_n(&object->file_users, __ATOMIC_RELAXED);
  do {
    if ((users & FILE_CLOSING) || (users & FILE_USERS) == FILE_USERS) return NULL;
  } while (!__atomic_compare_exchange_n(&object->file_users, &users, users + 1,
                                         0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
  lease->context = context;
  lease->previous = context->file_leases;
  lease->thread = L;
  lease->object = object;
  context->file_leases = lease;
  /* Test the live close function after reserving the stream. */
  lease->close = __atomic_load_n(&stream->closef, __ATOMIC_ACQUIRE);
  if (l_likely(lease->close != NULL && stream->f != NULL)) return stream->f;
  releasefile(lease);
  return NULL;
}


static Udata *rootfile (lua_State *L, int index, LuaNativeRoot *root) {
  void *stream = luaL_checkudata(L, index, LUA_FILEHANDLE);
  luaL_rootarg(L, index, root);
  luaL_argexpected(L, ttisfulluserdata(&root->value) &&
    uvalue(&root->value)->len >= sizeof(LStream) &&
    getudatamem(uvalue(&root->value)) == stream, index, LUA_FILEHANDLE);
  return uvalue(&root->value);
}


static FILE *openlease (lua_State *L, int index, LuaNativeRoot *root,
                        LuaFileLease *lease) {
  Udata *object = rootfile(L, index, root);
  FILE *file = borrowfile(L, object, lease, luaE_getnativestackcontext());
  if (l_unlikely(file == NULL)) luaL_error(L, "attempt to use a closed file");
  return file;
}


static int finishlease (lua_State *L, LuaNativeRoot *root, LuaFileLease *lease,
                        int results) {
  releasefile(lease);
  return luaL_rootresult(L, root, 1, results);
}


static int io_type (lua_State *L) {
  LStream *p;
  luaL_checkany(L, 1);
  p = (LStream *)luaL_testudata(L, 1, LUA_FILEHANDLE);
  if (p == NULL)
    luaL_pushfail(L);  /* not a file */
  else if (isclosed(p))
    lua_pushliteral(L, "closed file");
  else
    lua_pushliteral(L, "file");
  return 1;
}


static int f_tostring (lua_State *L) {
  LuaNativeRoot root;
  LuaFileLease lease;
  Udata *object = rootfile(L, 1, &root);
  FILE *file = borrowfile(L, object, &lease, luaE_getnativestackcontext());
  if (file == NULL)
    lua_pushliteral(L, "file (closed)");
  else {
    releasefile(&lease);
    lua_pushfstring(L, "file (%p)", file);
  }
  return luaL_rootresult(L, &root, 1, 1);
}


static void checkfile (lua_State *L) {
  LStream *p = tolstream(L);
  if (l_unlikely(isclosed(p)))
    luaL_error(L, "attempt to use a closed file");
}


/*
** When creating file handles, always creates a 'closed' file handle
** before opening the actual file; so, if there is a memory error, the
** handle is in a consistent state.
*/
static LStream *newprefile (lua_State *L) {
  LStream *p = (LStream *)lua_newuserdatauv(L, sizeof(LStream), 0);
  p->closef = NULL;  /* mark file handle as 'closed' */
  luaL_setmetatable(L, LUA_FILEHANDLE);
  return p;
}


/*
** Calls the 'close' function from a file handle. The 'volatile' avoids
** a bug in some versions of the Clang compiler (e.g., clang 3.0 for
** 32 bits).
*/
static int io_noclose (lua_State *L);

#if defined(LUA_FENCED_LINES)
static void joinfileprobes (lua_State *L, Udata *object) {
  LuaWorld *world = &G(L)->world;
  /* The close function is already cleared. Force pre-existing probes to
  ** publish their slot before inspecting the enrollment list. */
  luaX_fencenativevalues();
  for (;;) {
    LuaParticipation *part;
    int busy;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    for (part = world->participants; part != NULL; part = part->next)
      if (__atomic_load_n(&part->file_probe, __ATOMIC_ACQUIRE) == object) break;
    busy = part != NULL;
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    if (!busy) return;
    sched_yield();
  }
}
#endif

static int aux_close (lua_State *L, int require_open) {
  LuaNativeRoot root;
  Udata *object = rootfile(L, 1, &root);
  LStream *p = cast(LStream *, getudatamem(object));
  volatile lua_CFunction cf = __atomic_load_n(&p->closef, __ATOMIC_ACQUIRE);
  NativeStackContext *context = luaE_getnativestackcontext();
  LuaFileLease *lease;
  unsigned users;
  if (cf == NULL) goto closed;
  if (cf == io_noclose)
    return luaL_rootresult(L, &root, 1, io_noclose(L));
  for (lease = context->file_leases; lease != NULL; lease = lease->previous) {
    if (lease->object == object)
      return luaL_error(L, "cannot close a file from its own I/O operation");
  }
  users = __atomic_fetch_or(&object->file_users, FILE_CLOSING, __ATOMIC_ACQ_REL);
  if (users & FILE_CLOSING) goto closed;
  cf = __atomic_exchange_n(&p->closef, NULL, __ATOMIC_ACQ_REL);
#if defined(LUA_FENCED_LINES)
  if (users & FILE_PROBED) joinfileprobes(L, object);
#endif
  if (users & FILE_USERS) {
    LuaWorld *world = &G(L)->world;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    while (__atomic_load_n(&object->file_users, __ATOMIC_ACQUIRE) & FILE_USERS)
      luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
  }
  if (cf != NULL && p->f == NULL) cf = NULL;
  __atomic_store_n(&object->file_users, 0, __ATOMIC_RELEASE);
  if (cf != NULL) return luaL_rootresult(L, &root, 1, (*cf)(L));
 closed:
  if (require_open) return luaL_error(L, "attempt to use a closed file");
  return luaL_rootresult(L, &root, 1, 0);
}


static int f_close (lua_State *L) {
  return aux_close(L, 1);
}


static int io_close (lua_State *L) {
  if (lua_isnone(L, 1))  /* no argument? */
    lua_getfield(L, LUA_REGISTRYINDEX, IO_OUTPUT);  /* use default output */
  return f_close(L);
}


static int f_gc (lua_State *L) {
  aux_close(L, 0);  /* ignore closed and incompletely open files */
  return 0;
}


/*
** function to close regular files
*/
static int io_fclose (lua_State *L) {
  LStream *p = tolstream(L);
  errno = 0;
  return luaL_fileresult(L, (fclose(p->f) == 0), NULL);
}


static LStream *newfile (lua_State *L) {
  LStream *p = newprefile(L);
  p->f = NULL;
  p->closef = &io_fclose;
  return p;
}


static void opencheck (lua_State *L, const char *fname, const char *mode) {
  LStream *p = newfile(L);
  p->f = fopen(fname, mode);
  if (l_unlikely(p->f == NULL))
    luaL_error(L, "cannot open file '%s' (%s)", fname, strerror(errno));
}


static int io_open (lua_State *L) {
  const char *filename = luaL_checkstring(L, 1);
  const char *mode = luaL_optstring(L, 2, "r");
  LStream *p = newfile(L);
  const char *md = mode;  /* to traverse/check mode */
  luaL_argcheck(L, l_checkmode(md), 2, "invalid mode");
  errno = 0;
  p->f = fopen(filename, mode);
  return (p->f == NULL) ? luaL_fileresult(L, 0, filename) : 1;
}


/*
** function to close 'popen' files
*/
static int io_pclose (lua_State *L) {
  LStream *p = tolstream(L);
  errno = 0;
  return luaL_execresult(L, l_pclose(L, p->f));
}

#if defined(LUA_USE_POSIX)
typedef struct LuaProcessStream {
  LStream stream;
  LuaProcess process;
} LuaProcessStream;

static int io_spawnpclose (lua_State *L) {
  LuaProcessStream *p = cast(LuaProcessStream *, tolstream(L));
  LuaPipeSignal signal;
  int failure, status;
  luaPR_blockpipe(&signal);
  failure = fclose(p->stream.f) == 0 ? 0 : errno;
  luaPR_restorepipe(&signal, failure != 0);
  status = luaPR_wait(L, &p->process);
  if (status != -1 && failure != 0) {
    errno = failure;
    status = -1;
  }
  return luaL_execresult(L, status);
}

static int io_spawnpopen (lua_State *L, const char *command, const char *mode) {
  LuaProcessStream *p = lua_newuserdatauv(L, sizeof(*p), 0);
  p->stream.closef = NULL;
  luaL_setmetatable(L, LUA_FILEHANDLE);
  p->stream.f = luaPR_open(L, &p->process, command, mode);
  if (p->stream.f == NULL) return luaL_fileresult(L, 0, command);
  p->stream.closef = &io_spawnpclose;
  return 1;
}
#endif


static int io_popen (lua_State *L) {
  const char *filename = luaL_checkstring(L, 1);
  const char *mode = luaL_optstring(L, 2, "r");
  LStream *p;
  luaL_argcheck(L, l_checkmodep(mode), 2, "invalid mode");
#if defined(LUA_USE_POSIX)
  if (luaPR_managed()) return io_spawnpopen(L, filename, mode);
#endif
  p = newprefile(L);
  errno = 0;
  p->f = l_popen(L, filename, mode);
  p->closef = &io_pclose;
  return (p->f == NULL) ? luaL_fileresult(L, 0, filename) : 1;
}


static int io_tmpfile (lua_State *L) {
  LStream *p = newfile(L);
  errno = 0;
  p->f = tmpfile();
  return (p->f == NULL) ? luaL_fileresult(L, 0, NULL) : 1;
}


static int getiofile (lua_State *L, const char *findex) {
  LStream *p;
  lua_getfield(L, LUA_REGISTRYINDEX, findex);
  p = cast(LStream *, luaL_checkudata(L, -1, LUA_FILEHANDLE));
  if (l_unlikely(isclosed(p)))
    luaL_error(L, "default %s file is closed", findex + IOPREF_LEN);
  return lua_gettop(L);
}


static int g_iofile (lua_State *L, const char *f, const char *mode) {
  if (!lua_isnoneornil(L, 1)) {
    const char *filename = lua_tostring(L, 1);
    if (filename)
      opencheck(L, filename, mode);
    else {
      checkfile(L);
      lua_pushvalue(L, 1);
    }
    lua_setfield(L, LUA_REGISTRYINDEX, f);
  }
  /* return current value */
  lua_getfield(L, LUA_REGISTRYINDEX, f);
  return 1;
}


static int io_input (lua_State *L) {
  return g_iofile(L, IO_INPUT, "r");
}


static int io_output (lua_State *L) {
  return g_iofile(L, IO_OUTPUT, "w");
}


#if defined(__linux__)
#define io_readline luaB_fileiterator
#else
static int io_readline (lua_State *L);
#endif


/*
** maximum number of arguments to 'f:lines'/'io.lines' (it + 3 must fit
** in the limit for upvalues of a closure)
*/
#define MAXARGLINE	250

/*
** Auxiliary function to create the iteration function for 'lines'.
** The iteration function is a closure over 'io_readline', with
** the following upvalues:
** 1) The file being read (first value in the stack)
** 2) the number of arguments to read
** 3) a boolean, true iff file has to be closed when finished ('toclose')
** *) a variable number of format arguments (rest of the stack)
*/
static void aux_lines (lua_State *L, int toclose) {
  int n = lua_gettop(L) - 1;  /* number of arguments to read */
  luaL_argcheck(L, n <= MAXARGLINE, MAXARGLINE + 2, "too many arguments");
  lua_pushvalue(L, 1);  /* file */
  lua_pushinteger(L, n);  /* number of arguments to read */
  lua_pushboolean(L, toclose);  /* close/not close file when finished */
  lua_rotate(L, 2, 3);  /* move the three values to their positions */
  if (n == 0)
    luaQ_pushmanaged(L, io_readline, 3);
  else
    lua_pushcclosure(L, io_readline, 3 + n);
}


static int f_lines (lua_State *L) {
  checkfile(L);
  aux_lines(L, 0);
  return 1;
}


/*
** Return an iteration function for 'io.lines'. If file has to be
** closed, also returns the file itself as a second result (to be
** closed as the state at the exit of a generic for).
*/
static int io_lines (lua_State *L) {
  int toclose;
  if (lua_isnone(L, 1)) lua_pushnil(L);  /* at least one argument */
  if (lua_isnil(L, 1)) {  /* no file name? */
    lua_getfield(L, LUA_REGISTRYINDEX, IO_INPUT);  /* get default input */
    lua_replace(L, 1);  /* put it at index 1 */
    checkfile(L);
    toclose = 0;  /* do not close it after iteration */
  }
  else {  /* open a new file */
    const char *filename = luaL_checkstring(L, 1);
    opencheck(L, filename, "r");
    lua_replace(L, 1);  /* put file at index 1 */
    toclose = 1;  /* close it after iteration */
  }
  aux_lines(L, toclose);  /* push iteration function */
  if (toclose) {
    lua_pushnil(L);  /* state */
    lua_pushnil(L);  /* control */
    lua_pushvalue(L, 1);  /* file is the to-be-closed variable (4th result) */
    return 4;
  }
  else
    return 1;
}


/*
** {======================================================
** READ
** =======================================================
*/


/* maximum length of a numeral */
#if !defined (L_MAXLENNUM)
#define L_MAXLENNUM     200
#endif


/* auxiliary structure used by 'read_number' */
typedef struct {
  FILE *f;  /* file being read */
  int c;  /* current character (look ahead) */
  int n;  /* number of elements in buffer 'buff' */
  char buff[L_MAXLENNUM + 1];  /* +1 for ending '\0' */
} RN;


/*
** Add current char to buffer (if not out of space) and read next one
*/
static int nextc (RN *rn) {
  if (l_unlikely(rn->n >= L_MAXLENNUM)) {  /* buffer overflow? */
    rn->buff[0] = '\0';  /* invalidate result */
    return 0;  /* fail */
  }
  else {
    rn->buff[rn->n++] = cast_char(rn->c);  /* save current char */
    rn->c = l_getc(rn->f);  /* read next one */
    return 1;
  }
}


/*
** Accept current char if it is in 'set' (of size 2)
*/
static int test2 (RN *rn, const char *set) {
  if (rn->c == set[0] || rn->c == set[1])
    return nextc(rn);
  else return 0;
}


/*
** Read a sequence of (hex)digits
*/
static int readdigits (RN *rn, int hex) {
  int count = 0;
  while ((hex ? isxdigit(rn->c) : isdigit(rn->c)) && nextc(rn))
    count++;
  return count;
}


/*
** Read a number: first reads a valid prefix of a numeral into a buffer.
** Then it calls 'lua_stringtonumber' to check whether the format is
** correct and to convert it to a Lua number.
*/
static int read_number (lua_State *L, FILE *f) {
  RN rn;
  int count = 0;
  int hex = 0;
  char decp[2];
  rn.f = f; rn.n = 0;
  decp[0] = lua_getlocaledecpoint();  /* get decimal point from locale */
  decp[1] = '.';  /* always accept a dot */
  l_lockfile(rn.f);
  do { rn.c = l_getc(rn.f); } while (isspace(rn.c));  /* skip spaces */
  test2(&rn, "-+");  /* optional sign */
  if (test2(&rn, "00")) {
    if (test2(&rn, "xX")) hex = 1;  /* numeral is hexadecimal */
    else count = 1;  /* count initial '0' as a valid digit */
  }
  count += readdigits(&rn, hex);  /* integral part */
  if (test2(&rn, decp))  /* decimal point? */
    count += readdigits(&rn, hex);  /* fractional part */
  if (count > 0 && test2(&rn, (hex ? "pP" : "eE"))) {  /* exponent mark? */
    test2(&rn, "-+");  /* exponent sign */
    readdigits(&rn, 0);  /* exponent digits */
  }
  ungetc(rn.c, rn.f);  /* unread look-ahead char */
  l_unlockfile(rn.f);
  rn.buff[rn.n] = '\0';  /* finish string */
  if (l_likely(lua_stringtonumber(L, rn.buff)))
    return 1;  /* ok, it is a valid number */
  else {  /* invalid format */
   lua_pushnil(L);  /* "result" to be removed */
   return 0;  /* read fails */
  }
}


static int test_eof (lua_State *L, FILE *f) {
  int c = getc(f);
  ungetc(c, f);  /* no-op when c == EOF */
  lua_pushliteral(L, "");
  return (c != EOF);
}


/* No Lua operations inside the stdio lock. */
static int readlinechunk (FILE *f, char *buff, size_t *len) {
  int c = EOF;
  size_t i = 0;
  l_lockfile(f);
  while (i < LUAL_BUFFERSIZE && (c = l_getc(f)) != EOF && c != '\n')
    buff[i++] = cast_char(c);
  l_unlockfile(f);
  *len = i;
  return i == LUAL_BUFFERSIZE ? 0 : c;
}


static int readlinerest (FILE *f, luaL_Buffer *b) {
  int c;
  size_t len;
  do {
    char *buff = luaL_prepbuffer(b);
    c = readlinechunk(f, buff, &len);
    luaL_addsize(b, len);
  } while (c == 0);  /* full chunk */
  return c;
}


static int read_line (lua_State *L, FILE *f, int chop) {
  luaL_Buffer b;
  int c;
  luaL_buffinit(L, &b);
  c = readlinerest(f, &b);
  if (!chop && c == '\n')  /* want a newline and have one? */
    luaL_addchar(&b, '\n');  /* add ending newline to result */
  luaL_pushstringresult(&b);  /* close buffer */
  /* return ok if read something (either a newline or something else) */
  return (c == '\n' || lua_rawlen(L, -1) > 0);
}


#if defined(LUA_BUFFERED_LINES)
/* Consume a complete line from the existing stdio buffer. The cursor is
** shared with other file methods. The try-lock and bounded scan keep the
** managed slot available for Lua without waiting or refilling the stream. */
static int readlinebuffered (FILE *f, char *buffer, size_t *len) {
#if defined(LUTHR_STDIO_READPTR)
  const char *first;
  size_t available;
#elif defined(__APPLE__)
  const char *first;
#else
  char *first;
#endif
  int found = 0;
  if (ftrylockfile(f) != 0) return 0;
#if defined(LUTHR_STDIO_READPTR)
  first = __freadptr(f, &available);
  if (first != NULL) {
#elif defined(__APPLE__)
  /* Use the same buffered cursor as Darwin's getc_unlocked. */
  first = cast(const char *, f->_p);
  if (first != NULL && f->_r > 0) {
    size_t available = cast_sizet(f->_r);
#else
  first = f->_IO_read_ptr;
  if (first != NULL && first < f->_IO_read_end) {
    size_t available = cast_sizet(f->_IO_read_end - first);
#endif
    char *newline;
    if (available > LUAL_BUFFERSIZE) available = LUAL_BUFFERSIZE;
    newline = cast(char *, memchr(first, '\n', available));
    if (newline != NULL) {
      *len = cast_sizet(newline - first);
      memcpy(buffer, first, *len);
#if defined(LUTHR_STDIO_READPTR)
      __freadptrinc(f, *len + 1);
      clearerr(f);
#elif defined(__APPLE__)
      f->_p += *len + 1;
      f->_r -= cast_int(*len + 1);
      clearerr(f);
#else
      f->_IO_read_ptr = newline + 1;
      f->_flags &= ~(_IO_EOF_SEEN | _IO_ERR_SEEN);
#endif
      found = 1;
    }
  }
  funlockfile(f);
  return found;
}
#endif

#if defined(LUA_FENCED_LINES)
/* A buffered probe cannot yield or enter Lua. Announce it on its owned
** stack; a closer publishes the closing state and joins the announced
** probe with the kernel fence before disposing of the stream. */
luaAT_entry(static, int, probefileline,
    (lua_State *L, Udata *object, char *buffer, size_t *len),
    (L, object, buffer, len)) {
  LStream *stream = cast(LStream *, getudatamem(object));
  LuaParticipation *part = L->admission;
  unsigned users = __atomic_load_n(&object->file_users, __ATOMIC_ACQUIRE);
  int found = -1;
  /* The first probe and close compete on this word. An already closing
  ** stream cannot acquire its first probe after the closer has sampled it.
  ** Acquire also joins a close that cleared this word before a late probe
  ** set the flag again on the closed stream. */
  if (!(users & FILE_PROBED))
    users = __atomic_fetch_or(&object->file_users, FILE_PROBED, __ATOMIC_ACQ_REL);
  if (users & FILE_CLOSING) return -1;
  lua_assert(__atomic_load_n(&part->file_probe, __ATOMIC_RELAXED) == NULL);
  __atomic_store_n(&part->file_probe, object, __ATOMIC_RELAXED);
  __atomic_signal_fence(__ATOMIC_SEQ_CST);
  if (!isclosed(stream) && stream->f != NULL)
    found = readlinebuffered(stream->f, buffer, len);
  __atomic_store_n(&part->file_probe, NULL, __ATOMIC_RELEASE);
  return found;
}
#endif

#if defined(__linux__)
int luaB_tryfileiterator (lua_State *L, CClosure *iterator,
                          StkId result, const Instruction *at) {
#if defined(LUA_FENCED_LINES)
  const TValue *file;
  char bytes[LUAL_BUFFERSIZE];
  ptrdiff_t offset;
  size_t len;
  TString *line;
  if (!luaX_membarrier_available || gethookmask(L) || L->policy != NULL ||
      luaTK_hasstops(L) || L->tbclist.p >= result || iterator->nupvalues != 3 ||
      !luaA_local(L, obj2gco(iterator)) ||
      !ttisinteger(&iterator->upvalue[1]) || ivalue(&iterator->upvalue[1]) != 0)
    return 0;
  file = &iterator->upvalue[0];
  if (!ttisfulluserdata(file) || uvalue(file)->len < sizeof(LStream) ||
      probefileline(L, uvalue(file), bytes, &len) <= 0) return 0;
  /* The caller retains the iterator. Publish its live registers before
  ** creating a Lua string. The stream is free for other uses by then. */
  offset = savestack(L, result);
  L->ci->u.l.rootpc = at;
  L->ci->u.l.savedpc = at + 1;
  L->top.p = result;
  line = luaS_cachelstr(L, bytes, len);
  result = restorestack(L, offset);
  setsvalue2s(L, result, line);
  L->top.p = result + 1;
  return 1;
#else
  UNUSED(L); UNUSED(iterator); UNUSED(result); UNUSED(at);
  return 0;
#endif
}
#endif

/* A buffered probe can hold a short lease under managed admission. Release
** it before waiting for a native slot, which a concurrent close may hold. */
static int readiterline (lua_State *L, Udata *owner, NativeStackContext *context) {
  luaL_Buffer b;
  LuaFileLease lease;
  FILE *f;
  int buffered = 0;
  size_t len;
  int c;
#if defined(LUA_BUFFERED_LINES)
#if defined(LUA_FENCED_LINES)
  if (luaX_membarrier_available)
    buffered = probefileline(L, owner, b.init.b, &len);
  else
#endif
  {
    f = borrowfile(L, owner, &lease, context);
    if (f != NULL) {
      buffered = readlinebuffered(f, b.init.b, &len);
      releasefile(&lease);
    }
    else buffered = -1;
  }
  if (buffered < 0) return luaL_error(L, "file is already closed");
#else
  UNUSED(context);
#endif
  if (buffered) c = '\n';
  else {
    LuaCallScope call;
    int failed, error;
    luaQ_begincall(L, 0, &call);
    luaQ_entercall(L, &call);
    f = borrowfile(L, owner, &lease, call.context);
    if (f == NULL) {
      luaQ_leavecall(L, &call);
      return luaL_error(L, "file is already closed");
    }
    clearerr(f);
    errno = 0;
    c = readlinechunk(f, b.init.b, &len);
    if (c == 0) {
      luaL_buffinit(L, &b);
      luaL_addsize(&b, len);
      readlinerest(f, &b);
    }
    error = errno;
    failed = ferror(f);
    releasefile(&lease);
    luaQ_leavecall(L, &call);
    if (l_unlikely(failed)) {
      errno = error;
      luaL_fileresult(L, 0, NULL);
      return luaL_error(L, "%s", lua_tostring(L, -2));
    }
  }
  if (c == 0)
    luaL_pushstringresult(&b);
  else if (c == '\n' || len != 0) {
    TString *line = luaS_cachelstr(L, b.init.b, len);
    setsvalue2s(L, L->top.p, line);
    api_incr_top(L);
    luaC_checkGC(L);
  }
  else return 0;  /* end of file */
  return 1;
}


static void read_all (lua_State *L, FILE *f) {
  size_t nr;
  luaL_Buffer b;
  luaL_buffinit(L, &b);
  do {  /* read file in chunks of LUAL_BUFFERSIZE bytes */
    char *p = luaL_prepbuffer(&b);
    nr = fread(p, sizeof(char), LUAL_BUFFERSIZE, f);
    luaL_addsize(&b, nr);
  } while (nr == LUAL_BUFFERSIZE);
  luaL_pushstringresult(&b);  /* close buffer */
}


static int read_chars (lua_State *L, FILE *f, size_t n) {
  size_t nr;  /* number of chars actually read */
  char *p;
  luaL_Buffer b;
  luaL_buffinit(L, &b);
  p = luaL_prepbuffsize(&b, n);  /* prepare buffer to read whole block */
  nr = fread(p, sizeof(char), n, f);  /* try to read 'n' chars */
  luaL_addsize(&b, nr);
  luaL_pushstringresult(&b);  /* close buffer */
  return (nr > 0);  /* true iff read something */
}


static int g_read (lua_State *L, FILE *f, int first, int nargs) {
  int n, success;
  clearerr(f);
  errno = 0;
  if (nargs == 0) {  /* no arguments? */
    success = read_line(L, f, 1);
    n = first + 1;  /* to return 1 result */
  }
  else {
    /* ensure stack space for all results and for auxlib's buffer */
    luaL_checkstack(L, nargs+LUA_MINSTACK, "too many arguments");
    success = 1;
    for (n = first; nargs-- && success; n++) {
      if (lua_type(L, n) == LUA_TNUMBER) {
        size_t l = (size_t)luaL_checkinteger(L, n);
        success = (l == 0) ? test_eof(L, f) : read_chars(L, f, l);
      }
      else {
        const char *p = luaL_checkstring(L, n);
        if (*p == '*') p++;  /* skip optional '*' (for compatibility) */
        switch (*p) {
          case 'n':  /* number */
            success = read_number(L, f);
            break;
          case 'l':  /* line */
            success = read_line(L, f, 1);
            break;
          case 'L':  /* line with end-of-line */
            success = read_line(L, f, 0);
            break;
          case 'a':  /* file */
            read_all(L, f);  /* read entire file */
            success = 1; /* always success */
            break;
          default:
            return luaL_argerror(L, n, "invalid format");
        }
      }
    }
  }
  if (ferror(f))
    return luaL_fileresult(L, 0, NULL);
  if (!success) {
    lua_pop(L, 1);  /* remove last result */
    luaL_pushfail(L);  /* push nil instead */
  }
  return n - first;
}


static int io_read (lua_State *L) {
  LuaNativeRoot root;
  LuaFileLease lease;
  int index = getiofile(L, IO_INPUT);
  FILE *f = openlease(L, index, &root, &lease);
  return finishlease(L, &root, &lease, g_read(L, f, 1, index - 1));
}


static int f_read (lua_State *L) {
  LuaNativeRoot root;
  LuaFileLease lease;
  FILE *f = openlease(L, 1, &root, &lease);
  return finishlease(L, &root, &lease, g_read(L, f, 2, lua_gettop(L) - 1));
}


/*
** Iteration function for 'lines'.
*/
#if !defined(__linux__)
static
#endif
int io_readline (lua_State *L) {
  LuaNativeRoot file;
  LuaFileLease lease;
  LuaCallScope call;
  LuaObjectScope scope;
  CClosure *closure;
  Udata *owner;
  FILE *stream;
  lua_Integer count;
  int i, n, managed, toclose, shared;
  StkId top;
  NativeStackContext *context;
  /* Prepare the iterator inputs in one managed scope. Read from the file
  ** only after releasing the scope since even a single line can block. */
  lua_lock(L);
  luaR_pushroot(L, &file);
  closure = clCvalue(s2v(L->ci->func.p));
  shared = !luaA_local(L, obj2gco(closure));
  if (shared) luaA_begin(L, obj2gco(closure), &scope);
  luaR_copyroot(L, &file, &closure->upvalue[0]);
  n = tointeger(&closure->upvalue[1], &count) ? cast_int(count) : 0;
  toclose = !l_isfalse(&closure->upvalue[2]);
  if (shared) luaA_end(L, &scope);
  top = L->ci->func.p + 2;
  if (L->tbclist.p >= top) {
    lua_unlock(L);
    lua_settop(L, 1);  /* a hook may have installed a close slot */
    lua_lock(L);
  }
  else {
    if (L->top.p < top) setnilvalue2s(top - 1);
    L->top.p = top;
  }
  if (n > 0) {
    if (n > MAXARGLINE || !luaA_checkstack(L, n + 1)) {
      luaR_poproot(L, &file);
      lua_unlock(L);
      return luaL_error(L, "stack overflow (too many arguments)");
    }
    luaA_begin(L, obj2gco(closure), &scope);
    for (i = 0; i < n; i++) {
      if (i + 3 < closure->nupvalues) {
        setobj2s(L, L->top.p, &closure->upvalue[i + 3]);
      }
      else
        setnilvalue2s(L->top.p);
      api_incr_top(L);
    }
    luaA_end(L, &scope);
  }
  if (!ttisfulluserdata(&file.value) || uvalue(&file.value)->len < sizeof(LStream)) {
    luaR_poproot(L, &file);
    lua_unlock(L);
    return luaL_error(L, "file is already closed");
  }
  owner = uvalue(&file.value);
  context = luaX_context(L);
  managed = context->api_region != NULL && context->api_region->state == L;
  if (n <= 0 && managed) {
    n = readiterline(L, owner, context);
    if (n == 1) luaR_poproot(L, &file);
    lua_unlock(L);
    if (n == 1) return 1;
    goto eof;
  }
  /* Keep the stream reachable while blocked, even if debug replaces the
  ** closure's upvalue. 'g_read' takes the format count explicitly. */
  lua_unlock(L);
  if (managed) {
    /* A debug hook can replace the format count on a managed iterator. */
    luaQ_begincall(L, 0, &call);
    luaQ_entercall(L, &call);
  }
  stream = borrowfile(L, owner, &lease, managed ? call.context : context);
  if (stream != NULL) {
    n = g_read(L, stream, 2, n < 0 ? 0 : n);
    releasefile(&lease);
  }
  if (managed) luaQ_leavecall(L, &call);
  if (stream == NULL) return luaL_error(L, "file is already closed");
  lua_assert(n > 0);  /* should return at least a nil */
  if (lua_toboolean(L, -n))  /* read at least one value? */
    return luaL_rootresult(L, &file, 1, n);
  if (n > 1) {  /* error information instead of EOF */
    return luaL_error(L, "%s", lua_tostring(L, -n + 1));
  }
 eof:
  if (toclose) {  /* generator created file? */
    lua_settop(L, 0);  /* clear stack */
    luaL_pushrooted(L, &file);  /* close the stream that reached EOF */
  }
  luaL_rootresult(L, &file, 1, 0);
  if (toclose) {
    if (managed) {
      LuaCallScope call;
      luaQ_begincall(L, 0, &call);
      luaQ_entercall(L, &call);
      aux_close(L, 0);
      luaQ_leavecall(L, &call);
    }
    else aux_close(L, 0);
  }
  return 0;
}

/* }====================================================== */


static int writeerror (lua_State *L, size_t written) {
  int n = luaL_fileresult(L, 0, NULL);
  lua_pushinteger(L, cast_st2S(written));
  return n + 1;
}


static int g_write (lua_State *L, FILE *f, const LuaFileLease *lease, int arg) {
  int nargs = lua_gettop(L) - arg;
  size_t totalbytes = 0;  /* total number of bytes written */
#if defined(LUA_USE_POSIX)
  int managed = lease->close == io_spawnpclose;
#else
  UNUSED(lease);
#endif
  errno = 0;
  for (; nargs--; arg++) {  /* for each argument */
    char buff[LUA_N2SBUFFSZ];
    const char *s;
    size_t numbytes;  /* bytes written in one call to 'fwrite' */
    size_t len = lua_numbertocstring(L, arg, buff);  /* try as a number */
    if (len > 0) {  /* did conversion work (value was a number)? */
      s = buff;
      len--;
    }
    else  /* must be a string */
      s = luaL_checklstring(L, arg, &len);
#if defined(LUA_USE_POSIX)
    if (managed) {
      LuaPipeSignal signal;
      luaPR_blockpipe(&signal);
      numbytes = fwrite(s, 1, len, f);
      luaPR_restorepipe(&signal, numbytes < len || ferror(f));
    }
    else
#endif
      numbytes = fwrite(s, sizeof(char), len, f);
    totalbytes += numbytes;
    if (numbytes < len) return writeerror(L, totalbytes);
  }
  return 1;  /* no errors; file handle already on stack top */
}


static int io_write (lua_State *L) {
  LuaNativeRoot root;
  LuaFileLease lease;
  int index = getiofile(L, IO_OUTPUT);
  FILE *f = openlease(L, index, &root, &lease);
  return finishlease(L, &root, &lease, g_write(L, f, &lease, 1));
}


enum { SMALL_WRITE_ARGS = 4, SMALL_WRITE_BYTES = 256 };

typedef struct SmallWrite {
  size_t count;
  size_t lengths[SMALL_WRITE_ARGS];
  char bytes[SMALL_WRITE_BYTES];
} SmallWrite;


/* Snapshot a bounded set of plain arguments while the native frame owns
** the stack. A rejected probe leaves the original partial-write and error
** ordering to g_write. The successful probe releases the stack before I/O. */
static Udata *preparesmallwrite (lua_State *L, SmallWrite *write) {
  CallInfo *ci = L->ci;
  StkId first = ci->func.p + 1;
  ptrdiff_t nargs = L->top.p - first;
  const TValue *file = s2v(first);
  const LStream *stream;
  TValue mt;
  size_t i, used = 0;
  if (isLua(ci) || nargs < 1 || nargs > SMALL_WRITE_ARGS + 1 ||
      L->top.p >= ci->top.p ||
      !ttisfulluserdata(file) || uvalue(file)->len < sizeof(LStream) ||
      !luaA_cachedregistryfield(L, LUA_FILEHANDLE, &mt) || !ttistable(&mt) ||
      luaA_readmetatable(G(L), file) != hvalue(&mt)) return NULL;
  stream = cast(const LStream *, getudatamem(uvalue(file)));
  /* Custom stream callbacks can reenter Lua between individual writes. */
  if (__atomic_load_n(&stream->closef, __ATOMIC_ACQUIRE) != io_fclose) return NULL;
  write->count = cast_sizet(nargs - 1);
  for (i = 0; i < write->count; i++) {
    const TValue *value = s2v(first + i + 1);
    size_t len;
    if (ttisstring(value)) {
      const char *bytes = getlstr(tsvalue(value), len);
      if (len > sizeof(write->bytes) - used) return NULL;
      memcpy(write->bytes + used, bytes, len);
    }
    else if (ttisinteger(value) && sizeof(write->bytes) - used >= LUA_N2SBUFFSZ)
      len = luaO_tostringbuff(value, write->bytes + used);
    else return NULL;
    write->lengths[i] = len;
    used += len;
  }
  setobj2s(L, L->top.p, file);
  api_incr_top(L);
  return uvalue(file);
}


#if defined(__arm__)
#define f_write luaB_filewrite
#else
static
#endif
int f_write (lua_State *L) {
  LuaNativeRoot root;
  LuaFileLease lease;
  FILE *f;
  SmallWrite write;
  if (luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) {
    Udata *owner = preparesmallwrite(L, &write);
    if (owner != NULL) {
      /* Retain the result's existing strong edge under the same claim. */
      luaR_pushroot(L, &root);
      luaR_copyroot(L, &root, s2v(L->top.p - 1));
      f = borrowfile(L, owner, &lease, luaX_context(L));
      if (f == NULL) luaR_poproot(L, &root);
    }
    luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
    if (owner != NULL) {
      size_t i, written = 0;
      int saved;
      if (f == NULL) return luaL_error(L, "attempt to use a closed file");
      errno = 0;
      for (i = 0; i < write.count; i++) {
        size_t len = write.lengths[i];
        size_t count = fwrite(write.bytes + written, 1, len, f);
        written += count;
        if (count < len) break;
      }
      saved = errno;
      releasefile(&lease);
      if (luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) {
        luaR_poproot(L, &root);
        luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
      }
      else luaL_rootresult(L, &root, 1, 0);
      errno = saved;
      return i == write.count ? 1 : writeerror(L, written);
    }
  }
  f = openlease(L, 1, &root, &lease);
  luaL_pushrooted(L, &root);  /* push file at the stack top (to be returned) */
  return finishlease(L, &root, &lease, g_write(L, f, &lease, 2));
}


static int f_seek (lua_State *L) {
  static const int mode[] = {SEEK_SET, SEEK_CUR, SEEK_END};
  static const char *const modenames[] = {"set", "cur", "end", NULL};
  LuaNativeRoot root;
  LuaFileLease lease;
  FILE *f = openlease(L, 1, &root, &lease);
  int op = luaL_checkoption(L, 2, "cur", modenames);
  lua_Integer p3 = luaL_optinteger(L, 3, 0);
  l_seeknum offset = (l_seeknum)p3;
  luaL_argcheck(L, (lua_Integer)offset == p3, 3,
                  "not an integer in proper range");
  errno = 0;
  op = l_fseek(f, offset, mode[op]);
  if (l_unlikely(op))
    return finishlease(L, &root, &lease, luaL_fileresult(L, 0, NULL));
  else {
    lua_pushinteger(L, (lua_Integer)l_ftell(f));
    return finishlease(L, &root, &lease, 1);
  }
}


static int f_setvbuf (lua_State *L) {
  static const int mode[] = {_IONBF, _IOFBF, _IOLBF};
  static const char *const modenames[] = {"no", "full", "line", NULL};
  LuaNativeRoot root;
  LuaFileLease lease;
  FILE *f = openlease(L, 1, &root, &lease);
  int op = luaL_checkoption(L, 2, NULL, modenames);
  lua_Integer sz = luaL_optinteger(L, 3, LUAL_BUFFERSIZE);
  int res;
  errno = 0;
  res = setvbuf(f, NULL, mode[op], (size_t)sz);
  return finishlease(L, &root, &lease, luaL_fileresult(L, res == 0, NULL));
}


static int aux_flush (lua_State *L, int index) {
  LuaNativeRoot root;
  LuaFileLease lease;
  FILE *f = openlease(L, index, &root, &lease);
  int result;
  errno = 0;
#if defined(LUA_USE_POSIX)
  if (lease.close == io_spawnpclose) {
    LuaPipeSignal signal;
    luaPR_blockpipe(&signal);
    result = fflush(f);
    luaPR_restorepipe(&signal, result != 0);
  }
  else
#endif
    result = fflush(f);
  return finishlease(L, &root, &lease, luaL_fileresult(L, result == 0, NULL));
}


static int f_flush (lua_State *L) {
  return aux_flush(L, 1);
}


static int io_flush (lua_State *L) {
  return aux_flush(L, getiofile(L, IO_OUTPUT));
}


/*
** functions for 'io' library
*/
static const luaL_Reg iolib[] = {
  {"close", io_close},
  {"flush", io_flush},
  {"input", io_input},
  {"lines", io_lines},
  {"open", io_open},
  {"output", io_output},
  {"popen", io_popen},
  {"read", io_read},
  {"tmpfile", io_tmpfile},
  {"type", io_type},
  {"write", io_write},
  {NULL, NULL}
};


/*
** methods for file handles
*/
static const luaL_Reg meth[] = {
  {"read", f_read},
  {"write", f_write},
  {"lines", f_lines},
  {"flush", f_flush},
  {"seek", f_seek},
  {"close", f_close},
  {"setvbuf", f_setvbuf},
  {NULL, NULL}
};


/*
** metamethods for file handles
*/
static const luaL_Reg metameth[] = {
  {"__index", NULL},  /* placeholder */
  {"__gc", f_gc},
  {"__close", f_gc},
  {"__tostring", f_tostring},
  {NULL, NULL}
};


static void createmeta (lua_State *L) {
  luaL_newmetatable(L, LUA_FILEHANDLE);  /* metatable for file handles */
  luaL_setfuncs(L, metameth, 0);  /* add metamethods to new metatable */
  luaL_newlibtable(L, meth);  /* create method table */
  luaL_setfuncs(L, meth, 0);  /* add file methods to method table */
  lua_setfield(L, -2, "__index");  /* metatable.__index = method table */
  lua_pop(L, 1);  /* pop metatable */
}


/*
** function to (not) close the standard files stdin, stdout, and stderr
*/
static int io_noclose (lua_State *L) {
  luaL_pushfail(L);
  lua_pushliteral(L, "cannot close standard file");
  return 2;
}


static void createstdfile (lua_State *L, FILE *f, const char *k,
                           const char *fname) {
  LStream *p = newprefile(L);
  p->f = f;
  p->closef = &io_noclose;
  if (k != NULL) {
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, k);  /* add file to registry */
  }
  lua_setfield(L, -2, fname);  /* add file to module */
}


LUAMOD_API int luaopen_io (lua_State *L) {
  luaL_newlib(L, iolib);  /* new module */
  createmeta(L);
  /* create (and set) default files */
  createstdfile(L, stdin, IO_INPUT, "stdin");
  createstdfile(L, stdout, IO_OUTPUT, "stdout");
  createstdfile(L, stderr, NULL, "stderr");
  return 1;
}

