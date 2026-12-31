#ifndef test_row_writer_h
#define test_row_writer_h

#include "require.h"
#include <ltableaccess.h>

/* Advertise a real row on the current even image. Subsequent writes use
 * the row protocol until a layout owner drains and clears its groups. */
static inline void advertise_writer_row(lua_State *L, Table *table) {
  LuaTableWriter *row = luaH_borrowlayout(L, table, table, table->sequence);
  require(row != NULL);
  luaH_releasewriter(L, table, row);
  require(table->sequence & LUA_TABLE_WRITER_GROUP_MASK);
}

#endif
