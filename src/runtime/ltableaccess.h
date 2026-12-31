/* Element versions and layout admission. See lua.h for license. */
#ifndef ltableaccess_h
#define ltableaccess_h

#include "lstate.h"
#include "lgc.h"
#include "laccess.h"
#include "ltable.h"

LUAI_DDEC(const TValue luaH_absentkey;)

/* Shared and possibly weak lookups retain their checked snapshots. */
LUAI_FUNC int luaH_trygetkey (lua_State *, Table *, const TValue *, TValue *,
                             lu_byte *);
LUAI_FUNC int luaH_trygetsharedint (lua_State *, Table *, lua_Integer,
                                    TValue *, lu_byte *);
LUAI_FUNC int luaH_trygetsharedshortstr (lua_State *, Table *, TString *,
                                         TValue *, lu_byte *);
LUAI_FUNC int luaH_readproxyindex (lua_State *, Table *, TValue *);
#if LUA_ARM_VARIANTS || LUA_AARCH64_RCPC
LUAI_FUNC int luaH_trygetsharedshortstr_ordered (lua_State *, Table *, TString *,
                                                TValue *, lu_byte *);
#endif
LUAI_FUNC int luaH_trygetshortslot (lua_State *, Table *, TString *, TValue *,
                                    lu_byte *, unsigned *);
/* A tagged shape selects an inline field. A flat image selects a node.
** A captured split field replaces the image base with the address of
** its optional compact cell. All locations expire at the next safepoint. */
typedef struct LuaNamedBorrow {
  union {
    const Node *nodes;
    const LuaHashCell *compact;
  };
  union {
    const Node *node;
    struct { lu_byte index, kind; } record;
  };
  uint64_t layout;
} LuaNamedBorrow;

LUAI_FUNC int luaH_trygetloophash (lua_State *, Table *, TString *, TValue *,
                                  lu_byte *, LuaNamedBorrow *);
/* Caller holds managed admission or a shared read ticket. Only a strong,
** present field succeeds. */
LUAI_FUNC int luaH_readsharedname (lua_State *, Table *, const char *, size_t,
                                    TValue *, LuaRegistryField *);
LUAI_FUNC int luaH_readregistrykey (lua_State *, Table *, TString *,
                                     TValue *, LuaRegistryBinding *);
/* Zero leaves the assignment pending, minus one leaves only the read pending. */
LUAI_FUNC int luaH_trysetshortslotread (lua_State *, Table *, TString *,
                                       TValue *, unsigned);
/* A shared read ticket acquired outside marking also retains weak fields. */
LUAI_FUNC int luaH_readsharedpointer (lua_State *, Table *, void *, TValue *);
LUAI_FUNC lu_byte luaH_getinthash (Table *, lua_Integer, TValue *);

/* Bound the chain walk while the native caller holds a stack ticket. */
l_sinline int luaH_smallhash (const Node *nodes) {
  enum { MAX_NATIVE_HASH_NODES = 16 };
  return luaH_hashdir(nodes) == NULL && luaH_nodesize(nodes) <= MAX_NATIVE_HASH_NODES;
}

l_sinline unsigned luaH_indexin (lua_Integer key, unsigned limit) {
  return (l_castS2U(key) - 1u < limit) ? cast_uint(key) : 0;
}

l_sinline Node *luaH_shortposition (Node *nodes, TString *key) {
  return nodes + lmod(key->hash, twoto(nodes->u.lsize));
}

l_sinline unsigned luaH_distributedpart (lua_Unsigned bits) {
  return 1 + cast_uint(luaH_foldhashkey(bits) % LUA_HASH_SHARDS);
}

/* A private table can already have an integer directory. Resolve its
** ordinary hash lane under ownership before probing a short name. */
l_sinline Node *luaH_ownedshortposition (Node *image, TString *key) {
  LuaHashDirectory *dir = luaH_hashdir(image);
  if (dir != NULL)
    image = luaH_part(dir, luaH_distributedpart(key->hash))->nodes;
  return luaH_shortposition(image, key);
}

l_sinline const TValue *luaH_shortslot (Node *node, TString *key) {
  lua_assert(strisinterned(key));
  for (;;) {
    int next;
    if (keyisshrstr(node) && keystrval(node) == key) return gval(node);
    next = gnext(node);
    if (next == 0) return &luaH_absentkey;
    node += next;
  }
}

