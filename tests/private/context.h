#ifndef LUTHR_TEST_CONTEXT_H
#define LUTHR_TEST_CONTEXT_H

#include <lcontext.h>

static inline int test_fiber_create(LuaFiber *fiber, void (*entry)(void *),
                                    void *argument) {
  return luaCT_create(fiber, (LuaFiberStack){0}, entry, argument);
}

static inline void test_fiber_destroy(LuaFiber *fiber) {
  luaCT_unmap(luaCT_release(fiber));
}

int test_register_pause(LuaFiber *);

#endif
