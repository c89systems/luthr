/* Shared initialization for managed and bounded userdata allocation.
** See Copyright Notice in lua.h
*/
#ifndef luserdata_h
#define luserdata_h

#include "laccess.h"

l_sinline Udata *luaS_inituserdata (lua_State *L, GCObject *object,
                                    size_t s, unsigned short nuvalue) {
  Udata *u = gco2u(object);
  int i;
  u->len = s;
  u->file_users = 0;
  luaA_initlock(&u->access);
  luaA_initlock(&u->payload_access);
  luaA_initsharing(L, u);
  if (nuvalue != 0) u->sequence = 0;
  u->nuvalue = nuvalue;
  u->metatable = NULL;
  u->metatable_version = 0;
  u->gclist = NULL;
  for (i = 0; i < nuvalue; i++)
    setnilvalue(&u->uv[i].uv);
  return u;
}

#endif