l_sinline lu_byte luaH_hashvalue (const TValue *value, TValue *result) {
  if (!ttisnil(value)) setobj(cast(lua_State *, NULL), result, value);
  return ttypetag(value);
}

l_sinline lu_byte luaH_arrayvalue (Table *table, unsigned index, TValue *result) {
  lu_byte tag = *getArrTag(table, index);
  if (!tagisempty(tag)) farr2val(table, index, tag, result);
  return tag;
}

/* A frozen strong table's write barriers retain its edges. Until the marker
** freezes the mode, an owner can still attach a weak metatable this cycle. */
l_sinline lu_byte luaH_privatevalue (lua_State *L, Table *table, TValue *result,
                                      lu_byte tag) {
  if (!tagisempty(tag)) {
    if (iscollectable(result) && luaC_tracing(L) &&
        !luaC_weakvalid(G(L), luaC_tablestate(table)))
      luaC_traceobject(L, gcvalue(result));
    return tag;
  }
  if (__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL)
    return LUA_VABSTKEY;
  setnilvalue(result);
  return LUA_VNIL;
}

l_sinline int luaH_trygetint (lua_State *L, Table *table, lua_Integer key,
                              TValue *result, lu_byte *tag) {
  unsigned index;
  lu_byte found;
  if (!luaA_localtable(L, table))
    return luaH_trygetsharedint(L, table, key, result, tag);
  index = luaH_indexin(key, table->asize);
  found = index != 0 ? luaH_arrayvalue(table, index - 1, result)
                     : luaH_getinthash(table, key, result);
  *tag = luaH_privatevalue(L, table, result, found);
  return 1;
}

/* Raw lookup in a private table. The caller handles marking and misses. */
l_sinline lu_byte luaH_localshort (Table *table, TString *key, TValue *result) {
  Node *nodes = table->node;
  LuaRecordShape keys = luaH_recordshape(nodes);
  if (keys != 0) {
    unsigned index = luaH_recordindex(keys, key);
    return index < luaH_recordcount(keys)
      ? luaH_recordlocalvalue(luaH_inlinerecordvalues(table) + index,
                              luaH_recordtag(table->arraydata, index), result)
      : LUA_VABSTKEY;
  }
  return luaH_hashvalue(luaH_shortslot(luaH_ownedshortposition(nodes, key), key),
                         result);
}

l_sinline LUA_ARM_INLINE int luaH_trygetshortmode (lua_State *L, Table *table,
                    TString *key, TValue *result, lu_byte *tag, int ordered) {
  if (!luaA_localtable(L, table)) {
#if LUA_ARM_VARIANTS || LUA_AARCH64_RCPC
    if (ordered) return luaH_trygetsharedshortstr_ordered(L, table, key, result, tag);
#else
    UNUSED(ordered);
#endif
    return luaH_trygetsharedshortstr(L, table, key, result, tag);
  }
  *tag = luaH_privatevalue(L, table, result, luaH_localshort(table, key, result));
  return 1;
}

/* A private receiver can still have a shared metatable. Resolve its current
** __index with raw lookup semantics on every miss. */
l_sinline int luaH_readindex (lua_State *L, Table *mt, TValue *method) {
  if (!luaC_tracing(L) && luaA_localtable(L, mt) &&
      !(__atomic_load_n(&mt->sequence, __ATOMIC_RELAXED) & 1)) {
    lu_byte tag = luaH_localshort(mt, G(L)->tmname[TM_INDEX], method);
    if (tagisempty(tag)) setnilvalue(method);
  }
  else return luaH_readshortstr(G(L), L, mt, G(L)->tmname[TM_INDEX], method);
  return 1;
}

/* A private receiver cannot gain a missing key or change metatables while
** we own its stack. */
l_sinline int luaH_privateindex (lua_State *L, Table *table) {
  return luaA_localtable(L, table) &&
         !(__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1);
}

l_sinline int luaH_indexmethod (lua_State *L, Table *table, const TValue *key,
                               TValue *method) {
  if (!luaH_privateindex(L, table))
    return ttisstring(key) && luaH_readproxyindex(L, table, method);
  if (table->metatable != NULL) return luaH_readindex(L, table->metatable, method);
  setnilvalue(method);
  return 1;
}

l_sinline int luaH_trygetshortstr (lua_State *L, Table *table, TString *key,
                                   TValue *result, lu_byte *tag) {
  return luaH_trygetshortmode(L, table, key, result, tag, 0);
}

