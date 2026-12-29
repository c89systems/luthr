/* The first coroutine stack and frames live in its object allocation. */
#ifndef serial_stack_h
#define serial_stack_h
#include "lstate.h"
#include "serial_heap.h"

enum { SERIAL_INLINE_FRAMES = 2, SERIAL_INLINE_STACK = 32 };

typedef struct SerialThread {
  LX thread;
  CallInfo frames[SERIAL_INLINE_FRAMES];
  StackValue stack[SERIAL_INLINE_STACK + EXTRA_STACK];
} SerialThread;

typedef struct SerialGlobal {
  global_State base;
  unsigned native_pages;
  SerialHeap heap;
} SerialGlobal;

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
