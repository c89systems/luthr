/* The first coroutine stack and frames live in its object allocation. */
#ifndef serial_stack_h
#define serial_stack_h
#include "lstate.h"
#include "serial_heap.h"
#include "serial_table.h"

enum { SERIAL_INLINE_FRAMES = 2, SERIAL_INLINE_STACK = 32 };

typedef struct SerialThread {
  LX thread;
  CallInfo frames[SERIAL_INLINE_FRAMES];
  StackValue stack[SERIAL_INLINE_STACK + EXTRA_STACK];
} SerialThread;

typedef struct SerialGlobal {
  global_State base;
  struct SerialLoadRoots *loading;
  unsigned native_pages;
  unsigned callback_bytes;
  SerialHeap heap;
#if SERIAL_DATE_LAYOUTS
  SerialRecordPlan date_record;
#endif
} SerialGlobal;

LUAI_FUNC void serialcheckcstack(lua_State *L);
LUAI_FUNC TStatus serialpcallc(lua_State *L, StkId func, int wanted,
                               lua_CFunction call);
LUAI_FUNC void serialcallfinalizer(lua_State *L);

l_sinline SerialThread *serialthread(lua_State *L) {
  return cast(SerialThread *, cast(lu_byte *, L) - offsetof(LX, l));
}

l_sinline StkId serialstack(lua_State *L) {
  return L == mainthread(G(L)) ? NULL : serialthread(L)->stack;
}

l_sinline int serialframe(lua_State *L, CallInfo *ci) {
  if (L == mainthread(G(L)))
    return 0;
  CallInfo *frames = serialthread(L)->frames;
  return ci == &frames[0] || ci == &frames[1];
}
#endif
