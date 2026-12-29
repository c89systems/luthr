#define LUA_CORE

#include "lprefix.h"

#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "serial_heap.h"

void serialheap_allocator(global_State *g, SerialHeap *heap, lua_Alloc alloc,
                          void *data) {
  heap->allocator = alloc;
  heap->allocator_data = data;
  g->frealloc = heap->host_allocations ? serialhost_alloc : alloc;
  g->ud = heap->host_allocations ? (void *)g : data;
#if defined(EMERGENCYGCTESTS)
  heap->enabled = 0;
#else
  heap->enabled =
      SERIAL_HEAP_BYTES != 0 && alloc == luaL_alloc && !heap->host_allocations;
#endif
}

void serialheap_init(global_State *g, SerialHeap *heap, lua_Alloc alloc,
                     void *data) {
  memset(heap, 0, sizeof(*heap));
#if !defined(EMERGENCYGCTESTS)
  heap->host_allocations = SERIAL_HOST_PAGES != 0 && alloc != luaL_alloc;
#endif
  serialheap_allocator(g, heap, alloc, data);
}

void serialheap_close(SerialHeap *heap) {
  serialhost_close(heap);
  free(heap->base);
}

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
