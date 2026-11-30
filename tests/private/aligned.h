#ifndef LUTHR_TEST_ALIGNED_H
#define LUTHR_TEST_ALIGNED_H

#include <stdlib.h>
#include <string.h>

static inline void *test_aligned_calloc(size_t alignment, size_t size) {
  void *memory;
  if (posix_memalign(&memory, alignment, size) != 0)
    return NULL;
  memset(memory, 0, size);
  return memory;
}

#endif
