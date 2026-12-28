/* Predecoded dispatch families, generated from the same opcode names.
** See Copyright Notice in lua.h. */
#define vmjump() goto *(&&L_cells + dispatch[ip - code].offset)
#define vmbreak vmfetch(); vmjump()

#define DISPATCH_OFFSET(label) (&&label - &&L_cells)
static const int32_t disptab[LUA_DISPATCH_COUNT] = {
/* The second family starts at NUM_OPCODES and uses zero for L_cells. */
#define LUA_OPCODE(name, ...) [OP_##name] = DISPATCH_OFFSET(L_fast_OP_##name),
#include "loplist.h"
#undef LUA_OPCODE
#define VM_PAIR(first,second) \
  [LUA_PAIR_##first##_##second] = DISPATCH_OFFSET(L_fast_LUA_PAIR_##first##_##second),
#include "loppairs.h"
#undef VM_PAIR
  [LUA_SETRECORD_0] = DISPATCH_OFFSET(L_fast_LUA_SETRECORD_0),
  [LUA_SETRECORD_1] = DISPATCH_OFFSET(L_fast_LUA_SETRECORD_1),
  [LUA_SETRECORD_2] = DISPATCH_OFFSET(L_fast_LUA_SETRECORD_2),
  [LUA_SETRECORD_3] = DISPATCH_OFFSET(L_fast_LUA_SETRECORD_3),
  [LUA_PROJECT_TABLE] = DISPATCH_OFFSET(L_fast_LUA_PROJECT_TABLE),
  [LUA_STRING_RANGE_CALL] = DISPATCH_OFFSET(L_fast_LUA_STRING_RANGE_CALL),
  [LUA_RELOAD_FIELD] = DISPATCH_OFFSET(L_fast_LUA_RELOAD_FIELD),
  [LUA_RELOAD_INDEX] = DISPATCH_OFFSET(L_fast_LUA_RELOAD_INDEX),
  [LUA_RELOAD_KEY] = DISPATCH_OFFSET(L_fast_LUA_RELOAD_KEY),
  [LUA_NATIVE_LOOP] = DISPATCH_OFFSET(L_fast_LUA_NATIVE_LOOP),
  [LUA_NATIVE_RESULT_LOOP] = DISPATCH_OFFSET(L_fast_LUA_NATIVE_RESULT_LOOP),
  [LUA_NATIVE_BODY] = DISPATCH_OFFSET(L_fast_LUA_NATIVE_BODY),
  [LUA_NATIVE_FIELD] = DISPATCH_OFFSET(L_fast_LUA_NATIVE_FIELD),
  [LUA_NATIVE_SEQUENCE] = DISPATCH_OFFSET(L_fast_LUA_NATIVE_SEQUENCE),
  [LUA_CALL_FUNCTION_FIELD] = DISPATCH_OFFSET(L_fast_LUA_CALL_FUNCTION_FIELD),
  [LUA_ADD_FIELD] = DISPATCH_OFFSET(L_fast_LUA_ADD_FIELD),
#if LUA_DATE_PROJECTION
  [LUA_CALL_DATE_FIELD] = DISPATCH_OFFSET(L_fast_LUA_CALL_DATE_FIELD),
#endif
};
#undef DISPATCH_OFFSET
