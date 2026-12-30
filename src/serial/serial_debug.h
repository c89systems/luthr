#ifndef serial_debug_h
#define serial_debug_h

#include "lua.h"
#include "llimits.h"

enum {
  SERIAL_INFO_VALID = 1 << 0,
  SERIAL_INFO_SOURCE = 1 << 1,
  SERIAL_INFO_LINE = 1 << 2,
  SERIAL_INFO_UPVALUES = 1 << 3,
  SERIAL_INFO_TAIL = 1 << 4,
  SERIAL_INFO_NAME = 1 << 5,
  SERIAL_INFO_TRANSFER = 1 << 6,
  SERIAL_INFO_LINES = 1 << 7,
  SERIAL_INFO_FUNCTION = 1 << 8
};

/* Return the fields produced by the live debug query and its validity. */
LUAI_FUNC unsigned serialgetinfo(lua_State *L, const char *what, lua_Debug *ar);

#endif
