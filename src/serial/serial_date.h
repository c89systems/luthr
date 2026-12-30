/* Included by loslib.c after the platform date conversion definitions. */
#include "serial_stack.h"

typedef struct SerialDateField {
  const char *name;
  size_t offset;
  int delta;
} SerialDateField;

enum { SERIAL_DATE_ISDST = SERIAL_RECORD_FIELDS - 1 };

#define DATEFIELD(name, member, delta)                                         \
  {name, offsetof(struct tm, member), delta}
static const SerialDateField serialdatefields[SERIAL_RECORD_FIELDS] = {
    DATEFIELD("year", tm_year, 1900), DATEFIELD("month", tm_mon, 1),
    DATEFIELD("day", tm_mday, 0),     DATEFIELD("hour", tm_hour, 0),
    DATEFIELD("min", tm_min, 0),      DATEFIELD("sec", tm_sec, 0),
    DATEFIELD("yday", tm_yday, 1),    DATEFIELD("wday", tm_wday, 1),
    DATEFIELD("isdst", tm_isdst, 0),
};
#undef DATEFIELD

static void serialdatevalue(lua_State *L, const struct tm *date, unsigned index,
                            TValue *result) {
  const SerialDateField *field = serialdatefields + index;
  int value = *cast(const int *, cast(const char *, date) + field->offset);
  if (index == SERIAL_DATE_ISDST) {
    if (value < 0) {
      setnilvalue(result);
    } else if (value != 0) {
      setbtvalue(result);
    } else {
      setbfvalue(result);
    }
    return;
  }
#if defined(LUA_NUMTIME) && LUA_MAXINTEGER <= INT_MAX
  if (l_unlikely(value > LUA_MAXINTEGER - field->delta))
    luaL_error(L, "field '%s' is out-of-bound", field->name);
#else
  UNUSED(L);
#endif
  setivalue(result, cast(lua_Integer, value) + field->delta);
}

/* os.time updates a user table, so its writes use the usual metamethods. */
static void setallfields(lua_State *L, const struct tm *date) {
  unsigned count =
      date->tm_isdst < 0 ? SERIAL_DATE_ISDST : SERIAL_RECORD_FIELDS;
  for (unsigned index = 0; index < count; ++index) {
    serialdatevalue(L, date, index, s2v(L->top.p));
    api_incr_top(L);
    lua_setfield(L, -2, serialdatefields[index].name);
  }
}

#if SERIAL_DATE_LAYOUTS && !(defined(LUA_NUMTIME) && LUA_MAXINTEGER <= INT_MAX)
/* The constructor has already rooted the table. Copy the hash structure
 * after all insertions, since collisions can move earlier fields. */
static void savedatelayout(lua_State *L, Table *table, const struct tm *date,
                           SerialRecordPlan *plan) {
  for (unsigned index = 0; index < SERIAL_RECORD_FIELDS; ++index) {
    TValue value;
    serialdatevalue(L, date, index, &value);
    TString *name = luaS_new(L, serialdatefields[index].name);
    serialnewfield(L, table, name, &value);
    plan->keys[index] = name;
  }
  for (unsigned index = 0; index < SERIAL_RECORD_FIELDS; ++index) {
    const TValue *value = luaH_Hgetshortstr(table, plan->keys[index]);
    const Node *node = cast(const Node *, value);
    lua_assert(!isempty(value) && keyisshrstr(node));
    plan->slots[index] = cast_byte(node - table->node);
    plan->links[index] = cast(ls_byte, gnext(node));
  }
  plan->state = SERIAL_RECORD_READY;
}

static void filldatelayout(lua_State *L, Table *table, const struct tm *date,
                           const SerialRecordPlan *plan) {
  /* The table is white and this path performs no allocation. */
  for (unsigned index = 0; index < SERIAL_RECORD_FIELDS; ++index) {
    Node *node = gnode(table, plan->slots[index]);
    TValue key;
    setsvalue(L, &key, plan->keys[index]);
    setnodekey(node, &key);
    gnext(node) = plan->links[index];
    serialdatevalue(L, date, index, gval(node));
  }
}
#endif

static void pushdatetable(lua_State *L, const struct tm *date) {
  Table *table = serialnewrecord(L);
  sethvalue2s(L, L->top.p, table);
  api_incr_top(L);

  /* Match lua_createtable's GC boundary. A finalizer can observe the
   * unfinished table through debug APIs, so use ordinary writes after GC. */
  int observed = 0;
  luaC_condGC(L, observed = 1, (void)0);
  if (l_unlikely(observed)) {
    setallfields(L, date);
    return;
  }

#if SERIAL_DATE_LAYOUTS && !(defined(LUA_NUMTIME) && LUA_MAXINTEGER <= INT_MAX)
  if (date->tm_isdst >= 0) {
    SerialRecordPlan *plan = &cast(SerialGlobal *, G(L))->date_record;
    if (plan->state == SERIAL_RECORD_READY) {
      filldatelayout(L, table, date, plan);
      return;
    }
    if (plan->state == SERIAL_RECORD_SEEN) {
      savedatelayout(L, table, date, plan);
      return;
    }
    plan->state = SERIAL_RECORD_SEEN;
  }
#endif

  unsigned count =
      date->tm_isdst < 0 ? SERIAL_DATE_ISDST : SERIAL_RECORD_FIELDS;
  for (unsigned index = 0; index < count; ++index) {
    TValue value;
    serialdatevalue(L, date, index, &value);
    TString *name = luaS_new(L, serialdatefields[index].name);
    serialnewfield(L, table, name, &value);
  }
}
