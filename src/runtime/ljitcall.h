/* Bounded callback operations shared by native emitters. See lua.h. */
#ifndef ljitcall_h
#define ljitcall_h

#include "lbuiltin.h"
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

/* A no-result assertion can stay in a nonparking loop only when the
** live callee is the builtin and the single argument passes. */
l_sinline int checkedassert (StkId func) {
  return checktag(s2v(func), LUA_VBCF) && bcfindex(s2v(func)) == LUA_LEAF_ASSERT &&
         !l_isfalse(s2v(func + 1));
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

/* Hints live only until the scan leaves storage admission. A record's
** immutable shape identifies the field position across receivers.
** Each receiver still supplies its own tags, version and live value. */
#ifndef LUA_SCAN_FIELD_HINTS
#define LUA_SCAN_FIELD_HINTS 4
#endif
#ifndef LUA_SCAN_CAPTURE_HINTS
#define LUA_SCAN_CAPTURE_HINTS 2
#endif
#ifndef LUA_SCAN_ARRAY_HINT
#define LUA_SCAN_ARRAY_HINT 1
#endif
_Static_assert(LUA_SCAN_FIELD_HINTS >= 0 && LUA_SCAN_FIELD_HINTS <= 4 &&
               LUA_SCAN_CAPTURE_HINTS >= 0 && LUA_SCAN_CAPTURE_HINTS <= 2 &&
               (LUA_SCAN_ARRAY_HINT == 0 || LUA_SCAN_ARRAY_HINT == 1),
               "scan hint capacities exceed their bounded admission");
enum { LUA_SCAN_FIELDS = LUA_SCAN_FIELD_HINTS,
       LUA_SCAN_CAPTURES = LUA_SCAN_CAPTURE_HINTS,
       LUA_INLINE_CAPTURE_BORROWS = 2 };

l_sinline int scanfieldsite (unsigned site) {
  const unsigned count = LUA_SCAN_FIELDS;
  return site < count;
}

l_sinline int scancapturesite (unsigned site) {
  const unsigned count = LUA_SCAN_CAPTURES;
  return site < count;
}

/* A record field position depends on the shape and name. A captured
** field also depends on which upvalue supplies the receiver. */
typedef struct LuaScanKeys {
  unsigned fields[LUA_SCAN_FIELDS ? LUA_SCAN_FIELDS : 1];
  unsigned captures[LUA_SCAN_CAPTURES ? LUA_SCAN_CAPTURES : 1];
} LuaScanKeys;

l_sinline unsigned scanslot (unsigned *keys, unsigned limit, unsigned key) {
  unsigned i;
  for (i = 0; i < limit; i++) {
    if (keys[i] == key + 1) break;
    if (keys[i] == 0) {
      keys[i] = key + 1;
      break;
    }
  }
  return i;
}

l_sinline unsigned captureslot (LuaScanKeys *keys, Instruction ins) {
  unsigned key = (cast_uint(GETARG_B(ins)) << SIZE_C) | GETARG_C(ins);
  return scanslot(keys->captures, LUA_SCAN_CAPTURES, key);
}

l_sinline int readinlinefield (Table *table, unsigned index, lu_byte kind,
                               uint64_t layout, TValue *value) {
  const Value *cell = luaH_inlinerecordvalues(table) + index;
  __atomic_load(cell, &value->value_, __ATOMIC_ACQUIRE);
  if (!luaH_samelayout(table, layout)) return 0;
  if (luaH_recordinline(kind)) {
    uint64_t bits = val_(value).bits;
    if (bits == LUA_RECORD_FROZEN) return 0;
    luaH_unpackinlinerecord(kind, bits, value);
  }
  else settt_(value, kind);
  return 1;
}

/* Keep the general lookup out of the inlined scan probes. */
LUAI_FUNC int luaJ_scanmiss (lua_State *L, TValue *dst,
                             const TValue *receiver, const TValue *key);

l_sinline int scanfield (lua_State *L, TValue *dst, const TValue *receiver,
                         const TValue *key, LuaRecordBorrow *hint) {
  Table *table;
  if (!ttistable(receiver)) return 0;
  table = hvalue(receiver);
  if (!luaC_tracing(L)) {
    if (hint->table == table) {
      TValue value;
      if (readinlinefield(table, hint->index, hint->kind, hint->layout, &value)) {
        if (isempty(&value)) return 0;
        setobj(L, dst, &value);
        return 1;
      }
    }
    if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == LUA_OBJECT_SHARED) {
      uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
      Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
      LuaRecordShape keys = luaH_recordshape(nodes);
      lu_byte tag;
      if (keys && luaH_readplainrecord(G(L), table, keys, tsvalue(key), dst,
                                       &tag, layout, hint))
        return 1;
    }
  }
  return luaJ_scanmiss(L, dst, receiver, key);
}

