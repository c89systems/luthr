#ifndef serial_table_h
#define serial_table_h
#include "lobject.h"

/* Size selection is the ordinary Lua table capacity. Small arrays and
** hashes start inside the table's allocation and can grow into new blocks. */
LUAI_FUNC Table *serialnewtable(lua_State *L, unsigned asize, unsigned hsize);
#endif
