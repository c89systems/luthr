/*
** $Id: ltable.h $
** Lua tables (hash)
** See Copyright Notice in lua.h
*/

#ifndef ltable_h
#define ltable_h

#include <pthread.h>
#include "larmvariant.h"
#include "lmempage.h"
#include "lobject.h"

#define gnode(t,i)	(&(t)->node[i])
#define gval(n)		(&(n)->i_val)
#define gnext(n)	((n)->u.next)
#define setnext(n,v) __atomic_store_n(&(n)->u.next, (v), __ATOMIC_RELEASE)


/*
** Clear all bits of fast-access metamethods, which means that the table
** may have any of these metamethods. (First access that fails after the
** clearing will set the bit again.)
*/
#define gettableflags(t) __atomic_load_n(&(t)->flags, __ATOMIC_ACQUIRE)
#define settableflags(t,f) __atomic_store_n(&(t)->flags, (f), __ATOMIC_RELEASE)
#define invalidateTMcache(t) \
  { if (__atomic_load_n(&(t)->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) \
      __atomic_fetch_and(&(t)->flags, cast_byte(~maskflags), __ATOMIC_RELAXED); \
    else settableflags(t, gettableflags(t) & cast_byte(~maskflags)); }


LUAI_DDEC(const Node luaH_dummynode;)

/* Writer groups only help the next layout owner find outstanding claims.
** Readers still validate the layout generation and split-value flag. */
l_sinline LUA_ARM_INLINE int luaH_equallayout (uint64_t current, uint64_t layout) {
  return ((current ^ layout) & ~cast(uint64_t, LUA_TABLE_WRITER_GROUP_MASK)) == 0;
}

l_sinline LUA_ARM_INLINE int luaH_samelayout (const Table *table, uint64_t layout) {
  return luaH_equallayout(__atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE),
                          layout);
}

/* The node field points to the constructor's immutable shape, a single
** interned name or an array of names. The array word holds either inline
** tags or a pointer to tags and full-width slots.
** Both forms keep the low bit set, unlike an ordinary array pointer. */
#define LUA_RECORD_TAG cast(uintptr_t, 2)
#define LUA_RECORD_SINGLE cast(uintptr_t, 4)
#define LUA_RECORD_SHAPE_MASK (LUA_RECORD_TAG | LUA_RECORD_SINGLE)
_Static_assert(_Alignof(Table) >= 8 && _Alignof(TString) >= 8,
               "record shape pointer tags");
#define LUA_RECORD_TAGS cast(uintptr_t, 1)
#define LUA_RECORD_BACKING cast(uintptr_t, 2)
/* The packed marker is outside the Lua tag range and carries no GC edge. */
enum { LUA_RECORD_MAX_FIELDS = 4, LUA_RECORD_PACKED = 0x3f,
       LUA_RECORD_WIDE = 0x3e, LUA_RECORD_WIDE_FROZEN = 0x3d,
       LUA_RECORD_FLOAT = 0x3c };
#define LUA_RECORD_FROZEN UINT64_MAX
#define LUA_RECORD_FLOAT_EMPTY (UINT64_MAX - 1)
#if UINTPTR_MAX == UINT32_MAX
/* The leaf builtin is the only value tag that uses its eighth bit. */
enum { LUA_RECORD_TAG_BASE = 2, LUA_RECORD_TAG_WIDTH = 7,
       LUA_RECORD_BUILTIN = 0x3b };
#else
enum { LUA_RECORD_TAG_BASE = 8, LUA_RECORD_TAG_WIDTH = 8 };
#endif
#define LUA_RECORD_TAG_MASK ((1u << LUA_RECORD_TAG_WIDTH) - 1u)
_Static_assert(LUA_RECORD_TAG_BASE + LUA_RECORD_TAG_WIDTH * LUA_RECORD_MAX_FIELDS
                 <= sizeof(uintptr_t) * CHAR_BIT, "record tag word");

/* The low byte is the Lua tag. Bit 8 reserves the payload for a writer.
** Each publication advances the version above those bits. */
enum { LUA_RECORD_BUSY = 1 << 8, LUA_RECORD_VERSION_STEP = 1 << 9 };

typedef struct LuaRecordField {
  Value payload;
  uint64_t stamp;
} LuaRecordField;

typedef struct LuaRecordStorage {
  uintptr_t tags;
  LuaRecordField fields[LUA_RECORD_MAX_FIELDS];
} LuaRecordStorage;

l_sinline LuaRecordStorage *luaH_recordbacking (uintptr_t image) {
  uintptr_t flags = LUA_RECORD_TAGS | LUA_RECORD_BACKING;
  return (image & flags) == flags ? cast(LuaRecordStorage *, image & ~flags) : NULL;
}

l_sinline uintptr_t luaH_recordtags (uintptr_t image) {
  LuaRecordStorage *backing = luaH_recordbacking(image);
  return backing != NULL ? __atomic_load_n(&backing->tags, __ATOMIC_ACQUIRE) : image;
}

l_sinline LuaRecordShape luaH_recordshape (const Node *image) {
  uintptr_t address = cast(uintptr_t, image);
  return (address & LUA_RECORD_TAG) ? address : 0;
}

l_sinline LuaRecordShape luaH_singleshape (TString *name) {
  lua_assert((cast(uintptr_t, name) & LUA_RECORD_SHAPE_MASK) == 0);
  return cast(uintptr_t, name) | LUA_RECORD_SHAPE_MASK;
}

l_sinline LuaRecordShape luaH_multishape (Table *names) {
  lua_assert((cast(uintptr_t, names) & LUA_RECORD_SHAPE_MASK) == 0);
  return cast(uintptr_t, names) | LUA_RECORD_TAG;
}

l_sinline GCObject *luaH_recordobject (LuaRecordShape shape) {
  return cast(GCObject *, shape & ~LUA_RECORD_SHAPE_MASK);
}

l_sinline unsigned luaH_recordcount (LuaRecordShape shape) {
  return shape & LUA_RECORD_SINGLE
    ? 1 : cast(Table *, luaH_recordobject(shape))->asize;
}

l_sinline Value *luaH_inlinerecordvalues (const Table *table) {
  return cast(Value *, table + 1);
}

l_sinline lu_byte luaH_unpackwide (LuaRecordField field, TValue *result) {
  lu_byte tag = cast_byte(field.stamp);
  if (!tagisempty(tag)) {
    val_(result) = field.payload;
    settt_(result, tag);
  }
  return tag;
}

l_sinline int luaH_tryloadwide (const LuaRecordField *slot,
                                  LuaRecordField *field) {
  uint64_t stamp = __atomic_load_n(&slot->stamp, __ATOMIC_ACQUIRE);
  if (stamp & LUA_RECORD_BUSY) return 0;
  field->stamp = stamp;
  /* Observing a newer payload also orders the second stamp load after
  ** the reservation that preceded that payload's release store. */
  __atomic_load(&slot->payload, &field->payload, __ATOMIC_ACQUIRE);
  return __atomic_load_n(&slot->stamp, __ATOMIC_ACQUIRE) == stamp;
}

/* Layout ownership prevents new fast writers. A previously admitted
** reservation has only the two publication stores left to perform. */
l_sinline LuaRecordField luaH_loadownedwide (const LuaRecordField *slot) {
  LuaRecordField field;
  while (!luaH_tryloadwide(slot, &field)) lua_spinpause();
  return field;
}

