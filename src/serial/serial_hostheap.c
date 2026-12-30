#define LUA_CORE

#include "lprefix.h"

#include <stdint.h>
#include <string.h>

#include "lauxlib.h"
#include "serial_stack.h"

enum { HOST_HEAP_MIN_LIVE = 32 * 1024 };

typedef union HostPage HostPage;

typedef union HostBlock {
  struct {
    HostPage *page;
    unsigned capacity;
  } allocation;
  LUAI_MAXALIGN;
} HostBlock;

union HostPage {
  struct {
    unsigned used;
    unsigned live;
    unsigned tag;
  } slots;
  LUAI_MAXALIGN;
};

struct SerialHostHeap {
  HostPage *current[LUA_TOTALTYPES];
  unsigned pages;
};

_Static_assert(sizeof(HostPage) % sizeof(HostBlock) == 0,
               "the first slot must preserve allocation alignment");

/* Each allocator tag has one active page. Allocations of that tag can
 * share a page regardless of size. Their addresses stay fixed until free. */
static HostPage *newpage(SerialHeap *heap, unsigned tag) {
  SerialHostHeap *host = heap->host;
  if (host->pages >= SERIAL_HOST_PAGES)
    return NULL;
  HostPage *page =
      (*heap->allocator)(heap->allocator_data, NULL, tag, SERIAL_HEAP_PAGE);
  if (page == NULL)
    return NULL;
  page->slots.used = sizeof(HostPage);
  page->slots.live = 0;
  page->slots.tag = tag;
  ++host->pages;
  host->current[tag] = page;
  return page;
}

static unsigned padded(size_t size) {
  return cast_uint((size + sizeof(HostBlock) - 1) / sizeof(HostBlock)) *
         sizeof(HostBlock);
}

static void *newblock(global_State *g, SerialHeap *heap, size_t size,
                      size_t tag) {
  if (size <= SERIAL_MAX_POOLED && tag < LUA_TOTALTYPES) {
    SerialHostHeap *host = heap->host;
    if (host == NULL && gettotalbytes(g) >= HOST_HEAP_MIN_LIVE) {
      host = (*heap->allocator)(heap->allocator_data, NULL, 0, sizeof(*host));
      if (host != NULL) {
        memset(host, 0, sizeof(*host));
        heap->host = host;
      }
    }
    if (host != NULL) {
      unsigned capacity = padded(size);
      unsigned bytes = sizeof(HostBlock) + capacity;
      HostPage *page = host->current[tag];
      if (page == NULL || bytes > SERIAL_HEAP_PAGE - page->slots.used)
        page = newpage(heap, cast_uint(tag));
      if (page != NULL) {
        HostBlock *slot = (HostBlock *)((char *)page + page->slots.used);
        page->slots.used += bytes;
        ++page->slots.live;
        slot->allocation.page = page;
        slot->allocation.capacity = capacity;
        return slot + 1;
      }
    }
  }
  HostBlock *raw =
      (*heap->allocator)(heap->allocator_data, NULL, tag, size + sizeof(*raw));
  if (raw == NULL)
    return NULL;
  raw->allocation.page = NULL;
  return raw + 1;
}

static void freeslot(SerialHeap *heap, HostPage *page) {
  if (--page->slots.live != 0)
    return;
  SerialHostHeap *host = heap->host;
  unsigned tag = page->slots.tag;
  if (host->current[tag] == page)
    host->current[tag] = NULL;
  --host->pages;
  (*heap->allocator)(heap->allocator_data, page, SERIAL_HEAP_PAGE, 0);
}

/* Grow the last slot in a page without copying, when it still fits. */
static int growtail(HostPage *page, HostBlock *slot, size_t size) {
  unsigned capacity = slot->allocation.capacity;
  if (size > SERIAL_MAX_POOLED ||
      (char *)(slot + 1) + capacity != (char *)page + page->slots.used)
    return 0;
  unsigned bigger = padded(size);
  if (bigger - capacity > SERIAL_HEAP_PAGE - page->slots.used)
    return 0;
  page->slots.used += bigger - capacity;
  slot->allocation.capacity = bigger;
  return 1;
}

static void *serialhost_alloc(void *data, void *block, size_t oldsize,
                              size_t newsize) {
  global_State *g = data;
  SerialHeap *heap = &cast(SerialGlobal *, g)->heap;
  if (block == NULL && newsize == 0)
    return (*heap->allocator)(heap->allocator_data, NULL, oldsize, newsize);
  if (newsize > SIZE_MAX - sizeof(HostBlock))
    return NULL;
  if (block == NULL)
    return newblock(g, heap, newsize, oldsize);

  HostBlock *raw = (HostBlock *)block - 1;
  HostPage *page = raw->allocation.page;
  if (page == NULL) {
    size_t bytes = newsize == 0 ? 0 : newsize + sizeof(*raw);
    raw = (*heap->allocator)(heap->allocator_data, raw, oldsize + sizeof(*raw),
                             bytes);
    return raw != NULL ? raw + 1 : NULL;
  }
  if (newsize == 0) {
    freeslot(heap, page);
    return NULL;
  }
  if (newsize <= raw->allocation.capacity || growtail(page, raw, newsize))
    return block;

  void *grown = newblock(g, heap, newsize, page->slots.tag);
  if (grown == NULL)
    return NULL;
  memcpy(grown, block, oldsize);
  freeslot(heap, page);
  return grown;
}

void serialheap_allocator(global_State *g, SerialHeap *heap, lua_Alloc alloc,
                          void *data) {
  heap->allocator = alloc;
  heap->allocator_data = data;
  g->frealloc = heap->host_allocations ? serialhost_alloc : alloc;
  g->ud = heap->host_allocations ? (void *)g : data;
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
  SerialHostHeap *host = heap->host;
  if (host != NULL) {
    lua_assert(host->pages == 0);
    (*heap->allocator)(heap->allocator_data, host, sizeof(*host), 0);
  }
}
