#ifndef serial_decimal_h
#define serial_decimal_h

#include "llimits.h"

/* Convert into a buffer with space for the digits, sign, and terminator. */
LUAI_FUNC unsigned serialdecimal(char *buffer, lua_Unsigned n, int negative);

#endif