l_sinline int luaH_replacewide (LuaRecordField *slot, uint64_t stamp,
                                  lu_byte tag, uint64_t bits) {
  uint64_t published = (stamp & ~UINT64_C(255)) + LUA_RECORD_VERSION_STEP;
  lua_assert(!(stamp & LUA_RECORD_BUSY));
  if (!__atomic_compare_exchange_n(&slot->stamp, &stamp,
          stamp | LUA_RECORD_BUSY, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return 0;
  __atomic_store_n(&slot->payload.bits, bits, __ATOMIC_RELEASE);
  __atomic_store_n(&slot->stamp, published | tag, __ATOMIC_RELEASE);
  return 1;
}

l_sinline LuaRecordField luaH_exchangewide (LuaRecordField *slot, lu_byte tag,
                                             uint64_t bits) {
  LuaRecordField old;
  do { old = luaH_loadownedwide(slot); }
  while (!luaH_replacewide(slot, old.stamp, tag, bits));
  return old;
}

l_sinline unsigned luaH_recordtagshift (unsigned index) {
  return LUA_RECORD_TAG_BASE + index * LUA_RECORD_TAG_WIDTH;
}

l_sinline uintptr_t luaH_recordtagbits (unsigned index, unsigned tag) {
#if UINTPTR_MAX == UINT32_MAX
  if (tag == LUA_VBCF) tag = LUA_RECORD_BUILTIN;
#endif
  lua_assert(tag <= LUA_RECORD_TAG_MASK);
  return cast(uintptr_t, tag) << luaH_recordtagshift(index);
}

/* A constructor starts with absent keys. Store the complete tag word
** without touching any payload, including recycled pointer bits. Only
** positions in the immutable shape are addressable. */
l_sinline uintptr_t luaH_emptyrecordtags (void) {
  uintptr_t tags = LUA_RECORD_TAGS;
  unsigned i;
  for (i = 0; i < LUA_RECORD_MAX_FIELDS; i++)
    tags |= luaH_recordtagbits(i, LUA_VABSTKEY);
  return tags;
}

l_sinline lu_byte luaH_recordtag (uintptr_t tags, unsigned index) {
  lu_byte tag = cast_byte((tags >> luaH_recordtagshift(index)) & LUA_RECORD_TAG_MASK);
#if UINTPTR_MAX == UINT32_MAX
  if (tag == LUA_RECORD_BUILTIN) return LUA_VBCF;
#endif
  return tag;
}

l_sinline void luaH_setrecordtag (uintptr_t *word, unsigned index, lu_byte tag) {
  uintptr_t tags = (*word & ~luaH_recordtagbits(index, LUA_RECORD_TAG_MASK)) |
                   luaH_recordtagbits(index, tag);
  __atomic_store_n(word, tags, __ATOMIC_RELEASE);
}

/* The low byte holds the Lua tag. The high 56 bits hold a signed integer
** or zero for values whose tag fully describes them. Packed slots never
** contain GC references, and their inline storage cannot be reused after
** materialization because a reader or writer may retain its address. */
l_sinline uint64_t luaH_packrecord (const TValue *value) {
  lu_byte tag = rawtt(value);
  if (tag == LUA_VNUMINT) {
    uint64_t shifted = l_castS2U(ivalue(value)) + (UINT64_C(1) << 55);
    if (shifted < (UINT64_C(1) << 56))
      return (shifted << 8) | LUA_VNUMINT;
  }
  else if (tag == LUA_VTRUE || tag == LUA_VFALSE || tagisempty(tag))
    return tag == LUA_VNIL ? LUA_VEMPTY : tag;
  return LUA_RECORD_FROZEN;
}

l_sinline lu_byte luaH_unpackrecord (uint64_t bits, TValue *result) {
  lu_byte tag = cast_byte(bits);
  lua_assert(bits != LUA_RECORD_FROZEN);
  val_(result).i = l_castU2S((bits >> 8) - (UINT64_C(1) << 55));
  settt_(result, tag);
  return tag;
}

l_sinline int luaH_recordinline (lu_byte kind) {
  return kind == LUA_RECORD_PACKED || kind == LUA_RECORD_FLOAT;
}

/* The field's layout identifies binary64. Two reserved words represent
** deletion and retirement. Conflicting NaN payloads use full-width storage. */
l_sinline uint64_t luaH_packfloatrecord (const TValue *value) {
  if (ttisnil(value)) return LUA_RECORD_FLOAT_EMPTY;
  if (!ttisfloat(value) || val_(value).bits >= LUA_RECORD_FLOAT_EMPTY)
    return LUA_RECORD_FROZEN;
  return val_(value).bits;
}

l_sinline int luaH_inlinerecordempty (lu_byte kind, uint64_t bits) {
  return kind == LUA_RECORD_FLOAT ? bits == LUA_RECORD_FLOAT_EMPTY
                                 : tagisempty(cast_byte(bits));
}

l_sinline lu_byte luaH_unpackinlinerecord (lu_byte kind, uint64_t bits,
                                           TValue *result) {
  if (kind == LUA_RECORD_FLOAT) {
    lu_byte tag = bits == LUA_RECORD_FLOAT_EMPTY ? LUA_VEMPTY : LUA_VNUMFLT;
    val_(result).bits = bits;
    settt_(result, tag);
    return tag;
  }
  return luaH_unpackrecord(bits, result);
}

/* The logical array is empty throughout the compact layout's lifetime. */
l_sinline Value *luaH_readarray (const Table *table) {
  uintptr_t data = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
  return (data & LUA_RECORD_TAGS) ? NULL : cast(Value *, data);
}

l_sinline Value *luaH_array (const Table *table) {
  lua_assert(!(table->arraydata & LUA_RECORD_TAGS));
  return cast(Value *, table->arraydata);
}

l_sinline lu_byte luaH_recordlocalvalue (const Value *payload, lu_byte tag,
                                         TValue *result) {
  if (!tagisempty(tag)) {
    val_(result) = *payload;
    settt_(result, tag);
  }
  return tag;
}

/* Ownership protects the image. Published scalar slots remain atomic even
** under ownership because an earlier writer may still be finishing. */
l_sinline lu_byte luaH_ownedrecordvalue (const Table *table, uintptr_t image,
                                         unsigned index, lu_byte tag,
                                         TValue *result) {
  if (luaH_recordinline(tag)) {
    const Value *payload = luaH_inlinerecordvalues(table) + index;
    return luaH_unpackinlinerecord(tag,
                __atomic_load_n(&payload->bits, __ATOMIC_ACQUIRE), result);
  }
  if (tag == LUA_RECORD_WIDE) {
    const LuaRecordStorage *backing = luaH_recordbacking(image);
    return luaH_unpackwide(luaH_loadownedwide(&backing->fields[index]), result);
  }
  return luaH_recordlocalvalue(luaH_inlinerecordvalues(table) + index, tag,
                                result);
}

l_sinline lu_byte luaH_recordvalue (const Table *table, unsigned index,
                                    TValue *result) {
  uintptr_t image = table->arraydata;
  return luaH_ownedrecordvalue(table, image, index,
                                 luaH_recordtag(luaH_recordtags(image), index),
                                 result);
}

#define isdummy(t) ((t)->node == &luaH_dummynode || luaH_recordshape((t)->node))

/* Directory tags are immutable after publication. Keep the reference kind
** in the tagged image so looking it up never touches a writer's partition. */
#define LUA_HASH_DIRECTORY_TAG cast(uintptr_t, 1)
#define LUA_HASH_REFERENCE_TAG cast(uintptr_t, 4)
#define LUA_HASH_DIRECTORY_MASK (LUA_HASH_DIRECTORY_TAG | LUA_HASH_REFERENCE_TAG)
enum {
  LUA_ARRAY_SHARDS = 16,
  LUA_HASH_SHARDS = 15,
  LUA_HASH_PARTS = LUA_ARRAY_SHARDS + 1  /* include the flat prefix */
};
enum {
  /* A borrowed span can cover several strided accesses before resolving
  ** another page. Leaf allocations still grow on demand. */
  LUA_SPARSE_SHARD_SHIFT = 11,
  LUA_INT_PAGE_SIZE = 1 << LUA_SPARSE_SHARD_SHIFT,
  LUA_INT_RANGE_SHIFT = 16,
  LUA_INT_RANGE_SIZE = 1 << LUA_INT_RANGE_SHIFT
};
enum {
  LUA_HASH_WRITING = 1,
  LUA_HASH_WAITING = 2
};

/* Compact cells have an optional TValue tail for wide values. Clustered
** keys can use pages, whose cells use the same encoding. */
enum {
  LUA_INT_WIDE = 1, LUA_INT_PAGE = 2, LUA_INT_DIRECTORY = 4,
  LUA_INT_RANGE = 8, LUA_INT_DIRECT_DIRECTORY = 16
};
typedef struct LuaIntHash {
  unsigned size;
  unsigned used;
  unsigned flags;
  unsigned first;  /* direct rank, range suffix, or LUA_IHASH_PROBED */
  lua_Unsigned base;  /* key window or start of a direct directory or leaf */
  uint64_t slots[];
} LuaIntHash;

_Static_assert(offsetof(LuaIntHash, slots) == sizeof(LuaIntHash), "integer cells");
_Static_assert(_Alignof(TValue) <= _Alignof(uint64_t), "integer value tail");

l_sinline TValue *luaH_intvalues (const LuaIntHash *hash) {
  return hash != NULL && (hash->flags & LUA_INT_WIDE)
    ? cast(TValue *, cast(uintptr_t, hash->slots + hash->size)) : NULL;
}

l_sinline TValue *luaH_intpayload (const LuaIntHash *hash, const uint64_t *slot) {
  lua_assert(hash->flags & LUA_INT_WIDE);
  return luaH_intvalues(hash) + (slot - hash->slots);
}

#define LUA_IHASH_KIND  (UINT64_C(3) << 61)
#define LUA_IHASH_VALUE (UINT64_C(1) << 61)
#define LUA_IHASH_WIDE  (UINT64_C(2) << 61)
#define LUA_IHASH_DEAD  (UINT64_C(3) << 61)
#define LUA_IHASH_SEAL  (UINT64_C(1) << 63)
#define LUA_IHASH_PROBED UINT_MAX

l_sinline int luaH_intdirect (const LuaIntHash *hash) {
  return hash->first != LUA_IHASH_PROBED;
}

/* Keep one signed 32-bit window in the atomic cells. Positive indices that
** can belong to the array remain eligible for normal array growth. */
l_sinline int luaH_intcandidate (lua_Integer key) {
  return key <= 0 || l_castS2U(key) > UINT_MAX;
}

l_sinline lua_Unsigned luaH_intbase (lua_Integer key) {
  return l_castS2U(key) - l_castS2U(cast(int32_t, key));
}

#define LUA_INTBASE_RANGE cast(lua_Unsigned, 1)
enum { LUA_INT_HINT_STRIDE_SHIFT = 1, LUA_INT_HINT_RESIDUE_SHIFT = 5 };

l_sinline int luaH_intkey (lua_Unsigned base, lua_Integer key) {
  return luaH_intcandidate(key) &&
    luaH_intbase(key) == (base & ~cast(lua_Unsigned, UINT32_MAX));
}

l_sinline unsigned luaH_intstride (unsigned hint) {
  return (hint >> LUA_INT_HINT_STRIDE_SHIFT) & 15u;
}

/* A matching suffix contributes no bits to the direct slot index. */
l_sinline unsigned luaH_intstridehint (lua_Unsigned layout, lua_Integer key) {
  unsigned hint = cast_uint(layout) & ~cast_uint(LUA_INTBASE_RANGE);
  unsigned mask = (1u << luaH_intstride(hint)) - 1;
  return (cast_uint(key) & mask) == (hint >> LUA_INT_HINT_RESIDUE_SHIFT) ? hint : 0;
}

l_sinline lua_Integer luaH_intkeyof (const LuaIntHash *hash, uint64_t word) {
  if (hash->flags & LUA_INT_PAGE)
    return l_castU2S(hash->base + (word & (LUA_INT_PAGE_SIZE - 1)));
  if (hash->flags & LUA_INT_RANGE)
    return l_castU2S(hash->base + (word & (LUA_INT_RANGE_SIZE - 1)));
  return l_castU2S(hash->base + l_castS2U(cast(int32_t, word)));
}

l_sinline lua_Integer luaH_intvalueof (uint64_t word) {
  return cast(int64_t, word << 3) >> 35;
}

l_sinline uint64_t luaH_intword (lua_Integer key, const TValue *value) {
  const lua_Integer limit = INT64_C(1) << 28;
  lua_Integer number;
  if (!ttisinteger(value)) return 0;
  number = ivalue(value);
  if (number < -limit || number >= limit) return 0;
  return LUA_IHASH_VALUE | cast(uint32_t, key) |
    ((cast(uint64_t, number) & ((UINT64_C(1) << 29) - 1)) << 32);
}

l_sinline lua_Unsigned luaH_foldhashkey (lua_Unsigned bits) {
  return bits ^ (bits >> 16);
}

l_sinline unsigned luaH_sparseshift (lua_Integer key) {
  return key < -LUA_INT_PAGE_SIZE || key > cast(lua_Integer, UINT_MAX)
    ? LUA_SPARSE_SHARD_SHIFT : 0;
}

/* Cluster distant integer keys by page. Keep the negative indices
** next to zero striped so their slots stay on different cache lines. */
l_sinline unsigned luaH_inthashpart (lua_Integer key) {
  lua_Unsigned bits = luaH_foldhashkey(l_castS2U(key));
  return 1 + cast_uint((bits >> luaH_sparseshift(key)) % LUA_HASH_SHARDS);
}

/* Keep the offset in a group when removing the partition from its rank.
** A packed window uses only the low 32 bits of the folded key. Within
** either half of the window the discarded high bits are constant. */
l_sinline uint64_t luaH_shardrank (uint64_t bits, unsigned shift) {
  uint64_t mask = (UINT64_C(1) << shift) - 1;
  return (((bits >> shift) / LUA_HASH_SHARDS) << shift) | (bits & mask);
}

l_sinline unsigned luaH_intrank (lua_Integer key) {
  uint32_t bits = cast(uint32_t, luaH_foldhashkey(l_castS2U(key)));
  unsigned shift = luaH_sparseshift(key);
  /* The small striped range and page ranks have disjoint coordinates. */
  if (shift == 0) return bits / LUA_HASH_SHARDS + (UINT32_C(1) << 31);
  return cast_uint(luaH_shardrank(bits, LUA_SPARSE_SHARD_SHIFT));
}

l_sinline unsigned luaH_intbucket (unsigned size, unsigned rank) {
  uint32_t group = rank >> 3;
  group ^= group >> 11;
  group *= UINT32_C(0x9e3779b9);
  return ((group << 3) | (rank & 7u)) & (size - 1);
}

/* MurmurHash3's word finalizer disperses keys that share low index bits. */
l_sinline uint32_t luaH_intmix (lua_Integer key) {
  uint32_t word = cast(uint32_t, key);
  word ^= word >> 16;
  word *= UINT32_C(0x85ebca6b);
  word ^= word >> 13;
  word *= UINT32_C(0xc2b2ae35);
  return word ^ (word >> 16);
}

l_sinline lua_Unsigned luaH_intpagebase (lua_Integer key) {
  return l_castS2U(key) & ~cast(lua_Unsigned, LUA_INT_PAGE_SIZE - 1);
}

l_sinline lua_Unsigned luaH_intrangebase (lua_Integer key) {
  return l_castS2U(key) & ~cast(lua_Unsigned, LUA_INT_RANGE_SIZE - 1);
}

l_sinline lua_Unsigned luaH_intleafbase (const LuaIntHash *root, lua_Integer key) {
  return (root->flags & LUA_INT_RANGE) ? luaH_intrangebase(key) : luaH_intpagebase(key);
}

l_sinline unsigned luaH_intpageoffset (lua_Integer key) {
  unsigned offset = cast_uint(key) & (LUA_INT_PAGE_SIZE - 1);
  if (key < 0 && key >= -LUA_INT_PAGE_SIZE)
    return (offset ^ (LUA_INT_PAGE_SIZE - 1)) / LUA_HASH_SHARDS;
  return offset;
}

l_sinline LuaIntHash *luaH_intpageat (const LuaIntHash *root, unsigned i) {
  return cast(LuaIntHash *, cast(uintptr_t,
    __atomic_load_n(&root->slots[i], __ATOMIC_ACQUIRE)));
}

l_sinline unsigned luaH_intpageshift (const LuaIntHash *root) {
  return root->flags & LUA_INT_RANGE ? LUA_INT_RANGE_SHIFT : LUA_SPARSE_SHARD_SHIFT;
}

l_sinline unsigned luaH_intpagehome (const LuaIntHash *root, lua_Unsigned base) {
  uint64_t group = base >> LUA_SPARSE_SHARD_SHIFT;
  group ^= group >> 21;
  group *= UINT64_C(0x9e3779b97f4a7c15);
  return cast_uint(group ^ (group >> 32)) & (root->size - 1);
}

/* A page identity stays in its bucket until the directory grows. Only the
** partition owner can install or replace a page. Readers retain the image. */
l_sinline unsigned luaH_intpagebucket (const LuaIntHash *root, lua_Unsigned base,
                                       LuaIntHash **page) {
  if (root->flags & LUA_INT_DIRECT_DIRECTORY) {
    lua_Unsigned index = (base - root->base) >> luaH_intpageshift(root);
    *page = index < root->size ? luaH_intpageat(root, cast_uint(index)) : NULL;
    return index < root->size ? cast_uint(index) : root->size;
  }
  unsigned i = luaH_intpagehome(root, base);
  for (;;) {
    *page = luaH_intpageat(root, i);
    if (*page == NULL || (*page)->base == base) return i;
    i = (i + 1) & (root->size - 1);
  }
}

l_sinline unsigned luaH_intdirbucket (const LuaIntHash *root, lua_Integer key,
                                      LuaIntHash **leaf) {
  return luaH_intpagebucket(root, luaH_intleafbase(root, key), leaf);
}

l_sinline LuaIntHash *luaH_intleaf (LuaIntHash *root, lua_Integer key) {
  if (l_unlikely(root->flags & LUA_INT_DIRECTORY)) {
    LuaIntHash *page = NULL;
    if (root->size != 0)
      luaH_intdirbucket(root, key, &page);
    return page;
  }
  return root;
}

l_sinline unsigned luaH_intstridebits (const LuaIntHash *root) {
  /* A full range can require two cells of capacity per key. */
  return (root->flags & LUA_INT_RANGE) ? LUA_INT_RANGE_SHIFT + 1 :
    LUA_SPARSE_SHARD_SHIFT;
}

l_sinline lua_Unsigned luaH_intspan (const LuaIntHash *root) {
  if (root == NULL) return 0;
  return root->flags & LUA_INT_DIRECTORY
    ? cast(lua_Unsigned, root->size) << luaH_intstridebits(root) : root->size;
}

l_sinline unsigned luaH_intleafcount (const LuaIntHash *root) {
  if (root == NULL || root->size == 0) return 0;
  return (root->flags & LUA_INT_DIRECTORY) ? root->size : 1;
}

l_sinline LuaIntHash *luaH_intscanleaf (LuaIntHash *root, unsigned i) {
  return (root->flags & LUA_INT_DIRECTORY) ? luaH_intpageat(root, i) : root;
}

/* A cursor skips the unused portion of a leaf's coordinate range
** in one step. Only allocated cells are examined. */
l_sinline LuaIntHash *luaH_intleafat (LuaIntHash *root, lua_Unsigned offset,
                                      lua_Unsigned *start, lua_Unsigned *next) {
  if (root->flags & LUA_INT_DIRECTORY) {
    unsigned shift = luaH_intstridebits(root);
    unsigned index = cast_uint(offset >> shift);
    *start = cast(lua_Unsigned, index) << shift;
    *next = cast(lua_Unsigned, index + 1) << shift;
    return luaH_intpageat(root, index);
  }
  *start = 0;
  *next = root->size;
  return root;
}

/* Deletion retains the exact key for 'next'. An empty slot terminates the
** probe. Only growth can discard a tombstone. */
l_sinline uint64_t *luaH_intprobe (LuaIntHash *hash, lua_Integer key,
                                    uint64_t *word) {
  unsigned rank, first = hash->first;
  if (hash->flags & LUA_INT_RANGE) {
    if (first == LUA_IHASH_PROBED)
      rank = luaH_intmix(key);
    else if (luaH_intstridehint(first, key) == 0) {
      *word = 0;
      return NULL;
    }
    else {
      rank = (cast_uint(key) & (LUA_INT_RANGE_SIZE - 1)) >> luaH_intstride(first);
      first = 0;
    }
  }
  else rank = (hash->flags & LUA_INT_PAGE) ? luaH_intpageoffset(key) : luaH_intrank(key);
  if (first != LUA_IHASH_PROBED) {
    unsigned index = rank - first;
    if (index < hash->size) {
      uint64_t *slot = &hash->slots[index];
      *word = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
      /* A key from the other half of the window can have the same rank. */
      if (!(*word & LUA_IHASH_KIND) || cast(uint32_t, *word) == cast(uint32_t, key))
        return slot;
    }
  }
  else {
    unsigned i, index = hash->flags & LUA_INT_RANGE
      ? rank & (hash->size - 1) : luaH_intbucket(hash->size, rank);
    for (i = 0; i < hash->size; ++i) {
      uint64_t *slot = &hash->slots[index];
      *word = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
      if (!(*word & LUA_IHASH_KIND) || cast(uint32_t, *word) == cast(uint32_t, key))
        return slot;
      index = (index + 1) & (hash->size - 1);
    }
  }
  *word = 0;
  return NULL;
}

/* Growth appends blocks without moving published slots. A retained directory
** keeps its original bound. A type change can replace one integer block. */
typedef struct LuaPartArray {
  unsigned size;  /* logical bound, including holes */
  unsigned slots;
  unsigned reserved;  /* indices assigned to array blocks from first use */
  Value *blocks[];
} LuaPartArray;

typedef struct LuaHashPart {
  Node *nodes;
  LuaPartArray *array;
  uint64_t version;  /* odd during structural or split-value changes */
  uint64_t block_version;  /* advances when a published block changes type */
  unsigned gate;
  unsigned firsthashindex;  /* lower bound on the array indices in the hash */
  unsigned lasthashindex;  /* upper bound, reset on rehash */
  unsigned general_array;  /* an array assignment needed the full value format */
  unsigned array_reserved;  /* assigned to the array even before its first page */
  unsigned refend;  /* highest allocated local index, including released slots */
  unsigned reffree;  /* first released local index, or zero */
  pthread_cond_t changed;
  struct LuaWaiter *waiters;  /* address-sharded hash wait mutex */
} LuaHashPart;

typedef struct LuaHashDirectory {
  LuaHashPart parts[LUA_HASH_PARTS - 1];
  lua_Unsigned intbase;  /* immutable integer window and range layout */
  LuaIntHash *integers[];  /* absent from the registry directory */
} LuaHashDirectory;
_Static_assert(_Alignof(LuaHashDirectory) >= 8, "hash directory image tags");

/* Index zero denotes the flat array prefix and has no directory entry. */
#define luaH_part(dir, index) (&(dir)->parts[(index) - 1])

enum { LUA_NEXT_PROBE_LIMIT = 128 };

typedef struct LuaHashCursor {
  Node *nodes;
  const LuaPartArray *array;
  LuaIntHash *integers;
  const LuaHashPart *part;
  uint64_t version;
  lua_Unsigned index;
  unsigned partition;
} LuaHashCursor;

l_sinline LuaHashDirectory *luaH_hashdir (const Node *image) {
  uintptr_t address = cast(uintptr_t, image);
  return address & LUA_HASH_DIRECTORY_TAG
    ? cast(LuaHashDirectory *, address & ~LUA_HASH_DIRECTORY_MASK) : NULL;
}

l_sinline int luaH_isrefdir (const Node *image) {
  return (cast(uintptr_t, image) & LUA_HASH_DIRECTORY_MASK)
         == LUA_HASH_DIRECTORY_MASK;
}

l_sinline LuaIntHash *luaH_partintegers (const Table *table, unsigned part) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  return part != 0 && !luaH_isrefdir(image) ? __atomic_load_n(
    &luaH_hashdir(image)->integers[part - 1], __ATOMIC_ACQUIRE) : NULL;
}

/* The directory is retained by the reader's storage epoch. */
l_sinline int luaH_cursorpart (LuaHashCursor *cursor,
                               const LuaHashDirectory *dir) {
  const LuaHashPart *part = luaH_part(dir, cursor->partition);
  cursor->part = part;
  cursor->version = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
  if (cursor->version & 1) return 0;
  cursor->nodes = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
  cursor->array = __atomic_load_n(&part->array, __ATOMIC_ACQUIRE);
  return 1;
}

l_sinline unsigned luaH_nodesize (const Node *nodes) {
  lua_assert(luaH_hashdir(nodes) == NULL);
  return nodes == &luaH_dummynode || luaH_recordshape(nodes) != 0
    ? 0 : twoto(nodes->u.lsize);
}

enum { LUA_HASH_PARTITIONED = 1, LUA_HASH_CELLS = 2 };

/* Separate atomic cells keep private nodes compact and give small shared
** hashes a cache line for each independently written value. */
typedef struct LuaHashCell {
  uint64_t word;
} LuaHashCell;

/* A compiled burst borrows this slot only until its next safepoint.
** The version protects the meaning of the address, not its lifetime. */
typedef struct LuaHashBorrow {
  Table *table;
  TString *name;  /* NULL when retaining an integer page */
  union {
    LuaHashCell *cell;
    LuaIntHash *page;
  };
  uint64_t layout;
} LuaHashBorrow;

/* A direct integer page has one slot per member of this bounded span. */
typedef struct LuaIntegerBorrow {
  Table *table;
  LuaHashDirectory *directory;
  uint64_t *slots;
  lua_Unsigned first;
  uint64_t layout;
  unsigned extent, mask, shift, partition;
} LuaIntegerBorrow;

l_sinline uint64_t *luaH_intborrowcell (const LuaIntegerBorrow *borrow,
                                        Table *table, lua_Integer key) {
  if (borrow->table == table) {
    lua_Unsigned offset = l_castS2U(key) - borrow->first;
    if (offset < borrow->extent && !(offset & borrow->mask))
      return borrow->slots + (offset >> borrow->shift);
  }
  return NULL;
}

LUAI_FUNC uint64_t *luaH_borrowintegers (Table *, lua_Integer, LuaIntegerBorrow *);
LUAI_FUNC LuaHashPart *luaH_claimintegers (lua_State *, const LuaIntegerBorrow *);

/* A compiled index access retains an integer block for one admitted burst. */
typedef struct LuaArrayBorrow {
  Table *table;
  Value *first;
  uint64_t layout;
  unsigned index;
  unsigned short size;
  lu_byte transposed;
} LuaArrayBorrow;

l_sinline size_t luaH_hashcellstride (unsigned count) {
  return count <= 16 ? 64 : sizeof(LuaHashCell);
}

l_sinline size_t luaH_hashcellbytes (unsigned count) {
  return 63 + luaH_hashcellstride(count) * count;
}

l_sinline LuaHashCell *luaH_hashcell (const Node *nodes, const Node *node) {
  unsigned count = luaH_nodesize(nodes);
  uintptr_t address = (cast(uintptr_t, nodes + count) + 63) & ~cast(uintptr_t, 63);
  return cast(LuaHashCell *, address + (node - nodes) * luaH_hashcellstride(count));
}

l_sinline unsigned luaH_hashparts (const Table *table) {
  return luaH_hashdir(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE))
         != NULL ? LUA_HASH_PARTS : 1;
}

