#define LUA_CORE

#include "lprefix.h"

#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "serial_heap.h"

void serialheap_allocator(SerialHeap *heap, lua_Alloc alloc) {
#if defined(EMERGENCYGCTESTS)
  UNUSED(alloc);
  heap->enabled = 0;
#else
  heap->enabled = SERIAL_HEAP_BYTES != 0 && alloc == luaL_alloc;
#endif
}

void serialheap_init(SerialHeap *heap, lua_Alloc alloc) {
  memset(heap, 0, sizeof(*heap));
  serialheap_allocator(heap, alloc);
}

void serialheap_close(SerialHeap *heap) { free(heap->base); }

static unsigned bin_size(unsigned bin) {
  if (bin < 8)
    return (bin + 1) * 32;
  if (bin < 12)
    return 320 + (bin - 8) * 64;
  return 640 + (bin - 12) * 128;
}

/* A provisioned page keeps one size class for its lifetime. When all the
 * pages are assigned, empty lists fall through to the ordinary allocator. */
void serialheap_refill(SerialHeap *heap, unsigned bin) {
  if (heap->used >= SERIAL_HEAP_BYTES)
    return;
  if (heap->base == NULL) {
    heap->base = malloc(SERIAL_HEAP_BYTES);
    if (heap->base == NULL) {
      heap->used = SERIAL_HEAP_BYTES;
      return;
    }
  }
  char *page = heap->base + heap->used;
  heap->used += SERIAL_HEAP_PAGE;
  unsigned size = bin_size(bin);
  void *head = NULL;
  for (unsigned offset = 0; offset + size <= SERIAL_HEAP_PAGE; offset += size) {
    void **slot = (void **)(page + offset);
    *slot = head;
    head = slot;
  }
  heap->free_list[bin] = head;
}
