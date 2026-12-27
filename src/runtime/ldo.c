/*
** $Id: ldo.c $
** Stack and Call structure of Lua
** See Copyright Notice in lua.h
*/

#define ldo_c
#define LUA_CORE

#include "lprefix.h"


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"

#include "lapi.h"
#include "lauxowned.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "lcontext.h"
#include "laccess.h"
#include "lcontrol.h"
#include "lroots.h"
#include "lcoroscope.h"
#include "lctype.h"
#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "ljit.h"
#include "lmem.h"
#include "lobject.h"
#include "lopcodes.h"
#include "lparser.h"
#include "lscheduler.h"
#include "lstate.h"
#include "lstackapi.h"
#include "lstring.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "ltm.h"
#include "ltask.h"
#include "lundump.h"
#include "lvm.h"
#include "lzio.h"



#define errorstatus(s)	((s) > LUA_YIELD)


/*
** these macros allow user-specific actions when a thread is
** resumed/yielded.
*/
#if !defined(luai_userstateresume)
#define luai_userstateresume(L,n)	((void)L)
#define LUA_DEFAULT_USERSTATERESUME
#endif

#if !defined(luai_userstateyield)
#define luai_userstateyield(L,n)	((void)L)
#define LUA_DEFAULT_USERSTATEYIELD
#endif


/*
** {======================================================
** Error-recovery functions
** =======================================================
*/

/* Recovery state is only used when retiring or unwinding a boundary. */
typedef struct LuaUnwindState {
  unsigned execution_native_depth;
  LuaCallScope *execution_trusted;
  lu_byte luthr_stack_overflow;
  LuaNativeRoot *native_roots;
  unsigned native_depth;
  unsigned reclaiming;
  LuaWorldScope world_scope;
  LuaObjectScope *object_scopes;
  LuaApiRegion *api_region;
} LuaUnwindState;

/* chained list of long jump buffers */
typedef struct lua_longjmp {
  struct lua_longjmp *previous;
  struct lua_longjmp *execution_previous;
  NativeStackContext *context;
  LuaExecution *execution;
  const LuaUnwindState *unwind;
  LuaGCFrame *gc_frame;
  LuaCoroutineScope *coroutine_scopes;
  struct LuaFileLease *file_leases;
  struct LuaWarningScope *warning_scopes;
  volatile pthread_t carrier;
#if defined(__APPLE__)
  LuaContext b;  /* retained-stack register state */
#else
  intptr_t b[5];  /* compiler-owned stack context; no libc thread encoding */
#endif
  volatile TStatus status;  /* error code */
} lua_longjmp;

/* Only this logical execution owns these retained native stack locations.
** A state encountered by a nested API call can belong to another execution. */
void luaD_rebindexecution (LuaExecution *execution) {
  lua_longjmp *boundary;
  pthread_t carrier = pthread_self();
  lua_assert(execution != NULL && execution->native_depth == 0 &&
             execution->managed_depth == 0);
  for (boundary = execution->protected; boundary != NULL;
       boundary = boundary->execution_previous)
    boundary->carrier = carrier;
}


/*
** LUAI_THROW/LUAI_TRY define how Lua does exception handling.
** C++ source builds use exceptions. C recovery contexts live on the
** retained runtime stack and can migrate with it between carriers.
*/
#if !defined(LUAI_THROW)				/* { */

#if defined(__cplusplus) && !defined(LUA_USE_LONGJMP)	/* { */

/* C++ exceptions */
#define LUAI_THROW(L,c)		throw(c)

static void LUAI_TRY (lua_State *L, lua_longjmp *c, Pfunc f, void *ud) {
  try {
    f(L, ud);  /* call function protected */
  }
  catch (lua_longjmp *c1) { /* Lua error */
    if (c1 != c)  /* not the correct level? */
      throw;  /* rethrow to upper level */
  }
  catch (...) {  /* non-Lua exception */
    c->status = -1;  /* create some error code */
  }
}


#elif defined(__APPLE__)				/* }{ */

#define LUAI_THROW(L,c) luaCT_throwerror(&(c)->b)
#define LUAI_TRY(L,c,f,ud) \
  if (luaCT_saveerror(&(c)->b) == 0) ((f)(L, ud))

#else							/* }{ */

/* The throw lives in a function called below the matching protected entry. */
#define LUAI_THROW(L,c) __builtin_longjmp(cast_voidp((c)->b), 1)
#define LUAI_TRY(L,c,f,ud) \
  if (__builtin_setjmp(cast_voidp((c)->b)) == 0) ((f)(L, ud))

#endif							/* } */

#endif							/* } */


void luaD_seterrorobj (lua_State *L, TStatus errcode, StkId oldtop) {
  if (errcode == LUA_ERRMEM) {  /* memory error? */
    setsvalue2s(L, oldtop, G(L)->memerrmsg); /* reuse preregistered msg. */
  }
  else {
    lua_assert(errorstatus(errcode));  /* must be a real error */
    lua_assert(!ttisnil(s2v(L->top.p - 1)));  /* with a non-nil object */
    setobjs2s(L, oldtop, L->top.p - 1);  /* move it to 'oldtop' */
  }
  L->top.p = oldtop + 1;  /* top goes back to old top plus error object */
}


l_noret luaD_throw (lua_State *L, TStatus errcode) {
  if (L->errorJmp) {  /* thread has an error handler? */
    NativeStackContext *context = luaE_getnativestackcontext();
    if (L->errorJmp->context != context ||
        L->errorJmp->execution != context->execution ||
        !pthread_equal(L->errorJmp->carrier, pthread_self())) {
      fputs("Luthr error crossed a foreign carrier's protected boundary\n", stderr);
      abort();
    }
    luaO_unwind(L->errorJmp->coroutine_scopes);
    luaIO_unwind(context, L->errorJmp->file_leases);
    luaE_unwindwarnings(context, L->errorJmp->warning_scopes);
    luaA_unwind(L, L->errorJmp->unwind->object_scopes);
    context->api_region = L->errorJmp->unwind->api_region;
    L->errorJmp->status = errcode;  /* set status */
    LUAI_THROW(L, L->errorJmp);  /* jump to it */
  }
  else {  /* thread has no error handler */
    global_State *g = G(L);
    lua_State *mainth = mainthread(g);
    lua_CFunction panicf;
    luaO_unwind(NULL);
    luaIO_unwind(luaE_getnativestackcontext(), NULL);
    luaE_unwindwarnings(luaE_getnativestackcontext(), NULL);
    luaA_unwind(L, NULL);
    luaE_getnativestackcontext()->api_region = NULL;
    L->native_roots = NULL;  /* every native scope on this thread is abandoned */
    {
      LuaWorldScope empty = {0};
      luaW_restore(L, empty, 1);  /* retain this state while closing frames */
    }
    errcode = luaE_resetthread(L, errcode);  /* close all upvalues */
    L->status = errcode;
    if (L != mainth) {
      LuaNativeRoot error;
      LuaWorldScope source;
      luaR_pushroot(L, &error);
      luaR_setroot(L, &error, s2v(L->top.p - 1));
      source = luaW_detach(L);
      lua_lock(mainth);
      if (mainth->errorJmp != NULL &&
          mainth->errorJmp->context == luaX_boundcontext(mainth) &&
          mainth->errorJmp->execution == luaQ_current() &&
          pthread_equal(mainth->errorJmp->carrier, pthread_self())) {
        LuaWorldScope depth;
        setobj2s(mainth, mainth->top.p++, &error.value);
        depth = luaW_detach(mainth);
        lua_lock(L);
        lua_assert(L->native_depth == 2);
        luaR_poproot(L, &error);
        luaX_endnativevalues(&L->stack_gate);
        L->native_depth -= 2;  /* detach pin and error-cleanup pin */
        lua_unlock(L);  /* no more source-state accesses after this leave */
        luaW_attach(mainth, depth);
        luaD_throw(mainth, errcode);
      }
      lua_unlock(mainth);
      luaW_attach(L, source);
      luaR_poproot(L, &error);
    }
    {
      LuaObjectScope access;
      luaA_beginlock(L, &g->panic_access, &access);
      panicf = g->panic;
      luaA_end(L, &access);
    }
    lua_assert(L->native_depth == 1);
    luaX_endnativevalues(&L->stack_gate);
    L->native_depth--;  /* all abandoned runtime scopes retire before panic */
    if (panicf != NULL) {
      lua_unlock(L);
      panicf(L);  /* last chance to jump out on this carrier */
    }
    abort();
  }
}


/* A reentrant self-close must not jump over another state's live operation
** or return into a protected receiver owned by another execution/carrier. */
int luaD_canselfclose (lua_State *L) {
  NativeStackContext *context = luaE_getnativestackcontext();
  lua_longjmp *base = L->errorJmp;
  if (base == NULL)
    return context->coroutine_scopes == NULL && context->file_leases == NULL &&
           context->warning_scopes == NULL;
  while (base->previous != NULL) base = base->previous;
  return base->context == context &&
         base->execution == context->execution &&
         pthread_equal(base->carrier, pthread_self()) &&
         base->coroutine_scopes == context->coroutine_scopes &&
         base->file_leases == context->file_leases &&
         base->warning_scopes == context->warning_scopes;
}


l_noret luaD_throwbaselevel (lua_State *L, TStatus errcode) {
  if (L->errorJmp) {
    const LuaUnwindState *unwind;
    /* unroll error entries up to the first level */
    while (L->errorJmp->previous != NULL)
      L->errorJmp = L->errorJmp->previous;
    unwind = L->errorJmp->unwind;
    luaO_unwind(L->errorJmp->coroutine_scopes);
    luaIO_unwind(luaE_getnativestackcontext(), L->errorJmp->file_leases);
    luaE_unwindwarnings(luaE_getnativestackcontext(), L->errorJmp->warning_scopes);
    luaA_unwind(L, unwind->object_scopes);
    luaX_context(L)->overflow = unwind->luthr_stack_overflow;
    L->native_roots = unwind->native_roots;
    luaW_restore(L, unwind->world_scope, unwind->native_depth);
  }
  luaD_throw(L, errcode);
}


static __attribute__((noinline)) void restoreexecution (lua_State *L,
    lua_longjmp *lj, TStatus status) {
  LuaExecution *execution = lj->execution;
  const LuaUnwindState *unwind = lj->unwind;
  lua_assert(execution != NULL);
  /* Retire the jump buffer before any cleanup callback can park this stack. */
  execution->protected = lj->execution_previous;
  execution->trusted = unwind->execution_trusted;
  /* A managed coroutine yield can keep running on this task. Release the
  ** cached permit on a scheduler park, an error, or an abandoned native frame.
  ** Self-close can abandon a native frame while reporting LUA_OK. */
  if (execution->native_depth != unwind->execution_native_depth ||
      (status != LUA_OK && (status != LUA_YIELD || execution->scheduler == NULL)))
    luaQ_restorenative(execution, L, unwind->execution_native_depth);
}

l_sinline __attribute__((always_inline)) TStatus finishprotected (lua_State *L,
    lua_longjmp *lj, l_uint32 oldnCcalls) {
  NativeStackContext *context = lj->context;
  LuaExecution *execution = lj->execution;
  const LuaUnwindState *unwind = lj->unwind;
  TStatus status = lj->status;
  lua_assert(context->execution == execution);
  *luaX_gcslot(context) = lj->gc_frame;
  context->api_region = unwind->api_region;
  L->reclaiming = unwind->reclaiming;
  if (execution != NULL) restoreexecution(L, lj, status);
  if (l_unlikely(status != LUA_OK)) {
    L->native_roots = unwind->native_roots;  /* native scopes have unwound */
    luaW_restore(L, unwind->world_scope, unwind->native_depth);
  }
  L->errorJmp = lj->previous;  /* restore old error handler */
  L->nCcalls = oldnCcalls;
  if (l_unlikely(status != LUA_OK))
    context->overflow = unwind->luthr_stack_overflow;
  return status;
}

/* Every boundary retains the live host chains, even when its other
** unwind scopes are known at entry. */
l_sinline __attribute__((always_inline)) void protectstack (lua_State *L,
    lua_longjmp *lj, NativeStackContext *context, LuaExecution *execution,
    const LuaUnwindState *unwind, pthread_t carrier) {
  lj->previous = L->errorJmp;
  lj->carrier = carrier;
  lj->context = context;
  lj->execution = execution;
  lj->gc_frame = *luaX_gcslot(context);
  lj->unwind = unwind;
  lj->coroutine_scopes = context->coroutine_scopes;
  lj->file_leases = context->file_leases;
  lj->warning_scopes = context->warning_scopes;
  lj->status = LUA_OK;
  if (execution != NULL) {
    lj->execution_previous = execution->protected;
    execution->protected = lj;
  }
  L->errorJmp = lj;
}

static TStatus runprotected (lua_State *L, Pfunc f, void *ud,
                              NativeStackContext *context) {
  l_uint32 oldnCcalls = L->nCcalls;
  LuaUnwindState unwind;
  lua_longjmp lj;
  LuaExecution *execution = context->execution;
  if (execution != NULL) {
    unwind.execution_native_depth = execution->native_depth;
    unwind.execution_trusted = execution->trusted;
  }
  unwind.luthr_stack_overflow = context->overflow;
  unwind.native_roots = L->native_roots;
  unwind.native_depth = L->native_depth;
  unwind.reclaiming = L->reclaiming;
  /* A host can install recovery under a storage ticket. The gate may
  ** already name another carrier waiting for that ticket. Only our
  ** own heap reservation can carry a heap or collection depth. */
  unwind.world_scope =
    __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) == context
      ? luaW_scope(L) : (LuaWorldScope){0};
  unwind.object_scopes = L->object_scopes;
  unwind.api_region = context->api_region;
  protectstack(L, &lj, context, execution, &unwind, pthread_self());
  LUAI_TRY(L, &lj, f, ud);  /* call 'f' catching errors */
  return finishprotected(L, &lj, oldnCcalls);
}

TStatus luaD_rawrunprotected (lua_State *L, Pfunc f, void *ud) {
  return runprotected(L, f, ud, luaX_context(L));
}

/* Retain outer operations when a nested receiver catches an error. */
void luaD_releaseoperations (lua_State *L) {
  luaO_release(L->errorJmp != NULL ? L->errorJmp->coroutine_scopes : NULL);
  luaIO_unwind(luaE_getnativestackcontext(),
               L->errorJmp != NULL ? L->errorJmp->file_leases : NULL);
  luaE_unwindwarnings(luaE_getnativestackcontext(),
                      L->errorJmp != NULL ? L->errorJmp->warning_scopes : NULL);
}

/* }====================================================== */


/*
** {==================================================================
** Stack reallocation
** ===================================================================
*/

/* some stack space for error handling */
#define STACKERRSPACE	200


/*
** LUAI_MAXSTACK limits the size of the Lua stack.
** It must fit into INT_MAX/2.
*/

#if !defined(LUAI_MAXSTACK)
#if 1000000 < (INT_MAX / 2)
#define LUAI_MAXSTACK           1000000
#else
#define LUAI_MAXSTACK           (INT_MAX / 2u)
#endif
#endif


/* maximum stack size that respects size_t */
#define MAXSTACK_BYSIZET  ((MAX_SIZET / sizeof(StackValue)) - STACKERRSPACE)

/*
** Minimum between LUAI_MAXSTACK and MAXSTACK_BYSIZET
** (Maximum size for the stack must respect size_t.)
*/
#define MAXSTACK	cast_int(LUAI_MAXSTACK < MAXSTACK_BYSIZET  \
			        ? LUAI_MAXSTACK : MAXSTACK_BYSIZET)


/* stack size with extra space for error handling */
#define ERRORSTACKSIZE	(MAXSTACK + STACKERRSPACE)


/* raise a stack error while running the message handler */
l_noret luaD_errerr (lua_State *L) {
  TString *msg = G(L)->errerrmsg;
  setsvalue2s(L, L->top.p, msg);
  L->top.p++;  /* assume EXTRA_STACK */
  luaD_throw(L, LUA_ERRERR);
}


/*
** Check whether stacks have enough space to run a simple function (such
** as a finalizer): At least BASIC_STACK_SIZE in the Lua stack, two
** available CallInfos, and two "slots" in the C stack.
*/
int luaD_checkminstack (lua_State *L) {
  if (luaD_nativeposition() <= luaD_nativelimit(luaX_context(L)))
    return 0;
  if (getCcalls(L) >= LUAI_MAXCCALLS - 2)
    return 0;  /* not enough C-stack slots */
  if (luaE_cireserve(L->ci) == NULL && luaE_extendCI(L, 0) == NULL)
    return 0;  /* unable to reserve both frames */
  if (L->stack_last.p - L->top.p >= BASIC_STACK_SIZE)
    return 1;  /* enough (BASIC_STACK_SIZE) free slots in the Lua stack */
  else  /* try to grow stack to a size with enough free slots */
    return luaD_growstack(L, BASIC_STACK_SIZE, 0);
}


/* The owner can park while preparing the replacement. Until it resumes,
** both mutators and collectors still see the original stack and frames.
** Retarget only under the coroutine gate, with no safepoint until every
** interior pointer names the new stack. Freeing the old storage can park. */
static int resizestack (lua_State *L, lua_State *owner, int newsize,
                        int raiseerror) {
  StkId oldstack, newstack;
  CallInfo *ci;
  int oldsize, copied, i;
  lua_assert(G(L) == G(owner));
  lua_assert(newsize <= MAXSTACK || newsize == ERRORSTACKSIZE);
#if !defined(HARDSTACKTESTS)
  if (newsize == stacksize(L)) return 1;
#endif
  /* Reset and idle trimming can reuse the storage that remains part of
  ** the host thread even after the value stack has grown out of it. */
  if (L->inline_stack && newsize <= HOST_STACK_SIZE) {
    newstack = luaE_hoststack(L);
    if (L->stack.p == newstack) return 1;
    newsize = HOST_STACK_SIZE;
  }
  else
    newstack = cast(StkId, luaM_allocstack(owner,
      (cast_sizet(newsize) + EXTRA_STACK) * sizeof(StackValue), raiseerror));
  if (l_unlikely(newstack == NULL)) {
    if (raiseerror) luaM_error(L);
    return 0;
  }
  /* A trace may have started while preparing the replacement. Publish the
  ** live stack before replacing its storage. */
  if (L == owner) luaC_checksnapshot(L);
  else if (luaC_scanready(G(owner))) luaC_snapshot(owner, L);
  oldstack = L->stack.p;
  oldsize = stacksize(L);
  copied = (oldsize < newsize ? oldsize : newsize) + EXTRA_STACK;
  memcpy(newstack, oldstack, cast_sizet(copied) * sizeof(StackValue));
  for (i = copied; i < newsize + EXTRA_STACK; i++)
    setnilvalue2s(newstack + i);
  L->stack.p = newstack;
  L->stack_last.p = newstack + newsize;
  L->top.p = newstack + (L->top.p - oldstack);
  L->tbclist.p = newstack + (L->tbclist.p - oldstack);
  for (ci = L->ci; ci != NULL; ci = ci->previous) {
    ci->top.p = newstack + (ci->top.p - oldstack);
    ci->func.p = newstack + (ci->func.p - oldstack);
    if (isLua(ci))
      ci->u.l.trap = 1;  /* refresh cached stack pointers in the VM */
  }
  if (newsize > oldsize) L->gc_check_pending = 1;
  if (!luaE_inlinestack(L, oldstack))
    luaM_freearray(owner, oldstack, cast_sizet(oldsize) + EXTRA_STACK);
  return 1;
}

int luaD_reallocstack (lua_State *L, int newsize, int raiseerror) {
  return resizestack(L, L, newsize, raiseerror);
}

static int growthsize (int size, int needed) {
  int grown = size + (size >> 1);
  if (grown > MAXSTACK) grown = MAXSTACK;
  return needed > grown ? needed : grown;
}

/* Size a new frame as if lua_checkstack had grown its basic stack. */
int luaD_initialstack (lua_State *L, int entries) {
  if (entries >= MAXSTACK) luaG_runerror(L, "stack overflow");
  return growthsize(BASIC_STACK_SIZE, entries + 1);
}


/*
** Try to grow the stack by at least 'n' elements. When 'raiseerror'
** is true, raises any error; otherwise, return 0 in case of errors.
*/
int luaD_growstack (lua_State *L, int n, int raiseerror) {
  int size = stacksize(L);
  if (l_unlikely(size > MAXSTACK)) {
    /* if stack is larger than maximum, thread is already using the
       extra space reserved for errors, that is, thread is handling
       a stack error; cannot grow further than that. */
    lua_assert(stacksize(L) == ERRORSTACKSIZE);
    if (raiseerror)
      luaD_errerr(L);  /* stack error inside message handler */
    return 0;  /* if not 'raiseerror', just signal it */
  }
  else if (n < MAXSTACK) {  /* avoids arithmetic overflows */
    int needed = cast_int(L->top.p - L->stack.p) + n;
    int newsize = growthsize(size, needed);
    if (l_likely(newsize <= MAXSTACK))
      return luaD_reallocstack(L, newsize, raiseerror);
  }
  /* else stack overflow */
  /* add extra size to be able to handle the error message */
  luaD_reallocstack(L, ERRORSTACKSIZE, raiseerror);
  if (raiseerror)
    luaG_runerror(L, "stack overflow");
  return 0;
}


/*
** Compute how much of the stack is being used, by computing the
** maximum top of all call frames in the stack and the current top.
*/
static int stackinuse (lua_State *L) {
  CallInfo *ci;
  int res;
  StkId lim = L->top.p;
  for (ci = L->ci; ci != NULL; ci = ci->previous) {
    if (lim < ci->top.p) lim = ci->top.p;
  }
  lua_assert(lim <= L->stack_last.p + EXTRA_STACK);
  res = cast_int(lim - L->stack.p) + 1;  /* part of stack in use */
  if (res < LUA_MINSTACK)
    res = LUA_MINSTACK;  /* ensure a minimum size */
  return res;
}