#if LUA_ARM_VARIANTS || LUA_AARCH64_RCPC
l_sinline LUA_ARM_INLINE int luaH_trygetshortstr_ordered (lua_State *L,
                         Table *table, TString *key, TValue *result, lu_byte *tag) {
  return luaH_trygetshortmode(L, table, key, result, tag, 1);
}
#endif

/* Nonparking lookup. A successful read can report an absent key. */
l_sinline int luaH_tryget (lua_State *L, Table *table, const TValue *key,
                           TValue *result, lu_byte *tag) {
  if (ttisinteger(key)) return luaH_trygetint(L, table, ivalue(key), result, tag);
  if (ttisshrstring(key))
    return luaH_trygetshortstr(L, table, tsvalue(key), result, tag);
  return luaH_trygetkey(L, table, key, result, tag);
}

/* Complete a raw hit or resolve the receiver's __index without a wait.
** A known miss was observed under this same uninterrupted stack admission. */
l_sinline int luaH_tryindex (lua_State *L, Table *table, const TValue *key,
                              TValue *result, TValue *method, lu_byte *tag,
                              int miss) {
  if (!miss) {
    if (!luaH_tryget(L, table, key, result, tag)) return 0;
    if (*tag != LUA_VABSTKEY) {
      setnilvalue(method);
      return 1;
    }
  }
  if (!luaH_indexmethod(L, table, key, method)) return 0;
  if (ttisnil(method)) {
    setnilvalue(result);
    *tag = LUA_VNIL;
  }
  else *tag = LUA_VABSTKEY;
  return 1;
}

l_sinline unsigned luaH_writerindex (const void *slot) {
  uintptr_t address = cast(uintptr_t, slot);
  return cast_uint((address >> 3) ^ (address >> 12)) & (LUA_TABLE_WRITERS - 1);
}

l_sinline LuaTableWriter *luaH_writer (global_State *g, const Value *slot) {
  return &g->table_writers[luaH_writerindex(slot)];
}

/* A busy row need only stop a read of the element it owns. The second
** sequence check validates that identity against reuse of the row. */
l_sinline int luaH_readrow (LuaTableWriter *writer, const Value *payload,
                            uint64_t *before) {
  *before = __atomic_load_n(&writer->sequence, __ATOMIC_ACQUIRE);
  return !(*before & 1) ||
    __atomic_load_n(&writer->slot, __ATOMIC_ACQUIRE) != cast(uintptr_t, payload);
}

l_sinline int luaH_samerow (const LuaTableWriter *writer, uint64_t before) {
  return writer == NULL ||
         __atomic_load_n(&writer->sequence, __ATOMIC_ACQUIRE) == before;
}

l_sinline void luaH_beginrow (LuaTableWriter *writer, Value *slot) {
  uint64_t sequence = __atomic_load_n(&writer->sequence, __ATOMIC_RELAXED);
  lua_assert(!(sequence & 1));
  __atomic_store_n(&writer->slot, cast(uintptr_t, slot), __ATOMIC_RELEASE);
  __atomic_store_n(&writer->sequence, sequence + 1, __ATOMIC_RELEASE);
}

l_sinline int luaH_readvalue (global_State *g, const Value *payload,
                              const lu_byte *tag, TValue *value, uint64_t layout) {
  LuaTableWriter *writer = NULL;
  uint64_t before = 0;
  if (layout & LUA_TABLE_SPLIT_VALUES) {
    writer = luaH_writer(g, payload);
    if (!luaH_readrow(writer, payload, &before)) return 0;
  }
  /* An empty slot's first value is published by its tag. */
  value->tt_ = __atomic_load_n(tag, __ATOMIC_ACQUIRE);
  __atomic_load(payload, &value->value_, __ATOMIC_ACQUIRE);
  return luaH_samerow(writer, before);
}

/* The storage ticket retains the array and its bound. The caller must
** validate the layout before consuming any of the sampled values. */
l_sinline int luaH_probeindex (global_State *g, Value *array, uint64_t layout,
                               lua_Integer index, TValue *value) {
  unsigned k = luaH_indexin(index, arraycapacity(array));
  return k != 0 &&
    luaH_readvalue(g, array - k, arraytag(array, k - 1), value, layout) &&
    !isempty(value);
}

