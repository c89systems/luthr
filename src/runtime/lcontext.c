/* Retained runtime stack transitions. See lua.h for license. */
#define _GNU_SOURCE
#define LUA_CORE
#include "lcontext.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(LUA_USE_VALGRIND)
#include <memcheck.h>
#endif
#if defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif

#if defined(__x86_64__)
_Static_assert(offsetof(LuaContext, rsp) == 0, "rsp offset");
_Static_assert(offsetof(LuaContext, rbx) == 8, "rbx offset");
_Static_assert(offsetof(LuaContext, rbp) == 16, "rbp offset");
_Static_assert(offsetof(LuaContext, r12) == 24, "r12 offset");
_Static_assert(offsetof(LuaContext, r13) == 32, "r13 offset");
_Static_assert(offsetof(LuaContext, r14) == 40, "r14 offset");
_Static_assert(offsetof(LuaContext, r15) == 48, "r15 offset");
_Static_assert(offsetof(LuaContext, mxcsr) == 56, "mxcsr offset");
_Static_assert(offsetof(LuaContext, control) == 60, "x87 offset");
#elif defined(__aarch64__)
_Static_assert(offsetof(LuaContext, x19) == 0 &&
               offsetof(LuaContext, fp) == 80 &&
               offsetof(LuaContext, lr) == 88 &&
               offsetof(LuaContext, sp) == 96 &&
               offsetof(LuaContext, fpcr) == 104 &&
               offsetof(LuaContext, d8_d15) == 112 &&
               offsetof(LuaContext, fpsr) == 176, "AAPCS64 context layout");
#elif defined(__arm__)
_Static_assert(offsetof(LuaContext, r4_r11) == 0 &&
               offsetof(LuaContext, sp) == 32 &&
               offsetof(LuaContext, lr) == 36 &&
               offsetof(LuaContext, d8_d15) == 40 &&
               offsetof(LuaContext, fpscr) == 104, "AAPCS32 context layout");
#endif

enum { STACK_BYTES = 128U * 1024U };

size_t luaCT_stackstride (void) {
  long page = sysconf(_SC_PAGESIZE);
  return page > 0 && STACK_BYTES % page == 0 ? STACK_BYTES + 2U * (size_t)page : 0;
}

/* Keep a guard page on each side of every stack, including at the boundary
 * between two neighbours. Issue nothing until the whole batch is protected.
 * Each issued range can then be released independently. */
static int mapstacks(LuaStackReserve *reserve, unsigned count) {
  size_t stride = luaCT_stackstride(), bytes, page;
  char *mapping;
  if (stride == 0) return EINVAL;
  page = (stride - STACK_BYTES) / 2;
  bytes = count * stride;
  mapping = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED)
    return errno;
  for (unsigned i = 0; i < count; ++i) {
    char *base = mapping + i * stride + page;
    if (mprotect(base, STACK_BYTES, PROT_READ | PROT_WRITE) != 0) {
      int error = errno;
      if (munmap(mapping, bytes) != 0)
        abort();
      return error;
    }
  }
  reserve->next = mapping;
  reserve->stride = stride;
  __atomic_store_n(&reserve->remaining, count, __ATOMIC_RELAXED);
  return 0;
}

static LuaFiberStack takestack(LuaStackReserve *reserve) {
  LuaFiberStack stack;
  stack.mapping = reserve->next;
  stack.mapping_size = reserve->stride;
  stack.base = reserve->next + (reserve->stride - STACK_BYTES) / 2;
  stack.size = STACK_BYTES;
  reserve->next += reserve->stride;
  __atomic_store_n(&reserve->remaining, reserve->remaining - 1,
                   __ATOMIC_RELAXED);
  return stack;
}

LuaFiberStack luaCT_takestack(LuaStackReserve *reserve) {
  if (reserve->remaining == 0 &&
      (reserve->unavailable || mapstacks(reserve, LUA_FIBER_STACK_BATCH) != 0)) {
    reserve->unavailable = 1;
    return (LuaFiberStack){0}; /* retry with one stack in luaCT_create */
  }
  return takestack(reserve);
}

void luaCT_freereserve(LuaStackReserve *reserve) {
  if (reserve->remaining != 0 &&
      munmap(reserve->next, reserve->remaining * reserve->stride) != 0)
    abort();
  *reserve = (LuaStackReserve){0};
}

