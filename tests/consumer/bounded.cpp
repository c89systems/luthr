#include "bounded.h"
#include <memory>

int main() {
  budget heap{};
  {
    std::unique_ptr<State, decltype(&api(close))> vm(
        api(newstate)(bounded_alloc, &heap, 0), api(close));
    exercise(vm.get(), &heap);
  }
  check(heap.live == 0);
}