/* The low seven bits are a Lua tag. Zero leaves the ordinary node
** authoritative. A 45-bit body holds an eight-byte-aligned 48-bit address.
** The upper twelve bits carry a revision that closes the cell on saturation. */
enum { LUA_HASH_CELL_TAG_BITS = 7, LUA_HASH_CELL_BODY_BITS = 45 };
#define LUA_HASH_CELL_TAG (UINT64_C(127))
#define LUA_HASH_CELL_LIMIT (UINT64_C(1) << LUA_HASH_CELL_BODY_BITS)
#define LUA_HASH_CELL_BIAS (LUA_HASH_CELL_LIMIT / 2)
#define LUA_HASH_CELL_STEP (LUA_HASH_CELL_LIMIT << LUA_HASH_CELL_TAG_BITS)
#define LUA_HASH_CELL_EPOCH (~(LUA_HASH_CELL_STEP - 1))

l_sinline int lightindexslot (const Node *node, TString *key,
                              TValue *value, int nativeonly) {
  lu_byte tag;
  if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) != ctb(LUA_VSHRSTR) ||
      __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE) != obj2gco(key))
    return 0;
  tag = __atomic_load_n(&node->u.tt_, __ATOMIC_ACQUIRE);
  if (nativeonly ? tag != LUA_VLCF : !tagislcf(tag)) return 0;
  settt_(value, tag);
  __atomic_load(&node->u.value_, &value->value_, __ATOMIC_ACQUIRE);
  return 1;
}

/* Validate weak identity against a live table. No node is dereferenced
** here, so a detached carrier only needs to exclude collection. */
l_sinline int luaH_callcurrent (global_State *g, const LuaLoopBinding *cache,
                                const Table *table) {
  return cache->table == cast(uintptr_t, table) &&
         cache->epoch == g->strcache_epoch &&
         luaH_samelayout(table, cache->layout) &&
         luaH_samerow(cache->writer, cache->revision);
}

/* Read the current value under storage admission, using the previous
** bucket as a hint. A native method requires an ordinary C
** function. A captured field can also carry a managed call kind.
** A split image without compact cells may update the tag and payload
** independently, so it requires ordinary dispatch. */
l_sinline __attribute__((always_inline)) int luaH_readcallfield (
    Table *table, TString *key, unsigned *hint, TValue *function, int nativeonly) {
  uint64_t layout;
  const Node *nodes;
  unsigned size, index, steps;
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (layout & 1) return 0;
  nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (luaH_hashdir(nodes) != NULL || luaH_recordshape(nodes) != 0) return 0;
  if ((layout & LUA_TABLE_SPLIT_VALUES) && !(nodes->u.hashflags & LUA_HASH_CELLS))
    return 0;
  size = twoto(nodes->u.lsize);
  index = *hint;
  if (index < size &&
      lightindexslot(nodes + index, key, function, nativeonly))
    goto found;
  index = lmod(key->hash, size);
  for (steps = 0; steps < 3 && index < size; steps++) {
    const Node *node = nodes + index;
    int next;
    if (lightindexslot(node, key, function, nativeonly)) goto found;
    next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    if (next == 0) break;
    index += cast_uint(next);
  }
  return 0;
 found:
  /* A populated compact cell supersedes the flat value, including
  ** when the name has been deleted or rebound to a Lua closure. */
  if ((layout & LUA_TABLE_SPLIT_VALUES) &&
      (__atomic_load_n(&luaH_hashcell(nodes, nodes + index)->word,
                       __ATOMIC_ACQUIRE) & LUA_HASH_CELL_TAG))
    return 0;
  if (!luaH_samelayout(table, layout)) return 0;
  if (*hint != index) *hint = index;
  return 1;
}

l_sinline uint64_t luaH_hashcellbody (uint64_t word) {
  return (word >> LUA_HASH_CELL_TAG_BITS) & (LUA_HASH_CELL_LIMIT - 1);
}

l_sinline uint64_t luaH_packhash (const TValue *value, unsigned hash) {
  uint64_t body;
  lu_byte tag = rawtt(value);
  if (ttisnil(value)) {
    tag = LUA_VEMPTY;
    body = hash;
  }
  else if (ttisinteger(value)) body = l_castS2U(ivalue(value)) + LUA_HASH_CELL_BIAS;
  else if (iscollectable(value)) {
    uintptr_t pointer = cast(uintptr_t, gcvalue(value));
    if (pointer & 7) return 0;
    body = pointer >> 3;
  }
  else if (ttisboolean(value)) body = 0;
  else return 0;
  return body < LUA_HASH_CELL_LIMIT
    ? (body << LUA_HASH_CELL_TAG_BITS) | tag : 0;
}

