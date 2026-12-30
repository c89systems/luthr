#ifndef serial_load_h
#define serial_load_h

#include <string.h>

#include "lparser.h"
#include "serial_stack.h"

enum { SERIAL_LOAD_STRINGS = 8, SERIAL_SMALL_CONSTANTS = 4 };

typedef struct SerialLoadRoots {
  struct SerialLoadRoots *previous;
  LClosure *closure;
  Table *table;
  unsigned count;
  TString *strings[SERIAL_LOAD_STRINGS];
} SerialLoadRoots;

l_sinline SerialLoadRoots *serialload(lua_State *L) {
  return cast(SerialGlobal *, G(L))->loading;
}

LUAI_FUNC Table *serialloadtable(lua_State *L, SerialLoadRoots *roots);
LUAI_FUNC LClosure *serialparse(lua_State *L, ZIO *z, Mbuffer *buff,
                              Dyndata *dyd, const char *name, int firstchar);
LUAI_FUNC LClosure *serialundump(lua_State *L, ZIO *z, const char *name,
                                int fixed);

/* Fixed-size loads within the token span avoid a library call for small names. */
l_sinline int serialtokenmatches(const char *a, const char *b, size_t size) {
  if (size >= 4 && size <= 8) {
    uint32_t first_a, first_b, last_a, last_b;
    memcpy(&first_a, a, sizeof(first_a));
    memcpy(&first_b, b, sizeof(first_b));
    memcpy(&last_a, a + size - 4, sizeof(last_a));
    memcpy(&last_b, b + size - 4, sizeof(last_b));
    return ((first_a ^ first_b) | (last_a ^ last_b)) == 0;
  }
  return memcmp(a, b, size) == 0;
}

#endif