/*
** If stack size is more than 3 times the current use, reduce that size
** to twice the current use. (So, the final stack size is at most 2/3 the
** previous size, and half of its entries are empty.)
** As a particular case, if stack was handling a stack overflow and now
** it is not, 'max' (limited by MAXSTACK) will be smaller than
** stacksize (equal to ERRORSTACKSIZE in this case), and so the stack
** will be reduced to a "regular" size.
*/
static int stacktrimsize (lua_State *L) {
  int inuse, max;
  int capacity = stacksize(L);
  if (capacity <= (LUA_MINSTACK > MAXSTACK / 3 ? MAXSTACK : 3 * LUA_MINSTACK))
    return 0;
  inuse = stackinuse(L);
  max = (inuse > MAXSTACK / 3) ? MAXSTACK : inuse * 3;
  /* if thread is currently not handling a stack overflow and its
     size is larger than maximum "reasonable" size, shrink it */
  if (inuse <= MAXSTACK && capacity > max)
    return (inuse > MAXSTACK / 2) ? MAXSTACK : inuse * 2;
  return 0;
}

int luaD_cantrimstack (lua_State *L) {
#if defined(HARDSTACKTESTS)
  UNUSED(L);
  return 1;  /* retain forced relocations in stack stress builds */
#else
  return luaE_cantrimCI(L) || stacktrimsize(L) != 0;
#endif
}

void luaD_shrinkstack (lua_State *L, lua_State *owner) {
  int nsize = stacktrimsize(L);
#if defined(HARDSTACKTESTS)
  if (nsize == 0) nsize = stacksize(L);
#endif
  if (nsize != 0)
    resizestack(L, owner, nsize, 0);
  luaE_shrinkCI(L, owner);
}

/* }================================================================== */


/*
** Call a hook for the given event. Make sure there is a hook to be
** called. (Both the hook pointer and mask, which trigger this
** function, can be changed asynchronously by signals.)
*/
void luaD_hook (lua_State *L, int event, int line,
                              int ftransfer, int ntransfer) {
  lua_Hook hook = gethook(L);
  if (hook && L->allowhook) {  /* make sure there is a hook */
    int luahook = hook == luaB_debughook;
    int owned = luahook && !luaW_ownsheap(L);
    LuaCallScope call;
    CallInfo *ci = L->ci;
    ptrdiff_t top = savestack(L, L->top.p);  /* preserve original 'top' */
    ptrdiff_t ci_top = savestack(L, ci->top.p);  /* idem for 'ci->top' */
    lua_Debug ar;
    L->private_spawn = 0;
    if (!owned) luaQ_begincall(L, luahook || luaQ_ismanagedhook(L, hook), &call);
    ar.event = event;
    ar.currentline = line;
    ar.i_ci = ci;
    L->transferinfo.ftransfer = ftransfer;
    L->transferinfo.ntransfer = ntransfer;
    if (isLua(ci) && L->top.p < ci->top.p)
      L->top.p = ci->top.p;  /* protect entire activation register */
    luaD_checkstack(L, LUA_MINSTACK);  /* ensure minimum stack size */
    if (ci->top.p < L->top.p + LUA_MINSTACK)
      ci->top.p = L->top.p + LUA_MINSTACK;
    L->allowhook = 0;  /* cannot call hooks inside a hook */
    ci->callstatus |= CIST_HOOKED;
    if (owned) luaB_runhook(L, &ar);
    else {
      luaQ_entercall(L, &call);
      (*hook)(L, &ar);
      luaQ_leavecall(L, &call);
    }
    lua_assert(!L->allowhook);
    L->allowhook = 1;
    ci->top.p = restorestack(L, ci_top);
    L->top.p = restorestack(L, top);
    ci->callstatus &= ~CIST_HOOKED;
  }
}


/*
** Executes a call hook for Lua functions. This function is called
** whenever 'hookmask' is not zero, so it checks whether call hooks are
** active.
*/
void luaD_hookcall (lua_State *L, CallInfo *ci) {
  L->oldpc = 0;  /* set 'oldpc' for new function */
  if (gethookmask(L) & LUA_MASKCALL) {  /* is call hook on? */
    int event = (ci->callstatus & CIST_TAIL) ? LUA_HOOKTAILCALL
                                             : LUA_HOOKCALL;
    Proto *p = ci_func(ci)->p;
    ci->u.l.savedpc++;  /* hooks assume 'pc' is already incremented */
    luaD_hook(L, event, -1, 1, p->numparams);
    ci->u.l.savedpc--;  /* correct 'pc' */
  }
}


/*
** Executes a return hook for Lua and C functions and sets/corrects
** 'oldpc'. (Note that this correction is needed by the line hook, so it
** is done even when return hooks are off.)
*/
static void rethook (lua_State *L, CallInfo *ci, int nres) {
  if (gethookmask(L) & LUA_MASKRET) {  /* is return hook on? */
    StkId firstres = L->top.p - nres;  /* index of first result */
    int delta = 0;  /* correction for vararg functions */
    int ftransfer;
    if (isLua(ci)) {
      Proto *p = ci_func(ci)->p;
      if (p->flag & PF_VAHID)
        delta = ci->u.l.nextraargs + p->numparams + 1;
    }
    ci->func.p += delta;  /* if vararg, back to virtual 'func' */
    ftransfer = cast_int(firstres - ci->func.p);
    luaD_hook(L, LUA_HOOKRET, -1, ftransfer, nres);  /* call it */
    ci->func.p -= delta;
  }
  if (isLua(ci = ci->previous))
    L->oldpc = pcRel(ci->u.l.savedpc, ci_func(ci)->p);  /* set 'oldpc' */
}


/*
** Check whether 'func' has a '__call' metafield. If so, put it in the
** stack, below original 'func', so that 'luaD_precall' can call it.
** Raise an error if there is no '__call' metafield.
** Bits CIST_CCMT in status count how many _call metamethods were
** invoked and how many corresponding extra arguments were pushed.
** (This count will be saved in the 'callstatus' of the call).
**  Raise an error if this counter overflows.
*/
static unsigned tryfuncTM (lua_State *L, StkId func, unsigned status) {
  LuaNativeRoot method;
  StkId p;
  luaR_pushroot(L, &method);
  luaT_gettmbyobj(L, s2v(func), TM_CALL, &method);
  if (l_unlikely(ttisnil(&method.value)))  /* no metamethod? */
    luaG_callerror(L, s2v(func));
  for (p = L->top.p; p > func; p--)  /* open space for metamethod */
    setobjs2s(L, p, p-1);
  L->top.p++;  /* stack space pre-allocated by the caller */
  setobj2s(L, func, &method.value);  /* snapshot is the new function */
  luaR_poproot(L, &method);
  if ((status & MAX_CCMT) == MAX_CCMT)  /* is counter full? */
    luaG_runerror(L, "'__call' chain too long");
  return status + (1u << CIST_CCMT);  /* increment counter */
}


/* Share the multi-result and __close epilogue across the call paths. */
static __attribute__((noinline)) void moveotherresults (lua_State *L,
    StkId res, int nres, l_uint32 fwanted) {
  int wanted = get_nresults(fwanted);
  StkId firstresult;
  int i;
  if (fwanted & CIST_TBC) {
    L->ci->u2.nres = nres;
    L->ci->callstatus |= CIST_CLSRET;  /* in case of yields */
    res = luaF_close(L, res, CLOSEKTOP, 1);
    L->ci->callstatus &= ~CIST_CLSRET;
    if (gethookmask(L)) {
      ptrdiff_t savedres = savestack(L, res);
      rethook(L, L->ci, nres);
      res = restorestack(L, savedres);
    }
  }
  if (wanted == LUA_MULTRET) wanted = nres;
  firstresult = L->top.p - nres;
  if (nres > wanted)  /* extra results? */
    nres = wanted;  /* don't need them */
  for (i = 0; i < nres; i++)  /* move all results to correct place */
    setobjs2s(L, res + i, firstresult + i);
  for (; i < wanted; i++)  /* complete wanted number of results */
    setnilvalue2s(res + i);
  L->top.p = res + wanted;  /* top points after the last result */
}


/*
** Given 'nres' results at 'firstResult', move 'fwanted-1' of them
** to 'res'.  Handle most typical cases (zero results for commands,
** one result for expressions) separately. CIST_TBC selects the common
** epilogue even when the result count would otherwise take a short path.
*/
l_sinline void moveresults (lua_State *L, StkId res, int nres,
                                          l_uint32 fwanted) {
  switch (fwanted) {  /* handle typical cases separately */
    case 0 + 1:  /* no values needed */
      L->top.p = res;
      return;
    case 1 + 1:  /* one value needed */
      if (nres == 0)   /* no results? */
        setnilvalue2s(res);  /* adjust with nil */
      else  /* at least one result */
        setobjs2s(L, res, L->top.p - nres);  /* move it to proper place */
      L->top.p = res + 1;
      return;
    default:
      moveotherresults(L, res, nres, fwanted);
      break;
  }
}


l_sinline void checkreturn (lua_State *L) {
  if (l_unlikely(luaTK_hasstops(L))) luaTK_deliverstop(L);
  if (l_unlikely(L->policy != NULL)) luaCP_checklimit(L);
}

/* The open list is ordered from the highest stack slot down. Captures in
** earlier frames cannot observe writes to this result area. */
l_sinline int capturesfrom (lua_State *L, StkId first) {
  return L->openupval != NULL && L->openupval->level >= savestack(L, first);
}

/*
** Finishes a function call: calls hook if necessary, moves current
** number of results to proper place, and returns to previous call
** info. If function has to close variables, hook must be called after
** that.
*/
void luaD_poscall (lua_State *L, CallInfo *ci, int nres) {
  l_uint32 fwanted = ci->callstatus & (CIST_TBC | CIST_NRESULTS);
  if (l_unlikely(gethookmask(L)) && !(fwanted & CIST_TBC))
    rethook(L, ci, nres);
  /* move results to proper place */
  moveresults(L, ci->func.p, nres, fwanted);
  if (capturesfrom(L, ci->func.p))
    luaF_storelocals(L, ci->func.p, cast_int(L->top.p - ci->func.p));
  /* function cannot be in any of these cases when returning */
  lua_assert(!(ci->callstatus &
        (CIST_HOOKED | CIST_YPCALL | CIST_FIN | CIST_CLSRET)));
  L->ci = ci->previous;  /* back to caller (after closing variables) */
  checkreturn(L);
}



#define next_ci(L)  (L->ci->next ? L->ci->next : luaE_extendCI(L, 1))


/*
** Allocate and initialize CallInfo structure. At this point, the
** only valid fields in the call status are number of results,
** CIST_C (if it's a C function), and number of extra arguments.
** (All these bit-fields fit in 16-bit values.)
*/
l_sinline CallInfo *prepCallInfo (lua_State *L, StkId func, unsigned status,
                                                StkId top) {
  return luaD_initframe(L, next_ci(L), func, status, top);
}


l_sinline int managedCfunction (const TValue *function) {
  return ttypetag(function) == LUA_VMCF ||
         (ttisCclosure(function) && clCvalue(function)->managed);
}

l_sinline __attribute__((always_inline)) CallInfo *begincframe (
    lua_State *L, StkId func, unsigned status, int managed, LuaCallScope *call) {
  CallInfo *ci;
  ptrdiff_t function;
  if (l_unlikely(L->wake_head != NULL)) luaSC_flushwakes(L);
  /* Only foreign admission may park before the frame is built. */
  if (!managed) function = savestack(L, func);
  luaQ_begincall(L, managed, call);
  if (!managed) func = restorestack(L, function);
  checkstackp(L, LUA_MINSTACK, func);  /* ensure minimum stack size */
  L->ci = ci = prepCallInfo(L, func, status | CIST_C,
                               L->top.p + LUA_MINSTACK);
  lua_assert(ci->top.p <= L->stack_last.p);
  if (l_unlikely(gethookmask(L) & LUA_MASKCALL)) {
    int narg = cast_int(L->top.p - func) - 1;
    luaD_hook(L, LUA_HOOKCALL, -1, 1, narg);
  }
  return ci;
}

l_sinline __attribute__((always_inline)) int callbody (lua_State *L, StkId func,
                         unsigned status, lua_CFunction f, int managed) {
  int n;
  LuaCallScope call;
  CallInfo *ci = begincframe(L, func, status, managed, &call);
  luaQ_entercall(L, &call);
  n = (*f)(L);  /* do the actual call */
  luaQ_leavecall(L, &call);
  lua_assert(L->ci == ci);
  UNUSED(ci);
  return n;
}

/* Specialize the scope transitions, keeping the scope off the native
** stack of calls that can enter through an existing frame. */
static int __attribute__((noinline)) callCwithscope (lua_State *L, StkId func,
                         unsigned status, lua_CFunction f, int managed) {
  if (managed) return callbody(L, func, status, f, 1);
  return callbody(L, func, status, f, 0);
}

/* The builtin yield has no native body to unwind. Keep its CallInfo so
** resumed arguments, debug inspection and close see the usual Lua frame. */
#if !defined(HARDSTACKTESTS)
static int trysuspend (lua_State *L, StkId func, StkId top, unsigned status,
                       const Instruction *at) {
  CallInfo *ci = L->ci->next;
  LuaExecution *execution;
  if (ci == NULL || L->stack_last.p - top <= LUA_MINSTACK ||
      !yieldable(L) || !L->resume_active || gethookmask(L) || luaW_ownsheap(L))
    return 0;
  /* A host-driven execution can observe the protected unwind on yield. */
  execution = luaX_execution(L);
  if (execution != NULL && execution->native_restore != NULL) return 0;
  if (at != NULL) {
    L->ci->u.l.rootpc = at;
    L->ci->u.l.savedpc = at + 1;
  }
  L->top.p = top;
  luaD_initframe(L, ci, func, status | CIST_C, top + LUA_MINSTACK);
  ci->u.c.k = NULL;
  ci->u2.nyield = cast_int(top - (func + 1));
  luai_userstateyield(L, ci->u2.nyield);
  L->status = LUA_YIELD;
  return 1;
}
#endif

static int tryvmprotected (lua_State *L, StkId func, unsigned status,
                            int handler);

/* Opaque and managed C frames share the same ABI and result completion. */
luaAT_entry(, int, luaD_precallC,
            (lua_State *L, StkId func, unsigned status, lua_CFunction f,
             int managed), (L, func, status, f, managed)) {
  CallInfo *ci;
  int n;
  if (managed && (f == luaB_pcall || f == luaB_xpcall) &&
      checktag(s2v(func), LUA_VMCF)) {
    n = tryvmprotected(L, func, status, f == luaB_xpcall);
    if (n >= 0) return n;
  }
#if !defined(HARDSTACKTESTS)
  n = -1;
  if (f == luaB_getinfo && luaB_trygetinfo(L, func, status)) n = 1;
  else if (managed && (f == luaB_sendvalue || f == luaB_receivemethod) &&
           isLua(L->ci) &&
           !gethookmask(L) && !capturesfrom(L, func) && L->policy == NULL &&
           !luaTK_hasstops(L) && !luaW_ownsheap(L) && L->ci->next != NULL &&
           L->stack_last.p - L->top.p > LUA_MINSTACK &&
           (n = luaB_trychannel(L, func, status, f == luaB_sendvalue)) >= 0) {
    /* A suspended call installed a real C frame. Complete that frame
    ** below using its live stack offsets, hook mask and captures. */
    if (isLua(L->ci)) {
      moveresults(L, func, n, status & CIST_NRESULTS);
      checkreturn(L);
      goto finished;
    }
  }
  else if (managed && f == luaB_auxwrap) {
    n = luaB_tryauxwrap(L, func, status);
    if (n >= 0 && isLuacode(L->ci)) {
      checkreturn(L);
      goto finished;
    }
  }
  else if (managed && f == luaB_require && !capturesfrom(L, func)) {
    n = luaB_tryrequire(L, func, status);
    if (n == LUA_REQUIRE_HIT) {
      moveresults(L, func, 1, status & CIST_NRESULTS);
      checkreturn(L);
      n = 1;
      goto finished;
    }
  }
  if (n < 0) {
    NativeStackContext *context = managed ? NULL
      : luaW_trynativeframe(L, func, status);
    if (context != NULL) {
      n = (*f)(L);
      luaW_finishnativeframe(L, context);
    }
    else n = callCwithscope(L, func, status, f, managed);
  }
#else
  n = callCwithscope(L, func, status, f, managed);
#endif
  api_checknelems(L, n);
  ci = L->ci;
  /* The frame can have moved or acquired cleanup during the call. Use the
  ** live frame after reentry, with the full return path for hooks and captures. */
  if (ci->callstatus == (CIST_C | (1 + 1)) && !capturesfrom(L, ci->func.p) &&
      gethookmask(L) == 0) {
    moveresults(L, ci->func.p, n, 1 + 1);
    L->ci = ci->previous;
    checkreturn(L);
  }
  else luaD_poscall(L, ci, n);
#if !defined(HARDSTACKTESTS)
 finished:
#endif
  /* A callback can consume the poll that first requested nursery work. */
  if (l_unlikely(L->task_nursery_pending) && L->native_depth == 0 && isLua(L->ci))
    L->poll_remaining = 1;
  return n;
}

/* An internal builtin can materialize a bounded result with the existing
** managed admission. Save the real call frame before the first allocation. */
CallInfo *luaD_beginleafresult (lua_State *L, StkId func, int nargs,
                                int wanted, const Instruction *at) {
  CallInfo *caller = L->ci;
  StkId top = func + 1 + nargs;
  if (at == NULL || caller->next == NULL || gethookmask(L) ||
      L->stack_last.p - top <= LUA_MINSTACK)
    return NULL;
  caller->u.l.rootpc = at;
  caller->u.l.savedpc = at + 1;
  L->top.p = top;
  return luaD_initframe(L, caller->next, func,
                        CIST_C | cast_uint(wanted + 1), top + LUA_MINSTACK);
}

enum { LEAF_VALUES, LEAF_FORWARD, LEAF_RETURNED };

static LUA_ARM_FORCE_INLINE int leafresult (lua_State *L, StkId func, unsigned builtin, int nargs,
                       TValue *value, int wanted, const Instruction *at,
                       int *kind) {
  const TValue *first = s2v(func + 1);
  switch (builtin) {
  case LUA_LEAF_ASSERT:
    if (l_isfalse(first)) return -1;
    *kind = LEAF_FORWARD;
    return nargs;
  case LUA_LEAF_TYPE:
    setsvalue(L, value, G(L)->type_names[ttype(first)]);
    return 1;
  case LUA_LEAF_STRBYTE: case LUA_LEAF_STRSUB:
    return luaB_leafrange(L, func, nargs, builtin == LUA_LEAF_STRBYTE, value);
  case LUA_LEAF_NEXT: {
    int more;
    if (!ttistable(first)) return -1;
    if (nargs < 2) setnilvalue(value);
    else { setobj(L, value, s2v(func + 2)); }
    more = luaH_trynext(L, hvalue(first), value, value + 1);
    if (more < 0) return -1;
    if (!more) setnilvalue(value);
    return more + 1;
  }
  case LUA_LEAF_SELECT: {
    lua_Integer index;
    if (ttisstring(first) && getstr(tsvalue(first))[0] == '#') {
      setivalue(value, nargs - 1);
      return 1;
    }
    if (!tointegerns(first, &index)) return -1;
    index = luaB_selectindex(index, nargs);
    if (index < 1) return -1;
    *kind = LEAF_FORWARD;
    return nargs - cast_int(index);
  }
  case LUA_LEAF_RAWGET: {
    lu_byte tag;
    if (nargs < 2 || !ttistable(first) ||
        !luaH_tryget(L, hvalue(first), s2v(func + 2), value, &tag)) return -1;
    if (tagisempty(tag)) setnilvalue(value);
    return 1;
  }
  case LUA_LEAF_RAWEQUAL:
    if (nargs < 2) return -1;
    if (luaV_rawequalobj(first, s2v(func + 2))) { setbtvalue(value); }
    else { setbfvalue(value); }
    return 1;
  case LUA_LEAF_TONUMBER:
    if (nargs >= 2 && !ttisnil(s2v(func + 2))) return -1;
    if (ttisnumber(first)) { setobj(L, value, first); }
    else if (ttisstring(first) && strisshr(tsvalue(first))) {
      TString *str = tsvalue(first);
      if (luaO_str2num(getshrstr(str), value) != cast_sizet(str->shrlen) + 1)
        setnilvalue(value);
    }
    else return -1;
    return 1;
  case LUA_LEAF_UTF8LEN:
    return luaB_leafutf8len(func, nargs, value);
  case LUA_LEAF_STRLEN:
    if (!ttisstring(first)) return -1;
    setivalue(value, cast(lua_Integer, tsslen(tsvalue(first))));
    return 1;
  case LUA_LEAF_MATHTOINTEGER: {
    lua_Integer integer;
    if (ttisstring(first)) return -1;  /* coercion uses the original frame */
    if (tointegerns(first, &integer)) {
      setivalue(value, integer);
    }
    else {
#if defined(LUA_FAILISFALSE)
      setbfvalue(value);
#else
      setnilvalue(value);
#endif
    }
    return 1;
  }
  case LUA_LEAF_STRFIND: case LUA_LEAF_STRMATCH: {
    int returned = 0;
    int n = luaB_leafmatch(L, func, nargs, builtin == LUA_LEAF_STRFIND,
                            value, wanted, at, &returned);
    if (returned) *kind = LEAF_RETURNED;
    return n;
  }
  case LUA_LEAF_STRFORMAT: case LUA_LEAF_STRREP: {
    int returned = 0;
    int n = luaB_leafstring(L, func, nargs, builtin == LUA_LEAF_STRREP,
                            value, wanted, at, &returned);
    if (returned) *kind = LEAF_RETURNED;
    return n;
  }
  case LUA_LEAF_OSDIFFTIME:
    if (nargs < 2) return -1;
    return luaB_leafdifftime(first, s2v(func + 2), value);
  case LUA_LEAF_STRPACK: case LUA_LEAF_STRUNPACK: {
    int returned = 0;
    int n = luaB_leafbinary(L, func, nargs, builtin == LUA_LEAF_STRUNPACK,
                            value, wanted, at, &returned);
    if (returned) *kind = LEAF_RETURNED;
    return n;
  }
  case LUA_LEAF_YIELD:
    return -1;  /* only a VM frame can suspend without a native call */
#define LUA_NUMERIC_CASE(name, expression) case LUA_LEAF_MATH_##name:
  LUA_NUMERIC_FUNCTIONS(LUA_NUMERIC_CASE)
#undef LUA_NUMERIC_CASE
    return luaB_leafmath(builtin, first, value);
  default:
    lua_assert(0);
    return -1;
  }
}

