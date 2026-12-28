#ifndef LUTHR_TEST_MOVING_ALLOCATOR_H
#define LUTHR_TEST_MOVING_ALLOCATOR_H

#include <luthr/lua_runtime.h>
#include <stdlib.h>
#include <string.h>

/* Zero initialization permits all requests. Under denial, count every
 * non-free request but reject only growth after the allowance runs out. */
struct moving_allocator {
  size_t live, peak, limit;
  size_t large_size;
  unsigned large_requests;
  unsigned remaining, failures, attempts;
  int deny;
};

static void *moving_realloc(void *context, void *old, size_t old_size,
                            size_t size) {
  struct moving_allocator *alloc = context;
  if (old == NULL)
    old_size = 0; /* Lua can pass a type tag for a new allocation. */
  if (size == 0) {
    alloc->live -= old_size;
    free(old);
    return NULL;
  }
  if (alloc->deny)
    alloc->attempts++;
  if (alloc->large_size && size >= alloc->large_size && size > old_size)
    alloc->large_requests++;
  if ((alloc->limit &&
       (size > alloc->limit || alloc->live - old_size > alloc->limit - size)) ||
      (alloc->deny && size > old_size && alloc->remaining == 0)) {
    alloc->failures++;
    return NULL;
  }
  if (alloc->deny && size > old_size)
    alloc->remaining--;

  /* Always relocate, including on shrink, to expose stale borrowers. */
  void *memory = malloc(size);
  if (memory == NULL)
    return NULL;
  if (old != NULL) {
    memcpy(memory, old, old_size < size ? old_size : size);
    free(old);
  }
  alloc->live = alloc->live - old_size + size;
  if (alloc->live > alloc->peak)
    alloc->peak = alloc->live;
  return memory;
}

static void *moving_alloc(void *context, size_t size) {
  return moving_realloc(context, NULL, 0, size);
}

static void moving_free(void *context, void *memory, size_t size) {
  (void)moving_realloc(context, memory, size, 0);
}

static inline luthr_lua_runtime_allocator_config
moving_config(struct moving_allocator *alloc) {
  luthr_lua_runtime_allocator_config config = {0};
  config.user = alloc;
  config.alloc_fn = moving_alloc;
  config.realloc_fn = moving_realloc;
  config.free_fn = moving_free;
  return config;
}

#endif
