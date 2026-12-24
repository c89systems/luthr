#ifndef LUTHR_TEST_WORKER_STACK_H
#define LUTHR_TEST_WORKER_STACK_H

#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#define WORKER_STACK_BYTES (128UL * 1024)

/* Inspect the running thread, including any enlargement by a stack cache.
 * musl rounds the mapping containing stack and TLS up to a page, then
 * reports the space left below TLS. Check the nominal default separately. */
static int worker_stack_matches(size_t expected, void **base) {
  pthread_attr_t attributes;
  long page = sysconf(_SC_PAGESIZE);
  size_t size = 0, guard = 0, slack = 0;
  int status;
  if (page <= 0 || pthread_getattr_np(pthread_self(), &attributes) != 0)
    return 0;
  status = pthread_attr_getstack(&attributes, base, &size);
  status |= pthread_attr_getguardsize(&attributes, &guard);
  status |= pthread_attr_destroy(&attributes);
#ifndef __GLIBC__
  slack = (size_t)page - 1;
#endif
  if (status || size < expected || size - expected > slack ||
      guard < (size_t)page) {
    fprintf(stderr, "worker stack %lu bytes, expected %lu..%lu, guard %lu\n",
            (unsigned long)size, (unsigned long)expected,
            (unsigned long)(expected + slack), (unsigned long)guard);
    return 0;
  }
  return 1;
}

#endif