/* An eligible builtin finishes in its caller's frame. Its caller delivers
** pending errors after publishing that frame. */
luaAT_entry(, int, luaD_tryleaf,
    (lua_State *L, StkId func, int nargs, int wanted, const Instruction *at),
    (L, func, nargs, wanted, at)) {
  int n, kind = LEAF_VALUES;
  TValue values[LUA_LEAF_RESULTS];
  if (nargs < 1 || !isLua(L->ci) || gethookmask(L) ||
      (wanted > 1 && wanted > L->ci->top.p - func) ||
      capturesfrom(L, func))
    return -1;
  n = leafresult(L, func, bcfindex(s2v(func)), nargs, values, wanted, at, &kind);
  if (kind == LEAF_RETURNED) return n;
  if (n < 0 || l_unlikely(gethookmask(L)))
    return -1;
  if (kind == LEAF_FORWARD) {
    L->top.p = func + 1 + nargs;
    moveresults(L, func, n, cast_uint(wanted + 1));
  }
  else {
    int i;
    if (wanted == LUA_MULTRET) {
      if (n > L->ci->top.p - func) return -1;
      wanted = n;
    }
    for (i = 0; i < n && i < wanted; i++) setobj2s(L, func + i, values + i);
    for (; i < wanted; i++) setnilvalue2s(func + i);
    L->top.p = func + wanted;
  }
  return n;
}

int luaD_callleaffallback (lua_State *L, StkId func, int wanted) {
  unsigned status = cast_uint(wanted + 1);
  lua_assert(checktag(s2v(func), LUA_VBCF));
#if !defined(HARDSTACKTESTS)
  if (bcfindex(s2v(func)) == LUA_LEAF_YIELD &&
      trysuspend(L, func, L->top.p, status, NULL))
    return 1;
#endif
  luaD_precallC(L, func, status, fvalue(s2v(func)), 1);
  return 0;
}

l_sinline int precallmanaged (lua_State *L, StkId func, unsigned status) {
  if (checktag(s2v(func), LUA_VBCF)) {
    int n = luaD_tryleaf(L, func, cast_int(L->top.p - func) - 1,
                        get_nresults(status), NULL);
    if (n >= 0) {
      luaTK_checkstop(L);
      luaCP_checklimit(L);
      return n;
    }
  }
  return luaD_precallC(L, func, status, fvalue(s2v(func)), 1);
}

/*
** Prepare a function for a tail call, building its call info on top
** of the current call info. 'narg1' is the number of arguments plus 1
** (so that it includes the function itself). Return the number of
** results for a C function, -1 for a Lua function, or -2 on suspension.
*/
int luaD_pretailcall (lua_State *L, CallInfo *ci, StkId func,
                                    int narg1, int delta) {
  unsigned status = LUA_MULTRET + 1;
  lu_byte tag;
 retry:
  tag = ttypetag(s2v(func));
  switch (tag) {
    case LUA_VCCL: {  /* C closure */
      CClosure *closure = clCvalue(s2v(func));
      return luaD_precallC(L, func, status, closure->f, closure->managed);
    }
    case LUA_VLCF:
      return luaD_precallC(L, func, status, fvalue(s2v(func)), 0);
    case LUA_VMCF:
#if !defined(HARDSTACKTESTS)
      if (checktag(s2v(func), LUA_VBCF) && bcfindex(s2v(func)) == LUA_LEAF_YIELD &&
          trysuspend(L, func, L->top.p, status, NULL))
        return -2;
#endif
      return precallmanaged(L, func, status);
    case LUA_VLCL: {  /* Lua function */
      Proto *p = clLvalue(s2v(func))->p;
      int fsize = p->maxstacksize;  /* frame size */
      int nfixparams = p->numparams;
      int i;
      checkstackp(L, fsize - delta, func);
      ci->func.p -= delta;  /* restore 'func' (if vararg) */
      for (i = 0; i < narg1; i++)  /* move down function and arguments */
        setobjs2s(L, ci->func.p + i, func + i);
      func = ci->func.p;  /* moved-down function */
      for (; narg1 <= nfixparams; narg1++)
        setnilvalue2s(func + narg1);  /* complete missing arguments */
      ci->top.p = func + 1 + fsize;  /* top for new function */
      lua_assert(ci->top.p <= L->stack_last.p);
      ci->u.l.savedpc = p->code;  /* starting point */
      ci->u.l.captures = 0;
      ci->u.l.rootpc = NULL;
      ci->callstatus |= CIST_TAIL;
      L->top.p = func + narg1;  /* set top */
      return -1;
    }
    default: {  /* not a function */
      checkstackp(L, 1, func);  /* space for metamethod */
      status = tryfuncTM(L, func, status);  /* try '__call' metamethod */
      narg1++;
      goto retry;  /* try again */
    }
  }
}


/*
** Prepares the call to a function (C or Lua). For C functions, also do
** the call. The function to be called is at '*func'.  The arguments
** are on the stack, right after the function.  Returns the CallInfo
** to be executed, if it was a Lua function. Otherwise (a C function)
** returns NULL, with all the results on the stack, starting at the
** original function position.
*/
CallInfo *luaD_precall (lua_State *L, StkId func, int nresults) {
  unsigned status = cast_uint(nresults + 1);
  lu_byte tag;
  lua_assert(status <= MAXRESULTS + 1);
 retry:
  tag = ttypetag(s2v(func));
  switch (tag) {
    case LUA_VCCL: {  /* C closure */
      CClosure *closure = clCvalue(s2v(func));
      luaD_precallC(L, func, status, closure->f, closure->managed);
      return NULL;
    }
    case LUA_VLCF:
      luaD_precallC(L, func, status, fvalue(s2v(func)), 0);
      return NULL;
    case LUA_VMCF:
      precallmanaged(L, func, status);
      return NULL;
    case LUA_VLCL: {  /* Lua function */
      CallInfo *ci;
      Proto *p = clLvalue(s2v(func))->p;
      int narg = cast_int(L->top.p - func) - 1;  /* number of real arguments */
      int nfixparams = p->numparams;
      int fsize = p->maxstacksize;  /* frame size */
      checkstackp(L, fsize, func);
      L->ci = ci = prepCallInfo(L, func, status, func + 1 + fsize);
      luaD_initluaframe(ci, p->code);
      for (; narg < nfixparams; narg++)
        setnilvalue2s(L->top.p++);  /* complete missing arguments */
      lua_assert(ci->top.p <= L->stack_last.p);
      return ci;
    }
    default: {  /* not a function */
      checkstackp(L, 1, func);  /* space for metamethod */
      status = tryfuncTM(L, func, status);  /* try '__call' metamethod */
      goto retry;  /* try again with metamethod */
    }
  }
}


/*
** Call a function (C or Lua) through C. 'inc' can be 1 (increment
** number of recursive invocations in the C stack) or nyci (the same
** plus increment number of non-yieldable calls).
** This function can be called with some use of EXTRA_STACK, so it should
** check the stack before doing anything else. 'luaD_precall' already
** does that.
*/
l_sinline StkId entercall (lua_State *L, StkId func, l_uint32 inc) {
  luaD_checknativestack(L);
  L->nCcalls += inc;
  if (l_unlikely(getCcalls(L) >= LUAI_MAXCCALLS)) {
    checkstackp(L, 0, func);  /* free any use of EXTRA_STACK */
    luaE_checkcstack(L);
  }
  return func;
}

/* Keep compiled calls together with the scalar helpers. Growth here
** should not move the host field sequence or interpreter dispatch. */
#if defined(__linux__) && defined(__x86_64__)
#define FIELD_SEQUENCE __attribute__((noinline, section(".luthr_sequences")))
#define SCALAR_ENTRY __attribute__((noinline, section(".luthr_scalar")))
#else
#define FIELD_SEQUENCE
#define SCALAR_ENTRY
#endif

#if !defined(HARDSTACKTESTS)
static __attribute__((noinline)) NativeStackContext *initialloopcontext (
    LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  NativeStackContext *context;
  if (frame->call->next == NULL || L->policy != NULL) return NULL;
  context = luaX_boundcontext(L);
  if (luaX_contextpolicy(context) != NULL || luaC_tracing(L)) return NULL;
  return context;
}

l_sinline LUA_ARM_INLINE NativeStackContext *loopcallcontext (LuaLoopFrame *frame, StkId top) {
  lua_State *L = frame->thread;
  NativeStackContext *context = frame->detached;
  if (L->stack_last.p - top <= LUA_MINSTACK ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1 || luaTK_hasstops(L)) return NULL;
  if (context == NULL) context = initialloopcontext(frame);
  else lua_assert(frame->call->next != NULL && L->policy == NULL);
  if (context == NULL || context->limit == 0 ||
      luaD_nativeposition() <= context->limit)
    return NULL;
  return context;
}

/* Only an initial withdrawal can fail to install the C frame. */
static __attribute__((noinline)) NativeStackContext *startloopnative (
    lua_State *L, StkId func, StkId argtop, unsigned status, int method) {
  StkId top = L->top.p;
  NativeStackContext *context;
  L->top.p = argtop;
  context = luaW_trynativeframe(L, func, status);
  if (context == NULL) {
    L->top.p = top;
    L->nCcalls -= method;
    ++L->poll_remaining;
  }
  return context;
}

static __attribute__((noinline)) int finishloopnative (
    LuaLoopFrame *frame, NativeStackContext *context, const Instruction *at,
    int method, int n) {
  lua_State *L = frame->thread;
  CallInfo *caller = frame->call;
  luaW_finishnativeframe(L, context);
  frame->detached = NULL;
  api_checknelems(L, n);
  /* A plain open C call returning one value needs no adjustment. Read
  ** the live frame after reentry and keep the Lua caller's line history.
  ** Cleanup, return hooks and captured slots use the full epilogue. */
  CallInfo *ci = L->ci;
  int mask = gethookmask(L);
  lua_assert(isLua(caller) && ci->previous == caller);
  if (n == 1 && ci->callstatus == CIST_C && !(mask & LUA_MASKRET) &&
      !capturesfrom(L, ci->func.p)) {
    if (mask) L->oldpc = pcRel(caller->u.l.savedpc, ci_func(caller)->p);
    moveresults(L, ci->func.p, n, 1 + 1);
    L->ci = caller;
    checkreturn(L);
  }
  else luaD_poscall(L, ci, n);
  L->nCcalls -= method;
  if (l_unlikely(L->task_nursery_pending)) L->poll_remaining = 1;
  frame->base = caller->func.p + 1;
  if (method) setobjs2s(L, frame->base + GETARG_A(*at), --L->top.p);
  return (!method || gethookmask(L) || caller->u.l.trap) ? -1 : 1;
}

/* Native calls can use the upper registers as scratch. Clear the discarded
** slots before they can become roots again, and retain the exact result top
** for an open call's consumer or a side exit to that consumer. */
l_sinline void clearloopregisters (lua_State *L, const CallInfo *caller) {
  StkId slot;
  for (slot = L->top.p; slot < caller->top.p; slot++) setnilvalue2s(slot);
}

l_sinline void loopcallresults (lua_State *L, CallInfo *caller, StkId func,
                                int n, unsigned status) {
  /* A single result also fills an open argument list exactly. */
  if (l_likely((status == 0 || status == 2) && n == 1))
    moveresults(L, func, 1, 2);
  else moveresults(L, func, n, status);
  clearloopregisters(L, caller);
}

l_sinline LUA_ARM_INLINE void leaveloopstack (LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  if (frame->stack_ticket) luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
  else luaX_leavesharedread(L);
}

/* Restore live registers and the next instruction before releasing the
** short stack claim. An open CALL keeps its result top. */
void luaD_finishloopstack (LuaLoopFrame *frame, unsigned resume) {
  lua_State *L = frame->thread;
  CallInfo *ci = frame->call;
  if (!luaP_isIT(frame->entry[resume])) L->top.p = ci->top.p;
  ci->u.l.rootpc = NULL;
  ci->u.l.savedpc = frame->entry + resume;
  leaveloopstack(frame);
  luaW_finishnativeframe(L, frame->detached);
  frame->base = ci->func.p + 1;
}

/* The fixed result entry requires a stack-only loop and one output.
** Table __index begins the sequence. Only a repeated userdata
** lookup can publish an append lease while already detached. */
enum LoopCallKind { LOOP_CALL, STACK_RESULT, TABLE_INDEX, USERDATA_INDEX };

/* Loops that only touch registers, captures and immutable data join the
** preferred carrier's short claim. A full stack borrower fences and joins
** that claim. Loops that read table storage still announce their epoch. */
l_sinline LUA_ARM_INLINE int retainloopstack (LuaLoopFrame *frame,
                                             enum LoopCallKind kind) {
  lua_State *L = frame->thread;
  unsigned requests = LUA_MARK_ACTIVE | LUA_MARK_ARMING | LUA_WORLD_ARM_TRACE;
#if LUA_CARRIER_STORAGE
  if (kind == LOOP_CALL && frame->access == LUA_LOOP_STORAGE &&
      luaX_isnativecarrier(luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED))) {
    frame->stack_ticket = 1;
    return luaX_claimcarrierstorage(L, requests);
  }
#endif
  lua_assert(kind != STACK_RESULT || frame->access == LUA_LOOP_REGISTERS);
  frame->stack_ticket = frame->access != LUA_LOOP_STORAGE &&
    luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED) != NULL;
  return frame->stack_ticket ? luaX_trycarrier(L, requests)
                             : luaX_trysharedaccess(L, requests);
}

#if defined(__arm__)
/* The first argument needs only its type. Put a small second integer and
** the known frame depth in the same word. Any stack claim retires both. */
l_sinline LUA_ARM_INLINE LuaNativeState nativeargumentpair (StkId func, StkId top) {
  const TValue *first = s2v(func + 1), *second = s2v(func + 2);
  unsigned tag;
  lua_Unsigned value;
  if (top != func + 3 || !ttisinteger(second)) return 0;
  tag = ttypetag(first);
  switch (tag) {
    case LUA_VUSERDATA: case LUA_VLIGHTUSERDATA:
    case LUA_VSHRSTR: case LUA_VLNGSTR: case LUA_VNUMINT:
      return 0;
  }
  value = l_castS2U(ivalue(second));
  if (value + LUA_NATIVE_PAIR_SIGN > LUA_NATIVE_PAIR_MASK) return 0;
  return LUA_NATIVE_ARGUMENT_PAIR | ((tag + 1u) << LUA_NATIVE_PAIR_TAG_SHIFT) |
         ((cast_uint(value) & LUA_NATIVE_PAIR_MASK) << LUA_NATIVE_FRAME_SHIFT);
}
#endif

/* A repeated native call often starts with one or more userdata handles.
** Pack the live payloads while the caller owns the stack. A single trailing
** value needs no mask. The dynamic publisher handles any longer suffix. */
luaAT_entry(static SCALAR_ENTRY, void, publishlooparguments,
            (lua_State *L, StkId func), (L, func)) {
  StkId args = func + 1;
  ptrdiff_t n = L->top.p - args;
  ptrdiff_t i, limit = n < LUA_NATIVE_ARGUMENTS ? n : LUA_NATIVE_ARGUMENTS;
#if defined(__arm__)
  /* Like luaW_publishnativearguments, leave the file writer its stack read. */
  if (fvalue(s2v(func)) == luaB_filewrite) return;
#endif
  for (i = 0; i < limit; i++) {
    const TValue *value = s2v(args + i);
    uint64_t word;
    if (ttisfulluserdata(value)) word = luaX_packuserdata(uvalue(value));
    else if (i + 1 == limit) word = luaW_packargument(value);
    else {
      unsigned mask = (1u << limit) - (1u << i);
      luaW_publishdynamicarguments(&L->stack_gate, args, mask);
      return;
    }
    __atomic_store_n(&L->stack_gate.arguments[i], word, __ATOMIC_RELEASE);
  }
}

l_sinline LUA_ARM_INLINE void publishloopcall (LuaLoopFrame *frame, StkId func,
                                               StkId argtop, unsigned status,
                                               LuaArgumentPublisher publish) {
  lua_State *L = frame->thread;
  CallInfo *caller = frame->call;
  lua_assert(L->ci == caller && caller->next != NULL && L->top.p == argtop);
  luaD_initframe(L, caller->next, func, CIST_C | status, argtop + LUA_MINSTACK);
#if LUA_CARRIER_STORAGE
  LuaStackGate *gate = &L->stack_gate;
  int observe = frame->stack_ticket ||
    luaX_isnativecarrier(luaX_nativecarrier(gate, __ATOMIC_RELAXED));
#endif
#if defined(__arm__)
  LuaNativeState pair = observe && publish == NULL ? nativeargumentpair(func, argtop) : 0;
  if (pair != 0 || argtop == func + 1)
#else
  if (argtop == func + 1)
#endif
  {
    /* No separate argument observations to publish. */
    lua_assert(__atomic_load_n(&L->stack_gate.arguments[0], __ATOMIC_RELAXED) == 0);
  }
  else if (argtop == func + 2 && ttisinteger(s2v(func + 1)))
    __atomic_store_n(&L->stack_gate.arguments[0],
       luaX_packinteger(ivalue(s2v(func + 1))), __ATOMIC_RELEASE);
  else if (publish != NULL) (*publish)(&L->stack_gate, func + 1);
  /* Reentry invalidates argument observations. When the first argument
  ** is a function, publish its type and read later arguments on demand. */
  else if (ttisfunction(s2v(func + 1)))
    __atomic_store_n(&L->stack_gate.arguments[0],
       LUA_ARGUMENT_TAG(ttypetag(s2v(func + 1))), __ATOMIC_RELEASE);
  else publishlooparguments(L, func);
#if LUA_CARRIER_STORAGE
  if (observe) {
    /* The C frame reserves LUA_MINSTACK slots beyond its arguments.
    ** The next stack writer retires this depth before changing it. */
#if defined(__arm__)
    if (pair != 0) __atomic_store_n(&gate->native_state, pair, __ATOMIC_RELEASE);
    else
#endif
    luaX_setframeview(gate, cast_uint(argtop - func));
    if (!frame->stack_ticket) luaX_leavesharedread(L);
    return;
  }
#endif
  leaveloopstack(frame);
}

/* A scalar loop continues under a stack ticket while its managed slot
** remains recallable. Each C call can block or reenter through the usual ABI. */
l_sinline __attribute__((always_inline)) int callloopnative (
    LuaLoopFrame *frame, NativeStackContext *context, StkId func,
    StkId argtop, const Instruction *at, unsigned status, enum LoopCallKind kind,
    LuaArgumentPublisher publish, uint64_t field, int counted) {
  lua_State *L = frame->thread;
  CallInfo *caller = frame->call;
  lua_CFunction function = fvalue(s2v(func));
  int method = kind == TABLE_INDEX || kind == USERDATA_INDEX;
  int n;
  --L->poll_remaining;
  L->nCcalls += method;
  caller->u.l.rootpc = at;
  caller->u.l.savedpc = at + 1;
  if (frame->detached != NULL) {
    L->top.p = argtop;
    if (kind == USERDATA_INDEX) {
      LuaStackGate *gate = &L->stack_gate;
      /* The generated call carries the packed key. The carrier may keep
      ** the idle append offer after releasing its storage ticket. */
      LuaStackWord idle = luaX_isnativecarrier(luaX_nativecarrier(gate, __ATOMIC_RELAXED))
        ? luaX_appendlease() : 0;
      lua_assert(argtop == func + 3 && ttisfulluserdata(s2v(func + 1)) &&
                 ttisshrstring(s2v(func + 2)));
      lua_assert(field == luaW_packargument(s2v(func + 2)));
      luaD_initframe(L, caller->next, func, CIST_C | status,
                     argtop + LUA_MINSTACK);
      __atomic_store_n(&gate->arguments[0],
        luaX_packuserdata(uvalue(s2v(func + 1))), __ATOMIC_RELEASE);
      __atomic_store_n(&gate->arguments[1], field, __ATOMIC_RELEASE);
      /* Only a shared ticket can transfer its values word to a lease.
      ** A guarded loop can enter here with just a carrier stack claim. */
      if (frame->stack_ticket) luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
      else luaX_releaseread(L, idle);
    }
    else {
      publishloopcall(frame, func, argtop, status, publish);
    }
  }
  else {
    context = startloopnative(L, func, argtop, status, method);
    if (context == NULL) return 0;
  }
  n = (*function)(L);
  if (kind == USERDATA_INDEX) luaX_endappend(&L->stack_gate);
  if (retainloopstack(frame, kind)) {
    CallInfo *call = L->ci;
    if (call->callstatus == (CIST_C | status) &&
        (status != 0 || n <= LUA_MINSTACK) &&
        !capturesfrom(L, call->func.p) &&
        (counted ? gethookmask(L) == LUA_MASKCOUNT :
                   !gethookmask(L) && !caller->u.l.trap) &&
        !luaTK_hasstops(L) && L->policy == NULL &&
        luaX_contextpolicy(context) == NULL && !L->task_nursery_pending &&
        __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) != context) {
      StkId above = call->func.p;
      StkId base = caller->func.p + 1;
      api_checknelems(L, n);
      if (kind == STACK_RESULT || kind == USERDATA_INDEX) {
        /* Only the first two arguments can be published here. A nested
        ** call clears its own observations before restoring this frame. */
        lua_assert(!__atomic_load_n(&L->stack_gate.arguments[2], __ATOMIC_RELAXED));
        __atomic_store_n(&L->stack_gate.arguments[0], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&L->stack_gate.arguments[1], 0, __ATOMIC_RELEASE);
      }
      else luaX_invalidatearguments(&L->stack_gate);
      if (method) {
        /* Native code may relocate the stack. The current caller frame and
        ** instruction give the result slot after either kind of return. */
        StkId dst = base + GETARG_A(*at);
        if (n == 0) setnilvalue2s(dst);
        else { setobjs2s(L, dst, L->top.p - n); }
        L->top.p = above;
      }
      else if (kind == STACK_RESULT) {
        moveresults(L, above, n, 2);
        clearloopregisters(L, caller);
      }
      else loopcallresults(L, caller, above, n, status);
      /* Count-only hooks still maintain the return PC for line hooks. */
      if (counted) L->oldpc = pcRel(caller->u.l.savedpc, frame->closure->p);
      L->ci = caller;
      L->nCcalls -= method;
      frame->base = base;
      frame->detached = context;
      return 1;
    }
    leaveloopstack(frame);
  }
  return finishloopnative(frame, context, at, method, n);
}

