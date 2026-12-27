/*
** $Id: ldo.h $
** Stack and Call structure of Lua
** See Copyright Notice in lua.h
*/

#ifndef ldo_h
#define ldo_h


#include "llimits.h"
#include "lobject.h"
#include "lstate.h"
#include "lzio.h"


/*
** Macro to check stack size and grow stack if needed.  Parameters
** 'pre'/'pos' allow the macro to preserve a pointer into the
** stack across reallocations, doing the work only when needed.
** It also allows the running of one GC step when the stack is
** reallocated.
** 'condmovestack' is used in heavy tests to force a stack reallocation
** at every check.
*/

#if !defined(HARDSTACKTESTS)
#define condmovestack(L,pre,pos)	((void)0)
#else
/* realloc stack keeping its size */
#define condmovestack(L,pre,pos)  \
  { int sz_ = stacksize(L); pre; luaD_reallocstack((L), sz_, 0); pos; }
#endif

#define luaD_checkstackaux(L,n,pre,pos)  \
	if (l_unlikely(L->stack_last.p - L->top.p <= (n))) \
	  { pre; luaD_growstack(L, n, 1); pos; } \
	else { condmovestack(L,pre,pos); }

/* In general, 'pre'/'pos' are empty (nothing to save) */
#define luaD_checkstack(L,n)	luaD_checkstackaux(L,n,(void)0,(void)0)



#define savestack(L,pt)		(cast_charp(pt) - cast_charp(L->stack.p))
#define restorestack(L,n)	cast(StkId, cast_charp(L->stack.p) + (n))


/* macro to check stack size, preserving 'p' */
#define checkstackp(L,n,p)  \
  luaD_checkstackaux(L, n, \
    ptrdiff_t t__ = savestack(L, p),  /* save 'p' */ \
    p = restorestack(L, t__))  /* 'pos' part: restore 'p' */

/* The frame already exists and the caller owns the stack reservation. */
l_sinline CallInfo *luaD_initframe (lua_State *L, CallInfo *ci, StkId func,
                                    unsigned status, StkId top) {
  lua_assert((status & ~(CIST_NRESULTS | CIST_C | MAX_CCMT)) == 0);
  L->ci = ci;
  ci->func.p = func;
  ci->callstatus = status;
  ci->top.p = top;
  return ci;
}

l_sinline void luaD_initluaframe (CallInfo *ci, const Instruction *code) {
  ci->u.l.savedpc = code;
  ci->u.l.captures = 0;
  ci->u.l.rootpc = NULL;
}


/*
** Maximum depth for nested C calls, syntactical nested non-terminals,
** and other features implemented through recursion in C. (Value must
** fit in a 16-bit unsigned integer. It must also be compatible with
** the size of the C stack.)
*/
#if !defined(LUAI_MAXCCALLS)
#define LUAI_MAXCCALLS		200
#endif

/* Supported native stacks grow downwards. Reserve 32 KiB for error handling,
** including unoptimized traceback frames, and stop before the final 8 KiB. */
l_sinline uintptr_t luaD_nativeposition (void) {
  uintptr_t position;
#if defined(__x86_64__)
  __asm__ volatile ("mov %%rsp, %0" : "=r" (position));
#elif defined(__aarch64__) || defined(__arm__)
  __asm__ volatile ("mov %0, sp" : "=r" (position));
#else
#error Unsupported Luthr Lua native stack architecture
#endif
  return position;
}

/* Native bounds belong to the running stack, which may enter several
** coroutines and can migrate with its execution. */
l_sinline uintptr_t luaD_nativelimit (NativeStackContext *context) {
  uintptr_t limit = context->limit;
  if (l_unlikely(limit == 0 || limit == UINTPTR_MAX))
    context->limit = limit = luaE_initnativestack();
  return limit;
}

l_sinline void luaD_checknativestack (lua_State *L) {
  NativeStackContext *context = luaX_context(L);
  uintptr_t limit = luaD_nativelimit(context);
  uintptr_t position = luaD_nativeposition();
  if (l_unlikely(position <= limit))
    luaE_nativestackerror(L, context, position);
}


/* type of protected functions, to be ran by 'runprotected' */
typedef void (*Pfunc) (lua_State *L, void *ud);

LUAI_FUNC l_noret luaD_errerr (lua_State *L);
LUAI_FUNC void luaD_seterrorobj (lua_State *L, TStatus errcode, StkId oldtop);
LUAI_FUNC TStatus luaD_protectedparser (lua_State *L, ZIO *z,
                                                  const char *name,
                                                  const char *mode);
LUAI_FUNC void luaD_hook (lua_State *L, int event, int line,
                                        int fTransfer, int nTransfer);
LUAI_FUNC void luaD_hookcall (lua_State *L, CallInfo *ci);
LUAI_FUNC void luaD_calllightmethod (lua_State *L, StkId func,
                                    lua_CFunction method);
#if !defined(HARDSTACKTESTS)
LUAI_FUNC void luaD_callfinalizers (lua_State *L, LuaNativeRoot *root);
typedef void (*LuaArgumentPublisher)(LuaStackGate *gate, StkId arguments);

LUAI_FUNC NativeStackContext *luaW_trynativeframe (lua_State *L, StkId func,
                                                   unsigned status);