int luaCT_create(LuaFiber *fiber, LuaFiberStack stack, void (*entry)(void *),
                 void *argument) {
  if (stack.mapping == NULL) {
    LuaStackReserve single = {0};
    int status = mapstacks(&single, 1);
    if (status != 0) return status;
    stack = takestack(&single);
  }
  /* A mapping can outlive several tasks. Each entry starts with its own
   * registers, native-stack metadata and sanitizer identity. */
  fiber->context = (LuaContext){0};
  fiber->caller = NULL;
  fiber->native = (NativeStackContext){0};
  fiber->execution = (LuaExecution){0};
  fiber->valgrind_stack = 0;
  fiber->stack = stack;
  fiber->entry = entry;
  fiber->argument = argument;
  fiber->native.limit = (uintptr_t)stack.base + 32768U;
  fiber->native.execution = &fiber->execution;
#if defined(LUA_USE_VALGRIND)
  if (RUNNING_ON_VALGRIND) {
    VALGRIND_MAKE_MEM_UNDEFINED(stack.base, stack.size);
    fiber->valgrind_stack =
        VALGRIND_STACK_REGISTER(stack.base, stack.base + stack.size);
  }
#endif
#if defined(__SANITIZE_THREAD__)
  fiber->sanitizer_context = __tsan_create_fiber(0);
  fiber->sanitizer_caller = NULL;
#endif
#if defined(__x86_64__)
  uintptr_t *start = (uintptr_t *)(stack.base + stack.size - 16U);
  start[0] = (uintptr_t)luaCT_boot;
  start[1] = 0; /* bootstrap never returns */
  fiber->context.rsp = (uintptr_t)start;
  fiber->context.r12 = (uintptr_t)fiber;
  __asm__ volatile("stmxcsr %0" : "=m"(fiber->context.mxcsr));
  __asm__ volatile("fnstcw %0" : "=m"(fiber->context.control));
#elif defined(__aarch64__)
  uintptr_t *start = (uintptr_t *)(stack.base + stack.size - 16U);
  start[0] = start[1] = 0; /* root frame record */
  fiber->context.sp = fiber->context.fp = (uintptr_t)start;
  fiber->context.lr = (uintptr_t)luaCT_boot;
  fiber->context.x19 = (uintptr_t)fiber;
  __asm__ volatile("mrs %0, fpcr" : "=r"(fiber->context.fpcr));
  __asm__ volatile("mrs %0, fpsr" : "=r"(fiber->context.fpsr));
#elif defined(__arm__)
  fiber->context.sp = (uintptr_t)(stack.base + stack.size);
  fiber->context.lr = (uintptr_t)luaCT_boot;
  fiber->context.r4_r11[0] = (uintptr_t)fiber;
  __asm__ volatile("vmrs %0, fpscr" : "=r"(fiber->context.fpscr));
#endif
  return 0;
}

LuaFiberStack luaCT_release(LuaFiber *fiber) {
  LuaFiberStack stack = fiber->stack;
  if (fiber->native.coroutine_scopes != NULL || fiber->native.file_leases != NULL ||
      fiber->native.warning_scopes != NULL)
    abort();
#if defined(LUA_USE_VALGRIND)
  if (RUNNING_ON_VALGRIND) {
    VALGRIND_STACK_DEREGISTER(fiber->valgrind_stack);
    VALGRIND_MAKE_MEM_NOACCESS(stack.base, stack.size);
  }
#endif
#if defined(__SANITIZE_THREAD__)
  __tsan_destroy_fiber(fiber->sanitizer_context);
#endif
  fiber->stack = (LuaFiberStack){0};
  return stack;
}

void luaCT_unmap(LuaFiberStack stack) {
  if (munmap(stack.mapping, stack.mapping_size) != 0)
    abort();
}

void luaCT_resume(LuaFiber *fiber, LuaContext *caller) {
  NativeStackContext *previous;
  fiber->caller = caller;
  previous = luaE_setnativestackcontext(&fiber->native);
#if defined(__SANITIZE_THREAD__)
  fiber->sanitizer_caller = __tsan_get_current_fiber();
  /* The physical stack transfer is synchronous: preserve the caller's
   * program order as well as the scheduler's cross-carrier publication. */
  __tsan_switch_to_fiber(fiber->sanitizer_context, 0);
#endif
  luaCT_switch(caller, &fiber->context);
  (void)luaE_setnativestackcontext(previous);
}

/* Transfer the return route as well as the execution context. The next
 * pause returns directly to the carrier, regardless of chain length. */
void luaCT_transfer(LuaFiber *from, LuaFiber *to) {
  to->caller = from->caller;
  (void)luaE_setnativestackcontext(&to->native);
#if defined(__SANITIZE_THREAD__)
  to->sanitizer_caller = from->sanitizer_caller;
  __tsan_switch_to_fiber(to->sanitizer_context, 0);
#endif
  luaCT_switch(&from->context, &to->context);
}

void luaCT_pause(LuaFiber *fiber) {
  /* No carrier/TLS address may be used after returning on another carrier. */
#if defined(__SANITIZE_THREAD__)
  __tsan_switch_to_fiber(fiber->sanitizer_caller, 0);
#endif
  luaCT_switch(&fiber->context, fiber->caller);
}

void luaCT_entry(LuaFiber *fiber) {
  fiber->entry(fiber->argument);
  abort();
}