/* The three lookups share the stack's named-field hints with C API reads.
** A hint can come from an unrelated table or a previous cache borrower.
** Retain no pointer across calls and validate the live key, payload and
** layout even when the predicted slot is still occupied. */
enum { FIELD_INDEX, METHOD_INDEX, METHOD_NAME };
_Static_assert(METHOD_NAME < (int)LUA_FIELD_HINTS, "field hint capacity");

static FIELD_SEQUENCE int refreshfield (lua_State *L, Table *table,
    TString *key, TValue *out, uint64_t *hint) {
  int result = luaH_probeshort(G(L), table, key, out);
  if (result > 0 && hint != NULL)
    *hint = (cast(uint64_t, key->hash) << 32) | cast_uint(result);
  return result;
}

/* When __index names the metatable itself, both reads can validate
** against the same flat layout. Compare identity only until validation.
** Other dictionaries need their own probe, with no further forwarding. */
static FIELD_SEQUENCE int fieldprobe (lua_State *L, Table *table,
                                       TString *key, TValue *out, unsigned site,
                                       TString *method) {
  LuaStringCache *cache = L->strcache;
  uint64_t *hint = cache ? &cache->field_hints[site] : NULL;
  if (hint != NULL) {
    unsigned slot = cast_uint(*hint) - 1;
    uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    const Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    if (!(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
        !(cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG)) &&
        slot < twoto(nodes->u.lsize) &&
        luaH_readflatnode(nodes + slot, key, out)) {
      if (method && ttistable(out) && gcvalue(out) == obj2gco(table)) {
        slot = cast_uint(cache->field_hints[METHOD_NAME]) - 1;
        if (slot < twoto(nodes->u.lsize) &&
            luaH_readflatnode(nodes + slot, method, out) &&
            luaH_samelayout(table, layout)) return 1;
      }
      else if (luaH_samelayout(table, layout)) goto found;
    }
  }
  if (!refreshfield(L, table, key, out, hint)) return 0;
 found:
  return !method || (ttistable(out) &&
    fieldprobe(L, hvalue(out), method, out, METHOD_NAME, NULL));
}

/* A miss leaves the result untouched, even when it aliases the receiver. */
static FIELD_SEQUENCE lu_byte localfield (Table *table, TString *key,
                                           TValue *out) {
  /* An array-only receiver can go straight to __index. Record shapes
  ** still carry named fields even without an ordinary hash array. */
  if (table->node == &luaH_dummynode) return LUA_VABSTKEY;
  return luaH_localshort(table, key, out);
}

static int readcall (lua_State *L, CallInfo *frame, int wanted, int *hostresults,
                     StkId func);

typedef struct InitialFields {
  NativeStackContext *context;
  int results;  /* nonnegative while returning with a storage ticket */
} InitialFields;

/* Give the native field sequence section a stable page offset as other
** translation units grow. The attribute also sets the ELF section alignment. */
#if defined(__linux__) && defined(__x86_64__)
__attribute__((aligned(4096)))
#endif
/* Check the same host lease and outstanding work at entry and again
** after arbitrary C code. The gate owner can be a waiting borrower. */
static FIELD_SEQUENCE int hostfields (lua_State *L, NativeStackContext *context) {
  return L->host_cache && !luaTK_hasstops(L) && !L->policy &&
    !L->state_poll && !L->task_owner && !L->object_scopes && !L->world_depth &&
    !L->resume_with_parent && !L->storage_retired && !luaC_retired(L) &&
    !L->reclaim_pages && !L->reclaim_credit && !L->stack_peer &&
    !luaC_barriernotice(G(L)) &&
    __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) != context;
}

/* An open method result can supply the trailing arguments to a read.
** Resolve the callee on the current stack, after any native reentry. */
static FIELD_SEQUENCE unsigned aftermethod (lua_State *L, CallInfo *ci,
    const Instruction *entry, int *hostresults) {
  Instruction tail = entry[3];
  if (GETARG_C(entry[2]) == 0 && GET_OPCODE(tail) == OP_TAILCALL &&
      GETARG_B(tail) == 0 && GETARG_C(tail) == 0 && !TESTARG_k(tail) &&
      GETARG_A(tail) < GETARG_A(entry[2]) && !ci->u.l.captures) {
    StkId callee = ci->func.p + 1 + GETARG_A(tail);
    if (ttisLclosure(s2v(callee)) &&
        readcall(L, ci, get_nresults(ci->callstatus), hostresults, callee))
      return LUA_FIELD_RETURN;
  }
  return 3;
}

/* A host with no managed execution can commit an open call and its
** trailing read under one storage ticket. Recheck the live C frame after
** native reentry. A read miss resumes at the consumer, never the call. */
static FIELD_SEQUENCE unsigned finishinitial (LuaLoopFrame *frame,
                                              InitialFields *initial) {
  lua_State *L = frame->thread;
  CallInfo *ci = frame->call;
  NativeStackContext *context = initial->context;
  if (context->execution || context->api_region || luaX_contextpolicy(context) ||
      !luaX_trysharedaccess(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                              LUA_WORLD_ARM_TRACE)) return 0;
  CallInfo *call = L->ci;
  int mask = gethookmask(L);
  if (call != ci->next || call->previous != ci || call->callstatus != CIST_C ||
      ci->previous != &L->base_ci ||
      (ci->callstatus & ~CIST_NRESULTS) != CIST_FRESH ||
      L->status != LUA_OK || L->native_depth != 1 ||
      L->task_finalizable || L->task_nursery_pending || L->openupval ||
      L->tbclist.p != L->stack.p || (mask & ~LUA_MASKCOUNT) ||
      luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED) ||
      !hostfields(L, context)) {
    luaX_leavesharedread(L);
    return 0;
  }
  api_checknelems(L, 1);
  luaX_invalidatearguments(&L->stack_gate);
  if (mask) L->oldpc = pcRel(ci->u.l.savedpc, ci_func(ci)->p);
  moveresults(L, call->func.p, 1, 1 + 1);
  L->ci = ci;
  unsigned resume = aftermethod(L, ci, frame->entry, &initial->results);
  if (resume == LUA_FIELD_RETURN) L->native_depth = 0;
  else luaD_finishloopstack(frame, resume);
  return resume;
}

/* Keep the slot available between an __index callback and a method on
** the returned object. Initial host entry can already hold a storage
** ticket. Every side exit restores managed admission and names the first
** unfinished instruction, including a miss before either call. */
static FIELD_SEQUENCE unsigned runfields (lua_State *L, CallInfo *ci,
    const Instruction *entry, int mask, InitialFields *initial) {
  LuaLoopFrame frame = { .thread = L, .call = ci, .base = ci->func.p + 1,
                         .closure = ci_func(ci), .entry = entry, .bounded = 1,
                         .detached = initial ? initial->context : NULL };
  StkId func = ci->top.p;
  const TValue *receiver = s2v(frame.base + GETARG_B(entry[0]));
  const TValue *k = frame.closure->p->k;
  const TValue *key = k + GETARG_C(entry[0]);
  TValue method;
  Table *table;
  int n;
  if (!ttistable(receiver) || ci->u.l.captures || L->poll_remaining <= 2 ||
      !strisinterned(tsvalue(key))) goto miss;
  table = hvalue(receiver);
  if (!luaH_privateindex(L, table) || !luaH_smallhash(table->node) ||
      luaC_tracing(L)) goto miss;
  if (tagisempty(localfield(table, tsvalue(key),
                            s2v(frame.base + GETARG_A(entry[0]))))) {
    NativeStackContext *context;
    if (!table->metatable ||
        !fieldprobe(L, table->metatable, G(L)->tmname[TM_INDEX], &method,
                    FIELD_INDEX, NULL) ||
        !checktag(&method, LUA_VLCF)) goto miss;
    context = loopcallcontext(&frame, func + 3);
    if (context == NULL) goto miss;
    setobj2s(L, func, &method);
    setobj2s(L, func + 1, receiver);
    setobj2s(L, func + 2, key);
    ++L->poll_remaining;  /* dispatch already charged the field */
    if (!callloopnative(&frame, context, func, func + 3, entry, 2, TABLE_INDEX,
                        luaX_publishfield, 0, mask)) {
      --L->poll_remaining;
      goto miss;
    }
    if (!frame.detached) return 1;
  }
  else if (initial && L->resume_active) {
    /* On a direct hit, a yieldable resume joins the gate before the
    ** first native call. A protected call keeps its entry ticket. */
    luaD_finishloopstack(&frame, 1);
    frame.detached = NULL;
  }
  /* Use the ticket from entry or from the return of __index until
  ** the method has a real C frame. */
  receiver = s2v(frame.base + GETARG_B(entry[1]));
  key = k + GETARG_C(entry[1]);
  if (ci->u.l.captures || !ttistable(receiver) || !strisinterned(tsvalue(key)) ||
      L->poll_remaining <= 2 || (mask && luaG_hookremaining(L) <= 2)) goto finish;
  table = hvalue(receiver);
  if (!luaH_privateindex(L, table) || !luaH_smallhash(table->node)) goto finish;
  if (tagisempty(localfield(table, tsvalue(key), &method))) {
    if (!table->metatable ||
        !fieldprobe(L, table->metatable, G(L)->tmname[TM_INDEX], &method,
                    METHOD_INDEX, tsvalue(key))) goto finish;
  }
  func = frame.base + GETARG_A(entry[1]);
  if (!checktag(&method, LUA_VLCF) || gethookmask(L) != mask ||
      (frame.detached && !loopcallcontext(&frame, func + 2))) goto finish;
  setobj2s(L, func + 1, receiver);
  setobj2s(L, func, &method);
  if (mask) L->hookcount -= 2;
  L->poll_remaining -= 2;
  ci->u.l.rootpc = entry + 2;
  ci->u.l.savedpc = entry + 3;
  L->top.p = func + 2;
  int host = initial && frame.detached;
  if (frame.detached)
    publishloopcall(&frame, func, func + 2, GETARG_C(entry[2]), luaX_publishreceiver);
  else frame.detached = luaW_trynativeframe(L, func, GETARG_C(entry[2]));
  if (frame.detached) {
    n = (*fvalue(&method))(L);
    if (host && n == 1 && GETARG_C(entry[2]) == 0 &&
        GET_OPCODE(entry[3]) == OP_TAILCALL && GETARG_B(entry[3]) == 0) {
      unsigned resume = finishinitial(&frame, initial);
      if (resume) return resume;
    }
    finishloopnative(&frame, frame.detached, entry + 2, 0, n);
  }
  else luaD_precallC(L, func, GETARG_C(entry[2]), fvalue(&method), 0);
  return aftermethod(L, ci, entry, NULL);
 miss:
  if (initial) luaD_finishloopstack(&frame, 0);
  return 0;
 finish:
  if (frame.detached) luaD_finishloopstack(&frame, 1);
  return 1;
}

unsigned luaD_fieldsequence (lua_State *L, CallInfo *ci,
                              const Instruction *entry, int mask) {
  return runfields(L, ci, entry, mask, NULL);
}

/* The new frame owns its registers. A failed field probe can keep the
** completed capture loads and retry the field through ordinary dispatch. */
static FIELD_SEQUENCE int startfields (lua_State *L, CallInfo *ci,
                                       InitialFields *initial) {
  LClosure *cl = ci_func(ci);
  Proto *p = cl->p;
  unsigned count = p->field_entry;
  const Instruction *entry;
  unsigned resume;
  int mask;
  if (!count || L->poll_remaining <= count ||
      (initial && luaD_nativeposition() <= initial->context->limit) ||
      cl->nupvalues != p->sizeupvalues || luaTK_hasstops(L) ||
      L->policy || L->state_poll || luaC_tracing(L)) goto ordinary;
  mask = gethookmask(L);
  if (mask & ~LUA_MASKCOUNT) goto ordinary;
  entry = p->code + count - 1;
  if (mask) {
    unsigned old = luaG_hookremaining(L);
    if (old <= count || gethookmask(L) != mask) goto ordinary;
    L->hookcount = old - count;
    L->oldpc = 0;
    ci->u.l.trap = 1;
  }
  L->poll_remaining -= count;
  for (const Instruction *pc = p->code; pc < entry; ++pc) {
    UpVal *uv = luaF_capturecell(cl, GETARG_B(*pc));
    TValue *dest = s2v(ci->func.p + 1 + GETARG_A(*pc));
    if (initial == NULL) luaF_loadupval(L, uv, dest);
    else if (luaF_localupval(L, uv)) { setobj(L, dest, luaF_privateslot(L, uv)); }
    else if (!luaF_tryloadshared(uv, dest)) {
      /* A ticket cannot wait on a writer. Keep the completed loads and
      ** refund the unexecuted suffix before entering the interpreter. */
      unsigned left = cast_uint(entry - pc) + 1;
      L->poll_remaining += left;
      if (mask) L->hookcount += left;
      ci->u.l.savedpc = pc;
      goto ordinary;
    }
  }
  if (initial) {
    /* No Lua slot or gate to withdraw. A side exit joins the gate,
    ** including an exit before the first call. */
    L->native_depth = 1;
    L->private_spawn = 0;
    if (L->allocation_debt.pending) luaM_flushdebt(L);
  }
  resume = runfields(L, ci, entry, mask, initial);
  if (resume == LUA_FIELD_RETURN) return 1;
  if (resume == 0) {
    /* Dispatch will charge the unexecuted GETFIELD on its next fetch. */
    ++L->poll_remaining;
    if (mask) ++L->hookcount;
  }
  ci->u.l.savedpc = entry + resume;
  ci->u.l.rootpc = NULL;
  return 0;
 ordinary:
  if (initial) {
    /* A collector can scan the new frame as soon as the ticket drops. */
    L->top.p = ci->top.p;
    luaX_leavesharedread(L);
    lua_lock(L);
  }
  return 0;
}

/* A native call can reenter Lua or yield. Commit its count before exposing
** the C frame. A failed initial withdrawal has executed no user code. */
luaAT_entry(, int, luaD_countedcall,
            (LuaLoopFrame *frame, StkId func, unsigned offset),
            (frame, func, offset)) {
  lua_State *L = frame->thread;
  const Instruction *at = frame->entry + offset;
  StkId top = GETARG_B(*at) ? func + GETARG_B(*at) : L->top.p;
  NativeStackContext *context;
  int done;
  if (!checktag(s2v(func), LUA_VLCF)) return 0;
  context = loopcallcontext(frame, top);
  if (context == NULL) return 0;
  /* The interpreter already charged the entry word. */
  if (offset != 0) --L->hookcount;
  done = callloopnative(frame, context, func, top, at, GETARG_C(*at), LOOP_CALL,
                        NULL, 0, 1);
  if (!done && offset != 0) ++L->hookcount;
  return done;
}

/* Run the same bounded Lua body used for C callbacks. The managed caller
** retains the stack and cannot acknowledge a new trace inside this body.
** A guard can fail after a write, so resume in a real frame at that opcode. */
static int tryloopclosure (LuaLoopFrame *frame, StkId func, StkId argtop,
                            const Instruction *at) {
  lua_State *L = frame->thread;
  CallInfo *caller = frame->call;
  LClosure *closure = clLvalue(s2v(func));
  const Proto *p = closure->p;
  const LuaLoopSite *site = p->nativecall;
  StkId base, top, slot;
  uintptr_t address;
  const Instruction *resume;
  OpCode op;
  if (site == NULL || frame->detached != NULL || caller->next == NULL)
    return 0;
  address = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
  if (address <= LUA_LOOP_UNAVAILABLE || L->poll_remaining <= site->words + 1 ||
      gethookmask(L) || caller->u.l.trap || L->policy != NULL ||
      luaTK_hasstops(L) || luaC_tracing(L) || capturesfrom(L, func)) return 0;
  base = func + 1;
  top = base + p->maxstacksize;
  if (argtop - base < p->numparams || top >= L->stack_last.p) return 0;
  for (slot = base + p->numparams; slot < top; slot++) setnilvalue2s(slot);
  L->top.p = top;
  --L->poll_remaining;
  resume = p->code + luaJ_runcall(address, site, L, base, closure);
  op = GET_OPCODE(*resume);
  if ((op == OP_RETURN0 || op == OP_RETURN1) && !gethookmask(L) &&
      !caller->u.l.trap && !luaTK_hasstops(L)) {
    --L->poll_remaining;
    loopcallresults(L, caller, func, 0, 1);
    return 1;
  }
  caller->u.l.rootpc = at;
  caller->u.l.savedpc = at + 1;
  frame->call = luaD_initframe(L, caller->next, func, 1, top);
  luaD_initluaframe(frame->call, resume);
  return -1;
}

/* Leave the generated loop with the same suspended C frame as the VM.
** A failed check leaves the original CALL, including its inputs, live. */
static int tryloopyield (LuaLoopFrame *frame, StkId func, StkId top,
                         const Instruction *at) {
  lua_State *L = frame->thread;
  if (frame->detached != NULL || frame->call->u.l.trap || luaTK_hasstops(L) ||
      L->policy != NULL || !trysuspend(L, func, top, GETARG_C(*at), at)) return 0;
  frame->call = L->ci;
  --L->poll_remaining;
  return -1;
}

/* An attached loop already owns the VM stack. Publish the exact CALL site
** before entering a managed builtin, which can park, relocate the stack or
** unwind. Once the call returns, a side exit must resume after it. */
static int tryloopmanaged (LuaLoopFrame *frame, StkId func, StkId top,
                           const Instruction *at) {
  lua_State *L = frame->thread;
  CallInfo *caller = frame->call;
  /* The VM can evaluate an immediate first resume across several opcodes.
  ** Leave the create call intact until it has checked that sequence. */
  if (GETARG_C(*at) == 2 && top - func == 2 &&
      fvalue(s2v(func)) == luaB_cocreate) return 0;
  if (frame->detached != NULL || gethookmask(L) || caller->u.l.trap ||
      L->policy != NULL || luaTK_hasstops(L) || luaW_ownsheap(L) ||
      caller->u.l.captures != 0 || getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      luaD_nativeposition() <= luaD_nativelimit(luaX_context(L))) return 0;
  --L->poll_remaining;
  caller->u.l.rootpc = at;
  caller->u.l.savedpc = at + 1;
  L->top.p = top;
  precallmanaged(L, func, GETARG_C(*at));
  lua_assert(L->ci == caller);
  frame->base = caller->func.p + 1;
  if (gethookmask(L) || caller->u.l.trap || caller->u.l.captures != 0 ||
      L->policy != NULL || luaTK_hasstops(L) || L->task_nursery_pending)
    return -1;
  clearloopregisters(L, caller);
  return 1;
}

luaAT_entry(, int, luaD_tryloopcall,
            (LuaLoopFrame *frame, StkId func, unsigned offset, LuaArgumentPublisher publish),
            (frame, func, offset, publish)) {
  const Instruction *at = frame->entry + offset;
  StkId top = func + GETARG_B(*at);
  NativeStackContext *context;
  lua_assert(frame->bounded && GET_OPCODE(*at) == OP_CALL &&
             GETARG_B(*at) != 0 && GETARG_C(*at) == 1);
  if (ttisLclosure(s2v(func))) return tryloopclosure(frame, func, top, at);
  if (checktag(s2v(func), LUA_VMCF)) return tryloopmanaged(frame, func, top, at);
  if (!checktag(s2v(func), LUA_VLCF)) {
    if (checktag(s2v(func), LUA_VBCF) && bcfindex(s2v(func)) == LUA_LEAF_YIELD)
      return tryloopyield(frame, func, top, at);
    return 0;
  }
  context = loopcallcontext(frame, top);
  if (context == NULL) return 0;
  return callloopnative(frame, context, func, top, at, 1, LOOP_CALL,
                        publish, 0, 0);
}

/* Both fixed and open calls must recheck the argument and any
** captures created by the producer before discarding stack slots. */
l_sinline int canforwardassert (lua_State *L, StkId func, int nargs) {
  if (nargs <= 0 || nargs > LUA_MINSTACK || l_isfalse(s2v(func + 1)) ||
      capturesfrom(L, func) || gethookmask(L)) return 0;
  return 1;
}

static SCALAR_ENTRY int loopotherresults (LuaLoopFrame *frame,
    StkId func, StkId top, const Instruction *at, unsigned results) {
  lua_State *L = frame->thread;
  if (ttisLclosure(s2v(func))) {
    const Proto *p = clLvalue(s2v(func))->p;
    if (p->scalar_ticks == 0 || frame->detached != NULL ||
        L->poll_remaining <= p->scalar_ticks + 1u ||
        !luaD_tryscalarlua(L, func, p, cast_int(top - func) - 1,
                           cast_int(results) - 1)) return 0;
    --L->poll_remaining;
    clearloopregisters(L, frame->call);
    return 1;
  }
  if (checktag(s2v(func), LUA_VBCF)) {
    unsigned builtin = bcfindex(s2v(func));
    int nargs = cast_int(top - (func + 1));
    if (builtin == LUA_LEAF_YIELD) return tryloopyield(frame, func, top, at);
    if (L->policy != NULL || luaTK_hasstops(L)) return 0;
    if (builtin == LUA_LEAF_ASSERT) {
      if (!canforwardassert(L, func, nargs)) return 0;
      L->top.p = top;
      moveresults(L, func, nargs, results);
    }
    else {
      /* These leaves only produce numeric results and never park or allocate.
      ** Keep string and storage operations on their original VM path. */
      if (frame->detached != NULL || frame->call->u.l.trap ||
          (builtin != LUA_LEAF_MATHTOINTEGER && builtin != LUA_LEAF_OSDIFFTIME &&
           (builtin < LUA_LEAF_MATH_sin || builtin > LUA_LEAF_MATH_frexp)) ||
          luaD_tryleaf(L, func, nargs, cast_int(results) - 1, NULL) < 0)
        return 0;
      clearloopregisters(L, frame->call);
    }
    --L->poll_remaining;
    return 1;
  }
  if (checktag(s2v(func), LUA_VMCF)) return tryloopmanaged(frame, func, top, at);
  return 0;
}