l_sinline Node *luaH_hashnodes (const Table *table, unsigned index) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *directory = luaH_hashdir(image);
  if (luaH_recordshape(image) != 0 || (directory != NULL && index == 0))
    return cast(Node *, &luaH_dummynode);
  return directory == NULL ? image :
    __atomic_load_n(&luaH_part(directory, index)->nodes, __ATOMIC_ACQUIRE);
}

LUAI_FUNC l_mem luaH_arrayslots (const Table *);
LUAI_FUNC void luaH_storemetatable (lua_State *, Table *, Table *);



/* returns the Node, given the value of a table entry */
#define nodefromval(v)	cast(Node *, (v))



#define luaH_fastgeti(t,k,res,tag) \
  { tag = luaH_getint(L, t, k, res); }


/*
** 'luaH_get*' operations set 'res' and return its tag on a hit or a miss
** resolved with no metatable. Otherwise LUA_VABSTKEY leaves 'res' intact
** so ordinary indexing can resolve a metamethod using the original key.
*/


/*
** The array part of a table is represented by an inverted array of
** values followed by an array of tags, to avoid wasting space with
** padding. In between them there is an unsigned int, explained later.
** The 'array' pointer points between the two arrays, so that values are
** indexed with negative indices and tags with non-negative indices.

             Values                              Tags
  --------------------------------------------------------
  ...  |   Value 1     |   Value 0     | header |0|1|...
  --------------------------------------------------------
                                       ^ luaH_array(t)

** Slot access should use the macros 'getArrTag'
** and 'getArrVal'.
*/