LUAI_FUNC void luaW_finishnativeframe (lua_State *L, NativeStackContext *context);
LUAI_FUNC void luaW_publishnativearguments (lua_State *L, StkId func);
LUAI_FUNC uint64_t luaW_packargument (const TValue *value);
LUAI_FUNC void luaW_publishresults (lua_State *L, int results);
LUAI_FUNC void luaW_publishdynamicarguments (LuaStackGate *gate, StkId arguments,
                                             unsigned dynamic);
LUAI_FUNC int luaD_tryreadframe (lua_State *, CallInfo *);
/* LUA_READ_FIELDS transfers the ticket and installed frame to the
** protected call or resume. All other outcomes release the ticket.
** LUA_READ_MANAGED skips further probes before managed admission. */
enum { LUA_READ_MANAGED = -1, LUA_READ_FIELDS = -2 };
LUAI_FUNC TStatus luaD_pcallfields (lua_State *L, NativeStackContext *context,
                                     int wanted);
LUAI_FUNC int luaD_tryreadcall (lua_State *L, NativeStackContext *context,
                                int nargs, int wanted, int *resumed);
LUAI_FUNC int luaD_trynativepcall (lua_State *L, NativeStackContext *context,
                                   int nargs, int nresults, TStatus *status);
#endif
LUAI_FUNC int luaD_pretailcall (lua_State *L, CallInfo *ci, StkId func,
                                              int narg1, int delta);
LUAI_FUNC CallInfo *luaD_precall (lua_State *L, StkId func, int nResults);
LUAI_FUNC int luaD_precallC (lua_State *L, StkId func, unsigned status,
                             lua_CFunction f, int managed);
/* A leaf probe cannot transfer control. Failure leaves the stack intact. */
LUAI_FUNC int luaD_tryleaf (lua_State *L, StkId func, int nargs, int wanted,
                            const Instruction *at);
LUAI_FUNC CallInfo *luaD_beginleafresult (lua_State *L, StkId func, int nargs,
                                         int wanted, const Instruction *at);
/* Returns nonzero when the builtin suspends the VM. */
LUAI_FUNC int luaD_callleaffallback (lua_State *L, StkId func, int wanted);
LUAI_FUNC void luaD_call (lua_State *L, StkId func, int nResults);
LUAI_FUNC void luaD_callnoyield (lua_State *L, StkId func, int nResults);
LUAI_FUNC int luaD_resume (lua_State *L, l_uint32 calls, int nargs,
                           int *nresults);
LUAI_FUNC int luaD_tryresumepair (lua_State *L, lua_State *co, StkId func,
                                  int nargs, unsigned status);
LUAI_FUNC CallInfo *luaD_pairyieldframe (lua_State *L, lua_State *co, StkId func,
                                         int nargs, unsigned status,
                                         l_uint32 *previous);
/* Keep native call entry with the scalar helpers. Changes to callback
** dispatch should not move the interpreter or host field sequences. */
#if defined(__linux__) && defined(__x86_64__)
#define LUA_SCALAR_ENTRY __attribute__((noinline, section(".luthr_scalar")))
#else
#define LUA_SCALAR_ENTRY
#endif

LUAI_FUNC int luaD_tryscalarcall (lua_State *L, StkId func, const Proto *p,
                                 int nargs, int wanted,
                                 NativeStackContext *context);
#if LUA_CARRIER_INTEGER_CALLBACKS
LUAI_FUNC int luaD_tryintegercallback (lua_State *L, NativeStackContext *context);
#endif
/* Complete a verified scalar body inside an admitted Lua caller. */
LUAI_FUNC int luaD_tryscalarlua (lua_State *L, StkId func, const Proto *p,
                                int nargs, int wanted);
LUAI_FUNC int luaD_trycapturelua (lua_State *L, StkId func, LClosure *closure,
                                  int nargs, int wanted);
LUAI_FUNC int luaD_trycompiledstack (lua_State *L, NativeStackContext *context,
                                     int nargs, int wanted, unsigned entry,
                                     TStatus *status);
LUAI_FUNC TStatus luaD_closeprotected (lua_State *L, ptrdiff_t level,
                                                     TStatus status);
LUAI_FUNC TStatus luaD_pcall (lua_State *L, Pfunc func, void *u,
                                        ptrdiff_t oldtop, ptrdiff_t ef);
LUAI_FUNC void luaD_poscall (lua_State *L, CallInfo *ci, int nres);
LUAI_FUNC int luaD_reallocstack (lua_State *L, int newsize, int raiseerror);
LUAI_FUNC void luaD_rebindexecution (LuaExecution *execution);
LUAI_FUNC void luaD_releaseoperations (lua_State *L);
LUAI_FUNC int luaD_canselfclose (lua_State *L);
LUAI_FUNC int luaD_growstack (lua_State *L, int n, int raiseerror);
LUAI_FUNC int luaD_initialstack (lua_State *L, int entries);
/* Caller owns the stack. This checks capacity and free frames without parking. */
LUAI_FUNC int luaD_cantrimstack (lua_State *L);
LUAI_FUNC void luaD_shrinkstack (lua_State *L, lua_State *owner);
LUAI_FUNC int luaD_checkminstack (lua_State *L);

/* Compiler nonlocal jumps must execute below, not inline into, their receiver. */
LUAI_FUNC l_noret luaD_throw (lua_State *L, TStatus errcode)
  __attribute__((noinline));
LUAI_FUNC l_noret luaD_throwbaselevel (lua_State *L, TStatus errcode);
LUAI_FUNC TStatus luaD_rawrunprotected (lua_State *L, Pfunc f, void *ud);

#endif