/* The general dispatcher reads both counts from the instruction. Argument
** values are live and return adjustment uses the actual count. */
l_sinline __attribute__((always_inline)) int loopresults (
    LuaLoopFrame *frame, StkId func, const Instruction *at,
    LuaArgumentPublisher publish, unsigned inputs, unsigned results) {
  lua_State *L = frame->thread;
  StkId top = inputs != 0 ? func + inputs : L->top.p;
  NativeStackContext *context;
  lua_assert(frame->bounded && GET_OPCODE(*at) == OP_CALL);
  if (!checktag(s2v(func), LUA_VLCF))
    return loopotherresults(frame, func, top, at, results);
  context = loopcallcontext(frame, top);
  if (context == NULL) return 0;
  return callloopnative(frame, context, func, top, at, results, LOOP_CALL,
                        publish, 0, 0);
}

luaAT_entry(SCALAR_ENTRY, int, luaD_tryloopresults,
            (LuaLoopFrame *frame, StkId func, unsigned offset, LuaArgumentPublisher publish),
            (frame, func, offset, publish)) {
  const Instruction *at = frame->entry + offset;
  return loopresults(frame, func, at, publish, GETARG_B(*at), GETARG_C(*at));
}

/* A fixed argument list with a single result needs neither open-list
** adjustment nor a storage epoch in a stack-only loop. */
luaAT_entry(SCALAR_ENTRY __attribute__((aligned(64))), int, luaD_tryloopvalue,
            (LuaLoopFrame *frame, StkId func, unsigned offset, LuaArgumentPublisher publish),
            (frame, func, offset, publish)) {
  const Instruction *at = frame->entry + offset;
  StkId top = func + GETARG_B(*at);
  NativeStackContext *context;
  lua_assert(frame->access == LUA_LOOP_REGISTERS);
  lua_assert(GETARG_B(*at) != 0 && GETARG_C(*at) == 2);
  lua_assert(GETARG_B(*at) <= 3 && publish == NULL);
  if (!checktag(s2v(func), LUA_VLCF))
    return luaD_tryloopresults(frame, func, offset, publish);
  context = loopcallcontext(frame, top);
  if (context == NULL) return 0;
  return callloopnative(frame, context, func, top, at, 2, STACK_RESULT,
                        NULL, 0, 0);
}

/* The producer has already returned. Check the live callee and result
** count before entering the general dispatcher. A miss must consume the
** original open list without running the producer again. */
luaAT_entry(SCALAR_ENTRY, int, luaD_tryloopopen,
            (LuaLoopFrame *frame, StkId func, unsigned offset, LuaArgumentPublisher publish),
            (frame, func, offset, publish)) {
  lua_State *L = frame->thread;
  const Instruction *at = frame->entry + offset;
  lua_assert(GETARG_B(*at) == 0 && (GETARG_C(*at) == 1 || GETARG_C(*at) == 2));
  if (!checktag(s2v(func), LUA_VBCF) || bcfindex(s2v(func)) != LUA_LEAF_ASSERT)
    return luaD_tryloopresults(frame, func, offset, publish);
  if (!canforwardassert(L, func, cast_int(L->top.p - (func + 1))) ||
      L->policy != NULL || luaTK_hasstops(L)) return 0;
  /* Only the first value can survive this call, regardless of how
  ** many arguments the producer supplied. */
  if (GETARG_C(*at) == 2) {
    setobjs2s(L, func, func + 1);
    ++func;
  }
  L->top.p = func;
  --L->poll_remaining;
  return 1;
}

l_sinline void leavecompiledstack (lua_State *L, unsigned storage) {
#if LUA_CARRIER_STORAGE
  if (storage == LUA_CALL_NATIVE_STORAGE)
    luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
  else
#endif
  if (storage) luaX_leavesharedread(L);
  else luaX_leavebounded(L);
}

static TStatus pcallfrom (lua_State *L, CallInfo *caller, Pfunc func,
                         void *u, ptrdiff_t old_top, ptrdiff_t ef);

static void continuecompiled (lua_State *L, void *ud) {
  UNUSED(ud);
  if (luaV_execute(L, L->ci)) luaD_throw(L, LUA_YIELD);
}

static __attribute__((noinline)) void resumecompiledstack (lua_State *L,
    StkId func, StkId top, const Instruction *at, int wanted, unsigned storage,
    TStatus *status) {
  CallInfo *ci;
  L->nCcalls += nyci;
  ci = luaD_initframe(L, L->ci->next, func, cast_uint(wanted + 1), top);
  ci->callstatus |= CIST_FRESH;
  luaD_initluaframe(ci, at);
  leavecompiledstack(L, storage);
  lua_lock(L);
  /* The bounded prefix cannot throw. Protect the remaining instructions
  ** from the original caller, without replaying capture assignments. */
  if (status != NULL)
    *status = pcallfrom(L, L->ci->previous, continuecompiled, NULL,
                        savestack(L, L->ci->func.p), 0);
  else continuecompiled(L, NULL);
  L->nCcalls -= nyci;
  adjustresults(L, wanted);
  lua_unlock(L);
}

/* The stack claim retains cells and operands and blocks trace arming.
** On a guard exit, publish a regular Lua frame before releasing the claim.
** Its written registers and capture assignments remain visible on reentry. */
luaAT_entry(, int, luaD_trycompiledstack,
            (lua_State *L, NativeStackContext *context, int nargs, int wanted,
             unsigned entry, TStatus *status),
            (L, context, nargs, wanted, entry, status)) {
  CallInfo *ci = L->ci;
  StkId func, base, top;
  LClosure *closure;
  Proto *p;
  LuaLoopSite *site;
  uintptr_t address;
  const Instruction *at;
  OpCode exit;
  unsigned storage;
  int count;
  TString *consumed = NULL;
  if (isLua(ci) || ci->next == NULL || gethookmask(L) || luaTK_hasstops(L) ||
      L->policy != NULL || luaX_contextpolicy(context) != NULL ||
      L->errorJmp == NULL || L->errorJmp->context != context ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1 || context->limit == 0 ||
      luaD_nativeposition() <= context->limit) return 0;
  api_checkpop(L, nargs + 1);
  func = L->top.p - (nargs + 1);
  if (!ttisLclosure(s2v(func)) || capturesfrom(L, func)) return 0;
  closure = clLvalue(s2v(func));
  p = closure->p;
  site = p->nativecall;
  if (site == NULL || nargs < p->numparams ||
      L->poll_remaining <= site->words ||
      L->stack_last.p - func <= p->maxstacksize + 1) return 0;
  address = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
  if (address <= LUA_LOOP_UNAVAILABLE) return 0;
  api_check(L, L->status == LUA_OK, "cannot do calls on non-normal thread");
  api_checkresults(L, nargs, wanted);
  storage = site->flags & LUA_CALL_READS_STORAGE;
#if LUA_CARRIER_STORAGE
  context->compiled_reentry = cast_byte(1 | storage);
  if (entry & LUA_CALL_NATIVE_STORAGE) storage = LUA_CALL_NATIVE_STORAGE;
  else if (entry & LUA_CALL_STORAGE_CLAIM) storage = LUA_CALL_READS_STORAGE;
  else
#endif
  if (storage && !luaX_retainstorage(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                                         LUA_WORLD_ARM_TRACE)) return 0;
  if ((entry & LUA_NATIVE_FRESH_STRING) && nargs != 0 && wanted == 0) {
    lua_assert(ttislngstring(s2v(L->top.p - 1)));
    consumed = tsvalue(s2v(L->top.p - 1));
  }
  luaX_invalidatearguments(&L->stack_gate);
  base = func + 1;
  top = base + p->maxstacksize;
#if LUA_PRIVATE_CALL_TRACE
  if (site->flags & LUA_CALL_PRIVATE_TRACE) {
    unsigned ticks;
    /* The trace has no side exits after it writes a result, and captures
    ** cannot alias the function slot. Return directly to that slot. */
    count = luaJ_calltrace(L, closure, luaJ_calltraceplan(site), base,
                          wanted == 0 ? NULL : s2v(func), &ticks);
    if (count >= 0) {
      L->poll_remaining -= ticks;
      goto returned;
    }
  }
#endif
  luaJ_initcallslots(p, site, base, top);
  L->top.p = top;
  at = p->code + luaJ_runcall(address, site, L, base, closure);
  exit = GET_OPCODE(*at);
  if ((exit == OP_RETURN0 || exit == OP_RETURN1) &&
      !gethookmask(L) && !luaTK_hasstops(L)) {
    count = exit == OP_RETURN1;
    --L->poll_remaining;
    /* Both paths can put the sole result in the function slot. Only
    ** missing results still need the caller's nil padding. */
    if (count && wanted != 0)
      setobjs2s(L, func, base + GETARG_A(*at));
#if LUA_PRIVATE_CALL_TRACE
   returned:
#endif
    L->top.p = func + (wanted == 0 ? 0 : count);
    if (wanted > count) moveresults(L, func, count, cast_uint(wanted + 1));
    adjustresults(L, wanted);
    /* No alias survived the bounded body. Recycle before publishing the
    ** final observation or releasing the carrier's storage claim. */
    if (consumed != NULL) luaS_recyclelongstr(L, consumed);
#if LUA_NATIVE_RESULT_VIEW || defined(__arm__)
    /* A fixed callback result can be observed through the packed view.
    ** The next bounded ticket or full stack owner retires it. */
    {
      uint64_t view = 0;
      LuaNativeState observation = 0;
      if (wanted == 1 &&
          luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED) != NULL) {
        const TValue *result = s2v(L->top.p - 1);
        if (ttisnil(result) || ttisstring(result))
          view = luaW_packargument(result);
      }
#if defined(__arm__)
      if (view != 0) {
        __atomic_store_n(&L->stack_gate.result_view, view, __ATOMIC_RELEASE);
        observation = LUA_NATIVE_RESULT;
      }
#else
      observation = view;
#endif
      if (observation != 0 || storage == LUA_CALL_NATIVE_STORAGE)
        __atomic_store_n(&L->stack_gate.native_state, observation, __ATOMIC_RELEASE);
      if (storage == LUA_CALL_NATIVE_STORAGE) return 1;
    }
#endif
    leavecompiledstack(L, storage);
    return 1;
  }
  luaJ_initsideexit(p, site, base, cast_uint(at - p->code));
  resumecompiledstack(L, func, top, at, wanted, storage, status);
  return 1;
}
#endif

static __attribute__((noinline)) lua_CFunction loopfieldindex (
    lua_State *L, const TValue *object) {
  TValue method;
  if (luaA_readobjectfield(L, object, G(L)->tmname[TM_INDEX], &method) &&
      checktag(&method, LUA_VLCF))
    return fvalue(&method);
  return NULL;
}

static __attribute__((noinline)) int loopfieldfallback (
    LuaLoopFrame *frame, const TValue *object, const TValue *key,
    const Instruction *at, lua_CFunction function) {
  lua_State *L = frame->thread;
  CallInfo *ci = frame->call;
  TValue method;
  --L->poll_remaining;
  ci->u.l.rootpc = at;
  ci->u.l.savedpc = at + 1;
  L->top.p = ci->top.p;
  setfvalue(&method, function);
  luaT_callTMres(L, &method, object, key, frame->base + GETARG_A(*at));
  frame->base = ci->func.p + 1;
  return (gethookmask(L) || ci->u.l.trap) ? -1 : 1;
}

/* A native callback can collect or change a binding while another task
** holds the only managed slot. Upgrade the existing claim in place so a
** fresh lookup does not depend on getting that slot back. */
FIELD_SEQUENCE int luaD_loopstorage (LuaLoopFrame *frame) {
#if LUA_CARRIER_STORAGE
  lua_State *L = frame->thread;
  unsigned requests = LUA_MARK_ACTIVE | LUA_MARK_ARMING | LUA_WORLD_ARM_TRACE;
  lua_assert(frame->access == LUA_LOOP_GUARDED);
  if (frame->detached && frame->stack_ticket &&
      !luaX_nativestorage(__atomic_load_n(&L->stack_gate.native_state,
                                          __ATOMIC_RELAXED)) &&
      !luaX_enterstorage(L, requests, 1))
    return 0;
#endif
  frame->access = LUA_LOOP_STORAGE;
  return 1;
}

/* A layout cannot prove that a light C function has not been replaced by
** another one. Sample its writer revision around a fresh value read, while
** the ticket still protects the nodes. Only the VM-owned writer survives. */
FIELD_SEQUENCE int luaD_loopbinding (LuaLoopFrame *frame, Table *table,
                                     TString *key, TValue *dst, int method) {
  LuaPointerRead *cache;
  unsigned *hint = method ? &frame->index_hint : &frame->capture_hint;
  global_State *g = G(frame->thread);
  uint64_t layout;
  if (frame->access != LUA_LOOP_GUARDED)
    return luaH_readcallfield(table, key, hint, dst, method);
  cache = method ? &frame->bindings->method : &frame->bindings->capture;
  if (!luaD_loopstorage(frame)) return 0;
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (!luaH_readcallfield(table, key, hint, dst, method)) return 0;
  /* A changing binding falls back to fresh reads for the rest of the run. */
  if (!cache->table && !(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
      luaA_tableowner(table) == LUA_OBJECT_SHARED) {
    Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    if (luaH_samelayout(table, layout)) {
      Node *node = nodes + *hint;
      LuaTableWriter *row = luaH_writer(g, &node->u.value_);
      uint64_t before = __atomic_load_n(&row->sequence, __ATOMIC_ACQUIRE);
      TValue value;
      if (!(before & 1) && lightindexslot(node, key, &value, method) &&
          luaH_samerow(row, before) && luaH_samelayout(table, layout)) {
        *cache = (LuaPointerRead){.table = cast(uintptr_t, table),
          .key = cast(uintptr_t, key), .writer = row, .epoch = g->strcache_epoch,
          .layout = layout, .revision = before, .value = value};
        frame->access = LUA_LOOP_GUARDED;
        return 1;
      }
    }
  }
  return 1;
}

l_sinline lua_CFunction loopindexmethod (LuaLoopFrame *frame, Udata *object) {
  uint32_t version = __atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE);
  Table *table = __atomic_load_n(&object->metatable, __ATOMIC_ACQUIRE);
  const LuaLoopBindings *cache = frame->bindings;
  lua_CFunction function;
  if (table == NULL || (version & 1)) return NULL;
  if (cache && luaH_callcurrent(G(frame->thread), &cache->method, table))
    function = fvalue(&cache->method.value);
  else {
    TValue value;
    if (!luaD_loopbinding(frame, table, G(frame->thread)->tmname[TM_INDEX], &value, 1))
      return NULL;
    function = fvalue(&value);
  }
  if (__atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE) != version)
    return NULL;
  return function;
}

/* Return zero to execute the original instruction, or a negative value
** when the field call completed and a newly installed trap needs dispatch. */
int luaD_loopfieldmethod (LuaLoopFrame *frame, const TValue *object,
                           const TValue *key, unsigned offset,
                           uint64_t field) {
  lua_State *L = frame->thread;
  const Instruction *at = frame->entry + offset;
  lua_CFunction function;
  lua_assert(ttisfulluserdata(object));
  function = loopindexmethod(frame, uvalue(object));
  if (function == NULL) {
    if (frame->detached != NULL) return 0;
    function = loopfieldindex(L, object);
    if (function == NULL) return 0;
  }
#if !defined(HARDSTACKTESTS)
  if (frame->bounded) {
    StkId func = frame->call->top.p;
    NativeStackContext *context = loopcallcontext(frame, func + 3);
    if (context != NULL) {
      int completed;
      setfvalue(s2v(func), function);
      setobj2s(L, func + 1, object);
      setobj2s(L, func + 2, key);
      completed = callloopnative(frame, context, func, func + 3, at, 2,
                                  USERDATA_INDEX, NULL, field, 0);
      if (completed) return completed;
    }
    if (frame->detached != NULL) return 0;
  }
#else
  UNUSED(field);
#endif
  return loopfieldfallback(frame, object, key, at, function);
}

#if !defined(HARDSTACKTESTS)
/* Only a top-level host call at the first instruction can consume the
** verified prefix. A nested call keeps its normal VM entry. */
static FIELD_SEQUENCE int hostfieldentry (lua_State *L, CallInfo *ci) {
  const Proto *p = ci_func(ci)->p;
  return ci->previous == &L->base_ci && p->field_entry &&
         ci->u.l.savedpc == p->code && startfields(L, ci, NULL);
}
#endif

l_sinline void ccall (lua_State *L, StkId func, int nResults, l_uint32 inc,
                       int returnyield) {
  CallInfo *ci;
  func = entercall(L, func, inc);
  if ((ci = luaD_precall(L, func, nResults)) != NULL) {  /* Lua function? */
    ci->callstatus |= CIST_FRESH;  /* mark that it is a "fresh" execute */
#if !defined(HARDSTACKTESTS)
    if (inc == 0 && startfields(L, ci, NULL)) return;  /* first resume */
    /* A non-yieldable API call has already installed a managed frame.
    ** A side exit keeps it for the first unfinished instruction. */
    if (inc == nyci &&
        ((L->callback_active && ci_func(ci)->p->read_ticks &&
          luaD_tryreadframe(L, ci)) ||
         (L->host_cache && hostfieldentry(L, ci)))) {
      L->nCcalls -= inc;
      return;
    }
#endif
    if (luaV_execute(L, ci) && !returnyield)
      luaD_throw(L, LUA_YIELD);  /* unwind a caller using the C API */
  }
  L->nCcalls -= inc;
}

/* Method lookup already resolved an opaque light C function. Keep the
** normal C frame, detach/attach and yield path without classifying it again. */
void luaD_calllightmethod (lua_State *L, StkId func, lua_CFunction method) {
  l_uint32 inc = isLuacode(L->ci) ? 1 : nyci;
  func = entercall(L, func, inc);
  luaD_precallC(L, func, 1 + 1, method, 0);
  L->nCcalls -= inc;
}


/*
** External interface for 'ccall'
*/
void luaD_call (lua_State *L, StkId func, int nResults) {
  /* A bounded builtin needs no fresh C activation. Keep the ordinary call
  ** path at the recursion limit so it reports the same overflow. */
  if (checktag(s2v(func), LUA_VBCF) && getCcalls(L) < LUAI_MAXCCALLS - 1 &&
      luaD_tryleaf(L, func, cast_int(L->top.p - func) - 1, nResults, NULL) >= 0) {
    luaTK_checkstop(L);
    luaCP_checklimit(L);
    return;
  }
  ccall(L, func, nResults, 1, 0);
}


/*
** Similar to 'luaD_call', but does not allow yields during the call.
*/
void luaD_callnoyield (lua_State *L, StkId func, int nResults) {
  ccall(L, func, nResults, nyci, 0);
}


/*
** Finish the job of 'lua_pcallk' after it was interrupted by an yield.
** (The caller, 'finishCcall', does the final call to 'adjustresults'.)
** The main job is to complete the 'luaD_pcall' called by 'lua_pcallk'.
** If a '__close' method yields here, eventually control will be back
** to 'finishCcall' (when that '__close' method finally returns) and
** 'finishpcallk' will run again and close any still pending '__close'
** methods. Similarly, if a '__close' method errs, 'precover' calls
** 'unroll' which calls ''finishCcall' and we are back here again, to
** close any pending '__close' methods.
** Note that, up to the call to 'luaF_close', the corresponding
** 'CallInfo' is not modified, so that this repeated run works like the
** first one (except that it has at least one less '__close' to do). In
** particular, field CIST_RECST preserves the error status across these
** multiple runs, changing only if there is a new error.
*/
static TStatus finishpcallk (lua_State *L,  CallInfo *ci) {
  TStatus status = getcistrecst(ci);  /* get original status */
  if (l_likely(status == LUA_OK))  /* no error? */
    status = LUA_YIELD;  /* was interrupted by an yield */
  else {  /* error */
    StkId func = restorestack(L, ci->u2.funcidx);
    L->allowhook = getoah(ci);  /* restore 'allowhook' */
    if (L->tbclist.p >= func || capturesfrom(L, func))
      func = luaF_close(L, func, status, 1);  /* can yield or raise an error */
    luaD_seterrorobj(L, status, func);
    luaD_shrinkstack(L, L);   /* restore stack size in case of overflow */
    setcistrecst(ci, LUA_OK);  /* clear original status */
  }
  ci->callstatus &= ~CIST_YPCALL;
  L->errfunc = ci->u.c.old_errfunc;
  /* if it is here, there were errors or yields; unlike 'lua_pcallk',
     do not change status */
  return status;
}


/*
** Completes the execution of a C function interrupted by an yield.
** The interruption must have happened while the function was either
** closing its tbc variables in 'moveresults' or executing
** 'lua_callk'/'lua_pcallk'. In the first case, it just redoes
** 'luaD_poscall'. In the second case, the call to 'finishpcallk'
** finishes the interrupted execution of 'lua_pcallk'.  After that, it
** calls the continuation of the interrupted function and finally it
** completes the job of the 'luaD_call' that called the function.  In
** the call to 'adjustresults', we do not know the number of results
** of the function called by 'lua_callk'/'lua_pcallk', so we are
** conservative and use LUA_MULTRET (always adjust).
*/
static void finishCcall (lua_State *L, CallInfo *ci) {
  int n;  /* actual number of results from C function */
  if (ci->callstatus & CIST_CLSRET) {  /* was closing TBC variable? */
    lua_assert(ci->callstatus & CIST_TBC);
    n = ci->u2.nres;  /* just redo 'luaD_poscall' */
    /* don't need to reset CIST_CLSRET, as it will be set again anyway */
  }
  else {
    int managed = managedCfunction(s2v(ci->func.p));
    lua_KFunction kf = ci->u.c.k;  /* continuation function */
    int protected = (ci->callstatus & CIST_YPCALL) != 0;
    TStatus status = LUA_YIELD;
    lua_assert(kf != NULL && yieldable(L));
    if (protected) status = finishpcallk(L, ci);
    adjustresults(L, LUA_MULTRET);  /* finish 'lua_callk' */
    /* Builtin result adjustment can use the suspended frame's stack. */
    n = protected && !luaW_ownsheap(L)
      ? luaB_finishprotected(L, kf, status, ci->u.c.ctx) : -1;
    if (n < 0) {
      LuaCallScope call;
      luaQ_begincall(L, managed, &call);
      luaQ_entercall(L, &call);
      n = (*kf)(L, APIstatus(status), ci->u.c.ctx);
      luaQ_leavecall(L, &call);
    }
    api_checknelems(L, n);
  }
  luaD_poscall(L, ci, n);  /* finish 'luaD_call' */
}