l_sinline void luaH_unpackhash (uint64_t word, TValue *value) {
  lu_byte tag = cast_byte(word & LUA_HASH_CELL_TAG);
  uint64_t body = luaH_hashcellbody(word);
  if (tag & BIT_ISCOLLECTABLE) val_(value).gc = cast(GCObject *, cast(uintptr_t, body << 3));
  else if (tag == LUA_VNUMINT) val_(value).i = l_castU2S(body - LUA_HASH_CELL_BIAS);
  else val_(value).bits = body;
  settt_(value, tag);
}

l_sinline lu_byte luaH_readhashkey (const Node *nodes, const Node *node,
                                    uint64_t layout) {
  if ((layout & LUA_TABLE_SPLIT_VALUES) && (nodes->u.hashflags & LUA_HASH_CELLS)) {
    uint64_t word = __atomic_load_n(&luaH_hashcell(nodes, node)->word,
                                      __ATOMIC_ACQUIRE);
    lu_byte tag = cast_byte(word & LUA_HASH_CELL_TAG);
    if (tag != 0) return tag == LUA_VEMPTY ? LUA_TDEADSTR : ctb(LUA_VSHRSTR);
  }
  return __atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE);
}

l_sinline int luaH_readcompact (const LuaHashCell *cell, TValue *value) {
  uint64_t word = __atomic_load_n(&cell->word, __ATOMIC_ACQUIRE);
  if (!(word & LUA_HASH_CELL_TAG)) return 0;
  luaH_unpackhash(word, value);
  return 1;
}

l_sinline int luaH_readhashvalue (global_State *g, const Node *nodes,
                                  const Node *node,
                                  TValue *value, uint64_t layout) {
  if ((layout & LUA_TABLE_SPLIT_VALUES) && (nodes->u.hashflags & LUA_HASH_CELLS) &&
      luaH_readcompact(luaH_hashcell(nodes, node), value)) return 1;
  return luaH_readvalue(g, &node->u.value_, &node->u.tt_, value, layout);
}

LUAI_FUNC int luaH_offeratomic (Table *, uint64_t);
LUAI_FUNC int luaH_replacehashcell (LuaHashCell *, uint64_t *, uint64_t);
LUAI_FUNC void luaH_syncatomic (Table *);

l_sinline int luaH_readpackedrecord (Table *table, unsigned index, lu_byte kind,
                                     TValue *value) {
  const Value *payload = luaH_inlinerecordvalues(table) + index;
  uint64_t bits = __atomic_load_n(&payload->bits, __ATOMIC_ACQUIRE);
  if (bits == LUA_RECORD_FROZEN) return 0;
  luaH_unpackinlinerecord(kind, bits, value);
  return 1;
}

/* A split slot's tag must be sampled within the writer row's version.
** The storage epoch retains the backing through layout validation. */
l_sinline int luaH_readsplitrecord (global_State *g, Table *table,
    const LuaRecordStorage *backing, unsigned index, lu_byte tag,
    TValue *value, uint64_t layout) {
  const Value *payload = luaH_inlinerecordvalues(table) + index;
  LuaTableWriter *writer = NULL;
  uint64_t before = 0;
  if (tag == LUA_RECORD_WIDE) {
    LuaRecordField field;
    lu_byte found;
    if (!luaH_tryloadwide(&backing->fields[index], &field)) return 0;
    found = luaH_unpackwide(field, value);
    settt_(value, found);
    return found != LUA_RECORD_WIDE_FROZEN;
  }
  if (layout & LUA_TABLE_SPLIT_VALUES) {
    uintptr_t tags;
    writer = luaH_writer(g, payload);
    if (!luaH_readrow(writer, payload, &before)) return 0;
    tags = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
    if ((tags & (LUA_RECORD_TAGS | LUA_RECORD_BACKING)) != LUA_RECORD_TAGS)
      return 0;
    tag = luaH_recordtag(tags, index);
    if (luaH_recordinline(tag)) return 0;
  }
  settt_(value, tag);
  if (!isempty(value)) __atomic_load(payload, &value->value_, __ATOMIC_ACQUIRE);
  return luaH_samerow(writer, before);
}

