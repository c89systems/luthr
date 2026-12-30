#ifndef serial_table_h
#define serial_table_h
#include "lobject.h"

/* Size selection is the ordinary Lua table capacity. Small arrays and
** hashes start inside the table's allocation and can grow into new blocks. */
LUAI_FUNC Table *serialnewtable(lua_State *L, unsigned asize, unsigned hsize);

/* Add a distinct short key and a scalar value to a pre-sized, private table. */
LUAI_FUNC void serialnewfield(lua_State *L, Table *table, TString *name,
                              TValue *value);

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

enum { SERIAL_RECORD_FIELDS = 9, SERIAL_RECORD_NODES = 16 };

/* Private native records reserve their inline hash in one allocation. */
LUAI_FUNC Table *serialnewrecord(lua_State *L);

#if SERIAL_DATE_LAYOUTS
enum { SERIAL_RECORD_EMPTY, SERIAL_RECORD_SEEN, SERIAL_RECORD_READY };

typedef struct SerialRecordPlan {
  TString *keys[SERIAL_RECORD_FIELDS];
  lu_byte slots[SERIAL_RECORD_FIELDS];
  ls_byte links[SERIAL_RECORD_FIELDS];
  lu_byte state;
} SerialRecordPlan;
#endif
#endif