/* Capacity is exact. Large flat arrays store wide length hints after their
** cards. Segmented blocks use the header hint as a format flag. */
#define LUA_ARRAY_HEADER_BYTES (sizeof(unsigned) + sizeof(uint16_t))
#define LUA_TABLE_FIRST_BYTES (sizeof(Value) + LUA_ARRAY_HEADER_BYTES + 1)
#define LUA_TABLE_BARE_BYTES (sizeof(Table) + LUA_TABLE_FIRST_BYTES)

/* Short inline extents are byte counts. A fixed hash with sixteen buckets
** has one larger extent, leaving the common table header the same size. */
#define LUA_TABLE_LARGE_INLINE UCHAR_MAX
#define LUA_TABLE_FIXED_HASH_NODES 16
#define LUA_TABLE_FIXED_HASH_BYTES \
  (_Alignof(Node) + LUA_TABLE_FIXED_HASH_NODES * sizeof(Node))

l_sinline size_t luaH_inlinebytes (const Table *table) {
  return table->inline_bytes == LUA_TABLE_LARGE_INLINE
    ? LUA_TABLE_FIXED_HASH_BYTES : table->inline_bytes;
}

l_sinline Value *luaH_firstarray (const Table *table) {
  if (table->inline_bytes == LUA_TABLE_FIRST_BYTES) {
    const LuaAllocBlock *block = cast(const LuaAllocBlock *, table) - 1;
    return luaMP_tablearray(luaMP_page(block), block) + 1;
  }
  return cast(Value *, table + 1) + 1;
}