l_sinline int luaH_readrecord (global_State *g, Table *table, uintptr_t image,
                               unsigned index, TValue *value, uint64_t layout) {
  LuaRecordStorage *backing;
  lu_byte tag;
  if (!(image & LUA_RECORD_TAGS)) return 0;
  backing = luaH_recordbacking(image);
  tag = luaH_recordtag(backing != NULL
                       ? __atomic_load_n(&backing->tags, __ATOMIC_ACQUIRE)
                       : image, index);
  if (luaH_recordinline(tag))
    return luaH_readpackedrecord(table, index, tag, value);
  return luaH_readsplitrecord(g, table, backing, index, tag, value, layout);
}

/* Each scan slot belongs to one constant key. The immutable shape
** identifies its position across records, while the tag image identifies
** the storage kind. Never retain either beyond storage admission. */
typedef struct LuaRecordBorrow {
  Table *table;
  LuaRecordShape shape;
  uint64_t layout;
  uintptr_t image;
  unsigned index;
  lu_byte kind;
} LuaRecordBorrow;

/* Uncontended compact records have inline tags and payloads. Validate
** the layout after sampling them. Leave split, wide, frozen and absent
** fields to the general reader. */
l_sinline int luaH_readplainrecord (global_State *g, Table *table,
                                   LuaRecordShape keys, TString *key,
                                   TValue *result, lu_byte *tag, uint64_t layout,
                                   LuaRecordBorrow *borrow) {
  unsigned i;
  uintptr_t image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
  TValue value;
  if ((layout & (1 | LUA_TABLE_SPLIT_VALUES)) ||
      (image & (LUA_RECORD_TAGS | LUA_RECORD_BACKING)) != LUA_RECORD_TAGS)
    return 0;
  if (borrow != NULL && borrow->shape == keys) i = borrow->index;
  else {
    i = luaH_recordindex(keys, key);
    if (i >= luaH_recordcount(keys)) return 0;
  }
  if (!luaH_readrecord(g, table, image, i, &value, layout) || isempty(&value) ||
      !luaH_samelayout(table, layout)) return 0;
  if (borrow != NULL)
    *borrow = (LuaRecordBorrow){table, keys, layout, image, i,
                                luaH_recordtag(image, i)};
  *tag = luaH_hashvalue(&value, result);
  return 1;
}

l_sinline int luaH_strongaccess (lua_State *L, Table *table) {
  return !luaC_tracing(L) || luaC_strongtable(G(L), table);
}

l_sinline LUA_ARM_INLINE int luaH_sharedwriteallowed (lua_State *L, Table *table) {
  return !luaW_stopped(&G(L)->world) &&
    !(gettableflags(table) & (LUA_TABLE_DIRECT_INDEX | LUA_TABLE_STRING_RANGES)) &&
    luaH_strongaccess(L, table);
}

