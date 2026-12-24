#include "bounded.h"
#include <memory>

static void run_host() {
  budget heap{};
  {
    std::unique_ptr<State, decltype(&api(close))> vm(
        api(newstate)(bounded_alloc, &heap, 0), api(close));
    exercise(vm.get(), &heap);
  }
  check(heap.live == 0);
}

int main() { check_hosts(); }