#define arraycapacity(a) (*cast(unsigned *, (a)))
#define arrayhint(a) cast(uint16_t *, cast(lu_byte *, (a)) + sizeof(unsigned))
#define arraytag(a,k) (cast(lu_byte *, (a)) + LUA_ARRAY_HEADER_BYTES + (k))
#define arrayval(a,k) ((a) - 1 - (k))

/* Adjacent indices share a lane until the end of their block. Keep the
** mapping stable as either the array or hash in that lane grows. */
enum {
  LUA_ARRAY_BLOCK_SHIFT = 8,
  LUA_ARRAY_BLOCK = 1 << LUA_ARRAY_BLOCK_SHIFT,
  LUA_PART_GROW_RUN = 64
};
l_sinline unsigned luaH_partindex (unsigned index) {
  unsigned offset = index - 1;
  return offset / (LUA_ARRAY_BLOCK * LUA_ARRAY_SHARDS) * LUA_ARRAY_BLOCK +
         offset % LUA_ARRAY_BLOCK + 1;
}

l_sinline lua_Integer luaH_indexfrompart (unsigned part, unsigned index) {
  unsigned offset = index - 1;
  return cast(lua_Integer, offset / LUA_ARRAY_BLOCK) *
    (LUA_ARRAY_BLOCK * LUA_ARRAY_SHARDS) +
    (part - 1) * LUA_ARRAY_BLOCK + offset % LUA_ARRAY_BLOCK + 1;
}

l_sinline unsigned luaH_arraycapacity (const Value *array) {
  return array != NULL ? arraycapacity(array) : 0;
}

l_sinline const LuaPartArray *luaH_partarray (const Table *table, unsigned part) {
  return __atomic_load_n(&luaH_part(luaH_hashdir(table->node), part)->array,
                         __ATOMIC_ACQUIRE);
}