/*
** Executes "full continuation" (everything in the stack) of a
** previously interrupted coroutine until the stack is empty (or another
** interruption long-jumps out of the loop).
*/
static void unroll (lua_State *L, void *ud) {
  CallInfo *ci;
  UNUSED(ud);
  while ((ci = L->ci) != &L->base_ci) {  /* something in the stack */
    if (!isLua(ci))  /* C function? */
      finishCcall(L, ci);  /* complete its execution */
    else {  /* Lua function */
      luaV_finishOp(L);  /* finish interrupted instruction */
      if (luaV_execute(L, ci)) return;
    }
  }
}


/*
** Try to find a suspended protected call (a "recover point") for the
** given thread.
*/
static CallInfo *findpcall (lua_State *L) {
  CallInfo *ci;
  for (ci = L->ci; ci != NULL; ci = ci->previous) {  /* search for a pcall */
    if (ci->callstatus & CIST_YPCALL)
      return ci;
  }
  return NULL;  /* no pending pcall */
}


/*
** Signal an error in the call to 'lua_resume', not in the execution
** of the coroutine itself. (Such errors should not be handled by any
** coroutine error handler and should not kill the coroutine.)
*/
static int resume_error (lua_State *L, const char *msg, int narg) {
  api_checkpop(L, narg);
  L->top.p -= narg;  /* remove args from the stack */
  setsvalue2s(L, L->top.p, luaS_new(L, msg));  /* push error message */
  api_incr_top(L);
  return LUA_ERRRUN;
}


/*
** Do the work for 'lua_resume' in protected mode. Most of the work
** depends on the status of the coroutine: initial state, suspended
** inside a hook, or regularly suspended (optionally with a continuation
** function), plus erroneous cases: non-suspended coroutine or dead
** coroutine.
*/
static void resume (lua_State *L, void *ud) {
  int n = *(cast(int*, ud));  /* number of arguments */
  StkId firstArg = L->top.p - n;  /* first argument */
  CallInfo *ci = L->ci;
  luaTK_checkstop(L);
  if (L->status == LUA_OK)  /* starting a coroutine? */
    ccall(L, firstArg - 1, LUA_MULTRET, 0, 1);  /* just call its body */
  else {  /* resuming from previous yield */
    lua_assert(L->status == LUA_YIELD);
    L->status = LUA_OK;  /* mark that it is running (again) */
    luaD_checknativestack(L);
    if (isLua(ci)) {  /* yielded inside a hook? */
      /* undo the instruction fetch increment: instruction was not
         executed yet */
      lua_assert(ci->callstatus & CIST_HOOKYIELD);
      ci->u.l.savedpc--;
      L->top.p = firstArg;  /* discard arguments */
      if (luaV_execute(L, ci)) return;
    }
    else {  /* 'common' yield */
      if (ci->u.c.k != NULL) {  /* does it have a continuation function? */
        LuaCallScope call;
        int managed = managedCfunction(s2v(ci->func.p));
        luaQ_begincall(L, managed, &call);
        luaQ_entercall(L, &call);
        n = (*ci->u.c.k)(L, LUA_YIELD, ci->u.c.ctx); /* call continuation */
        luaQ_leavecall(L, &call);
        api_checknelems(L, n);
      }
      luaD_poscall(L, ci, n);  /* finish 'luaD_call' */
    }
    unroll(L, NULL);  /* run continuation */
  }
}


#if defined(LUA_DEFAULT_USERSTATEYIELD) && !defined(HARDSTACKTESTS)
/* A bounded successor can suspend again with the same C frame, without
** entering a protected native call or reconstructing the interpreter. */
static CallInfo *yieldframe (lua_State *L) {
  CallInfo *ci = L->ci;
  CallInfo *caller;
  NativeStackContext *context;
  LuaExecution *execution;
  if (ci->callstatus != (CIST_C | 1) ||
      ci->u.c.k != NULL || !yieldable(L) || gethookmask(L) ||
      L->policy != NULL || luaTK_hasstops(L) || luaC_tracing(L) ||
      luaW_ownsheap(L) || !checktag(s2v(ci->func.p), LUA_VBCF) ||
      bcfindex(s2v(ci->func.p)) != LUA_LEAF_YIELD)
    return NULL;
  caller = ci->previous;
  if (!isLuacode(caller) || caller->u.l.trap || caller->u.l.captures != 0)
    return NULL;
  context = luaX_boundcontext(L);
  execution = context->execution;
  if ((execution != NULL && execution->native_restore != NULL) ||
      luaD_nativeposition() <= luaD_nativelimit(context))
    return NULL;
  return ci;
}

static int tryresumeyield (lua_State *L) {
  CallInfo *ci = yieldframe(L);
  return ci != NULL && luaJ_resumeyield(L, ci);
}
#endif

/* Both gates retain the suspended frame and its stack space. If no bounded
** resume commits, the caller restores the previous call depth. */
CallInfo *luaD_pairyieldframe (lua_State *L, lua_State *co, StkId func,
                               int nargs, unsigned status, l_uint32 *previous) {
#if defined(LUA_DEFAULT_USERSTATERESUME) && defined(LUA_DEFAULT_USERSTATEYIELD) && !defined(HARDSTACKTESTS)
  l_uint32 calls = getCcalls(L);
  int wanted = get_nresults(status);
  CallInfo *yielded;
  lua_assert(L->stack_peer == co && co->stack_peer == L);
  if (co->status != LUA_YIELD || co->task_owner != NULL ||
      co->resume_active || co->close_active || co->callback_active ||
      __atomic_load_n(&co->operation, __ATOMIC_ACQUIRE) != NULL ||
      calls >= LUAI_MAXCCALLS || L->ci->u.l.trap || gethookmask(L) ||
      L->policy != NULL || luaTK_hasstops(L) || capturesfrom(L, func) ||
      co->stack_last.p - co->top.p <= nargs ||
      (wanted >= 0 && wanted > L->ci->top.p - func))
    return NULL;
  *previous = co->nCcalls;
  co->nCcalls = calls + 1;
  yielded = yieldframe(co);
  if (yielded == NULL) co->nCcalls = *previous;
  return yielded;
#else
  UNUSED(L); UNUSED(co); UNUSED(func); UNUSED(nargs); UNUSED(status);
  UNUSED(previous);
  return NULL;
#endif
}

/* The bounded resume keeps both gates and publishes only scalar results. */
int luaD_tryresumepair (lua_State *L, lua_State *co, StkId func, int nargs,
                         unsigned status) {
  l_uint32 previous_calls;
  CallInfo *yielded = luaD_pairyieldframe(L, co, func, nargs, status,
                                         &previous_calls);
  StkId results;
  int i, count, wanted = get_nresults(status);
  if (yielded == NULL) return -1;
  if (!luaJ_resumeyield(co, yielded)) {
    co->nCcalls = previous_calls;
    return -1;
  }
  count = yielded->u2.nyield;
  results = co->top.p - count;
  if (wanted == LUA_MULTRET) wanted = count;
  for (i = 0; i < count && i < wanted; i++)
    setobjs2s(L, func + i, results + i);
  for (; i < wanted; i++) setnilvalue2s(func + i);
  L->top.p = func + wanted;
  co->top.p = results;
  return count;
}


/*
** Unrolls a coroutine in protected mode while there are recoverable
** errors, that is, errors inside a protected call. (Any error
** interrupts 'unroll', and this loop protects it again so it can
** continue.) Stops on normal return, yield or an unprotected error.
** A builtin yield can return LUA_OK with a suspended thread.
*/
static TStatus precover (lua_State *L, TStatus status) {
  CallInfo *ci;
  while (errorstatus(status) && (ci = findpcall(L)) != NULL) {
    L->ci = ci;  /* go down to recovery functions */
    setcistrecst(ci, status);  /* status to finish 'pcall' */
    status = luaD_rawrunprotected(L, unroll, NULL);
  }
  return status;
}


static int endresume (lua_State *L, TStatus status, int *nresults) {
  /* continue running after recoverable errors */
  status = precover(L, status);
  /* A builtin yield can return normally from either entry or unroll. */
  if (status == LUA_OK && L->status == LUA_YIELD) status = LUA_YIELD;
  if (status == LUA_OK && L->task_finalizable != 0)
    status = luaD_rawrunprotected(L, luaC_finishtasknursery, NULL);
  if (L->task_owner != NULL && L->task_owner->execution == NULL)
    luaTK_endhostheap(L, status);
  if (l_likely(!errorstatus(status)))
    lua_assert(status == L->status);  /* normal end or yield */
  else {  /* unrecoverable error */
    L->status = status;  /* mark thread as 'dead' */
    luaD_seterrorobj(L, status, L->top.p);  /* push error message */
    L->ci->top.p = L->top.p;
  }
  *nresults = (status == LUA_YIELD) ? L->ci->u2.nyield
                                    : cast_int(L->top.p - (L->ci->func.p + 1));
  L->resume_active = 0;
  return APIstatus(status);
}

/* Keep the managed body out of the public resume probe. */
__attribute__((noinline)) int luaD_resume (lua_State *L, l_uint32 calls,
                                           int nargs, int *nresults) {
  TStatus status;
  if (L->status == LUA_OK) {  /* may be starting a coroutine */
    if (L->ci != &L->base_ci)  /* not in base level? */
      return resume_error(L, "cannot resume non-suspended coroutine", nargs);
    else if (L->top.p - (L->ci->func.p + 1) == nargs)  /* no function? */
      return resume_error(L, "cannot resume dead coroutine", nargs);
  }
  else if (L->status != LUA_YIELD)  /* ended with errors? */
    return resume_error(L, "cannot resume dead coroutine", nargs);
  L->nCcalls = calls;
  if (getCcalls(L) >= LUAI_MAXCCALLS)
    return resume_error(L, "C stack overflow", nargs);
  L->nCcalls++;
  L->resume_active = 1;
  luai_userstateresume(L, nargs);
  api_checkpop(L, (L->status == LUA_OK) ? nargs + 1 : nargs);
#if defined(LUA_DEFAULT_USERSTATEYIELD) && !defined(HARDSTACKTESTS)
  if (L->status == LUA_YIELD && L->resume_with_parent && tryresumeyield(L)) {
    *nresults = L->ci->u2.nyield;
    L->resume_active = 0;
    return LUA_YIELD;
  }
#endif
  status = luaD_rawrunprotected(L, resume, &nargs);
  return endresume(L, status, nresults);
}

#if !defined(HARDSTACKTESTS)
/* A read body has no branches. Matching every input in program order
** therefore proves the same result. Revisit mutable cells even when a
** table's layout is unchanged: same-tag assignments can be in place. */
l_sinline int recordable (const TValue *v) {
  return ttisinteger(v) || (ttistable(v) && !luaC_tasktable(hvalue(v))) ||
         (ttisshrstring(v) && strisinterned(tsvalue(v)));
}

l_sinline int sameinput (const TValue *v, const TValue *expected) {
  return rawtt(v) == rawtt(expected) &&
         (ttisinteger(expected) ? ivalue(v) == ivalue(expected)
                                : gcvalue(v) == gcvalue(expected));
}

/* An argument used only as the final lookup key can vary independently
** of the prefix. The load must feed a result directly. */
static void findparameter (LuaHostRead *trace, const Proto *p,
                           unsigned first, unsigned count) {
  unsigned end = p->read_ticks;
  trace->parameter = 0;
  if (end < 2 || GET_OPCODE(p->code[end - 2]) != OP_GETTABLE) return;
  Instruction load = p->code[end - 2];
  unsigned key = GETARG_C(load);
  unsigned dest = GETARG_A(load);
  if (key >= p->numparams || key == cast_uint(GETARG_B(load)) ||
      dest - first >= count || (key != dest && key - first < count)) return;
  for (unsigned j = 0; j < end - 2; ++j) {
    Instruction i = p->code[j];
    if (cast_uint(GETARG_A(i)) == key) return;
    switch (GET_OPCODE(i)) {
      case OP_GETTABLE:
        if (cast_uint(GETARG_C(i)) == key) return;
        /* FALLTHROUGH */
      case OP_MOVE: case OP_GETI: case OP_GETFIELD:
        if (cast_uint(GETARG_B(i)) == key) return;
        break;
      default: break;
    }
  }
  trace->parameter = key + 1;
  trace->destination = dest - first;
}

static int matchinputs (lua_State *L, LuaHostRead *trace, LClosure *cl,
                        StkId args, int nargs) {
  unsigned inputs;
  const TValue *key = NULL;
  /* The caller holds a new storage ticket or managed admission. A batch
  ** must advance the epoch before reclaiming a displaced table image.
  ** Reject older observations before following any cached address. */
  if (trace->closure != cl ||
      trace->epoch != luaW_currentepoch(&G(L)->world)) return 0;
  /* Even a parameterless body can read mutable captures or table slots. */
  inputs = trace->inputs;
  if (!nargs && !inputs) return 1;
  for (int j = 0; j < nargs; j++) {
    if (sameinput(s2v(args + j), trace->args + j)) continue;
    if (cast_uint(j + 1) != trace->parameter) return 0;
    key = s2v(args + j);
    if (!ttisshrstring(key) || !strisinterned(tsvalue(key))) return 0;
    --inputs;
  }
  for (unsigned j = 0; j < inputs; j++) {
    LuaReadInput *in = trace->input + j;
    Table *t = in->table;
    TValue v;
    if (t == NULL) {
      UpVal *uv = luaF_capturecell(cl, in->source.capture);
      if (luaF_localupval(L, uv) || !luaF_tryloadshared(uv, &v)) return 0;
    }
    else {
      uint64_t layout = in->source.layout;
      /* Only unsplit slots qualify. A new key requires a layout change,
      ** but a same-tag store can replace the payload in place. */
      if (__atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE) != layout) return 0;
      luaH_readvalue(G(L), in->payload, in->tag, &v, 0);
      if (__atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE) != layout) return 0;
    }
    if (!sameinput(&v, &in->value)) return 0;
  }
  if (key != NULL) {
    LuaReadInput *in = trace->input + inputs;
    TValue v;
    int slot = luaH_probeshort(G(L), in->table, tsvalue(key), &v);
    if (slot <= 0 || !recordable(&v)) return 0;
    /* Once the key varies, keep only the prefix prediction. LUA_VEMPTY
    ** cannot match a Lua argument, so even a return to the original key
    ** probes the current table. Leave the input slots read-only across
    ** subsequent handoffs and update just the result. */
    if (!isempty(&trace->args[trace->parameter - 1]))
      setempty(&trace->args[trace->parameter - 1]);
    trace->output[trace->destination] = v;
    trace->packed[trace->destination] = luaW_packargument(&v);
  }
  return 1;
}

/* Locate a flat slot while recording. Layout changes invalidate its
** location. In-place updates still require reading both components. */
static __attribute__((noinline)) int locateslot (
    Table *table, TString *key, unsigned index, LuaReadInput *in) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (layout & (1 | LUA_TABLE_SPLIT_VALUES)) return 0;
  if (key != NULL) {
    const Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    const Node *node;
    TValue v;
    if ((cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG)) ||
        index > twoto(nodes->u.lsize)) return 0;
    node = nodes + (index - 1);
    if (!luaH_readflatnode(node, key, &v)) return 0;
    in->payload = &node->u.value_;
    in->tag = &node->u.tt_;
  }
  else {
    Value *array = luaH_readarray(table);
    if (!array || (layout & LUA_TABLE_INTEGER_ARRAY) ||
        index > arraycapacity(array)) return 0;
    in->payload = array - index;
    in->tag = arraytag(array, index - 1);
  }
  in->source.layout = layout;
  return luaH_samelayout(table, layout);
}

static LuaHostRead *recordinput (LuaHostRead *trace, Table *table,
                                 TString *key, unsigned index, TValue *v) {
  /* Adjacent array reads can still be awaiting layout validation.
  ** Copy only the bits until the entire body has succeeded. */
  if (trace->inputs == LUA_READ_INPUTS) return NULL;
  lua_assert(table == NULL || index != 0);
  LuaReadInput *in = trace->input + trace->inputs++;
  in->table = table;
  if (table == NULL) in->source.capture = index;
  else if (!locateslot(table, key, index, in)) return NULL;
  in->value = *v;
  return trace;
}

static LuaHostRead *startrecord (LuaHostRead *trace, StkId args, int nargs) {
  /* Leave a sampling interval after a failed prediction. Stable inputs
  ** can keep using a successful observation without any writes. */
  trace->skip = 63;
  trace->inputs = 0;
  for (int j = 0; j < nargs; j++) {
    if (!recordable(s2v(args + j))) return NULL;
    trace->args[j] = *s2v(args + j);
  }
  return trace;
}

static void finishrecord (LuaHostRead *trace, LClosure *cl, TValue *values,
                          unsigned first, unsigned count) {
  for (unsigned j = 0; j < trace->inputs; ++j)
    if (!recordable(&trace->input[j].value)) return;
  findparameter(trace, cl->p, first, count);
  trace->results = count;
  for (unsigned j = 0; j < count; ++j) {
    trace->output[j] = values[j];
    trace->packed[j] = luaW_packargument(values + j);
  }
  trace->closure = cl;
}

typedef struct ReadRange {
  const TValue *first;  /* NULL on a miss */
  int count;
} ReadRange;

/* Keep the scratch interpreter off the validated path. A failed
** instruction leaves the entire function for ordinary dispatch. */
static __attribute__((noinline)) ReadRange runreads (
    lua_State *L, LClosure *cl, StkId args, TValue *slots, LuaHostRead *trace) {
  const Proto *p = cl->p;
  unsigned first, count, pc;
  for (int j = 0; j < p->numparams; ++j) slots[j] = *s2v(args + j);
  for (pc = 0; pc < p->read_ticks; ++pc) {
    Instruction i = p->code[pc];
    OpCode op = GET_OPCODE(i);
    unsigned a = GETARG_A(i);
    TValue receiver;
    switch (op) {
      case OP_MOVE: slots[a] = slots[GETARG_B(i)]; break;
      case OP_LOADK: slots[a] = p->k[GETARG_Bx(i)]; break;
      case OP_LOADI: setivalue(slots + a, GETARG_sBx(i)); break;
      case OP_LOADF: setfltvalue(slots + a, cast_num(GETARG_sBx(i))); break;
      case OP_LOADFALSE: setbfvalue(slots + a); break;
      case OP_LOADTRUE: setbtvalue(slots + a); break;
      case OP_GETUPVAL: case OP_GETTABUP: {
        UpVal *uv = luaF_capturecell(cl, GETARG_B(i));
        if (luaF_localupval(L, uv)) receiver = *luaF_privateslot(L, uv);
        else if (!luaF_tryloadshared(uv, &receiver)) goto miss;
        if (trace)
          trace = recordinput(trace, NULL, NULL, GETARG_B(i), &receiver);
        if (op == OP_GETUPVAL) {
          slots[a] = receiver;
          break;
        }
        goto lookup;
      }
      case OP_GETI: case OP_GETTABLE: case OP_GETFIELD:
        receiver = slots[GETARG_B(i)];
       lookup: {
        Table *table;
        const TValue *key;
        unsigned c = GETARG_C(i);
        if (!ttistable(&receiver)) goto miss;
        table = hvalue(&receiver);
        if (!(luaA_tableowner(table) & LUA_OBJECT_SHARED)) goto miss;
        key = op == OP_GETTABLE ? slots + c : NULL;
        if (op == OP_GETI || (key != NULL && ttisinteger(key))) {
          unsigned base = GETARG_B(i);
          lua_Integer index = key == NULL ? c : ivalue(key);
          uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
          Value *array = luaH_readarray(table);
          if (array == NULL || (layout & (1 | LUA_TABLE_INTEGER_ARRAY))) goto miss;
          /* Retain one image across adjacent constant-index reads. Stop
          ** when a destination overwrites the receiver. The verified body
          ** ends in a return, so every read has a successor. */
          for (;;) {
            if (!luaH_probeindex(G(L), array, layout, index, slots + a))
              goto miss;
            if (trace)
              trace = recordinput(trace, table, NULL, cast_uint(index), slots + a);
            if (a == base) break;
            i = p->code[pc + 1];
            if (GET_OPCODE(i) != OP_GETI || cast_uint(GETARG_B(i)) != base) break;
            ++pc;
            a = GETARG_A(i);
            index = GETARG_C(i);
          }
          if (!luaH_samelayout(table, layout)) goto miss;
        }
        else {
          int slot;
          TString *name;
          if (key == NULL) key = p->k + c;
          if (!ttisshrstring(key) || !strisinterned(tsvalue(key))) goto miss;
          name = tsvalue(key);  /* the destination can replace the key */
          slot = luaH_probeshort(G(L), table, name, slots + a);
          if (!slot) goto miss;
          if (trace)
            trace = slot < 0 ? NULL : recordinput(trace, table, name,
                                                 cast_uint(slot), slots + a);
        }
        break;
      }
      case OP_RETURN: case OP_RETURN0: case OP_RETURN1:
        first = a;
        count = op == OP_RETURN ? GETARG_B(i) - 1 : op == OP_RETURN1;
        if (trace && count <= LUA_HOST_RESULTS && count != 0)
          finishrecord(trace, cl, slots + first, first, count);
        return (ReadRange){count ? slots + first : slots, cast_int(count)};
      default: goto miss;
    }
  }
 miss:
  return (ReadRange){NULL, 0};
}

