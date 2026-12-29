#ifndef serial_heap_h
#define serial_heap_h

#include <stdint.h>

#include "lstate.h"

enum {
  SERIAL_HEAP_BINS = 16,
  SERIAL_HEAP_PAGE = 4096,
  SERIAL_HEAP_BYTES = SERIAL_ARENA_KIB * 1024
};

typedef struct SerialHeap {
  void *free_list[SERIAL_HEAP_BINS];
  char *base;
  unsigned used;
  int enabled;
} SerialHeap;

LUAI_FUNC void serialheap_init(SerialHeap *heap, lua_Alloc alloc);
LUAI_FUNC void serialheap_allocator(SerialHeap *heap, lua_Alloc alloc);
LUAI_FUNC void serialheap_close(SerialHeap *heap);
LUAI_FUNC void serialheap_refill(SerialHeap *heap, unsigned bin);

l_sinline unsigned serialheap_bin(size_t size) {
  if (size <= 256)
    return (size - 1) / 32;
  if (size <= 512)
    return 8 + (size - 257) / 64;
  return 12 + (size - 513) / 128;
}

l_sinline void *serialheap_take(SerialHeap *heap, size_t size) {
  if (!SERIAL_HEAP_BYTES || !heap->enabled || size > 1024)
    return NULL;
  unsigned bin = serialheap_bin(size);
  void *block = heap->free_list[bin];
  if (block == NULL) {
    serialheap_refill(heap, bin);
    block = heap->free_list[bin];
    if (block == NULL)
      return NULL;
  }
  heap->free_list[bin] = *(void **)block;
  return block;
}

l_sinline int serialheap_reclaim(SerialHeap *heap, void *block, size_t size) {
  if (SERIAL_HEAP_BYTES && heap->base != NULL &&
      (uintptr_t)block - (uintptr_t)heap->base < SERIAL_HEAP_BYTES) {
    unsigned bin = serialheap_bin(size);
    *(void **)block = heap->free_list[bin];
    heap->free_list[bin] = block;
    return 1;
  }
  return 0;
}

#endif