l_sinline unsigned luaH_partcapacity (const LuaPartArray *array) {
  return array != NULL ? array->size : 0;
}

l_sinline unsigned luaH_partreserved (const LuaPartArray *array) {
  return array != NULL ? array->reserved : 0;
}

/* A reservation describes a range already committed to array storage. It
** uses full pages from the first index. Unreserved lanes start with small
** blocks so a few entries or registry references need little storage. */
enum { LUA_PART_BLOCK_SHIFT = LUA_ARRAY_BLOCK_SHIFT, LUA_PART_BLOCK_SIZE = LUA_ARRAY_BLOCK };
l_sinline unsigned luaH_partblock (unsigned index, unsigned reserved) {
  if (reserved != 0) return index >> LUA_PART_BLOCK_SHIFT;
  if (index >= LUA_PART_BLOCK_SIZE)
    return (index >> LUA_PART_BLOCK_SHIFT) + LUA_PART_BLOCK_SHIFT;
  return index != 0 ? l_numbits(unsigned) - __builtin_clz(index) : 0;
}

l_sinline unsigned luaH_partblockstart (unsigned block, unsigned reserved) {
  if (reserved != 0) return block << LUA_PART_BLOCK_SHIFT;
  if (block > LUA_PART_BLOCK_SHIFT)
    return (block - LUA_PART_BLOCK_SHIFT) << LUA_PART_BLOCK_SHIFT;
  return block != 0 ? 1u << (block - 1) : 0;
}

l_sinline unsigned luaH_partblocksize (unsigned block, unsigned reserved) {
  return reserved != 0 || block > LUA_PART_BLOCK_SHIFT ? LUA_PART_BLOCK_SIZE :
    block != 0 ? luaH_partblockstart(block, 0) : 1;
}

l_sinline unsigned luaH_partblocks (unsigned capacity, unsigned reserved) {
  return capacity != 0 ? luaH_partblock(capacity - 1, reserved) + 1 : 0;
}

l_sinline unsigned luaH_partblockcount (const LuaPartArray *array) {
  return luaH_partblocks(luaH_partcapacity(array), luaH_partreserved(array));
}

l_sinline unsigned luaH_nextpartindex (const LuaPartArray *array, unsigned index) {
  unsigned reserved = array->reserved;
  return luaH_partblockstart(luaH_partblock(index, reserved) + 1, reserved);
}

l_sinline Value *luaH_partblockview (const LuaPartArray *array, unsigned block) {
  return __atomic_load_n(&array->blocks[block], __ATOMIC_ACQUIRE);
}

l_sinline Value *luaH_partslot (const LuaPartArray *array, unsigned *index) {
  if (*index < luaH_partcapacity(array)) {
    unsigned reserved = array->reserved;
    unsigned block = luaH_partblock(*index, reserved);
    Value *values = luaH_partblockview(array, block);
    if (values != NULL) *index -= luaH_partblockstart(block, reserved);
    return values;
  }
  return NULL;
}

l_sinline int luaH_partcontains (const LuaPartArray *array, unsigned index) {
  return index != 0 && luaH_partslot(array, &(unsigned){index - 1}) != NULL;
}

l_sinline unsigned luaH_partslots (const LuaPartArray *array) {
  return array != NULL ? __atomic_load_n(&array->slots, __ATOMIC_RELAXED) : 0;
}

/* The integer format uses the existing payload lane as the whole value.
** The ordinary tag lane remains empty, so it never supplies collector edges. */
#define LUA_PART_EMPTY LUA_MININTEGER
#define LUA_PART_FROZEN (LUA_MININTEGER + 1)
#define LUA_ARRAY_SEALED (LUA_MININTEGER + 2)

enum { LUA_SHARED_INTEGER_ARRAY_MIN = 8 };

enum { LUA_ARRAY_LANES = 8, LUA_ARRAY_STRIPE = LUA_ARRAY_LANES * LUA_ARRAY_LANES };

l_sinline unsigned luaH_stripeoffset (unsigned offset) {
  return (offset % LUA_ARRAY_LANES) * LUA_ARRAY_LANES + offset / LUA_ARRAY_LANES;
}

/* Transpose each complete group of eight cache lines. Writers to adjacent
** logical indices can then update separate lines without padding every cell.
** The last partial group keeps its ordinary order. */
l_sinline Value *luaH_integercell (Value *array, unsigned index) {
  unsigned within = index % LUA_ARRAY_STRIPE;
  unsigned start = index - within;
  if (arraycapacity(array) - start >= LUA_ARRAY_STRIPE)
    index = start + luaH_stripeoffset(within);
  return arrayval(array, index);
}

l_sinline int luaH_integerarray (const Table *table) {
  return (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) &
          LUA_TABLE_INTEGER_ARRAY) != 0;
}

l_sinline int luaH_arrayintfits (const TValue *value) {
  return ttisinteger(value) && ivalue(value) > LUA_ARRAY_SEALED;
}

l_sinline int luaH_arrayintpresent (lua_Integer value) {
  return value > LUA_ARRAY_SEALED;
}

l_sinline int luaH_partinteger (const Value *block) {
  return *arrayhint(block) != 0;
}

l_sinline lua_Integer luaH_partintload (const Value *cell) {
  return __atomic_load_n(&cell->i, __ATOMIC_ACQUIRE);
}

/* Keep occupancy updates local to a range of slots. A growth heuristic can
** sample the counters while existing slots are being filled or cleared. */
enum { LUA_PART_COUNT_SLOTS = 64 };
l_sinline unsigned luaH_partcounts (unsigned size) {
  return (size + LUA_PART_COUNT_SLOTS - 1) / LUA_PART_COUNT_SLOTS;
}

l_sinline size_t luaH_partcountoffset (unsigned size) {
  return (LUA_ARRAY_HEADER_BYTES + size + sizeof(unsigned) - 1) &
         ~(sizeof(unsigned) - 1);
}

l_sinline size_t luaH_partblockbytes (unsigned size) {
  return cast_sizet(size) * sizeof(Value) + luaH_partcountoffset(size) +
         luaH_partcounts(size) * sizeof(unsigned);
}

l_sinline unsigned *luaH_partcountbase (const Value *array, unsigned size) {
  return cast(unsigned *, cast_charp(array) + luaH_partcountoffset(size));
}

l_sinline unsigned *luaH_partcount (const Value *array, unsigned index) {
  return luaH_partcountbase(array, luaH_arraycapacity(array)) +
         index / LUA_PART_COUNT_SLOTS;
}

/* Part zero remains the original flat prefix. */
l_sinline Value *luaH_nextarrayblock (const Table *table, unsigned part,
                                      unsigned *block) {
  const LuaPartArray *array;
  unsigned count;
  if (part == 0) return (*block)++ == 0 ? luaH_array(table) : NULL;
  array = luaH_partarray(table, part);
  count = luaH_partblockcount(array);
  while (*block < count) {
    Value *values = luaH_partblockview(array, (*block)++);
    if (values != NULL) return values;
  }
  return NULL;
}

/* Computes the address of the tag for the abstract C-index 'k' */
#define getArrTag(t,k)	arraytag(luaH_array(t), (k))

/* Computes the address of the value for the abstract C-index 'k' */
#define getArrVal(t,k)	arrayval(luaH_array(t), (k))

l_sinline TString *luaH_recordname (LuaRecordShape shape, unsigned index) {
  GCObject *names = luaH_recordobject(shape);
  return shape & LUA_RECORD_SINGLE ? cast(TString *, names)
    : cast(TString *, getArrVal(cast(Table *, names), index)->gc);
}

l_sinline unsigned luaH_recordindex (LuaRecordShape shape, const TString *key) {
  GCObject *names = luaH_recordobject(shape);
  const Table *array;
  unsigned i;
  if (shape & LUA_RECORD_SINGLE) return cast(const void *, names) != key;
  array = cast(const Table *, names);
  if (array->asize == 0 || cast(const void *, getArrVal(array, 0)->gc) == key)
    return 0;
  if (array->asize == 1 || cast(const void *, getArrVal(array, 1)->gc) == key)
    return 1;
  for (i = 2; i < array->asize; i++)
    if (cast(const void *, getArrVal(array, i)->gc) == key) return i;
  return array->asize;
}

