#include "bounded.h"

static void run_host(void) {
  struct budget budget = {0, 0};
  State *L = api(newstate)(bounded_alloc, &budget, 0);
  exercise(L, &budget);
  api(close)(L);
  check(budget.live == 0);
}

int main(void) {
  check_hosts();
  return 0;
}
