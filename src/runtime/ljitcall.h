/* Bounded callback operations shared by native emitters. See lua.h. */
#ifndef ljitcall_h
#define ljitcall_h

#include "lexec.h"
#include "lfunc.h"
#include "lopcodes.h"
#include "ltableaccess.h"
#include "lvm.h"

/* Match a capture increment whose intermediate register is still live.
** Lowering has already validated the arithmetic's following metamethod. */
l_sinline unsigned captureaddwords (const Proto *p, unsigned pc, int registers) {
  const Instruction *code = p->code + pc;
  int slot = GETARG_A(code[0]), index = GETARG_B(code[0]);
  unsigned length, words;
  Instruction add, store;
  if (pc + 4 >= cast_uint(p->sizecode)) return 0;
  length = GET_OPCODE(code[1]) == OP_LEN;
  words = 4 + length;
  if (pc + words >= cast_uint(p->sizecode)) return 0;
  add = code[1 + length];
  store = code[words - 1];
  if (GET_OPCODE(store) != OP_SETUPVAL || GETARG_A(store) != slot ||
      GETARG_B(store) != index || GETARG_A(add) != slot) return 0;
  if (GETARG_B(add) != slot &&
      !(registers && !length && GET_OPCODE(add) == OP_ADD &&
        GETARG_C(add) == slot)) return 0;
  if (length) {
    if (GET_OPCODE(add) != OP_ADD || GETARG_C(add) != GETARG_A(code[1]) ||
        GETARG_A(code[1]) == slot || GETARG_B(code[1]) == slot)
      return 0;
  }
  else if (GET_OPCODE(add) != OP_ADDI && !(registers && GET_OPCODE(add) == OP_ADD))
    return 0;
  return words;
}

/* Keep the complete capture and lookup chain inline in the bounded
** interpreter. Its yield loop repeats the chain for every value. */
#if defined(ljit_portable_c)
#define LUA_CAPTURE_INLINE inline __attribute__((always_inline))
#else
#define LUA_CAPTURE_INLINE LUA_ARM_FORCE_INLINE
#endif

static LUA_CAPTURE_INLINE
int getfield (lua_State *L, TValue *dst, const TValue *table, const TValue *key) {
  TValue result;
  lu_byte tag;
  if (!ttistable(table) ||
      !luaH_trygetshortstr(L, hvalue(table), tsvalue(key), &result, &tag) ||
      luaV_needsindex(tag))
    return 0;
  setobj(L, dst, &result);
  return 1;
}

/* A scan can read compact shared storage directly until its next poll.
** A publication may change even during a scan. Validate each layout and
** sample the live payload, never retain a value across instructions. */
l_sinline int scanfield (lua_State *L, TValue *dst,
                         const TValue *receiver, const TValue *key) {
  Table *table;
  if (!ttistable(receiver)) return 0;
  table = hvalue(receiver);
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == LUA_OBJECT_SHARED &&
      !luaC_tracing(L)) {
    uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    LuaRecordShape keys = luaH_recordshape(nodes);
    lu_byte tag;
    if (keys && luaH_readplainrecord(G(L), table, keys, tsvalue(key), dst,
                                     &tag, layout))
      return !luaV_needsindex(tag);
  }
  return getfield(L, dst, receiver, key);
}

l_sinline int scanindex (lua_State *L, TValue *dst,
                         const TValue *receiver, const TValue *key) {
  Table *table;
  TValue result;
  lu_byte tag;
  lua_Integer index;
  if (!ttistable(receiver) || !ttisinteger(key)) return 0;
  table = hvalue(receiver);
  index = ivalue(key);
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == LUA_OBJECT_SHARED &&
      !luaC_tracing(L)) {
    uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    if ((layout & (1 | LUA_TABLE_INTEGER_ARRAY)) == LUA_TABLE_INTEGER_ARRAY) {
      Value *array = luaH_readarray(table);
      lua_Unsigned offset = l_castS2U(index) - 1;
      if (offset < luaH_arraycapacity(array) && luaH_samelayout(table, layout)) {
        lua_Integer n = luaH_partintload(luaH_integercell(array, cast_uint(offset)));
        if (luaH_arrayintpresent(n)) {
          setivalue(dst, n);
          return 1;
        }
      }
    }
  }
  if (!luaH_trygetint(L, table, index, &result, &tag) || luaV_needsindex(tag))
    return 0;
  setobj(L, dst, &result);
  return 1;
}

static LUA_CAPTURE_INLINE int readcapture (lua_State *L, LClosure *closure,
                        TValue *result, unsigned index) {
  UpVal *cell = luaF_capturecell(closure, index);
  if (!luaF_localupval(L, cell))
    return luaF_tryloadshared(cell, result);
  setobj(L, result, luaF_privateslot(L, cell));
  return 1;
}

static LUA_CAPTURE_INLINE int readcapturedfield (lua_State *L, LClosure *closure,
                              TValue *result, Instruction ins) {
  TValue receiver;
  return readcapture(L, closure, &receiver, GETARG_B(ins)) &&
         getfield(L, result, &receiver, &closure->p->k[GETARG_C(ins)]);
}

#undef LUA_CAPTURE_INLINE

/* Preserve the original EQ for metamethods and long string comparisons. */
static int comparevalues (const TValue *left, const TValue *right) {
  if ((ttistable(left) && ttistable(right)) ||
      (ttisfulluserdata(left) && ttisfulluserdata(right)))
    return gcvalue(left) == gcvalue(right) ? 1 : -1;
  if (ttisstring(left) && ttisstring(right)) {
    TString *a = tsvalue(left), *b = tsvalue(right);
    size_t len = tsslen(a);
    if (a == b) return 1;
    if (len > LUA_NATIVE_WORK_SLICE / 4 && len == tsslen(b)) return -1;
  }
  return luaV_rawequalobj(left, right);
}

static LUA_ARM_FORCE_INLINE int writecapture (lua_State *L, LClosure *closure,
                         const TValue *value, unsigned index) {
  UpVal *cell = luaF_capturecell(closure, index);
  uintptr_t sharing = __atomic_load_n(&cell->sharing, __ATOMIC_ACQUIRE);
  lua_Unsigned integer;
  if (sharing == cast(uintptr_t, L)) {
    if (!upisopen(cell) || iscollectable(value)) return 0;
    setobj(L, luaF_privateslot(L, cell), value);
    return 1;
  }
  if (sharing != LUA_OBJECT_SHARED) return luaF_trystoreinteger(cell, value);
  integer = luaF_packinteger(value);
  if (integer == 0) return 0;
  /* The bounded body excludes trace arming and publishes only scalars. */
  __atomic_store_n(&cell->integer, integer, __ATOMIC_RELEASE);
  return 1;
}

#endif