/* Large arrays carry one stamp per group of slots. A run records a
** contiguous allocation-page range in this card. Both ordinary cards
** and runs can retain the major epoch of a clean young scan. */
enum { LUA_ARRAY_CARD_SLOTS = 64, LUA_ARRAY_CARD_MIN = 256 };
#define LUA_ARRAY_CARD_SCALAR UINT64_MAX
#define LUA_ARRAY_CARD_SCANNING (UINT64_MAX - 1)
#define LUA_ARRAY_CARD_RUN (UINT64_C(1) << 63)
#define LUA_ARRAY_CARD_RUN_BITS 12
#define LUA_ARRAY_CARD_RUN_MASK ((UINT64_C(1) << LUA_ARRAY_CARD_RUN_BITS) - 1)

l_sinline int luaH_cardhasrun (uint64_t stamp) {
  return stamp >= LUA_ARRAY_CARD_RUN && stamp < LUA_ARRAY_CARD_SCANNING;
}

l_sinline unsigned luaH_cardrunstart (uint64_t stamp) {
  return cast_uint(stamp) % LUA_ARRAY_CARD_SLOTS;
}

l_sinline unsigned luaH_cardruncount (uint64_t stamp) {
  return (cast_uint(stamp) / LUA_ARRAY_CARD_SLOTS) % LUA_ARRAY_CARD_SLOTS + 1;
}

l_sinline uint64_t luaH_cardrunepoch (uint64_t stamp) {
  return (stamp & ~LUA_ARRAY_CARD_RUN) >> LUA_ARRAY_CARD_RUN_BITS;
}

l_sinline size_t luaH_cardoffset (unsigned size) {
  size_t bytes = LUA_ARRAY_HEADER_BYTES + cast_sizet(size);
  return (bytes + sizeof(uint64_t) - 1) & ~(sizeof(uint64_t) - 1);
}

l_sinline unsigned luaH_arraycardcount (unsigned size) {
  return size / LUA_ARRAY_CARD_SLOTS + (size % LUA_ARRAY_CARD_SLOTS != 0);
}

l_sinline size_t luaH_arraycardend (unsigned size) {
  return luaH_cardoffset(size) + luaH_arraycardcount(size) * sizeof(uint64_t);
}

l_sinline unsigned *luaH_widehint (const Value *array, unsigned size) {
  return cast(unsigned *, cast_charp(array) + luaH_arraycardend(size));
}

l_sinline unsigned luaH_arrayhint (const Value *array) {
  unsigned hint = __atomic_load_n(arrayhint(array), __ATOMIC_ACQUIRE);
  if (l_unlikely(hint == UINT16_MAX)) {
    unsigned size = arraycapacity(array);
    if (size > UINT16_MAX)
      return __atomic_load_n(luaH_widehint(array, size), __ATOMIC_RELAXED);
  }
  return hint;
}

l_sinline void luaH_setarrayhint (Value *array, unsigned hint) {
  if (l_unlikely(hint >= UINT16_MAX)) {
    unsigned size = arraycapacity(array);
    if (size > UINT16_MAX)
      __atomic_store_n(luaH_widehint(array, size), hint, __ATOMIC_RELAXED);
    __atomic_store_n(arrayhint(array), UINT16_MAX, __ATOMIC_RELEASE);
  }
  else __atomic_store_n(arrayhint(array), cast(uint16_t, hint), __ATOMIC_RELAXED);
}

l_sinline uint64_t *luaH_arraycards (const Table *t) {
  return cast(uint64_t *, cast_charp(luaH_array(t)) + luaH_cardoffset(t->asize));
}

/* Invalidate before publishing a replacement payload. A marker that
** reads that payload must no longer accept the old range. */
l_sinline void luaH_invalidaterowrun (Table *t, unsigned index, lu_byte oldtag) {
  if (t->asize >= LUA_ARRAY_CARD_MIN && oldtag == ctb(LUA_VTABLE)) {
    uint64_t *card = &luaH_arraycards(t)[index / LUA_ARRAY_CARD_SLOTS];
    if (luaH_cardhasrun(__atomic_load_n(card, __ATOMIC_RELAXED)))
      __atomic_store_n(card, 0, __ATOMIC_RELEASE);
  }
}

l_sinline void luaH_dirtyarray (Table *t, unsigned index, const TValue *value) {
  if (t->asize >= LUA_ARRAY_CARD_MIN && iscollectable(value))
    __atomic_store_n(&luaH_arraycards(t)[index / LUA_ARRAY_CARD_SLOTS], 0,
                     __ATOMIC_RELEASE);
}



/*
** Move TValues to/from arrays, using C indices
*/
#define arr2obj(h,k,val)  \
  ((val)->tt_ = *getArrTag(h,(k)), (val)->value_ = *getArrVal(h,(k)))

#define storearraycell(h,k,val) \
  (luaO_storevalue(getArrVal(h,(k)), (val)->value_), \
   __atomic_store_n(getArrTag(h,(k)), (val)->tt_, __ATOMIC_RELEASE))

#define obj2arr(h,k,val)  \
  (luaH_invalidaterowrun(h, (k), *getArrTag(h,(k))), \
   storearraycell(h, (k), val), \
   luaH_dirtyarray(h, (k), val))


/*
** Often, we need to check the tag of a value before moving it. The
** following macros also move TValues to/from arrays, but receive the
** precomputed tag value or address as an extra argument.
*/
#define farr2val(h,k,tag,res)  \
  ((res)->tt_ = tag, (res)->value_ = *getArrVal(h,(k)))

#define fval2arr(h,k,tag,val)  \
  (luaH_invalidaterowrun(h, (k), *(tag)), \
   luaO_storevalue(getArrVal(h,(k)), (val)->value_), \
   __atomic_store_n((tag), (val)->tt_, __ATOMIC_RELEASE), \
   luaH_dirtyarray(h, (k), val))


LUAI_FUNC lu_byte luaH_get (lua_State *L, Table *t, const TValue *key, TValue *res);
LUAI_FUNC lu_byte luaH_getstr (lua_State *L, Table *t, TString *key, TValue *res);
LUAI_FUNC lu_byte luaH_getint (lua_State *L, Table *t, lua_Integer key, TValue *res);
LUAI_FUNC void luaH_shareintegerarray (Table *t);
LUAI_FUNC void luaH_widenintegerarray (lua_State *L, Table *t);

/* Caller owns 't'. Reads do not allocate; writes require rooted key/value
** storage that remains valid through allocation and collection. */
LUAI_FUNC lu_byte luaH_getowned (Table *t, const TValue *key, TValue *res);
/* Complete a write, including insertion/resize, under the caller's ownership.
** Unless raw, an absent key with a metatable returns zero for method lookup.
** Encoded storage locations never leave this operation. */
LUAI_FUNC int luaH_assignowned (lua_State *L, Table *t, const TValue *key,
                               TValue *value, int raw);
/* Try a non-allocating write. Failure leaves the operation
** for ordinary rooted access; no encoded storage location escapes. */
LUAI_FUNC int luaH_tryset (lua_State *, Table *, const TValue *, TValue *, int);
LUAI_FUNC int luaH_tryloopset (lua_State *, Table *, const TValue *, TValue *,
                               LuaHashBorrow *);
LUAI_FUNC int luaH_tryloopget (lua_State *, Table *, const TValue *, TValue *,
                               const LuaHashBorrow *);
LUAI_FUNC int luaH_borrowarray (Table *, lua_Integer, LuaArrayBorrow *);
LUAI_FUNC int luaH_trylocalfield (lua_State *, Table *, uint64_t,
                                  TString *, TValue *);
LUAI_FUNC int luaH_trylocalint (lua_State *, Table *, uint64_t,
                                lua_Integer, TValue *);
LUAI_FUNC int luaH_trysetfield (lua_State *, Table *, const TValue *, TValue *, int);
LUAI_FUNC int luaH_trylocalscalarfield (lua_State *, Table *, TString *,
                                        const TValue *);
