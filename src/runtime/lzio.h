/*
** $Id: lzio.h $
** Buffered streams
** See Copyright Notice in lua.h
*/


#ifndef lzio_h
#define lzio_h

#include "lua.h"

#include "lmem.h"


#define EOZ	(-1)			/* end of stream */

typedef struct Zio ZIO;
struct TString;

typedef struct Mbuffer {
  char *buffer;
  size_t n;
  size_t buffsize;
} Mbuffer;

#define luaZ_initbuffer(L, buff) ((buff)->buffer = NULL, (buff)->buffsize = 0)

#define luaZ_buffer(buff)	((buff)->buffer)
#define luaZ_sizebuffer(buff)	((buff)->buffsize)
#define luaZ_bufflen(buff)	((buff)->n)

#define luaZ_buffremove(buff,i)	((buff)->n -= cast_sizet(i))
#define luaZ_resetbuffer(buff) ((buff)->n = 0)


#define luaZ_resizebuffer(L, buff, size) \
	((buff)->buffer = luaM_reallocvchar(L, (buff)->buffer, \
				(buff)->buffsize, size), \
	(buff)->buffsize = size)

#define luaZ_freebuffer(L, buff)	luaZ_resizebuffer(L, buff, 0)


LUAI_FUNC void luaZ_init (lua_State *L, ZIO *z, lua_Reader reader,
                                        void *data, int managed);
LUAI_FUNC void luaZ_initbytes (lua_State *L, ZIO *z, const char *bytes,
                              size_t size);
LUAI_FUNC void luaZ_initstring (lua_State *L, ZIO *z,
                               const struct TString *source,
                               const struct TString *name);
LUAI_FUNC size_t luaZ_read (ZIO* z, void *b, size_t n);	/* read next n bytes */

LUAI_FUNC const void *luaZ_getaddr (ZIO* z, size_t n);


/* --------- Private Part ------------------ */

struct Zio {
  size_t n;			/* bytes in the current read window */
  size_t remaining;		/* rest of the current reader buffer */
  const char *p;		/* current position in buffer */
  lua_Reader reader;		/* reader function */
  void *data;			/* additional data */
  lua_State *L;			/* Lua state (for reader) */
  const struct TString *chunk_source;  /* rooted cache key, when eligible */
  const struct TString *chunk_name;
  int managed;
  unsigned budget;              /* unissued bytes through the next poll */
};


LUAI_FUNC int luaZ_fill (ZIO *z);

l_sinline int zgetc (ZIO *z) {
  if (z->n == 0) return luaZ_fill(z);
  --z->n;
  return cast_uchar(*z->p++);
}

#endif
