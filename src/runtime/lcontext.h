/* Retained runtime stacks. See lua.h for license. */
#ifndef lcontext_h
#define lcontext_h

#include "lstate.h"

typedef struct LuaContext {
#if defined(__x86_64__)
  uintptr_t rsp, rbx, rbp, r12, r13, r14, r15;
  unsigned mxcsr;
  unsigned short control;
#elif defined(__aarch64__)
  uintptr_t x19, x20, x21, x22, x23, x24, x25, x26, x27, x28, fp, lr, sp;
  uint64_t fpcr, d8_d15[8], fpsr;
#elif defined(__arm__) && defined(__ARM_PCS_VFP)
  uintptr_t r4_r11[8], sp, lr;
  uint64_t d8_d15[8];
  uint32_t fpscr;
#else
#error Unsupported Luthr context ABI
#endif
} LuaContext;

typedef struct LuaFiberStack {
  void *mapping;
  size_t mapping_size;
  char *base;
  size_t size;
} LuaFiberStack;

/* A scheduler owns the unissued suffix of a guarded mapping. */
typedef struct LuaStackReserve {
  char *next;
  size_t stride;
  unsigned remaining;  /* mapping owner writes, idle reclaimer samples */
  int unavailable;
} LuaStackReserve;

typedef struct LuaFiber {
  LuaContext context;
  LuaContext *caller;
  NativeStackContext native;
  LuaExecution execution;
  LuaFiberStack stack;
  unsigned valgrind_stack;
  void (*entry)(void *);
  void *argument;
#if defined(__SANITIZE_THREAD__)
  void *sanitizer_context;
  void *sanitizer_caller;
#endif
} LuaFiber;

enum { LUA_FIBER_STACK_BATCH = 16 };
LUAI_FUNC size_t luaCT_stackstride (void);
LUAI_FUNC int luaCT_create (LuaFiber *, LuaFiberStack, void (*)(void *), void *);
LUAI_FUNC LuaFiberStack luaCT_takestack (LuaStackReserve *);
LUAI_FUNC void luaCT_freereserve (LuaStackReserve *);
LUAI_FUNC LuaFiberStack luaCT_release (LuaFiber *);
LUAI_FUNC void luaCT_unmap (LuaFiberStack);
LUAI_FUNC void luaCT_resume (LuaFiber *, LuaContext *);
LUAI_FUNC void luaCT_transfer (LuaFiber *, LuaFiber *);
LUAI_FUNC void luaCT_pause (LuaFiber *);
LUAI_FUNC void luaCT_switch (LuaContext *, const LuaContext *);
LUAI_FUNC void luaCT_boot (void);
LUAI_FUNC l_noret luaCT_entry (LuaFiber *);
#if defined(__APPLE__)
LUAI_FUNC int luaCT_saveerror (LuaContext *) __attribute__((returns_twice));
LUAI_FUNC l_noret luaCT_throwerror (const LuaContext *);
#endif

#endif
