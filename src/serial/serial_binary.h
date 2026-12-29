/* Included by lstrlib.c after its format types and numeric size parser. */

enum { SERIAL_BINARY_BYTES = 256, SERIAL_BINARY_FIELDS = 8 };

/* Decode an unaligned field. The general parser handles alignment and
 * reports format errors. Native integer widths match that parser. */
l_sinline KOption serialbinaryoption(const char **format, size_t *width,
                                     int *little) {
  char code = *(*format)++;
  *width = 0;
  switch (code) {
  case 'b':
  case 'B':
    *width = 1;
    break;
  case 'h':
  case 'H':
    *width = sizeof(short);
    break;
  case 'l':
  case 'L':
    *width = sizeof(long);
    break;
  case 'j':
  case 'J':
    *width = SZINT;
    break;
  case 'T':
    *width = sizeof(size_t);
    return Kuint;
  case 'i':
  case 'I':
    *width = getnum(format, sizeof(int));
    return code == 'i' ? Kint : Kuint;
  case 's':
    *width = getnum(format, sizeof(size_t));
    return Kstring;
  case 'c':
    *width = getnum(format, cast_sizet(-1));
    return Kchar;
  case 'x':
    *width = 1;
    return Kpadding;
  case 'z':
    return Kzstr;
  case '<':
    *little = 1;
    return Knop;
  case '>':
    *little = 0;
    return Knop;
  case '=':
    *little = nativeendian.little;
    return Knop;
  case ' ':
    return Knop;
  default:
    return Kpaddalign; /* delegate to the general parser */
  }
  return code == 'b' || code == 'h' || code == 'l' || code == 'j' ? Kint
                                                                  : Kuint;
}

l_sinline int serialbinaryinteger(KOption opt, size_t width) {
  return (opt == Kint || opt == Kuint || opt == Kstring) && width != 0 &&
         width <= SZINT;
}

l_sinline void serialwriteword(char *dest, lua_Unsigned value, size_t width,
                               int little) {
  if (little == nativeendian.little)
    memcpy(dest, cast(const char *, &value) + (little ? 0 : SZINT - width),
           width);
  else {
    for (size_t i = 0; i < width; ++i) {
      dest[little ? i : width - 1 - i] = cast(char, value &MC);
      value >>= NB;
    }
  }
}

l_sinline lua_Unsigned serialreadword(const char *source, size_t width,
                                      int little) {
  lua_Unsigned value = 0;
  if (little == nativeendian.little)
    memcpy(cast(char *, &value) + (little ? 0 : SZINT - width), source, width);
  else {
    for (size_t i = 0; i < width; ++i)
      value = (value << NB) | cast_uchar(source[little ? width - 1 - i : i]);
  }
  return value;
}

static int serialbinarypack(lua_State *L) {
  StkId arg = L->ci->func.p + 1;
  if (L->top.p <= arg || !ttisstring(s2v(arg)))
    return 0;
  TString *spec = tsvalue(s2v(arg++));
  if (tsslen(spec) > SERIAL_BINARY_FIELDS * 4)
    return 0;
  const char *format = getstr(spec);
  int little = nativeendian.little;
  char bytes[SERIAL_BINARY_BYTES];
  size_t used = 0;
  for (; *format != '\0'; ++arg) {
    size_t width;
    KOption opt = serialbinaryoption(&format, &width, &little);
    if (width > sizeof(bytes) - used)
      return 0;
    char *dest = bytes + used;
    if (opt == Knop || opt == Kpadding) {
      if (opt == Kpadding)
        dest[0] = LUAL_PACKPADBYTE;
      used += width;
      --arg;
      continue;
    }
    if (arg >= L->top.p)
      return 0;
    const TValue *value = s2v(arg);
    if (opt == Kint || opt == Kuint) {
      if (!serialbinaryinteger(opt, width) || !ttisinteger(value))
        return 0;
      lua_Integer n = ivalue(value);
      if (width < SZINT) {
        if (opt == Kint) {
          lua_Integer limit = cast(lua_Integer, 1) << (width * NB - 1);
          if (n < -limit || n >= limit)
            return 0;
        } else if (l_castS2U(n) >= (cast(lua_Unsigned, 1) << (width * NB)))
          return 0;
      }
      serialwriteword(dest, l_castS2U(n), width, little);
      used += width;
    } else if (opt == Kchar || opt == Kstring || opt == Kzstr) {
      if (!ttisstring(value))
        return 0;
      size_t len;
      const char *text = getlstr(tsvalue(value), len);
      if (opt == Kchar) {
        if (len > width)
          return 0;
        memcpy(dest, text, len);
        memset(dest + len, LUAL_PACKPADBYTE, width - len);
        used += width;
      } else {
        if (len > sizeof(bytes) - used - width)
          return 0;
        if (opt == Kzstr) {
          if (len == sizeof(bytes) - used || memchr(text, '\0', len) != NULL)
            return 0;
          dest[len] = '\0';
          used++;
        } else {
          if (!serialbinaryinteger(opt, width) ||
              (width < SZINT && len >= (cast(lua_Unsigned, 1) << (width * NB))))
            return 0;
          serialwriteword(dest, cast(lua_Unsigned, len), width, little);
          dest += width;
        }
        memcpy(dest, text, len);
        used += width + len;
      }
    } else
      return 0;
  }
  lua_pushlstring(L, bytes, used);
  return 1;
}

