#ifndef LUTHR_TEST_REQUIRE_H
#define LUTHR_TEST_REQUIRE_H

#include <stdio.h>
#include <stdlib.h>

/* Fixture checks and their side effects must run in Release builds too. */
#define require(condition)                                                     \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      abort();                                                                 \
    }                                                                          \
  } while (0)

#endif
