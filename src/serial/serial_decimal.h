#ifndef serial_decimal_h
#define serial_decimal_h

#include "llimits.h"

/* Convert into a buffer with space for the digits, sign, and terminator. */
LUAI_FUNC unsigned serialdecimal(char *buffer, lua_Unsigned n, int negative);

/* A bounded plain decimal always fits a Lua integer on this executor. */
l_sinline int serialparseinteger(const char *text, size_t length,
                                 lua_Integer *result) {
  if (length == 0)
    return 0;
  int negative = *text == '-';
  if (negative || *text == '+') {
    ++text;
    --length;
  }
  if (length == 0 || length > (sizeof(lua_Integer) < 8 ? 9 : 18))
    return 0;
  lua_Unsigned value = 0;
  for (size_t i = 0; i < length; ++i) {
    unsigned digit = cast_uint(cast_uchar(text[i])) - '0';
    if (digit > 9)
      return 0;
    value = value * 10 + digit;
  }
  *result = l_castU2S(negative ? 0u - value : value);
  return 1;
}

#endif