l_sinline int luaH_casarrayinteger (Value *cell, lua_Integer value) {
  lua_Integer old = luaH_partintload(cell);
  return (old == LUA_PART_EMPTY || luaH_arrayintpresent(old)) &&
    __atomic_compare_exchange_n(&cell->i, &old, value, 0,
                                 __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* The owned search accepts this hint. The empty hash makes size+1 absent
** for the sampled layout. Reading the last tag needs no payload snapshot,
** but a weak value may need the collector's pending cutoff applied. */
l_sinline unsigned luaH_cachedborder (lua_State *L, Table *table, int nometa) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Value *array;
  unsigned size;
  lu_byte tag;
  if ((layout & 1) ||
      (nometa && __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL) ||
      __atomic_load_n(&table->node, __ATOMIC_ACQUIRE) != &luaH_dummynode)
    return 0;
  array = luaH_readarray(table);
  if (array == NULL) return 0;
  size = arraycapacity(array);
  if (luaH_arrayhint(array) != size)
    return 0;
  if (layout & LUA_TABLE_INTEGER_ARRAY) {
    lua_Integer integer;
    if (!luaH_samelayout(table, layout)) return 0;
    integer = luaH_partintload(luaH_integercell(array, size - 1));
    return luaH_arrayintpresent(integer) && luaH_samelayout(table, layout) ? size : 0;
  }
  tag = __atomic_load_n(arraytag(array, size - 1), __ATOMIC_ACQUIRE);
  if (!tagisempty(tag) &&
      (!(tag & BIT_ISCOLLECTABLE) || luaH_strongaccess(L, table)) &&
      luaH_samelayout(table, layout)) return size;
  return 0;
}

LUAI_FUNC LuaTableWriter *luaH_claimwriter (lua_State *, Table *, const void *, uint64_t);
LUAI_FUNC LuaTableWriter *luaH_borrowlayout (lua_State *, Table *, const void *, uint64_t);
LUAI_FUNC int luaH_beginsplit (Table *, LuaTableWriter *, Value *, uint64_t);
LUAI_FUNC void luaH_releasewriter (lua_State *, Table *, LuaTableWriter *);
/* Only registry transactions combine the stack and shared ticket bits.
** The last array lane is outside the set used by string hash writes. */
enum { LUA_MAIN_REFS = LUA_ARRAY_SHARDS };
_Static_assert(LUA_ARRAY_SHARDS > LUA_HASH_SHARDS, "separate reference lane");
l_sinline int luaH_mainrefs (global_State *g) {
  unsigned mask = LUA_GATE_VALUES | LUA_GATE_SHARED_READ;
  return (__atomic_load_n(&mainthread(g)->stack_gate.values,
                          __ATOMIC_SEQ_CST) & mask) == mask;
}

/* Reserve just the writer bit. Before touching any cells the claimant
** must check for conflicting owners and validate its layout. */
l_sinline int luaH_tryclosepart (LuaHashPart *part) {
  unsigned gate = __atomic_load_n(&part->gate, __ATOMIC_RELAXED);
  return !(gate & LUA_HASH_WRITING) &&
    __atomic_compare_exchange_n(&part->gate, &gate, gate | LUA_HASH_WRITING,
                                0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

/* One grants admission, zero rejects the layout, and minus one means busy. */
LUAI_FUNC int luaH_claimpart (lua_State *, Table *, LuaHashPart *, uint64_t);
LUAI_FUNC void luaH_releasepart (lua_State *, Table *, LuaHashPart *);
typedef struct LuaPartNotice {
  LuaHashPart *part;
  unsigned flags;
} LuaPartNotice;
LUAI_FUNC int luaH_tryclaimpart (lua_State *, Table *, LuaHashPart *,
                                uint64_t, LuaPartNotice *);
LUAI_FUNC void luaH_openpart (Table *, LuaHashPart *, LuaPartNotice *);
LUAI_FUNC void luaH_notifypart (lua_State *, const LuaPartNotice *);
LUAI_FUNC int luaH_absentshort (Table *, TString *);

/* A flat hash adds new keys under layout ownership. Reviving a retired
** slot first advertises split values. Sample the layout before the
** absence bit so a completed writer's invalidation is visible. */
l_sinline int luaH_absentmethod (lua_State *L, Table *mt, unsigned event) {
  uint64_t layout;
  lua_assert(event <= TM_EQ);
  if (!(luaA_tableowner(mt) & LUA_OBJECT_SHARED)) return 0;
  layout = __atomic_load_n(&mt->sequence, __ATOMIC_ACQUIRE);
  if (!(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
      (gettableflags(mt) & (1u << event))) {
    Node *nodes = __atomic_load_n(&mt->node, __ATOMIC_ACQUIRE);
    if (!luaH_recordshape(nodes) && !luaH_hashdir(nodes) &&
        luaH_samelayout(mt, layout)) return 1;
  }
  return luaH_absentshort(mt, G(L)->tmname[event]);
}
LUAI_FUNC int luaH_probenonflat (global_State *, Table *, Node *, uint64_t,
                                TString *, TValue *);

/* The value tag orders insertion into a tombstone. The caller retains
** this flat image and validates its layout after sampling the payload. */
l_sinline int luaH_readflatnode (const Node *node, TString *key, TValue *v) {
  if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) != ctb(LUA_VSHRSTR))
    return 0;
  v->tt_ = __atomic_load_n(&node->u.tt_, __ATOMIC_ACQUIRE);
  if (isempty(v) ||
      __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE) != obj2gco(key))
    return 0;
  __atomic_load(&node->u.value_, &v->value_, __ATOMIC_ACQUIRE);
  return 1;
}

/* Admission retains the node allocation while this reader samples a short
** collision chain. A payload published into an empty slot is ordered by
** the value tag. Acquiring each sampled component ensures a reader that
** observes a newer layout also observes its preceding reservation.
** Return a one-based slot on a hit and zero for ordinary dispatch.
** Indexing can also return -1 for a validated miss without a metatable. */
l_sinline __attribute__((always_inline)) int luaH_scanflatshort (
    Table *table, const Node *nodes, TString *key, uint64_t layout,
    TValue *value, int indexing) {
  unsigned size = twoto(nodes->u.lsize);
  unsigned index = lmod(key->hash, size);
  unsigned step;
  for (step = 0; step < 4; ++step) {
    const Node *node = nodes + index;
    int next;
    if (luaH_readflatnode(node, key, value))
      return luaH_equallayout(__atomic_load_n(&table->sequence, __ATOMIC_RELAXED),
                              layout) ? cast_int(index + 1) : 0;
    next = __atomic_load_n(&node->u.next,
                           indexing ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED);
    if (!next) {
      if (indexing && !__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) &&
          luaH_samelayout(table, layout)) return -1;
      break;
    }
    index += cast_uint(next);
    if (index >= size) break;
  }
  return 0;
}