/* A storage ticket or an admitted Lua frame retains sampled values.
** Until commit, a guard failure leaves the stack and hook budget intact.
** A null frame selects a direct host read. A Lua frame supplies either its own
** function or the target of an unexecuted tail call. */
static int readcall (lua_State *L, CallInfo *frame, int wanted, int *hostresults,
                     StkId func) {
  int nargs = cast_int(L->top.p - func) - 1;
  LClosure *cl;
  const Proto *p;
  TValue slots[LUA_SCALAR_REGISTERS];
  unsigned ticks;
  int count;
  int mask;
  LuaHostRead *trace = NULL;
  const TValue *output;
  if (frame) {
    /* A tail read overwrites the original frame's result area. */
    if ((frame->callstatus & ~(CIST_NRESULTS | CIST_FRESH | CIST_TAIL)) ||
        capturesfrom(L, frame->func.p) ||
        (luaW_control(&G(L)->world) & (LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                                       LUA_WORLD_ARM_TRACE))) return 0;
  }
  cl = clLvalue(s2v(func));
  p = cl->p;
  ticks = p->read_ticks;
  if (ticks == 0) return 0;
  if (frame && func != frame->func.p) ++ticks;  /* include TAILCALL */
  if (p->sizeupvalues != cl->nupvalues ||
      nargs != p->numparams || L->poll_remaining <= ticks ||
      L->stack_last.p - L->top.p <= p->maxstacksize ||
      (L->task_owner != NULL && (frame == NULL || !L->callback_active)) ||
      L->state_poll != NULL || L->policy != NULL || luaTK_hasstops(L) ||
      (wanted != LUA_MULTRET && cast_uint(wanted) > LUA_SCALAR_REGISTERS))
    return 0;
  mask = gethookmask(L);
  if (mask & ~LUA_MASKCOUNT) return 0;
  if (frame == NULL && hostresults == NULL) {
    api_checkpop(L, nargs + 1);
    api_checkresults(L, nargs, wanted);
  }
  if (L->host_cache && nargs <= LUA_READ_ARGS) {
    trace = &G(L)->host_read;
    if (trace->closure != NULL) {
      if (matchinputs(L, trace, cl, func + 1, nargs)) {
        count = cast_int(trace->results);
        output = trace->output;
        goto commit;
      }
      trace->closure = NULL;
    }
    if (trace->skip != 0) {
      trace->skip--;
      trace = NULL;
    }
    else {
      trace->epoch = luaW_currentepoch(&G(L)->world);
      trace = startrecord(trace, func + 1, nargs);
    }
  }
  {
    ReadRange range = runreads(L, cl, func + 1, slots, trace);
    if (range.first == NULL) return 0;
    count = range.count;
    output = range.first;
    trace = NULL;
  }
 commit:
  if (gethookmask(L) != mask) return 0;
  if (mask != 0) {
    /* A later reset stays pending. Never cross an event or charge for
    ** a discarded probe. */
    unsigned old = luaG_hookremaining(L);
    if (old <= ticks || gethookmask(L) != mask) return 0;
    L->hookcount = old - ticks;
  }
  if (frame == NULL) luaX_invalidatearguments(&L->stack_gate);
  else func = frame->func.p;
  int results = wanted == LUA_MULTRET ? count : wanted;
  if (trace != NULL && results == count) {
    lua_assert(count == 1 || count == 2);
    setobj2s(L, func, output);
    if (count == 2) setobj2s(L, func + 1, output + 1);
  }
  else {
    trace = NULL;
    for (int j = 0; j < results; ++j) {
      if (j < count) { setobj2s(L, func + j, output + j); }
      else setnilvalue2s(func + j);
    }
  }
  L->top.p = func + results;
  L->poll_remaining -= ticks;
  if (frame != NULL) {
    /* Count-only dispatch advances oldpc at call and return. */
    L->ci = frame->previous;
    if (mask)
      L->oldpc = isLua(L->ci) ? pcRel(L->ci->u.l.savedpc, ci_func(L->ci)->p) : 0;
    /* Only the managed caller can have a task stop or a policy to
    ** deliver. The host still owns its ticket and publishes results below. */
    if (hostresults == NULL) {
      checkreturn(L);
      return 1;
    }
  }
  if (hostresults != NULL) {
    *hostresults = cast_int(L->top.p - L->ci->func.p) - 1;
  }
  else adjustresults(L, wanted);
  if (trace == NULL) luaW_publishresults(L, results);
  else luaX_setresults(&L->stack_gate, trace->packed[count - 1],
                       count == 2 ? trace->packed[0] : 0);
  return 1;
}

int luaD_tryreadframe (lua_State *L, CallInfo *ci) {
  /* Do not restart a partially executed body. A hook suspended at
  ** entry is also excluded by the call status check in readcall. */
  if (ci->u.l.savedpc != ci_func(ci)->p->code) return 0;
  return readcall(L, ci, get_nresults(ci->callstatus), NULL, ci->func.p);
}

static FIELD_SEQUENCE void runinitial (lua_State *L, void *ud) {
  CallInfo *ci = L->ci;
  /* runprotected restores the original depth on success and on error. */
  if (!L->resume_active) L->nCcalls += nyci;
  if (!startfields(L, ci, cast(InitialFields *, ud))) {
    luaD_checknativestack(L);
    if (luaV_execute(L, ci) && !L->resume_active) luaD_throw(L, LUA_YIELD);
  }
}

/* Host field entry has no managed execution or enclosing error handler.
** Use the ordinary receiver when outer native roots or overflow need saving. */
static FIELD_SEQUENCE TStatus protectinitial (lua_State *L, InitialFields *initial) {
  static const LuaUnwindState empty = {0};
  NativeStackContext *context = initial->context;
  l_uint32 oldnCcalls = L->nCcalls;
  lua_longjmp lj;
  if (l_unlikely(L->native_roots != NULL || context->overflow))
    return runprotected(L, runinitial, initial, context);
  lua_assert(!L->errorJmp && !L->native_depth && !L->reclaiming &&
             !L->object_scopes && !L->world_depth && !context->api_region &&
             !context->execution &&
             __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) != context);
  protectstack(L, &lj, context, NULL, &empty, pthread_self());
  LUAI_TRY(L, &lj, runinitial, initial);
  /* A self-close can jump with LUA_OK. Only a committed return still owns
  ** the ticket and has completed all the nested operations. */
  if (l_likely(initial->results >= 0)) {
    lua_assert(lj.status == LUA_OK && context->api_region == NULL &&
               !L->reclaiming && *luaX_gcslot(context) == lj.gc_frame);
    L->errorJmp = NULL;
    L->nCcalls = oldnCcalls;
    return LUA_OK;
  }
  return finishprotected(L, &lj, oldnCcalls);
}

/* hostcall validated the live base frame, callee and argument range.
** Require room for the entire verified prefix and its largest C frame.
** Nothing may park or raise until the protected receiver is installed. */
l_sinline __attribute__((always_inline)) int initialfields (
    lua_State *L, NativeStackContext *context, StkId func, const Proto *p,
    int nargs, int wanted, int resume) {
  if ((resume ? L->base_ci.next != NULL : L->errfunc != 0) ||
      nargs != p->numparams ||
      L->stack_last.p - (func + 1) <= p->maxstacksize + LUA_MINSTACK + 3 ||
      !hostfields(L, context))
    return 0;
  api_checkpop(L, nargs + 1);
  if (!resume) api_checkresults(L, nargs, wanted);
  if (!L->base_ci.next) luaE_prepareframes(L);
  luaX_invalidatearguments(&L->stack_gate);
  CallInfo *ci = luaD_initframe(L, L->base_ci.next, func, cast_uint(wanted + 1),
                               func + 1 + p->maxstacksize);
  luaD_initluaframe(ci, p->code);
  ci->callstatus |= CIST_FRESH;
  if (resume) {
    L->resume_active = 1;
    L->nCcalls = 1;
  }
  return 1;
}

/* Classify the callee before reserving scratch registers for a read. */
l_sinline int hostcall (lua_State *L, NativeStackContext *context,
                        int nargs, int wanted, int *resumed) {
  StkId func;
  /* The reader uses scratch registers. Even a base frame with no
  ** linked successor can accept its explicitly written results. */
  if (L->ci != &L->base_ci || L->status != LUA_OK || L->native_depth != 0 ||
      L->openupval != NULL || L->tbclist.p != L->stack.p ||
      L->resume_active || L->close_active || L->errorJmp != NULL ||
      L->callback_owner != NULL || L->reclaiming || L->task_finalizable ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      nargs < 0 || nargs >= L->top.p - (L->ci->func.p + 1)) return 0;
  func = L->top.p - nargs - 1;
  if (!ttisLclosure(s2v(func))) return 0;
  const Proto *p = clLvalue(s2v(func))->p;
  if (p->read_ticks) return readcall(L, NULL, wanted, resumed, func);
  if (p->field_entry && initialfields(L, context, func, p, nargs, wanted,
                                      resumed != NULL))
    return LUA_READ_FIELDS;
  return !resumed && !p->scalar_ticks ? LUA_READ_MANAGED : 0;
}

int luaD_tryreadcall (lua_State *L, NativeStackContext *context,
                      int nargs, int wanted, int *resumed) {
  int done;
  if (context->execution != NULL || context->api_region != NULL ||
      luaX_contextpolicy(context) != NULL || context->limit == 0 ||
      luaD_nativeposition() <= context->limit ||
      !luaX_trysharedaccess(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                              LUA_WORLD_ARM_TRACE)) return 0;
  done = hostcall(L, context, nargs, wanted, resumed);
  if (done == LUA_READ_FIELDS) return done;
  if (done > 0 && resumed) {
    L->nCcalls = 1;
    if (L->host_cache) luaE_returnhostcache(L);
  }
  luaX_leavesharedread(L);
  return done;
}
#endif

/* Share host cache and result publication across both resume paths. */
static __attribute__((noinline)) int closeresume (lua_State *L, int status,
                                                  int *nresults) {
  if (L->host_cache && !L->resume_active && L->native_depth == 0) {
    if (status == LUA_YIELD) luaE_returnhostpages(L);
    else luaE_returnhostcache(L);
  }
#if !defined(HARDSTACKTESTS)
  if (status == LUA_OK && *nresults > 0 && L->ci == &L->base_ci &&
      !L->native_depth && L->openupval == NULL && L->tbclist.p == L->stack.p &&
      luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED) == NULL &&
      luaX_boundcontext(L)->api_region == NULL)
    luaW_publishresults(L, *nresults);
#endif
  lua_unlock(L);
  return status;
}

static __attribute__((noinline)) int resumemanaged (lua_State *L,
                              l_uint32 calls, int nargs, int *nresults) {
  int status;
  lua_lock(L);
  status = luaD_resume(L, calls, nargs, nresults);
  return closeresume(L, status, nresults);
}

LUA_API int lua_resume (lua_State *L, lua_State *from, int nargs,
                        int *nresults) {
  l_uint32 calls = from == NULL ? 0 : luaX_parentcalls(from);
#if defined(LUA_DEFAULT_USERSTATERESUME) && !defined(HARDSTACKTESTS)
  /* The read path commits a C depth of one. An idle parent supplies the
  ** same starting depth as a host that omitted the parent. */
  if (calls == 0) {
    NativeStackContext *context = luaE_getnativestackcontext();
    int result = luaD_tryreadcall(L, context, nargs, LUA_MULTRET, nresults);
    if (result > 0) return LUA_OK;
    if (result == LUA_READ_FIELDS) {
      InitialFields initial = { context, -1 };
      TStatus status = protectinitial(L, &initial);
      /* Keep the ticket until the protected receiver has been removed.
      ** Errors, yields and side exits already hold the ordinary gate. */
      if (initial.results >= 0) {
        lua_assert(status == LUA_OK && L->ci == &L->base_ci);
        *nresults = initial.results;
        /* Settle under the ticket before the generic loan return can
        ** claim the same charges with an atomic exchange. */
        luaM_finishbounded(L);
        luaE_returnhostcache(L);
        L->resume_active = 0;
        luaX_leavesharedread(L);
        return LUA_OK;
      }
      return closeresume(L, endresume(L, status, nresults), nresults);
    }
  }
#endif
  return resumemanaged(L, calls, nargs, nresults);
}

LUA_API int lua_isyieldable (lua_State *L) {
  int result;
  uintptr_t owner = luaX_valueenter(L, 1);
  result = yieldable(L);
  luaX_valueleave(L, owner);
  return result;
}


LUA_API int lua_yieldk (lua_State *L, int nresults, lua_KContext ctx,
                        lua_KFunction k) {
  CallInfo *ci;
  luai_userstateyield(L, nresults);
  lua_lock(L);
  ci = L->ci;
  api_checkpop(L, nresults);
  if (l_unlikely(!yieldable(L))) {
    if (L != mainthread(G(L)))
      luaG_runerror(L, "attempt to yield across a C-call boundary");
    else
      luaG_runerror(L, "attempt to yield from outside a coroutine");
  }
  L->status = LUA_YIELD;
  ci->u2.nyield = nresults;  /* save number of results */
  if (isLua(ci)) {  /* inside a hook? */
    lua_assert(!isLuacode(ci));
    api_check(L, nresults == 0, "hooks cannot yield values");
    api_check(L, k == NULL, "hooks cannot continue after yielding");
  }
  else {
    if ((ci->u.c.k = k) != NULL)  /* is there a continuation? */
      ci->u.c.ctx = ctx;  /* save context */
    luaD_throw(L, LUA_YIELD);
  }
  lua_assert(ci->callstatus & CIST_HOOKED);  /* must be inside a hook */
  lua_unlock(L);
  return 0;  /* return to 'luaD_hook' */
}


/*
** Auxiliary structure to call 'luaF_close' in protected mode.
*/
struct CloseP {
  StkId level;
  TStatus status;
};


/*
** Auxiliary function to call 'luaF_close' in protected mode.
*/
static void closepaux (lua_State *L, void *ud) {
  struct CloseP *pcl = cast(struct CloseP *, ud);
  luaF_close(L, pcl->level, pcl->status, 0);
}


/*
** Calls 'luaF_close' in protected mode. Return the original status
** or, in case of errors, the new status.
*/
TStatus luaD_closeprotected (lua_State *L, ptrdiff_t level, TStatus status) {
  CallInfo *old_ci = L->ci;
  lu_byte old_allowhooks = L->allowhook;
  for (;;) {  /* keep closing upvalues until no more errors */
    struct CloseP pcl;
    pcl.level = restorestack(L, level);
    if (L->tbclist.p < pcl.level && !capturesfrom(L, pcl.level))
      return status;
    pcl.status = status;
    status = luaD_rawrunprotected(L, &closepaux, &pcl);
    if (l_likely(status == LUA_OK))  /* no more errors? */
      return pcl.status;
    else {  /* an error occurred; restore saved state and repeat */
      L->ci = old_ci;
      L->allowhook = old_allowhooks;
    }
  }
}


static TStatus recovercall (lua_State *L, CallInfo *ci, lu_byte allowhooks,
                             ptrdiff_t top, TStatus status) {
  L->ci = ci;
  L->allowhook = allowhooks;
  status = luaD_closeprotected(L, top, status);
  luaD_seterrorobj(L, status, restorestack(L, top));
  luaD_shrinkstack(L, L);
  return status;
}


#if !defined(HARDSTACKTESTS)
/* A host pcall with no error handler can use the same ticket and protected
** receiver as an initial resume. Keep the stack prefix on return. */
FIELD_SEQUENCE TStatus luaD_pcallfields (lua_State *L, NativeStackContext *context,
                                         int wanted) {
  InitialFields initial = { context, -1 };
  ptrdiff_t top = savestack(L, L->ci->func.p);
  lu_byte hooks = L->allowhook;
  TStatus status = protectinitial(L, &initial);
  if (initial.results >= 0) {
    lua_assert(status == LUA_OK && L->ci == &L->base_ci);
    adjustresults(L, wanted);
    luaM_finishbounded(L);  /* settle before returning the loan, as in resume */
    /* A one-shot protected call should not pin the VM cache until GC.
    ** A subsequent allocation on this stack can borrow it for reuse. */
    if (L->host_cache == LUA_HOST_INITIAL) luaE_returnhostcache(L);
    luaX_leavesharedread(L);
  }
  else {
    if (l_unlikely(status != LUA_OK))
      status = recovercall(L, &L->base_ci, hooks, top, status);
    adjustresults(L, wanted);
    lua_unlock(L);
  }
  return status;
}
#undef FIELD_SEQUENCE
#endif

/* Restore the caller's frame and stack on an error. */
static TStatus pcallfrom (lua_State *L, CallInfo *old_ci, Pfunc func,
                         void *u, ptrdiff_t old_top, ptrdiff_t ef) {
  TStatus status;
  lu_byte old_allowhooks = L->allowhook;
  ptrdiff_t old_errfunc = L->errfunc;
  L->errfunc = ef;
  status = luaD_rawrunprotected(L, func, u);
  if (l_unlikely(status != LUA_OK))
    status = recovercall(L, old_ci, old_allowhooks, old_top, status);
  L->errfunc = old_errfunc;
  return status;
}

TStatus luaD_pcall (lua_State *L, Pfunc func, void *u, ptrdiff_t old_top,
                    ptrdiff_t ef) {
  return pcallfrom(L, L->ci, func, u, old_top, ef);
}



#if !defined(HARDSTACKTESTS)
/* A bounded native call nested inside one detached activation has no
** managed scopes to retain. All such calls share this recovery state. */
static const LuaUnwindState detachedunwind = {
  .execution_native_depth = 1, .native_depth = 1
};

struct NativeProtectedCall {
  lua_CFunction function;
  int bounded_return;
};


/* The enclosing opaque call already owns the carrier and any native permit.
** Publish the nested frame under a stack claim and let the callee enter
** managed execution through the usual APIs whenever it needs it. */
static __attribute__((noinline)) void f_nativeprotected (lua_State *L, void *ud) {
  struct NativeProtectedCall *call = cast(struct NativeProtectedCall *, ud);
  int n;
  luaW_publishnativearguments(L, L->ci->func.p);
  luaX_leavebounded(L);
  n = (*call->function)(L);
  if (luaX_tryboundedscope(L, 0)) {
    CallInfo *ci = L->ci;
    int wanted = get_nresults(ci->callstatus);
    if (l_likely(!(gethookmask(L) & ~LUA_MASKCOUNT) &&
                  !(ci->callstatus & CIST_TBC) &&
                  !capturesfrom(L, ci->func.p) && L->policy == NULL &&
                  (wanted == LUA_MULTRET ? n : wanted) <= LUA_MINSTACK &&
                  !luaTK_hasstops(L))) {
      api_checknelems(L, n);
      moveresults(L, ci->func.p, n, ci->callstatus & CIST_NRESULTS);
      L->ci = ci->previous;
      call->bounded_return = 1;
      return;  /* keep the stack claim while retiring the error handler */
    }
    luaX_leavebounded(L);
  }
  lua_lock(L);
  api_checknelems(L, n);
  luaD_poscall(L, L->ci, n);
}


/* The outer call pins the carrier, and entry through the bounded stack gate
** holds neither the heap nor an API region. The jump buffer still belongs to
** this call, and the coroutine and GC chains record its actual entry point. */
static TStatus runnativeprotected (lua_State *L, struct NativeProtectedCall *call,
                                    NativeStackContext *context) {
  LuaExecution *execution = context->execution;
  l_uint32 oldnCcalls = L->nCcalls;
  lua_longjmp lj;
  lua_assert(context->api_region == NULL && L->object_scopes == NULL);
  lua_assert(L->world_depth == 0 && !luaW_ownsheap(L));
  lua_assert(execution == NULL || (execution->trusted == NULL &&
                                  execution->native_depth == 1));
  protectstack(L, &lj, context, execution, &detachedunwind, L->errorJmp->carrier);
  LUAI_TRY(L, &lj, f_nativeprotected, call);
  /* Self-close may jump with LUA_OK. Only an actual return to the bounded
  ** stack gate proves that the native and API operations have completed. */
  if (l_likely(call->bounded_return)) {
    lua_assert(context->api_region == NULL && luaC_gcframe() == lj.gc_frame);
    lua_assert(execution == NULL || (execution->trusted == NULL &&
               execution->native_depth == 1));
    if (execution != NULL) execution->protected = lj.execution_previous;
    L->reclaiming = 0;
    L->errorJmp = lj.previous;
    L->nCcalls = oldnCcalls;
    return LUA_OK;
  }
  return finishprotected(L, &lj, oldnCcalls);
}


/* The caller already has a bounded claim. A rejected call leaves it held.
** A C-to-C call consumes no Lua instructions and has no Lua return PC.
** Reentry into Lua performs its own hook checks. */
int luaD_trynativepcall (lua_State *L, NativeStackContext *context,
                         int nargs, int nresults, TStatus *status) {
  LuaExecution *execution = context->execution;
  struct NativeProtectedCall call = {NULL, 0};
  CallInfo *caller;
  StkId func;
  lu_byte allowhooks;
  ptrdiff_t top, olderr;
  lua_assert(execution == NULL || (execution->managed_depth == 0 &&
             execution->scheduler != NULL && execution->trusted == NULL));
  api_checkpop(L, nargs + 1);
  func = L->top.p - (nargs + 1);
  if (!checktag(s2v(func), LUA_VLCF)) return 0;
  caller = L->ci;
  if (L->errorJmp == NULL || L->errorJmp->context != context ||
      L->errorJmp->execution != execution ||
      !pthread_equal(L->errorJmp->carrier, pthread_self()) ||
      L->native_depth != 1 || L->world_depth != 0 ||
      L->native_roots != NULL || L->reclaiming || context->overflow ||
      (execution != NULL && execution->native_depth != 1) ||
      luaW_ownsheap(L) || L->object_scopes != NULL || isLua(caller) ||
      (gethookmask(L) & ~LUA_MASKCOUNT) || L->policy != NULL ||
      luaX_contextpolicy(context) != NULL || luaTK_hasstops(L) ||
      caller->next == NULL || L->stack_last.p - L->top.p <= LUA_MINSTACK ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      context->limit == 0 || luaD_nativeposition() <= context->limit)
    return 0;
  api_check(L, L->status == LUA_OK, "cannot do calls on non-normal thread");
  api_checkresults(L, nargs, nresults);
  luaX_invalidatearguments(&L->stack_gate);
  call.function = fvalue(s2v(func));
  top = savestack(L, func);
  olderr = L->errfunc;
  allowhooks = L->allowhook;
  L->errfunc = 0;
  L->nCcalls += nyci;
  luaD_initframe(L, caller->next, func, cast_uint(nresults + 1) | CIST_C,
                    L->top.p + LUA_MINSTACK);
  *status = runnativeprotected(L, &call, context);
  L->nCcalls -= nyci;
  if (l_unlikely(*status != LUA_OK))
    *status = recovercall(L, caller, allowhooks, top, *status);
  L->errfunc = olderr;
  adjustresults(L, nresults);
  if (call.bounded_return) luaX_leavebounded(L);
  else lua_unlock(L);
  return 1;
}
#endif


/*
** Execute a protected parser.
*/
struct SParser {  /* data to 'f_parser' */
  ZIO *z;
  Mbuffer buff;  /* dynamic structure used by the scanner */
  Dyndata dyd;  /* dynamic structures used by the parser */
  const char *mode;
  const char *name;
  int binary;
};


