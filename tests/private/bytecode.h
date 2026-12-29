#ifndef LUTHR_TEST_BYTECODE_H
#define LUTHR_TEST_BYTECODE_H

#include "require.h"
#include <lua.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

struct test_chunk {
  char *bytes;
  size_t size;
  int ended;
  void *mapping;
};

static inline int write_chunk(lua_State *L, const void *bytes, size_t size,
                              void *context) {
  struct test_chunk *chunk = context;
  (void)L;
  require(!chunk->ended);
  if (bytes == NULL) {
    require(size == 0 && chunk->size != 0);
    chunk->ended = 1;
    return 0;
  }
  if (size != 0) {
    require(size <= SIZE_MAX - chunk->size);
    char *grown = realloc(chunk->bytes, chunk->size + size);
    if (grown == NULL)
      return 1;
    chunk->bytes = grown;
    memcpy(grown + chunk->size, bytes, size);
    chunk->size += size;
  }
  return 0;
}

/* Mode B borrows one contiguous image until the Lua state closes. */
static inline void map_chunk(struct test_chunk *chunk) {
  require(chunk->ended && chunk->mapping == NULL);
  chunk->mapping = mmap(NULL, chunk->size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  require(chunk->mapping != MAP_FAILED);
  memcpy(chunk->mapping, chunk->bytes, chunk->size);
  require(mprotect(chunk->mapping, chunk->size, PROT_READ) == 0);
}

struct chunk_reader {
  const char *next;
  size_t remaining, width;
};

static inline const char *read_chunk(lua_State *L, void *context,
                                     size_t *size) {
  struct chunk_reader *reader = context;
  const char *start = reader->next;
  (void)L;
  *size = reader->remaining < reader->width ? reader->remaining : reader->width;
  reader->next += *size;
  reader->remaining -= *size;
  return *size == 0 ? NULL : start;
}

static inline void load_chunk(lua_State *L, const struct test_chunk *chunk,
                              const char *name) {
  int fixed = chunk->mapping != NULL;
  struct chunk_reader reader = {fixed ? chunk->mapping : chunk->bytes,
                                chunk->size, fixed ? chunk->size : 7};
  require(chunk->ended);
  require(lua_load(L, read_chunk, &reader, name, fixed ? "B" : "b") == LUA_OK);
  require(reader.remaining == 0);
}

static inline void free_chunk(struct test_chunk *chunk) {
  if (chunk->mapping != NULL) {
    require(memcmp(chunk->mapping, chunk->bytes, chunk->size) == 0);
    require(munmap(chunk->mapping, chunk->size) == 0);
  }
  free(chunk->bytes);
}

#endif