/* The prefix may span many stripes. Keep its full capacity and
** validate the layout before sampling a cell. Any retired cell is
** frozen, including when a writer switches to general Lua values. */
typedef struct LuaScanArray {
  Table *table;
  Value *first;
  uint64_t layout;
  unsigned size;
} LuaScanArray;

typedef struct LuaCapturedField {
  UpVal *cell;
  uint64_t binding;
  Table *table;
  LuaNamedBorrow field;
} LuaCapturedField;

/* All three emitters decode the biased integer from bits 7 through 51.
** The upper revision bits are not part of the signed value. */
_Static_assert(LUA_HASH_CELL_TAG_BITS == 7 && LUA_HASH_CELL_BODY_BITS == 45 &&
               offsetof(LuaHashCell, word) == 0 && LUA_TABLE_SPLIT_VALUES == 2,
               "compact field layout");

typedef struct LuaScanCache {
  LuaRecordBorrow fields[LUA_SCAN_FIELDS ? LUA_SCAN_FIELDS : 1];
  LuaScanArray dense;
  LuaCapturedField captures[LUA_SCAN_CAPTURES ? LUA_SCAN_CAPTURES : 1];
} LuaScanCache;

#define LUA_SCAN_FRAME_BYTES(alignment) \
  ((LUA_SCAN_FIELDS != 0 || LUA_SCAN_CAPTURES != 0 || LUA_SCAN_ARRAY_HINT != 0) \
     ? (sizeof(LuaScanCache) + (alignment) - 1) & ~cast_sizet((alignment) - 1) : 0)

/* Only read loops call scanshort and scanindex. Entry checks tracing
** and neither probe can park or call Lua. A new trace must rendezvous
** with this stack before scanning it. Writers still run concurrently. */
l_sinline int scanshort (lua_State *L, TValue *dst, const TValue *receiver,
                         const TValue *key) {
  TValue value;
  int slot;
  if (!ttistable(receiver)) return 0;
  slot = luaH_scanfield(hvalue(receiver), tsvalue(key), &value, 1);
  if (slot) {
    if (slot < 0) setnilvalue(dst);
    else setobj(L, dst, &value);
    return 1;
  }
  return luaJ_scanmiss(L, dst, receiver, key);
}

/* Keep general integer dispatch out of the two inlined array probes. */
static __attribute__((noinline)) int getinteger (
    lua_State *L, TValue *dst, const TValue *table, lua_Integer key) {
  TValue result;
  lu_byte tag;
  if (!ttistable(table) ||
      !luaH_trygetint(L, hvalue(table), key, &result, &tag) || luaV_needsindex(tag))
    return 0;
  setobj(L, dst, &result);
  return 1;
}

l_sinline int scanindex (lua_State *L, TValue *dst, const TValue *receiver,
                         const TValue *key, LuaScanArray *hint) {
  Table *table;
  TValue result;
  lua_Integer index;
  lua_Unsigned offset;
  Value *first;
  unsigned size;
  if (ttisshrstring(key)) return scanshort(L, dst, receiver, key);
  if (!ttistable(receiver) || !ttisinteger(key)) return 0;
  table = hvalue(receiver);
  index = ivalue(key);
  offset = l_castS2U(index) - 1;
  if (hint && hint->table == table && luaH_samelayout(table, hint->layout)) {
    first = hint->first;
    size = hint->size;
  }
  else {
    uint64_t layout;
    Value *array;
    if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED)
      goto slow;
    layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    if (layout & 1) goto slow;
    array = luaH_readarray(table);
    if (!(layout & LUA_TABLE_INTEGER_ARRAY)) {
      if (array && luaH_probeindex(G(L), array, layout, index, &result) &&
          luaH_samelayout(table, layout)) {
        setobj(L, dst, &result);
        return 1;
      }
      goto slow;
    }
    size = luaH_arraycapacity(array);
    if (!size || !luaH_samelayout(table, layout)) goto slow;
    first = arrayval(array, 0);
    if (hint) *hint = (LuaScanArray){table, first, layout, size};
  }
  if (offset < size) {
    Value *cell = luaH_integercell(first + 1, cast_uint(offset));
    lua_Integer n = luaH_partintload(cell);
    if (luaH_arrayintpresent(n)) {
      setivalue(dst, n);
      return 1;
    }
  }
 slow:
  return getinteger(L, dst, receiver, index);
}

l_sinline int scanuncachedindex (lua_State *L, TValue *dst,
                                const TValue *receiver, const TValue *key) {
  return scanindex(L, dst, receiver, key, NULL);
}

l_sinline int dependentindex (Instruction first, Instruction second) {
  return GET_OPCODE(second) == OP_GETTABLE && GETARG_C(second) == GETARG_A(first);
}

LUAI_FUNC int luaJ_scanpair (lua_State *L, TValue *key, const TValue *source,
                             const TValue *index, TValue *dst,
                             const TValue *receiver);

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