l_sinline int luaH_plainhash (const Node *nodes, uint64_t layout) {
  return !(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
         !(cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG));
}

/* A storage ticket retains the sampled image through validation. A positive
** result is a one-based flat slot. Other hits return -1 and zero means the
** lookup needs ordinary dispatch. */
l_sinline __attribute__((always_inline)) int luaH_probeshort (
    global_State *g, Table *table, TString *key, TValue *value) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (luaH_plainhash(nodes, layout))
    return luaH_scanflatshort(table, nodes, key, layout, value, 0);
  return luaH_probenonflat(g, table, nodes, layout, key, value);
}

/* A managed reader can probe a shared flat image without retaining
** a bucket pointer. The caller excludes tracing or discards the result. */
l_sinline __attribute__((always_inline)) int luaH_scanfield (
    Table *table, TString *key, TValue *value, int indexing) {
  uint64_t layout;
  Node *nodes;
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED)
    return 0;
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (!luaH_plainhash(nodes, layout)) return 0;
  return luaH_scanflatshort(table, nodes, key, layout, value, indexing);
}

/* The host can borrow a hint before its first string. Other stacks use
** the private cache only when it already exists. */
l_sinline LuaRegistryReference *luaH_refhint (lua_State *L) {
#if LUA_REGISTRY_REFERENCE_HINTS
  if (L->host_cache) return &G(L)->host_reference;
  return L->strcache != NULL ? &L->strcache->reference : NULL;
#else
  UNUSED(L);
  return NULL;
#endif
}

/* The stack owner has exclusive use of this hint. The storage ticket
** retains a matching registry and its blocks through the read. Array
** growth preserves published slots. Same-type writes need not advance
** a version, so always read the current value from the slot. */
l_sinline int luaH_cachedref (lua_State *L, lua_Integer key, TValue *value) {
  const LuaRegistryReference *hint = luaH_refhint(L);
  global_State *g = G(L);
  if (hint && hint->key == key &&
      hint->binding == __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE) &&
      luaH_samelayout(hint->table, hint->layout)) {
    const LuaHashPart *part = hint->part;
    uint64_t revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
    if (revision & 1) return 0;
    if (__atomic_load_n(&part->block_version, __ATOMIC_ACQUIRE) ==
        hint->block_version) {
      luaH_readvalue(g, hint->payload, hint->tag, value, 0);
      return luaH_samelayout(hint->table, hint->layout) &&
             __atomic_load_n(&part->version, __ATOMIC_ACQUIRE) == revision &&
             !isempty(value);
    }
  }
  return 0;
}

LUAI_FUNC int luaH_readref (lua_State *, lua_Integer, TValue *);
LUAI_FUNC int luaH_tryref (lua_State *, Table *, const TValue *, LuaPartNotice *);
LUAI_FUNC int luaH_tryunref (lua_State *, Table *, int, LuaPartNotice *);
LUAI_FUNC void luaH_waitpart (lua_State *, LuaHashPart *);
LUAI_FUNC int luaH_quiescewriters (lua_State *, Table *, int);
/* Inputs remain rooted; NULL drains all rows, otherwise wait for one row. */
LUAI_FUNC void luaH_waitwriters (lua_State *, Table *, LuaTableWriter *);
LUAI_FUNC int luaH_waitlayout (lua_State *, Table *);
LUAI_FUNC void luaH_elementstore (lua_State *, Table *, Value *, lu_byte *,
                                 const TValue *);
LUAI_FUNC void luaH_recordstore (lua_State *, Table *, Value *, uintptr_t *,
                                unsigned, lu_byte, const TValue *);
#endif
