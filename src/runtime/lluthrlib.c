/* Native Luthr Lua module. See lua.h for license. */

#define LUA_LIB
#include "lprefix.h"

#include <errno.h>
#include <float.h>
#include <stdint.h>
#include <sys/random.h>

#include "lua.h"
#include "lauxlib.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "lexec.h"
#include "llimits.h"
#include "ltask.h"

/* Darwin caps getentropy at 256 bytes. Linux guarantees a full, uninterrupted
** getrandom read of this size once the kernel generator is initialized. */
enum { RANDOM_CHUNK = 256, RANDOM_FLOAT_BITS = l_floatatt(MANT_DIG) < 64
                                               ? l_floatatt(MANT_DIG) : 64 };

#if defined(__linux__)
/* Return errno by value so callers can reenter Lua after a native wait. */
static int randomread (void *buffer, size_t size, unsigned flags) {
  unsigned char *out = buffer;
  while (size != 0) {
    ssize_t got = getrandom(out, size, flags);
    if (got < 0 && errno == EINTR)
      continue;
    if (got <= 0)
      return got == 0 ? EIO : errno;
    out += got;
    size -= cast_sizet(got);
  }
  return 0;
}

static int randomerror (lua_State *L, int err) {
  if (err == EAGAIN)
    return luaL_error(L, "OS random generator is not ready");
  return luaL_error(L, "getrandom failed (errno %d)", err);
}
#endif

/* Called with a nonempty buffer of at most RANDOM_CHUNK bytes. */
static void randomfill (lua_State *L, void *buffer, size_t size) {
#if defined(__linux__)
  int err = randomread(buffer, size, GRND_NONBLOCK);
  if (err != 0)
    randomerror(L, err);
#elif defined(__APPLE__)
  if (getentropy(buffer, size) != 0)
    luaL_error(L, "getentropy failed (errno %d)", errno);
#else
#error "Luthr requires a non-blocking OS random generator"
#endif
}

static int luthr_waitrandomready (lua_State *L) {
  unsigned char byte;
  if (lua_gettop(L) != 0)
    return luaL_error(L, "wrong number of arguments");
#if defined(__linux__)
  {
    int err = randomread(&byte, sizeof(byte), GRND_NONBLOCK);
    if (err == EAGAIN) {
      LuaCallScope scope;
      if (luaQ_cancelcleanupwait(L, 1))
        return luaL_error(L, "OS random generator wait canceled");
      luaQ_begincall(L, 0, &scope);
      luaQ_entercall(L, &scope);
      err = randomread(&byte, sizeof(byte), 0);
      luaQ_leavecall(L, &scope);
      luaTK_checkstop(L);
    }
    if (err != 0)
      return randomerror(L, err);
  }
#else
  randomfill(L, &byte, sizeof(byte));
#endif
  return 0;
}

static int luthr_random (lua_State *L) {
  int narg = lua_gettop(L);
  lua_Integer low = 1, high;
  lua_Unsigned bits, span;
  unsigned work = 0;
  switch (narg) {
    case 0: {
      uint64_t word;
      const lua_Number scale = l_mathop(0.5) /
                               (UINT64_C(1) << (RANDOM_FLOAT_BITS - 1));
      randomfill(L, &word, sizeof(word));
      lua_pushnumber(L, (lua_Number)(word >> (64 - RANDOM_FLOAT_BITS)) * scale);
      return 1;
    }
    case 1:
      high = luaL_checkinteger(L, 1);
      if (high == 0) {
        randomfill(L, &bits, sizeof(bits));
        lua_pushinteger(L, l_castU2S(bits));
        return 1;
      }
      break;
    case 2:
      low = luaL_checkinteger(L, 1);
      high = luaL_checkinteger(L, 2);
      break;
    default:
      return luaL_error(L, "wrong number of arguments");
  }
  luaL_argcheck(L, low <= high, 1, "interval is empty");
  span = l_castS2U(high) - l_castS2U(low) + 1;
  randomfill(L, &bits, sizeof(bits));
  if (span != 0) {  /* zero represents the full integer range */
    /* Discard the first 2^N % span values so modulo is unbiased. */
    lua_Unsigned threshold = (0u - span) % span;
    while (bits < threshold) {
      luaQ_work(L, &work);
      randomfill(L, &bits, sizeof(bits));
    }
    bits %= span;
  }
  lua_pushinteger(L, l_castU2S(l_castS2U(low) + bits));
  return 1;
}

static int luthr_randombytes (lua_State *L) {
  lua_Integer count = luaL_checkinteger(L, 1);
  luaL_Buffer buffer;
  size_t size, remaining;
  char *out;
  unsigned work = 0;
  if (lua_gettop(L) != 1)
    return luaL_error(L, "wrong number of arguments");
  luaL_argcheck(L, count >= 0, 1, "length must be nonnegative");
  luaL_argcheck(L, l_castS2U(count) < MAX_SIZE, 1, "length is too large");
  size = cast_sizet(count);
  out = luaL_buffinitsize(L, &buffer, size);
  for (remaining = size; remaining != 0;) {
    size_t chunk = remaining < RANDOM_CHUNK ? remaining : RANDOM_CHUNK;
    randomfill(L, out, chunk);
    luaQ_workn(L, &work, chunk);
    out += chunk;
    remaining -= chunk;
  }
  luaL_pushresultsize(&buffer, size);
  return 1;
}

int luaB_openluthr (lua_State *L) {
  static const luaL_Reg funcs[] = {
    {"sort", luaB_sort},
    {"sort_by", luaB_sortby},
    {"random", luthr_random},
    {"random_bytes", luthr_randombytes},
    {"wait_random_ready", luthr_waitrandomready},
    {NULL, NULL}
  };
  const luaL_Reg *entry;
  luaL_newlibtable(L, funcs);
  for (entry = funcs; entry->name != NULL; ++entry) {
    luaQ_pushmanaged(L, entry->func, 0);
    lua_setfield(L, -2, entry->name);
  }
  return 1;
}
