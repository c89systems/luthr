#ifndef serial_heap_h
#define serial_heap_h

#include "lstate.h"

enum {
  SERIAL_HEAP_PAGE = 4096,
  SERIAL_HOST_PAGES = SERIAL_HOST_HEAP_KIB / (SERIAL_HEAP_PAGE / 1024),
  SERIAL_MAX_POOLED = 1024
};

typedef struct SerialHostHeap SerialHostHeap;

typedef struct SerialHeap {
  SerialHostHeap *host;
  lua_Alloc allocator;
  void *allocator_data;
  int host_allocations;
} SerialHeap;

LUAI_FUNC void serialheap_init(global_State *g, SerialHeap *heap,
                               lua_Alloc alloc, void *data);
LUAI_FUNC void serialheap_allocator(global_State *g, SerialHeap *heap,
                                    lua_Alloc alloc, void *data);
LUAI_FUNC void serialheap_close(SerialHeap *heap);

#endif
