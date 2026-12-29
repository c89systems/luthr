#ifndef serial_read_h
#define serial_read_h
#include "lobject.h"

typedef int (*SerialNative)(StkId args, TValue *result);

typedef struct SerialProto {
  Proto base;
  SerialNative native;
  int read_length;
  lu_byte hook_steps;
  lu_byte result_register;
} SerialProto;

l_sinline int serialreadable(const Proto *p) {
  return cast(const SerialProto *, p)->read_length > 0;
}

/* Classify the immutable code after compilation or binary loading. */
LUAI_FUNC void serialreadprepare(lua_State *L, Proto *p);
LUAI_FUNC SerialNative serialcompile(lua_State *L, const Proto *p, int length);
LUAI_FUNC void serialfreecode(lua_State *L, SerialNative native);

/* Evaluate a verified straight-line call and commit its results on success.
** A failed guard leaves the Lua stack, hooks, and upvalues untouched. */
LUAI_FUNC int serialread(lua_State *L, LClosure *closure, StkId func, int nargs,
                         int wanted);

l_sinline int serialtrycall(lua_State *L, StkId func, int nargs, int wanted) {
  if (!ttisLclosure(s2v(func)))
    return 0;
  LClosure *closure = clLvalue(s2v(func));
  return serialreadable(closure->p) &&
         serialread(L, closure, func, nargs, wanted);
}

#endif
