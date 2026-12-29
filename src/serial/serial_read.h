#ifndef serial_read_h
#define serial_read_h
#include "lobject.h"

typedef struct SerialProto {
  Proto base;
  int read_length;
} SerialProto;

/* Classify the immutable code after compilation or binary loading. */
LUAI_FUNC void serialreadprepare(Proto *p);

/* Evaluate a verified straight-line call and commit its results on success.
** A failed guard leaves the Lua stack, hooks, and upvalues untouched. */
LUAI_FUNC int serialread(lua_State *L, StkId func, int nargs, int wanted);

#endif