LUAI_FUNC Value *luaH_localintegerfield (lua_State *, Table *, TString *);
LUAI_FUNC int luaH_tryaddfield (lua_State *, Table *, TString *, lua_Integer,
                                TValue *);
LUAI_FUNC int luaH_trysetrecord (lua_State *, Table *, TString *, unsigned,
                                 TValue *);
LUAI_FUNC int luaH_setshared (lua_State *, Table *, const TValue *, TValue *, int);
/* Store the list values immediately above the rooted constructor register. */
LUAI_FUNC void luaH_setlist (lua_State *L, Table *t, StkId base,
                            unsigned count, unsigned last);

/* Requires object ownership or collector quiescence. */
LUAI_FUNC lu_byte luaH_getshortowned (Table *t, TString *key, TValue *result);

LUAI_FUNC void luaH_setint (lua_State *L, Table *t, lua_Integer key,
                                                    TValue *value);
LUAI_FUNC void luaH_set (lua_State *L, Table *t, const TValue *key,
                                                 TValue *value);

#define luaH_new(L,asize,hsize) luaH_newtable(L, asize, hsize, 1)
LUAI_FUNC Table *luaH_newtable (lua_State *, unsigned, unsigned, int);
LUAI_FUNC Table *luaH_trycachedtable (lua_State *, unsigned, unsigned);
LUAI_FUNC Table *luaH_newnative (lua_State *, int cached);
enum { LUA_TABLE_FILL_BATCH = 32 };
typedef struct LuaRecordFill {
  LuaRecordShape keys;
  struct {
    lua_Unsigned multiplier, addend;
    lu_byte reg;  /* optional result register of the initializer */
  } fields[LUA_RECORD_MAX_FIELDS];
} LuaRecordFill;

LUAI_FUNC int luaH_fillnewtables (lua_State *, Table *, lua_Integer,
                                  unsigned, StkId, const LuaRecordFill *);
LUAI_FUNC unsigned luaH_fillindices (lua_State *, Table *, lua_Integer,
                                     unsigned);
/* Fill an unpublished flat hash from distinct, permanent VM roots and scalars. */
LUAI_FUNC void luaH_planfields (TString *const *, uint16_t *, unsigned);
LUAI_FUNC Table *luaH_newfields (lua_State *, TString *const *,
                                 const uint16_t *, const TValue *, unsigned);
LUAI_FUNC Table *luaH_newrecord (lua_State *, LuaRecordShape, int);
LUAI_FUNC int luaH_tryemptyrecord (lua_State *, StkId, LuaRecordShape,
                                    LuaTableBatch *);
LUAI_FUNC Table *luaH_trynewrecord (lua_State *, LuaRecordShape, const TValue *, int);
/* Keep the array and hash in one allocation when the complete layout
** fits both a compact size class and the byte-sized payload length. */
#define LUA_TABLE_INLINE_LIMIT (sizeof(Table) + LUA_TABLE_LARGE_INLINE > 320 ? 320 : 288)
LUAI_FUNC void luaH_resize (lua_State *L, Table *t, unsigned nasize,
                                                    unsigned nhsize);
LUAI_FUNC void luaH_resizearray (lua_State *L, Table *t, unsigned nasize);
LUAI_FUNC void luaH_initrefs (lua_State *L, Table *registry);
LUAI_FUNC int luaH_ref (lua_State *L, Table *t, TValue *value);
LUAI_FUNC int luaH_unref (lua_State *L, Table *t, int ref);
LUAI_FUNC size_t luaH_arraybytes (unsigned int size);
LUAI_FUNC lu_mem luaH_size (const Table *owner, const Table *layout);
/* A dead table and its buffers can be freed by a sweep worker if all are
** pooled. Returning those blocks cannot enter the host allocator. */
LUAI_FUNC size_t luaH_pooledparts (Table *t);

/* Use the header charge only when both images still belong to its slot.
** A bare table's first array cell lives in the page's side storage. */
l_sinline size_t luaH_pooledsize (Table *t) {
  uintptr_t start = cast(uintptr_t, t + 1);
  size_t bytes = luaH_inlinebytes(t);
  if (t->node != &luaH_dummynode && cast(uintptr_t, t->node) - start >= bytes)
    return luaH_pooledparts(t);
  if (t->arraydata != 0 && t->arraydata - start >= bytes &&
      (bytes != LUA_TABLE_FIRST_BYTES ||
       t->arraydata != cast(uintptr_t, luaH_firstarray(t))))
    return luaH_pooledparts(t);
  lua_assert(luaH_pooledparts(t) == sizeof(*t) + bytes);
  return sizeof(*t) + bytes;
}
LUAI_FUNC void luaH_freeparts (lua_State *L, Table *t, int private);
LUAI_FUNC void luaH_free (lua_State *L, Table *t);
LUAI_FUNC void luaH_retire (lua_State *L, Table *t);
LUAI_FUNC int luaH_next (lua_State *L, Table *t, StkId key);
LUAI_FUNC int luaH_trynext (lua_State *L, Table *t, TValue *key, TValue *value);
LUAI_FUNC int luaH_nextlocked (lua_State *L, Table *t, StkId key);

/* Visit the edges outside the flat array prefix of an owned, non-record
** image. A partition can hold references in all three storage classes.
** The caller keeps the image stable and handles the metatable separately. */
typedef void (*LuaHashVisitor) (lua_State *, GCObject *, void *);

l_sinline void luaH_visithash (lua_State *L, const Table *t,
                               LuaHashVisitor visit, void *data) {
  unsigned p, parts = luaH_hashparts(t);
  lua_assert(t->node != NULL && !luaH_recordshape(t->node));
  for (p = 0; p < parts; ++p) {
    Node *node = luaH_hashnodes(t, p), *end = node + luaH_nodesize(node);
    if (p != 0) {
      LuaIntHash *root = luaH_partintegers(t, p);
      unsigned index, count = luaH_intleafcount(root), block, i;
      Value *array;
      for (index = 0; index < count; ++index) {
        LuaIntHash *hash = luaH_intscanleaf(root, index);
        const TValue *values = luaH_intvalues(hash);
        if (values == NULL) continue;
        for (i = 0; i < hash->size; ++i)
          if (iscollectable(&values[i])) visit(L, gcvalue(&values[i]), data);
      }
      for (block = 0; (array = luaH_nextarrayblock(t, p, &block)) != NULL;) {
        unsigned size = luaH_arraycapacity(array);
        if (luaH_partinteger(array)) continue;
        for (i = 0; i < size; ++i)
          if (*arraytag(array, i) & BIT_ISCOLLECTABLE)
            visit(L, arrayval(array, i)->gc, data);
      }
    }
    for (; node < end; ++node) {
      if (isempty(gval(node))) continue;
      if (keyiscollectable(node)) visit(L, gckey(node), data);
      if (iscollectable(gval(node))) visit(L, gcvalue(gval(node)), data);
    }
  }
}
LUAI_FUNC int luaH_hashresume (Table *t, const LuaHashDirectory *dir,
                               const TValue *key, uint64_t layout,
                               LuaHashCursor *cursor);
LUAI_FUNC lua_Unsigned luaH_getn (lua_State *L, Table *t);


#if defined(LUA_DEBUG)
LUAI_FUNC Node *luaH_mainposition (const Table *t, const TValue *key);
#endif

/* Collector snapshots borrow buffers under an admission storage epoch. Only
** validated chunks may be followed; captured pointers can otherwise be bits
** from a concurrently assigned numeric value. A NULL global state omits row
** checks; the caller must validate the sequence and still-private sharing. */
LUAI_FUNC unsigned luaH_tracechunk (struct global_State *, const Table *,
                                    unsigned, unsigned, int, uint64_t, GCObject **);
/* Nonparking snapshot. NULL L is reserved for collector reads of weak mode. */
LUAI_FUNC int luaH_readshortstr (struct global_State *, lua_State *, Table *,
                                TString *, TValue *);
LUAI_FUNC int luaH_readselfmethod (lua_State *, Udata *, TString *, TValue *);
LUAI_FUNC lua_CFunction luaH_readlightmethod (Udata *object, TString *key,
                                            unsigned *hint);

#endif