/* A private table and its inline hash have the same lifetime. A stack
** claim protects both. Check the current node address on every access
** because a previous call may have resized or shared the table. */
l_sinline int readinlinehash (lua_State *L, Table *table, TString *name,
                               TValue *dst) {
  Node *nodes;
  const TValue *slot;
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) ||
      luaC_tracing(L)) return 0;
  nodes = table->node;
  if (cast(uintptr_t, nodes) - cast(uintptr_t, table + 1) >= luaH_inlinebytes(table))
    return 0;
  lua_assert(!luaH_recordshape(nodes) && !luaH_hashdir(nodes));
  slot = luaH_shortslot(luaH_shortposition(nodes, name), name);
  if (isempty(slot)) return 0;
  setobj(L, dst, slot);
  return 1;
}

/* An opaque call may replace the environment, resize it or redefine the
** field. Validate the live capture before using any cached binding. */
l_sinline int readloopfield (LuaLoopFrame *frame, TValue *dst, unsigned index,
                             const TValue *key) {
  TValue table;
  if (!readcapture(frame->thread, frame->closure, &table, index)) return 0;
  if ((frame->detached || frame->access == LUA_LOOP_GUARDED) && ttistable(&table)) {
    Table *t = hvalue(&table);
    const LuaLoopBindings *cache = frame->bindings;
    TValue function;
    if (LUA_LOOP_BINDING_HINTS && cache &&
        cache->capture.key == cast(uintptr_t, tsvalue(key)) &&
        luaH_callcurrent(G(frame->thread), &cache->capture, t)) {
      setobj(frame->thread, dst, &cache->capture.value);
      return 1;
    }
    if (luaD_loopbinding(frame, t, tsvalue(key), &function, 0)) {
      setobj(frame->thread, dst, &function);
      return 1;
    }
    if (frame->access == LUA_LOOP_GUARDED) return 0;  /* upgrade failed */
  }
  else if (frame->access == LUA_LOOP_GUARDED && !luaD_loopstorage(frame))
    return 0;
  return getfield(frame->thread, dst, &table, key);
}

l_sinline int readborrowedfield (lua_State *L, Table *table,
                                 const LuaNamedBorrow *field, TValue *value) {
  int split = field->layout & LUA_TABLE_SPLIT_VALUES;
  if (!split && luaH_recordshape(field->nodes))
    return !luaC_tracing(L) &&
           readinlinefield(table, field->record.index, field->record.kind,
                           field->layout, value) && !isempty(value);
  if (!luaH_samelayout(table, field->layout)) return 0;
  if (!(split && field->compact && luaH_readcompact(field->compact, value)) &&
      !luaH_readvalue(G(L), &field->node->u.value_, &field->node->u.tt_,
                     value, field->layout)) return 0;
  return !isempty(value) && (!iscollectable(value) || !luaC_tracing(L)) &&
         luaH_samelayout(table, field->layout);
}

LUAI_FUNC int luaJ_refreshfield (lua_State *L, UpVal *cell, TValue *dst,
                                 const TValue *key, LuaCapturedField *cache);

/* A bounded burst retains the captured cell and the table image. The
** binding check loads the operand; the value is still read every time.
** No raw pointer from this cache crosses an admission change. */
l_sinline int readboundfield (lua_State *L, LClosure *closure, TValue *dst,
                             unsigned index, const TValue *key,
                             LuaCapturedField *cache) {
  UpVal *cell = luaF_capturecell(closure, index);
  TValue value;
  if (cache->cell == cell &&
      cache->binding == __atomic_load_n(&cell->sequence, __ATOMIC_ACQUIRE) &&
      readborrowedfield(L, cache->table, &cache->field, &value)) {
    setobj(L, dst, &value);
    return 1;
  }
  return luaJ_refreshfield(L, cell, dst, key, cache);
}

l_sinline int scanbinding (lua_State *L, LClosure *closure, TValue *dst,
                           Instruction ins, LuaCapturedField *cache) {
  return readboundfield(L, closure, dst, GETARG_B(ins),
                        closure->p->k + GETARG_C(ins), cache);
}

#undef LUA_CAPTURE_INLINE

/* Preserve the original EQ for metamethods and long string comparisons. */
l_sinline int comparevalues (const TValue *left, const TValue *right) {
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

l_sinline LUA_ARM_INLINE int writecapture (lua_State *L, LClosure *closure,
                         const TValue *value, unsigned index) {
  UpVal *cell = luaF_capturecell(closure, index);
  if (luaF_localupval(L, cell)) {
    if (!upisopen(cell) || iscollectable(value)) return 0;
    setobj(L, luaF_privateslot(L, cell), value);
    return 1;
  }
  /* Replacing a table must advance the binding version. Resume at
  ** SETUPVAL for any transition out of the general slot. */
  return luaF_trystoreinteger(cell, value);
}

#endif
