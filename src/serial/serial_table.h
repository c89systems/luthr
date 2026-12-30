#ifndef serial_table_h
#define serial_table_h
#include "lobject.h"

/* Size selection is the ordinary Lua table capacity. Small arrays and
** hashes start inside the table's allocation and can grow into new blocks. */
LUAI_FUNC Table *serialnewtable(lua_State *L, unsigned asize, unsigned hsize);

enum { SERIAL_ROW_FIELDS = 8 };
typedef struct SerialRowShape {
  Node nodes[SERIAL_ROW_FIELDS];
  lu_byte slots[SERIAL_ROW_FIELDS];
  unsigned logsize;
} SerialRowShape;

LUAI_FUNC void serialrowshape(lua_State *L, SerialRowShape *shape,
                              TString *const *keys, unsigned count,
                              unsigned logsize);
LUAI_FUNC Table *serialrowtable(lua_State *L, const SerialRowShape *shape);
LUAI_FUNC void serialclearrow(Table *table);

#endif