typedef struct SerialBinaryResult {
  const char *source;
  size_t length;
  lua_Integer value;
} SerialBinaryResult;

static int serialbinaryunpack(lua_State *L) {
  StkId base = L->ci->func.p + 1;
  if (L->top.p - base < 2 || !ttisstring(s2v(base)) ||
      !ttisstring(s2v(base + 1)))
    return 0;
  TString *spec = tsvalue(s2v(base));
  if (tsslen(spec) > SERIAL_BINARY_FIELDS * 4)
    return 0;
  lua_Integer first = 1;
  if (L->top.p - base > 2 && !ttisnil(s2v(base + 2))) {
    if (!ttisinteger(s2v(base + 2)))
      return 0;
    first = ivalue(s2v(base + 2));
  }
  size_t length;
  const char *bytes = getlstr(tsvalue(s2v(base + 1)), length);
  size_t pos = posrelatI(first, length) - 1;
  if (pos > length)
    return 0;
  const char *format = getstr(spec);
  int little = nativeendian.little;
  SerialBinaryResult values[SERIAL_BINARY_FIELDS];
  unsigned count = 0;
  int strings = 0;
  while (*format != '\0') {
    size_t width;
    KOption opt = serialbinaryoption(&format, &width, &little);
    if (width > length - pos)
      return 0;
    const char *source = bytes + pos;
    pos += width;
    if (opt == Knop || opt == Kpadding)
      continue;
    if (count == SERIAL_BINARY_FIELDS)
      return 0;
    SerialBinaryResult *result = values + count++;
    if (serialbinaryinteger(opt, width)) {
      lua_Unsigned word = serialreadword(source, width, little);
      if (opt == Kstring) {
        if (word > length - pos)
          return 0;
        result->source = bytes + pos;
        result->length = cast_sizet(word);
        pos += result->length;
        strings = 1;
      } else {
        if (opt == Kint && width < SZINT) {
          lua_Unsigned sign = cast(lua_Unsigned, 1) << (width * NB - 1);
          word = (word ^ sign) - sign;
        }
        result->source = NULL;
        result->value = l_castU2S(word);
      }
    } else if (opt == Kchar) {
      result->source = source;
      result->length = width;
      strings = 1;
    } else if (opt == Kzstr) {
      const char *end = cast(const char *, memchr(source, '\0', length - pos));
      if (end == NULL)
        return 0;
      result->source = source;
      result->length = ct_diff2sz(end - source);
      pos += result->length + 1;
      strings = 1;
    } else
      return 0;
  }
  if (L->ci->top.p - L->top.p < cast_int(count) + 1 + strings)
    return 0;
  if (strings) {
    /* Hold the subject below the results while string creation can collect. */
    setobjs2s(L, L->top.p, base + 1);
    api_incr_top(L);
  }
  for (unsigned i = 0; i < count; ++i) {
    const SerialBinaryResult *result = values + i;
    if (result->source != NULL)
      lua_pushlstring(L, result->source, result->length);
    else {
      setivalue(s2v(L->top.p), result->value);
      api_incr_top(L);
    }
  }
  setivalue(s2v(L->top.p), cast_st2S(pos) + 1);
  api_incr_top(L);
  return cast_int(count) + 1;
}