static void checkmode (lua_State *L, const char *mode, const char *x) {
  if (strchr(mode, x[0]) == NULL) {
    luaO_pushfstring(L,
       "attempt to load a %s chunk (mode is '%s')", x, mode);
    luaD_throw(L, LUA_ERRSYNTAX);
  }
}

static LClosure *reopenchunk (lua_State *L, struct SParser *p,
                             LuaNativeRoot *prototype, LuaNativeRoot *function) {
  const LuaStringCache *cache = L->strcache;
  const LuaLoadedChunk *entry;
  Proto *proto;
  LClosure *cl;
  if (cache == NULL || p->z->chunk_source == NULL) return NULL;
  entry = &cache->chunks[p->binary];
  if (entry->epoch != G(L)->strcache_epoch || entry->source != p->z->chunk_source ||
      entry->name != p->z->chunk_name) return NULL;
  /* The managed gate joins the cutoff that expires weak entries. Anchor
  ** the prototype before allocation can release the gate. */
  proto = entry->proto;
  setgcovalue(L, &prototype->value, obj2gco(proto));
  luaC_tracepointer(L, proto);
  cl = luaF_newLclosure(L, proto->sizeupvalues);
  setclLvalue(L, &function->value, cl);
  luaF_setproto(L, cl, proto);
  return cl;
}


static void rememberchunk (lua_State *L, const struct SParser *p) {
  LuaStringCache *cache = L->strcache;
  const TString *source = p->z->chunk_source;
  const TString *name = p->z->chunk_name;
  Proto *proto;
  if (cache == NULL || source == NULL) return;
  /* The task nursery can reclaim strings between shared GC epochs. */
  if (luaC_taskstring(obj2gco(source)) ||
      (name != NULL && luaC_taskstring(obj2gco(name)))) return;
  proto = clLvalue(s2v(L->top.p - 1))->p;
  /* Nested prototypes own a closure cache. Keep its scope within each load. */
  if (proto->sizep == 0)
    cache->chunks[p->binary] = (LuaLoadedChunk){
      G(L)->strcache_epoch, source, name, proto
    };
}


/*
** The unfinished closure and scanner's interned strings have separate roots.
** They remain live through reader callbacks and emergency collection.
*/
static void f_parser (lua_State *L, void *ud) {
  LuaNativeRoot strings, function;
  LClosure *cl;
  struct SParser *p = cast(struct SParser *, ud);
  const char *mode = p->mode ? p->mode : "bt";
  int c, fixed = 0;
  ptrdiff_t otop = savestack(L, L->top.p);  /* original top */
  /* A managed load can hand off before entering the parser. Native callers
  ** retain their existing cancellation boundaries. */
  if (!isLua(L->ci) && managedCfunction(s2v(L->ci->func.p)))
    luaTK_checkstop(L);
  luaD_checknativestack(L);
  luaD_checkstack(L, 2);
  luaR_pushroot(L, &strings);
  luaR_pushroot(L, &function);
  c = zgetc(p->z);  /* read first character */
  p->binary = (c == LUA_SIGNATURE[0]);
  if (p->binary) {
    if (strchr(mode, 'B') != NULL)
      fixed = 1;
    else
      checkmode(L, mode, "binary");
  }
  else {
    checkmode(L, mode, "text");
#if LUA_USE_CTYPE
    p->z->chunk_source = NULL;  /* token classification depends on the locale */
#endif
  }
  cl = reopenchunk(L, p, &strings, &function);
  if (cl == NULL) {
    if (p->binary)
      cl = luaU_undump(L, p->z, &strings, &function, p->name, fixed);
    else
      cl = luaY_parser(L, p->z, &strings, &function, &p->buff, &p->dyd, p->name, c);
  }
  lua_assert(cl->nupvalues == cl->p->sizeupvalues);
  luaF_initupvals(L, cl);
  L->top.p = restorestack(L, otop);  /* restore stack */
  setclLvalue2s(L, L->top.p++, cl);  /* publish the initialized closure */
  luaR_poproot(L, &function);
  luaR_poproot(L, &strings);
}


TStatus luaD_protectedparser (lua_State *L, ZIO *z, const char *name,
                                            const char *mode) {
  struct SParser p;
  TStatus status;
  Proto *building = L->building_protos;
  incnny(L);  /* cannot yield during parsing */
  p.z = z; p.name = name; p.mode = mode;
  p.dyd.actvar.arr = NULL; p.dyd.actvar.size = 0;
  p.dyd.gt.arr = NULL; p.dyd.gt.size = 0;
  p.dyd.label.arr = NULL; p.dyd.label.size = 0;
  luaZ_initbuffer(L, &p.buff);
  status = luaD_pcall(L, f_parser, &p, savestack(L, L->top.p), L->errfunc);
  luaZ_freebuffer(L, &p.buff);
  luaM_freearray(L, p.dyd.actvar.arr, cast_sizet(p.dyd.actvar.size));
  luaM_freearray(L, p.dyd.gt.arr, cast_sizet(p.dyd.gt.size));
  luaM_freearray(L, p.dyd.label.arr, cast_sizet(p.dyd.label.size));
  /* Both successful and abandoned parser graphs now have stable, initialized
  ** bounds. A concurrent scanner may inspect them without borrowing this
  ** execution's stack gate after the release below. */
  while (L->building_protos != building) {
    Proto *proto = L->building_protos;
    L->building_protos = proto->build_next;
    proto->build_next = NULL;
    __atomic_store_n(&proto->builder, NULL, __ATOMIC_RELEASE);
  }
  if (status == LUA_OK) rememberchunk(L, &p);
  decnny(L);
  return status;
}


/* These arithmetic operations cannot fail after their numeric type check. */
static int scalararith (lua_State *L, const Proto *p, const TValue *registers,
                        Instruction i, TValue *result) {
  OpCode op = GET_OPCODE(i);
  const TValue *left = registers + GETARG_B(i);
  const TValue *right;
  TValue immediate;
  int arithmetic;
  if (op == OP_ADDI) {
    setivalue(&immediate, GETARG_sC(i));
    right = &immediate;
    arithmetic = LUA_OPADD;
  }
  else if (op >= OP_ADDK && op <= OP_MODK) {
    right = p->k + GETARG_C(i);
    arithmetic = LUA_OPADD + (op - OP_ADDK);
  }
  else {
    right = registers + GETARG_C(i);
    arithmetic = LUA_OPADD + (op - OP_ADD);
  }
  if (ttisinteger(left) && ttisinteger(right)) {
    lua_Integer a = ivalue(left), b = ivalue(right), n;
    if (arithmetic == LUA_OPADD) n = intop(+, a, b);
    else if (arithmetic == LUA_OPMUL) n = intop(*, a, b);
    else if (arithmetic == LUA_OPMOD) {
      if (b == 0) return 0;
      n = b > 0 && (b & (b - 1)) == 0 ? a & (b - 1) : luaV_mod(L, a, b);
    }
    else n = intop(-, a, b);
    setivalue(result, n);
    return 1;
  }
  return luaO_rawarith(L, arithmetic, left, right, result);
}

/* The original arguments and closure keep all references live while this
** body runs. Allocate scratch registers only when interpretation is needed. */
static int __attribute__((noinline)) interpretscalar (lua_State *L, StkId args,
                                                       const Proto *p,
                                                       TValue *result,
                                                       unsigned *ticks) {
  unsigned pc = 0, executed = 0;
  TValue registers[LUA_SCALAR_REGISTERS];
  int i;
  for (i = 0; i < p->numparams; i++) {
    setobj(L, &registers[i], s2v(args + i));
  }
  while (pc < LUA_SCALAR_CODE_LIMIT && (p->scalar_mask & (1u << pc))) {
    Instruction ins = p->code[pc++];
    OpCode op = GET_OPCODE(ins);
    TValue *ra;
    executed++;
    if (op == OP_RETURN0 || op == OP_RETURN1) {
      *ticks = executed;
      if (op == OP_RETURN0) return 0;
      setobj(L, result, registers + GETARG_A(ins));
      return 1;
    }
    if (op == OP_JMP) {
      pc += GETARG_sJ(ins);
      continue;
    }
    ra = registers + GETARG_A(ins);
    switch (op) {
      case OP_MOVE: setobj(L, ra, registers + GETARG_B(ins)); break;
      case OP_LOADI: setivalue(ra, GETARG_sBx(ins)); break;
      case OP_LOADF: setfltvalue(ra, cast_num(GETARG_sBx(ins))); break;
      case OP_LOADFALSE: setbfvalue(ra); break;
      case OP_LOADTRUE: setbtvalue(ra); break;
      case OP_LOADNIL: {
        int extra = GETARG_B(ins);
        do { setnilvalue(ra++); } while (extra-- > 0);
        break;
      }
      case OP_LOADK: setobj(L, ra, p->k + GETARG_Bx(ins)); break;
      case OP_UNM: {
        const TValue *rb = registers + GETARG_B(ins);
        if (!luaO_rawarith(L, LUA_OPUNM, rb, rb, ra)) return -1;
        break;
      }
      case OP_NOT:
        if (l_isfalse(registers + GETARG_B(ins))) { setbtvalue(ra); }
        else { setbfvalue(ra); }
        break;
      case OP_ADDI:
      case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_MODK:
      case OP_ADD: case OP_SUB: case OP_MUL: case OP_MOD:
        if (!scalararith(L, p, registers, ins, ra)) return -1;
        pc++;  /* numeric operands made the metamethod branch unnecessary */
        break;
      case OP_EQI: case OP_TEST: {
        int condition, immediate = GETARG_sB(ins);
        if (op == OP_TEST) condition = !l_isfalse(ra);
        else if (ttisinteger(ra)) condition = ivalue(ra) == immediate;
        else condition = ttisfloat(ra) && luai_numeq(fltvalue(ra), cast_num(immediate));
        if (condition == GETARG_k(ins)) pc += GETARG_sJ(p->code[pc]);
        pc++;
        break;
      }
      default: lua_assert(0); return -1;
    }
  }
  return -1;
}

l_sinline lua_Integer affineresult (const Proto *p, lua_Integer value, int scale) {
  return intop(+, intop(*, value, scale), p->scalar.bias);
}

static SCALAR_ENTRY int guardedscalar (lua_State *L, StkId args, const Proto *p,
                                       TValue *result, unsigned *ticks) {
  if (p->scalar_scale == 0 && p->scalar.mod_test != 0 && ttisinteger(s2v(args))) {
    uint32_t test = p->scalar.mod_test;
    lua_Unsigned remainder = l_castS2U(ivalue(s2v(args))) &
                             (test & LUA_SCALAR_MOD_MASK);
    int equal = remainder == ((test & ~LUA_SCALAR_MOD_MATCH) >> LUA_SCALAR_MOD_SHIFT);
    if (equal != ((test & LUA_SCALAR_MOD_MATCH) != 0)) return -1;
    setobj(L, result, s2v(args));
    *ticks = LUA_SCALAR_MOD_TICKS;
    return 1;
  }
  return interpretscalar(L, args, p, result, ticks);
}

static int __attribute__((noinline)) scalarbody (lua_State *L, StkId args,
                                                 const Proto *p, TValue *result,
                                                 unsigned *ticks) {
  int scale = p->scalar_scale;
  if (scale != 0 && ttisinteger(s2v(args))) {
    setivalue(result, affineresult(p, ivalue(s2v(args)), scale));
    return 1;
  }
  return guardedscalar(L, args, p, result, ticks);
}

/* A one-instruction return can read its operand without a scratch frame. */
l_sinline int runscalar (lua_State *L, StkId args, const Proto *p,
                         TValue *scratch, const TValue **value,
                         unsigned *ticks) {
  *value = scratch;
  if (p->scalar_ticks == 1) {
    Instruction first = p->code[0];
    if (GET_OPCODE(first) == OP_RETURN0) return 0;
    *value = s2v(args + GETARG_A(first));
    return 1;
  }
  return scalarbody(L, args, p, scratch, ticks);
}

l_sinline void scalarresults (lua_State *L, StkId func, const TValue *value,
                               int count, int wanted, unsigned ticks) {
  int i;
  if (wanted == LUA_MULTRET) wanted = count;
  if (wanted > 0 && count != 0) { setobj2s(L, func, value); }
  for (i = count; i < wanted; i++) setnilvalue2s(func + i);
  L->top.p = func + wanted;
  L->poll_remaining -= ticks;
}

int luaD_tryscalarlua (lua_State *L, StkId func, const Proto *p,
                       int nargs, int wanted) {
  CallInfo *caller = L->ci;
  TValue result;
  const TValue *value;
  unsigned ticks = p->scalar_ticks;
  int count;
  lua_assert(ticks != 0 && isLuacode(caller));
  if (nargs < p->numparams || L->poll_remaining <= ticks || caller->next == NULL ||
      L->stack_last.p - (func + nargs + 1) <= p->maxstacksize ||
      caller->u.l.trap || gethookmask(L) || L->policy != NULL ||
      luaTK_hasstops(L) || capturesfrom(L, func)) return 0;
  count = runscalar(L, func + 1, p, &result, &value, &ticks);
  if (count < 0 || gethookmask(L) || caller->u.l.trap || luaTK_hasstops(L))
    return 0;
  scalarresults(L, func, value, count, wanted, ticks);
  return 1;
}

#if LUA_PORTABLE_INTEGER_LOOPS
int luaD_trycapturelua (lua_State *L, StkId func, LClosure *closure,
                        int nargs, int wanted) {
  const Proto *p = closure->p;
  const unsigned ticks = 4;
  if (nargs < p->numparams || L->poll_remaining <= ticks ||
      L->ci->u.l.trap || gethookmask(L) || L->policy != NULL ||
      luaTK_hasstops(L) || luaC_tracing(L) || capturesfrom(L, func))
    return 0;
  if (!luaJ_captureadd(L, func + 1, closure)) return 0;
  scalarresults(L, func, NULL, 0, wanted, ticks);
  return 1;
}
#endif

/* No arguments move and no protection record is needed until the function
** takes a path that can call, raise or yield. */
static int scalarprotected (lua_State *L, StkId func, int nargs, int handler,
                             TValue *values, unsigned *ticks) {
  StkId callee = func + 1;
  const Proto *p;
  const TValue *value;
  unsigned work;
  int count;
  if ((handler && (nargs < 2 || !ttisfunction(s2v(callee + 1)))) ||
      !ttisLclosure(s2v(callee)) || L->policy != NULL || luaTK_hasstops(L) ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1)
    return -1;
  p = clLvalue(s2v(callee))->p;
  work = p->scalar_ticks;
  if (work == 0 || L->poll_remaining <= work ||
      nargs - (1 + handler) < p->numparams ||
      L->ci->next == NULL || L->ci->next->next == NULL ||
      L->stack_last.p - (callee + nargs + 1 + handler) <=
          (p->maxstacksize > LUA_MINSTACK ? p->maxstacksize : LUA_MINSTACK))
    return -1;
  count = runscalar(L, callee + 1 + handler, p, values + 1, &value, &work);
  if (count < 0) return -1;
  setbtvalue(values);
  if (count != 0 && value != values + 1) setobj(L, values + 1, value);
  *ticks = work;
  return count + 1;
}

static int tryvmprotected (lua_State *L, StkId func, unsigned status,
                            int handler) {
  CallInfo *caller = L->ci;
  StkId top = L->top.p;
  int nargs = cast_int(top - func) - 1;
  int n;
  unsigned ticks;
  TValue values[2];
  if (!isLuacode(caller) || gethookmask(L) || capturesfrom(L, func) ||
      nargs < 1 + handler ||
      (handler && !ttisfunction(s2v(func + 2))) || caller->next == NULL ||
      L->stack_last.p - top <= LUA_MINSTACK || luaW_ownsheap(L))
    return -1;
  n = scalarprotected(L, func, nargs, handler, values, &ticks);
  if (n >= 0) {
    int i, wanted = get_nresults(status);
    if (l_unlikely(gethookmask(L))) return -1;
    if (wanted == LUA_MULTRET) wanted = n;
    for (i = 0; i < n && i < wanted; i++) setobj2s(L, func + i, values + i);
    for (; i < wanted; i++) setnilvalue2s(func + i);
    L->top.p = func + wanted;
    L->poll_remaining -= ticks;
    checkreturn(L);
    return n;
  }
  /* Keep the logical frame for debug inspection, errors and yields.
  ** Interpreter admission already owns the stack for the builtin body. */
  luaD_initframe(L, caller->next, func, CIST_C | status, top + LUA_MINSTACK);
  n = luaB_protectedowned(L, handler);
  luaD_poscall(L, L->ci, n);
  return n;
}

l_sinline LUA_ARM_INLINE int scalarcallready (lua_State *L, const CallInfo *ci,
    StkId func, StkId top, const Proto *p, NativeStackContext *context) {
  return L->poll_remaining > p->scalar_ticks && !gethookmask(L) &&
    L->errorJmp != NULL && L->errorJmp->context == context && !isLua(ci) &&
    (L->openupval == NULL || L->openupval->level < savestack(L, func)) &&
    ci->next != NULL && L->stack_last.p - top > p->maxstacksize &&
    getCcalls(L) < LUAI_MAXCCALLS - 1 &&
    context->limit != 0 && luaD_nativeposition() > context->limit;
}

#if LUA_CARRIER_INTEGER_CALLBACKS
/* The current carrier can return a guarded integer result with a short stack
** claim. The ordinary entry handles other bodies, policy and hooks. */
luaAT_entry(SCALAR_ENTRY, int, luaD_tryintegercallback,
            (lua_State *L, NativeStackContext *context), (L, context)) {
  const Proto *p;
  StkId top, func;
  lua_Integer value;
  unsigned ticks;
  int scale;
  lua_assert(context->api_region == NULL);
  if (!luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) return 0;
  top = L->top.p;
  api_checkpop(L, 2);
  func = top - 2;
  if (!ttisLclosure(s2v(func)) || !ttisinteger(s2v(func + 1))) goto fail;
  p = clLvalue(s2v(func))->p;
  scale = p->scalar_scale;
  if (scale == 0 || p->numparams > 1 ||
      !scalarcallready(L, L->ci, func, top, p, context) ||
      L->policy != NULL || luaX_contextpolicy(context) != NULL) goto fail;
  api_check(L, L->status == LUA_OK, "cannot do calls on non-normal thread");
  api_checkresults(L, 1, 1);
  ticks = p->scalar_ticks;
  value = affineresult(p, ivalue(s2v(func + 1)), scale);
  if (l_unlikely(gethookmask(L)) || luaTK_hasstops(L)) goto fail;
  luaX_invalidatearguments(&L->stack_gate);
  setivalue(s2v(func), value);
  L->top.p = func + 1;
  L->poll_remaining -= ticks;
  luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
  return 1;
 fail:
  luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
  return 0;
}
#endif

#if !defined(HARDSTACKTESTS)
/* Share one protected call and native admission across a bounded run of
** private light C finalizers. Reacquire the stack and validate the next
** method before replacing the frame. Never hold a storage ticket across
** a foreign call. */
SCALAR_ENTRY void luaD_callfinalizers (lua_State *L, LuaNativeRoot *root) {
  LuaCallScope call;
  StkId func = entercall(L, L->top.p - 2, nyci);
  lua_CFunction method = fvalue(s2v(func));
  CallInfo *ci = begincframe(L, func, 1, 0, &call);
  LuaExecution *execution = call.context->execution;
  /* Periodically return through normal scheduler admission even when
  ** every callback leaves a reusable frame. */
  unsigned hint = 0;
  int n, remaining = 32;
  luaQ_entercall(L, &call);
  for (;;) {
    n = (*method)(L);
    if (--remaining == 0 ||
        (execution && (!execution->scheduler || execution->native_depth != 1)) ||
        !luaX_trysharedaccess(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                                 LUA_WORLD_ARM_TRACE)) break;
    lua_assert(L->ci == ci);
    api_checknelems(L, n);
    func = ci->func.p;
    luaX_invalidatearguments(&L->stack_gate);
    if (ci->callstatus != (CIST_C | 1) || capturesfrom(L, func) ||
        L->wake_head || luaW_ownsheap(L) ||
        luaX_contextpolicy(call.context) ||
        (execution && __atomic_load_n(&execution->scheduler->reentry_waiting,
                                     __ATOMIC_ACQUIRE)) ||
        (method = luaC_nextfinalizer(L, root, &hint, func)) == NULL) {
      luaX_leavesharedread(L);
      break;
    }
    luaD_initframe(L, ci, func, CIST_C | 1, L->top.p + LUA_MINSTACK);
    luaW_publishnativearguments(L, func);
    luaX_leavesharedread(L);
  }
  luaQ_leavecall(L, &call);
  api_checknelems(L, n);
  luaD_poscall(L, L->ci, n);
  L->nCcalls -= nyci;
}
#endif

#undef SCALAR_ENTRY

/* Until the result is committed, the ordinary call can restart with its
** stack untouched. */
luaAT_entry(, int, luaD_tryscalarcall,
            (lua_State *L, StkId func, const Proto *p, int nargs,
             int wanted, NativeStackContext *context), (L, func, p, nargs, wanted, context)) {
  const LuaPolicy *policy;
  TValue result;
  const TValue *value;
  unsigned ticks = p->scalar_ticks;
  int count;
  lua_assert(p->scalar_ticks != 0);
  if (nargs < p->numparams ||
      !scalarcallready(L, L->ci, func, L->top.p, p, context))
    return 0;
  /* Reentry with full admission would apply the invocation's policy. */
  policy = luaX_contextpolicy(context);
  if (policy != L->policy) {
    if (policy != NULL && policy->global == G(L)) return 0;
    if (policy == NULL && context->execution != NULL &&
        context->execution->empty_policy == G(L))
      return 0;
  }
  count = runscalar(L, func + 1, p, &result, &value, &ticks);
  if (count < 0) return 0;
  policy = L->policy;
  if (gethookmask(L) ||
      (policy != NULL &&
       (__atomic_load_n(&policy->hookmask, __ATOMIC_ACQUIRE) != 0 ||
        luaCP_exhausted(L))) ||
      (luaTK_hasstops(L) && luaTK_pendingon(L, context->execution) != NULL))
    return 0;
  scalarresults(L, func, value, count, wanted, ticks);
  return 1;
}

