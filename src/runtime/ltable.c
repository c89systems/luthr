/*
** $Id: ltable.c $
** Lua tables (hash)
** See Copyright Notice in lua.h
*/

#define ltable_c
#define LUA_CORE

#include "lprefix.h"


/*
** Implementation of tables (aka arrays, objects, or hash tables).
** Tables keep its elements in two parts: an array part and a hash part.
** Non-negative integer keys are all candidates to be kept in the array
** part. The actual size of the array is the largest 'n' such that
** more than half the slots between 1 and n are in use.
** Hash uses a mix of chained scatter table with Brent's variation.
** A main invariant of these tables is that, if an element is not
** in its main position (i.e. the 'original' position that its hash gives
** to it), then the colliding element is in its own main position.
** Hence even when the load factor reaches 100%, performance remains good.
*/

#include <math.h>
#include <limits.h>
#include <string.h>

#include "lua.h"

#include "ldebug.h"
#include "lbuiltin.h"
#include "laccess.h"
#include "lroots.h"
#include "ldo.h"
#include "lgc.h"
#include "lmem.h"
#include "lmempage.h"
#include "lnursery.h"
#include "lobject.h"
#include "lscheduler.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "ltablestorage.h"
#include "lvm.h"


/*
** Only hash parts with at least 2^LIMFORLAST have a 'lastfree' field
** that optimizes finding a free slot. That field is stored just before
** the array of nodes, in the same block. Smaller tables do a complete
** search when looking for a free slot.
*/
#define LIMFORLAST    3  /* log2 of real limit (8) */

/*
** The union 'Limbox' stores 'lastfree' and ensures that what follows it
** is properly aligned to store a Node.
*/
typedef struct { Node *dummy; Node follows_pNode; } Limbox_aux;

typedef union {
  Node *lastfree;
  char padding[offsetof(Limbox_aux, follows_pNode)];
} Limbox;

#define haslastfree(nodes)     ((nodes)->u.lsize >= LIMFORLAST)
#define getlastfree(nodes)     ((cast(Limbox *, (nodes)) - 1)->lastfree)


/*
** MAXABITS is the largest integer such that 2^MAXABITS fits in an
** unsigned int.
*/
#define MAXABITS	(l_numbits(int) - 1)


/*
** MAXASIZEB is the maximum number of elements in the array part such
** that the size of the array fits in 'size_t'.
*/
#define MAXASIZEB	((MAX_SIZET - LUA_ARRAY_HEADER_BYTES - sizeof(unsigned) \
                            - 2 * sizeof(uint64_t)) / \
                         (sizeof(Value) + 2))


/*
** MAXASIZE is the maximum size of the array part. It is the minimum
** between 2^MAXABITS and MAXASIZEB.
*/
#define MAXASIZE  \
    (((1u << MAXABITS) < MAXASIZEB) ? (1u << MAXABITS) : cast_uint(MAXASIZEB))

/*
** MAXHBITS is the largest integer such that 2^MAXHBITS fits in a
** signed int.
*/
#define MAXHBITS	(MAXABITS - 1)


/*
** MAXHSIZE is the maximum size of the hash part. It is the minimum
** between 2^MAXHBITS and the maximum size such that, measured in bytes,
** it fits in a 'size_t'.
*/
#define MAXHSIZE	luaM_limitN(1 << MAXHBITS, Node)
#define HASH_PARTITION_THRESHOLD 256
enum { MAX_ARRAY_RESERVE = 65536 };


/*
** for other types, it is better to avoid modulo by power of 2, as
** they can have many 2 factors.
*/
#define hashmod(size,n)	((n) % (((size) - 1u) | 1u))


/*
** Common hash part for tables with empty hash parts. That allows all
** tables to have a hash part, avoiding an extra check ("is there a hash
** part?") when indexing. Its sole node has an empty value and a key
** (DEADKEY, NULL) that is different from any valid TValue.
*/
const Node luaH_dummynode = {
  .u = { .tt_ = LUA_VEMPTY, .key_tt = LUA_TDEADKEY }
};


const TValue luaH_absentkey = {ABSTKEYCONSTANT};

/* Zero denotes a key that cannot reside in a dense array. */
#define arrayindex(k) luaH_indexin(k, MAXASIZE)

l_sinline unsigned partarrayindex (lua_Integer key) {
  unsigned index = arrayindex(key);
  return index != 0 ? luaH_partindex(index) : 0;
}


l_sinline unsigned foldint (uint64_t bits, unsigned size) {
  uint64_t high = (bits >> 16) * UINT64_C(0x9e3779b97f4a7c15);
  return lmod(cast_uint(bits ^ (high >> 32)), size);
}

/* Partitioned images use the integer's rank within its partition. Fold
** high bits into the slot index for sparse keys. */
l_sinline unsigned hashint (unsigned size, lua_Integer i, int partitioned) {
  lua_Unsigned ui = l_castS2U(i);
  if (partitioned) {
    unsigned index = partarrayindex(i);
    uint64_t bits = index != 0 ? index - 1 :
      luaH_shardrank(luaH_foldhashkey(ui), luaH_sparseshift(i));
    return foldint(bits, size);
  }
  if (i < 0) return foldint(ui, size);
  if (size <= 2) return 0;  /* hashmod divides by one */
  if (ui <= cast_uint(INT_MAX)) return hashmod(size, cast_uint(ui));
  return cast_uint(hashmod(size, ui));
}


/*
** Hash for floating-point numbers.
** The main computation should be just
**     n = frexp(n, &i); return (n * INT_MAX) + i
** but there are some numerical subtleties.
** In a two-complement representation, INT_MAX may not have an exact
** representation as a float, but INT_MIN does; because the absolute
** value of 'frexp' is smaller than 1 (unless 'n' is inf/NaN), the
** absolute value of the product 'frexp * -INT_MIN' is smaller or equal
** to INT_MAX. Next, the use of 'unsigned int' avoids overflows when
** adding 'i'; the use of '~u' (instead of '-u') avoids problems with
** INT_MIN.
*/
#if !defined(l_hashfloat)
static unsigned l_hashfloat (lua_Number n) {
  int i;
  lua_Integer ni;
  n = l_mathop(frexp)(n, &i) * -cast_num(INT_MIN);
  if (!lua_numbertointeger(n, &ni)) {  /* is 'n' inf/-inf/NaN? */
    lua_assert(luai_numisnan(n) || l_mathop(fabs)(n) == cast_num(HUGE_VAL));
    return 0;
  }
  else {  /* normal case */
    unsigned int u = cast_uint(i) + cast_uint(ni);
    return (u <= cast_uint(INT_MAX) ? u : ~u);
  }
}
#endif


/*
** returns the 'main' position of an element in a table (that is,
** the index of its hash value).
*/
static unsigned mainindex (const Node *nodes, unsigned size, const TValue *key) {
  switch (ttypetag(key)) {
    case LUA_VNUMINT: return hashint(size, ivalue(key),
                                    nodes->u.hashflags & LUA_HASH_PARTITIONED);
    case LUA_VNUMFLT: return hashmod(size, l_hashfloat(fltvalue(key)));
    case LUA_VSHRSTR: return lmod(tsvalue(key)->hash, size);
    case LUA_VLNGSTR: return lmod(luaS_hashlongstr(tsvalue(key)), size);
    case LUA_VFALSE: return 0;
    case LUA_VTRUE: return lmod(1u, size);
    case LUA_VLIGHTUSERDATA: return hashmod(size, point2uint(pvalue(key)));
    case LUA_VLCF: case LUA_VMCF: case LUA_VBCF:
      return hashmod(size, point2uint(fvalue(key)));
    default: return hashmod(size, point2uint(gcvalue(key)));
  }
}


l_sinline unsigned nodesteps (const Node *nodes) {
  return twoto(nodes->u.lsize);  /* one entry in the dummy image */
}

l_sinline Node *mainpositionTV (Node *nodes, const TValue *key) {
  if (ttisshrstring(key)) return luaH_shortposition(nodes, tsvalue(key));
  return nodes + mainindex(nodes, nodesteps(nodes), key);
}

/* The first node carries the image header. In other nodes, publish the
** cached bits before the key tag. A concurrent string probe can sample
** the upper byte. Layout owners use the destination width when moving
** a key, including when a resize crosses the cache limit. */
enum { NODE_HASH_BITS = 16 };

l_sinline unsigned shortnodehash (const Node *base, const Node *node,
                                  unsigned width) {
  unsigned hash;
  lua_assert(keyisshrstr(node));
  if (node == base || width > NODE_HASH_BITS) return keystrval(node)->hash;
  hash = node->u.lsize | (cast_uint(node->u.hashflags) << 8);
  lua_assert(hash == cast(uint16_t, keystrval(node)->hash));
  return hash;
}

l_sinline void setnodehash (Node *base, Node *node, unsigned hash) {
  if (node != base) {
    node->u.lsize = cast_byte(hash);
    __atomic_store_n(&node->u.hashflags, cast_byte(hash >> 8), __ATOMIC_RELAXED);
  }
}

l_sinline unsigned distributedpart (lua_Unsigned bits) {
  return 1 + cast_uint(luaH_foldhashkey(bits) % LUA_HASH_SHARDS);
}

l_sinline unsigned integerpart (lua_Integer integer) {
  unsigned index = arrayindex(integer);
  return index != 0
    ? 1 + ((index - 1) / LUA_ARRAY_BLOCK) % LUA_ARRAY_SHARDS
    : luaH_inthashpart(integer);
}

l_sinline unsigned rangepart (lua_Integer key) {
  return 1 + cast_uint((luaH_foldhashkey(l_castS2U(key)) >> LUA_INT_RANGE_SHIFT) %
                       LUA_HASH_SHARDS);
}

l_sinline unsigned intkeypart (const LuaHashDirectory *dir, lua_Integer key) {
  if (dir != NULL && (dir->intbase & LUA_INTBASE_RANGE) &&
      luaH_intkey(dir->intbase, key))
    return rangepart(key);
  return integerpart(key);
}

static unsigned hashpart (const LuaHashDirectory *dir, const TValue *key) {
  lua_Integer integer;
  lua_Unsigned bits;
  switch (ttypetag(key)) {
    case LUA_VNIL: return 0;
    case LUA_VNUMINT: return intkeypart(dir, ivalue(key));
    case LUA_VNUMFLT:
      if (luaV_flttointeger(fltvalue(key), &integer, F2Ieq))
        return intkeypart(dir, integer);
      bits = l_hashfloat(fltvalue(key));
      break;
    case LUA_VSHRSTR: bits = tsvalue(key)->hash; break;
    case LUA_VLNGSTR: bits = luaS_hashlongstr(tsvalue(key)); break;
    case LUA_VFALSE: bits = 0; break;
    case LUA_VTRUE: bits = 1; break;
    case LUA_VLIGHTUSERDATA: bits = point2uint(pvalue(key)); break;
    case LUA_VLCF: case LUA_VMCF: case LUA_VBCF:
      bits = point2uint(fvalue(key));
      break;
    default: bits = point2uint(gcvalue(key)); break;
  }
  return distributedpart(bits);
}

l_sinline Node *keynodes (const Table *table, const TValue *key) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_RELAXED);
  LuaHashDirectory *directory = luaH_hashdir(image);
  if (luaH_recordshape(image) != 0) return cast(Node *, &luaH_dummynode);
  if (directory == NULL) return image;
  return ttisnil(key) ? cast(Node *, &luaH_dummynode) :
                       luaH_part(directory, hashpart(directory, key))->nodes;
}


/*
** Check whether key 'k1' is equal to the key in node 'n2'. This
** equality is raw, so there are no metamethods. Floats with integer
** values have been normalized, so integers cannot be equal to
** floats. It is assumed that 'eqshrstr' is simply pointer equality,
** so that short strings are handled in the default case.  The flag
** 'deadok' means to accept dead keys as equal to their original values.
** (Only collectable objects can produce dead keys.) Note that dead
** long strings are also compared by identity.  Once a key is dead,
** its corresponding value may be collected, and then another value
** can be created with the same address. If this other value is given
** to 'next', 'equalkey' will signal a false positive. In a regular
** traversal, this situation should never happen, as all keys given to
** 'next' came from the table itself, and therefore could not have been
** collected. Outside a regular traversal, we have garbage in, garbage
** out. What is relevant is that this false positive does not break
** anything.  (In particular, 'next' will return some other valid item
** on the table or nil.)
*/
static int equalkeybits (const TValue *k1, lu_byte tag, Value bits, int deadok) {
  if (rawtt(k1) != tag) {  /* not the same variants? */
    if (tag == ctb(LUA_VSHRSTR) && ttislngstring(k1)) {
      /* an external string can be equal to a short-string key */
      return luaS_eqstr(tsvalue(k1), gco2ts(gcvalueraw(bits)));
    }
    else if (tagislcf(tag) && ttislcf(k1))
      return fvalue(k1) == luaO_cfunction(tag, bits);
    else if (deadok && keytagisdead(tag) && iscollectable(k1)) {
      /* a collectable value can be equal to a dead key */
      return gcvalue(k1) == gcvalueraw(bits);
   }
   else
     return 0;  /* otherwise, different variants cannot be equal */
  }
  else {  /* equal variants */
    switch (tag) {
      case LUA_VNIL: case LUA_VFALSE: case LUA_VTRUE:
        return 1;
      case LUA_VNUMINT:
        return ivalue(k1) == ivalueraw(bits);
      case LUA_VNUMFLT:
        return luai_numeq(fltvalue(k1), fltvalueraw(bits));
      case LUA_VLIGHTUSERDATA:
        return pvalue(k1) == pvalueraw(bits);
      case LUA_VLCF: case LUA_VMCF: case LUA_VBCF:
        return fvalue(k1) == luaO_cfunction(tag, bits);
      case ctb(LUA_VLNGSTR):
        return luaS_eqstr(tsvalue(k1), gco2ts(gcvalueraw(bits)));
      default:
        return gcvalue(k1) == gcvalueraw(bits);
    }
  }
}

l_sinline int equalkey (const TValue *k1, const Node *n2, int deadok) {
  return equalkeybits(k1, keytt(n2), keyval(n2), deadok);
}


/*
** "Generic" get version. (Not that generic: not valid for integers,
** which may be in array part, nor for floats with integral values.)
** See explanation about 'deadok' in function 'equalkey'.
*/
static const TValue *findkey (Node *n, const TValue *key, int deadok) {
  for (;;) {  /* check whether 'key' is somewhere in the chain */
    if (equalkey(key, n, deadok))
      return gval(n);  /* that's it */
    else {
      int nx = gnext(n);
      if (nx == 0)
        return &luaH_absentkey;  /* not found */
      n += nx;
    }
  }
}

l_sinline const TValue *getgeneric (Node *nodes, const TValue *key, int deadok) {
  return findkey(mainpositionTV(nodes, key), key, deadok);
}

/*
** Check whether an integer key is in the array part of a table and
** return its index there, or zero.
*/
#define ikeyinarray(t,k)	luaH_indexin(k, (t)->asize)


/*
** Check whether a key is in the array part of a table and return its
** index there, or zero.
*/
static unsigned keyinarray (Table *t, const TValue *key) {
  return (ttisinteger(key)) ? ikeyinarray(t, ivalue(key)) : 0;
}


/*
** returns the index of a 'key' for table traversals. First goes all
** elements in the array part, then elements in the hash part. The
** beginning of a traversal is signaled by 0.
*/
static int intcursor (LuaIntHash *root, lua_Integer key, lua_Unsigned *offset) {
  LuaIntHash *hash = root;
  uint64_t word, *entry;
  lua_Unsigned start = 0;
  if (root->flags & LUA_INT_DIRECTORY) {
    unsigned bucket;
    if (root->size == 0) return 0;
    bucket = luaH_intdirbucket(root, key, &hash);
    if (hash == NULL) return 0;
    start = cast(lua_Unsigned, bucket) << luaH_intstridebits(root);
  }
  entry = luaH_intprobe(hash, key, &word);
  if (!(word & LUA_IHASH_KIND)) return 0;
  *offset = start + cast_uint(entry - hash->slots);
  return 1;
}

static lua_Unsigned findindex (lua_State *L, Table *t, TValue *key,
                               unsigned asize, unsigned *part) {
  lua_Unsigned i;
  if (ttisnil(key)) return 0;  /* first iteration */
  i = keyinarray(t, key);
  if (i != 0)  /* is 'key' inside array part? */
    return i;  /* yes; that's the index */
  else {
    Node *nodes;
    const TValue *n;
    unsigned capacity = 0;
    LuaIntHash *integers = NULL;
    LuaHashDirectory *directory = luaH_hashdir(t->node);
    if (directory != NULL) *part = hashpart(directory, key);
    if (*part != 0) {
      capacity = luaH_partcapacity(luaH_partarray(t, *part));
      integers = luaH_partintegers(t, *part);
      if (ttisinteger(key)) {
        if (integers != NULL && integers->size != 0 &&
            luaH_intkey(directory->intbase, ivalue(key))) {
          if (!intcursor(integers, ivalue(key), &i))
            luaG_runerror(L, "invalid key to 'next'");
          return asize + capacity + i + 1;
        }
        i = partarrayindex(ivalue(key));
        if (luaH_partcontains(luaH_partarray(t, *part), cast_uint(i)))
          return asize + i;
      }
    }
    nodes = luaH_hashnodes(t, *part);
    n = getgeneric(nodes, key, 1);
    if (l_unlikely(isabstkey(n)))
      luaG_runerror(L, "invalid key to 'next'");  /* key not found */
    i = cast_uint(nodefromval(n) - nodes);  /* key index in hash partition */
    /* hash elements are numbered after array ones */
    return (i + 1) + asize + capacity + luaH_intspan(integers);
  }
}


/* An in-flight integer overwrite can finish even after this caller
** acquired layout ownership. The tag and index are stable throughout. */
l_sinline lu_byte readownedarray (Table *table, unsigned index, TValue *value,
                                   int integers) {
  if (integers) {
    lua_Integer integer = luaH_partintload(luaH_integercell(luaH_array(table), index));
    if (!luaH_arrayintpresent(integer)) return LUA_VEMPTY;
    setivalue(value, integer);
    return LUA_VNUMINT;
  }
  else return luaH_arrayvalue(table, index, value);
}

static int rawnext (lua_State *L, Table *t, StkId key) {
  unsigned int asize = t->asize;
  unsigned part = 0, parts = luaH_hashparts(t);
  lua_Unsigned i = findindex(L, t, s2v(key), asize, &part);
  int integers = luaH_integerarray(t);
  for (; i < asize; i++) {  /* try first array part */
    lu_byte tag = readownedarray(t, cast_uint(i), s2v(key + 1), integers);
    if (!tagisempty(tag)) {  /* a non-empty entry? */
      setivalue(s2v(key), cast_int(i) + 1);
      return 1;
    }
  }
  i -= asize;
  for (; part < parts; part++, i = 0) {
    Node *nodes = luaH_hashnodes(t, part);
    if (part != 0) {
      const LuaPartArray *segments = luaH_partarray(t, part);
      unsigned capacity = luaH_partcapacity(segments);
      while (i < capacity) {
        unsigned offset = cast_uint(i);
        Value *array = luaH_partslot(segments, &offset);
        if (array == NULL) {
          i = luaH_nextpartindex(segments, cast_uint(i));
          continue;
        }
        unsigned end = luaH_arraycapacity(array);
        for (; offset < end; ++offset, ++i) {
          if (luaH_partinteger(array)) {
            lua_Integer value = luaH_partintload(arrayval(array, offset));
            lua_assert(value != LUA_PART_FROZEN);
            if (!luaH_arrayintpresent(value)) continue;
            setivalue(s2v(key), luaH_indexfrompart(part, cast_uint(i) + 1));
            setivalue(s2v(key + 1), value);
            return 1;
          }
          lu_byte tag = *arraytag(array, offset);
          if (!tagisempty(tag)) {
            setivalue(s2v(key), luaH_indexfrompart(part, cast_uint(i) + 1));
            s2v(key + 1)->tt_ = tag;
            s2v(key + 1)->value_ = *arrayval(array, offset);
            return 1;
          }
        }
      }
      i -= capacity;
      {
        LuaIntHash *root = luaH_partintegers(t, part);
        lua_Unsigned start, next, span = luaH_intspan(root);
        for (; i < span; i = next) {
          LuaIntHash *integers = luaH_intleafat(root, i, &start, &next);
          unsigned offset;
          if (integers == NULL) continue;
          for (offset = cast_uint(i - start); offset < integers->size; ++offset) {
            uint64_t word = __atomic_load_n(&integers->slots[offset], __ATOMIC_ACQUIRE);
            uint64_t kind = word & LUA_IHASH_KIND;
            if (kind == LUA_IHASH_VALUE) {
              setivalue(s2v(key + 1), luaH_intvalueof(word));
            }
            else if (kind == LUA_IHASH_WIDE) {
              setobj2s(L, key + 1, luaH_intpayload(integers, &integers->slots[offset]));
            }
            else continue;
            setivalue(s2v(key), luaH_intkeyof(integers, word));
            return 1;
          }
        }
        i -= span;
      }
    }
    for (; i < luaH_nodesize(nodes); i++) {
      Node *n = nodes + i;
      if (!isempty(gval(n))) {
        getnodekey(L, s2v(key), n);
        setobj2s(L, key + 1, gval(n));
        return 1;
      }
    }
  }
  return 0;  /* no more elements */
}


/* Extra space in Node array if it has a lastfree entry */
#define extraLastfree(nodes)	(haslastfree(nodes) ? sizeof(Limbox) : 0)

/* 'node' size in bytes */
static size_t sizehash (const Node *nodes) {
  unsigned count = luaH_nodesize(nodes);
  return cast_sizet(count) * sizeof(Node) + extraLastfree(nodes) +
    ((nodes->u.hashflags & LUA_HASH_CELLS) ? luaH_hashcellbytes(count) : 0);
}

static char *hashbase (Node *nodes) {
  return cast_charp(nodes) - extraLastfree(nodes);
}

/* A displaced inline image stays allocated with its owner. Existing readers
** can validate their layout sequence even after the owner resizes. */
static int separate (const Table *owner, const void *base) {
  return cast(uintptr_t, base) - cast(uintptr_t, owner + 1) >=
           luaH_inlinebytes(owner) &&
    (owner->inline_bytes != LUA_TABLE_FIRST_BYTES ||
     base != luaH_firstarray(owner) - 1);
}

static void freepart (lua_State *L, void *part, size_t bytes, int private) {
  if (private) luaM_freeprivate_(L, part, bytes);
  else luaM_free_(L, part, bytes);
}

static void freehash (lua_State *L, Table *t, Node *nodes, int private) {
  if (luaH_nodesize(nodes) != 0 && separate(t, hashbase(nodes)))
    freepart(L, hashbase(nodes), sizehash(nodes), private);
}


/*
** {=============================================================
** Rehash
** ==============================================================
*/

static int insertkey (lua_State *L, Node *nodes, const TValue *key, TValue *value);
static int insertat (lua_State *L, Node *nodes, const TValue *key, TValue *value,
                     Node *mp, unsigned hash);
static void newcheckedkey (Table *t, const TValue *key, TValue *value);
static const TValue *getintfromhash (Node *nodes, lua_Integer key);


/*
** Structure to count the keys in a table.
** 'total' is the total number of keys in the table.
** 'na' is the number of *array indices* in the table (see 'arrayindex').
** 'deleted' is true if there are deleted nodes in the hash part.
** 'nums' is a "count array" where 'nums[i]' is the number of integer
** keys between 2^(i - 1) + 1 and 2^i. Note that 'na' is the summation
** of 'nums'.
*/
typedef struct {
  unsigned total;
  unsigned na;
  int deleted;
  unsigned nums[MAXABITS + 1];
} Counters;


/*
** Check whether it is worth to use 'na' array entries instead of 'nh'
** hash nodes. (A hash node uses ~3 times more memory than an array
** entry: Two values plus 'next' versus one value.) Evaluate with size_t
** to avoid overflows.
*/
#define arrayXhash(na,nh)	(cast_sizet(na) <= cast_sizet(nh) * 3)

/*
** Compute the optimal size for the array part of table 't'.
** This size maximizes the number of elements going to the array part
** while satisfying the condition 'arrayXhash' with the use of memory if
** all those elements went to the hash part.
** 'ct->na' enters with the total number of array indices in the table
** and leaves with the number of keys that will go to the array part;
** return the optimal size for the array part.
*/
static unsigned computesizes (Counters *ct) {
  int i;
  unsigned int twotoi;  /* 2^i (candidate for optimal size) */
  unsigned int a = 0;  /* number of elements smaller than 2^i */
  unsigned int na = 0;  /* number of elements to go to array part */
  unsigned int optimal = 0;  /* optimal size for array part */
  /* traverse slices while 'twotoi' does not overflow and total of array
     indices still can satisfy 'arrayXhash' against the array size */
  for (i = 0, twotoi = 1;
       twotoi > 0 && arrayXhash(twotoi, ct->na);
       i++, twotoi *= 2) {
    unsigned nums = ct->nums[i];
    a += nums;
    if (nums > 0 &&  /* grows array only if it gets more elements... */
        arrayXhash(twotoi, a)) {  /* ...while using "less memory" */
      optimal = twotoi;  /* optimal size (till now) */
      na = a;  /* all elements up to 'optimal' will go to array part */
    }
  }
  ct->na = na;
  return optimal;
}


static void countint (lua_Integer key, Counters *ct) {
  unsigned int k = arrayindex(key);
  if (k != 0) {  /* is 'key' an array index? */
    ct->nums[luaO_ceillog2(k)]++;  /* count as such */
    ct->na++;
  }
}


l_sinline int arraykeyisempty (const Table *t, unsigned key, int integers) {
  if (integers)
    return !luaH_arrayintpresent(luaH_partintload(luaH_integercell(luaH_array(t), key - 1)));
  int tag = *getArrTag(t, key - 1);
  return tagisempty(tag);
}


/*
** Count keys in array part of table 't'.
*/
static void numusearray (const Table *t, Counters *ct) {
  int lg;
  unsigned int ttlg;  /* 2^lg */
  unsigned int ause = 0;  /* summation of 'nums' */
  unsigned int i = 1;  /* index to traverse all array keys */
  unsigned int asize = t->asize;
  int integers = luaH_integerarray(t);
  /* traverse each slice */
  for (lg = 0, ttlg = 1; lg <= MAXABITS; lg++, ttlg *= 2) {
    unsigned int lc = 0;  /* counter */
    unsigned int lim = ttlg;
    if (lim > asize) {
      lim = asize;  /* adjust upper limit */
      if (i > lim)
        break;  /* no more elements to count */
    }
    /* count elements in range (2^(lg - 1), 2^lg] */
    for (; i <= lim; i++) {
      if (!arraykeyisempty(t, i, integers))
        lc++;
    }
    ct->nums[lg] += lc;
    ause += lc;
  }
  ct->total += ause;
  ct->na += ause;
}


/*
** Count keys in hash part of table 't'. As this only happens during
** a rehash, all nodes have been used. A node can have a nil value only
** if it was deleted after being created.
*/
static void numusehash (Node *nodes, Counters *ct) {
  unsigned i = luaH_nodesize(nodes);
  unsigned total = 0;
  while (i--) {
    Node *n = &nodes[i];
    if (isempty(gval(n))) {
      lua_assert(!keyisnil(n));  /* entry was deleted; key cannot be nil */
      ct->deleted = 1;
    }
    else {
      total++;
      if (keyisinteger(n))
        countint(keyival(n), ct);
    }
  }
  ct->total += total;
}


/*
** Convert an "abstract size" (number of slots in an array) to
** "concrete size" (number of bytes in the array).
*/
static size_t arraypayload (unsigned int size) {
  if (size == 0)
    return 0;
  else
    return size * (sizeof(Value) + 1) + LUA_ARRAY_HEADER_BYTES;
}

static size_t partarraybytes (unsigned blocks) {
  return sizeof(LuaPartArray) + blocks * sizeof(Value *);
}

size_t luaH_arraybytes (unsigned int size) {
  if (size < LUA_ARRAY_CARD_MIN) return arraypayload(size);
  return cast_sizet(size) * sizeof(Value) + luaH_arraycardend(size) +
         (size > UINT16_MAX ? sizeof(unsigned) : 0);
}

static int arrayintegercount (const Value *array, unsigned size, unsigned *used) {
  unsigned i;
  *used = 0;
  for (i = 0; i < size; ++i) {
    lu_byte tag = *arraytag(array, i);
    if (!tagisempty(tag)) {
      if (tag != LUA_VNUMINT ||
          !luaH_arrayintpresent(luaH_partintload(arrayval(array, i))))
        return 0;
      ++*used;
    }
  }
  return 1;
}

/* The caller is the private producer or holds layout ownership. The old
** tags contain no GC edges and stay unchanged until this backing retires. */
void luaH_shareintegerarray (Table *table) {
  unsigned size = table->asize;
  Value *array;
  unsigned i, used;
  lua_assert(size >= LUA_SHARED_INTEGER_ARRAY_MIN);
  lua_Integer empty = table->metatable == NULL ? LUA_PART_EMPTY : LUA_ARRAY_SEALED;
  if (luaH_integerarray(table)) return;
  array = luaH_array(table);
  if (!separate(table, array - size) ||
      !arrayintegercount(array, size, &used) || used < size / 2) return;
  /* Each transposition consists of disjoint pairs. Initialize empty
  ** payloads as part of the same pass, leaving the old tags in place. */
  for (i = 0; i < size; ++i) {
    Value *original = arrayval(array, i), *mapped = luaH_integercell(array, i);
    unsigned j = cast_uint(array - 1 - mapped);
    lua_Integer value;
    if (j < i) continue;
    if (j == i && !tagisempty(*arraytag(array, i))) continue;
    value = tagisempty(*arraytag(array, i)) ? empty : luaH_partintload(original);
    if (j != i) {
      lua_Integer other = tagisempty(*arraytag(array, j)) ? empty : luaH_partintload(mapped);
      __atomic_store_n(&original->i, other, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&mapped->i, value, __ATOMIC_RELEASE);
  }
  lua_assert((__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) ||
             !(__atomic_load_n(&table->sharing, __ATOMIC_RELAXED) & LUA_OBJECT_SHARED));
  __atomic_fetch_or(&table->sequence, LUA_TABLE_INTEGER_ARRAY, __ATOMIC_RELAXED);
}

l_sinline lua_Integer freezeinteger (Value *cell) {
  lua_Integer value = __atomic_exchange_n(&cell->i, LUA_PART_FROZEN,
                                            __ATOMIC_ACQ_REL);
  lua_assert(value != LUA_PART_FROZEN);
  return value;
}

/* A late overwrite either precedes its cell's exchange and is copied,
** or finds the permanent sentinel in the old backing. The storage epoch
** retains that backing without making either operation wait for readers. */
void luaH_widenintegerarray (lua_State *L, Table *table) {
  LuaTableRetirement *retirement;
  Value *old, *replacement;
  unsigned i, size;
  size_t bytes;
  if (!luaH_integerarray(table)) return;
  lua_assert(__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1);
  size = table->asize;
  bytes = luaH_arraybytes(size);
  retirement = luaM_new(L, LuaTableRetirement);
  replacement = luaM_realloc_(L, NULL, 0, bytes);
  if (replacement == NULL) {
    luaM_free(L, retirement);
    luaM_error(L);
  }
  replacement += size;
  old = luaH_array(table);
  arraycapacity(replacement) = size;
  luaH_setarrayhint(replacement, luaH_arrayhint(old));
  for (i = 0; i < size; ++i) {
    lua_Integer value = freezeinteger(luaH_integercell(old, i));
    arrayval(replacement, i)->i = value;
    *arraytag(replacement, i) = luaH_arrayintpresent(value) ? LUA_VNUMINT : LUA_VEMPTY;
  }
  if (size >= LUA_ARRAY_CARD_MIN)
    memset(cast_charp(replacement) + luaH_cardoffset(size), 0xff,
           luaH_arraycardcount(size) * sizeof(uint64_t));
  __atomic_store_n(&table->arraydata, cast(uintptr_t, replacement),
                   __ATOMIC_RELEASE);
  __atomic_fetch_and(&table->sequence, ~cast(uint64_t, LUA_TABLE_INTEGER_ARRAY),
                     __ATOMIC_RELAXED);
  retirement->array = old - size;
  retirement->array_bytes = bytes;
  retirement->nodes = NULL;
  retirement->node_bytes = 0;
  luaHS_publish(L, retirement, 0);
}

static void resizecards (const Table *t, Value *array, unsigned size,
                         unsigned copied) {
  uint64_t *cards = cast(uint64_t *, cast_charp(array) + luaH_cardoffset(size));
  unsigned i;
  memset(cards, 0xff, luaH_arraycardcount(size) * sizeof(uint64_t));
  if (t->asize >= LUA_ARRAY_CARD_MIN) {
    const uint64_t *old = luaH_arraycards(t);
    for (i = 0; i < luaH_arraycardcount(copied); i++) {
      uint64_t stamp = __atomic_load_n(&old[i], __ATOMIC_ACQUIRE);
      if (luaH_cardhasrun(stamp) &&
          i * LUA_ARRAY_CARD_SLOTS + luaH_cardrunstart(stamp) +
            luaH_cardruncount(stamp) <= copied)
        cards[i] = LUA_ARRAY_CARD_RUN | (stamp & LUA_ARRAY_CARD_RUN_MASK);
      else if (stamp != LUA_ARRAY_CARD_SCALAR)
        cards[i] = 0;
    }
  }
  else {
    const lu_byte *tags = arraytag(array, 0);
    for (i = 0; i < copied; i++) {
      if (tags[i] & BIT_ISCOLLECTABLE) cards[i / LUA_ARRAY_CARD_SLOTS] = 0;
    }
  }
}


/*
** Prepare a replacement array, leaving the old image readable until the
** layout commits. A resize to zero requires no backing allocation.
** We could reallocate the array, but we still would need to move the
** elements to their new position, so the copy implicit in realloc is a
** waste. Moreover, most allocators will move the array anyway when the
** new size is double the old one (the most common case).
*/
static Value *resizearray (lua_State *L, Table *t, unsigned oldasize,
                           unsigned newasize, int packed) {
  if (oldasize == newasize)
    return luaH_array(t);  /* nothing to be done */
  else if (newasize == 0) return NULL;
  else {
    size_t newasizeb = luaH_arraybytes(newasize);
    unsigned tomove = oldasize < newasize ? oldasize : newasize;
    Value *np;
    if (luaC_hastaskheap(L)) luaC_taskbacking(L, t, newasizeb);
    np = cast(Value *, luaM_realloc_(L, NULL, 0, newasizeb));
    if (np == NULL)  /* allocation error? */
      return NULL;
    np += newasize;  /* shift pointer to the end of value segment */
    if (tomove > 0) {
      /* move common elements to new position */
      Value *op = luaH_array(t);  /* original array */
      if (!packed && !luaH_integerarray(t)) {
        memcpy(np - tomove, op - tomove, tomove * sizeof(Value));
        memcpy(arraytag(np, 0), arraytag(op, 0), tomove);
      }
    }
    arraycapacity(np) = newasize;
    luaH_setarrayhint(np, newasize / 2u);
    if (packed) tomove = 0;
    memset(arraytag(np, tomove), LUA_VEMPTY, newasize - tomove);
    if (newasize >= LUA_ARRAY_CARD_MIN)
      resizecards(t, np, newasize, luaH_integerarray(t) ? 0 : tomove);
    return np;
  }
}


/*
** Creates an array for the hash part of a table with the given
** size, or reuses the dummy node if size is zero.
** The computation for size overflow is in two steps: the first
** comparison ensures that the shift in the second one does not
** overflow.
*/
l_sinline Node *initnodes (char *storage, int lsize, int flags) {
  Node *base;
  if (lsize < 0) {  /* no elements to hash part? */
    base = cast(Node *, &luaH_dummynode);
  }
  else {
    int i;
    unsigned size = twoto(lsize);
    size_t offset = lsize >= LIMFORLAST ? sizeof(Limbox) : 0;
    base = cast(Node *, storage + offset);
    base->u.lsize = cast_byte(lsize);
    base->u.hashflags = cast_byte(flags);
    if (offset != 0)
      cast(Limbox *, storage)->lastfree = base + size;
    for (i = 0; i < cast_int(size); i++) {
      Node *n = base + i;
      setnext(n, 0);
      setnilkey(n);
      setempty(gval(n));
      if (flags & LUA_HASH_CELLS) {
        LuaHashCell *cell = luaH_hashcell(base, n);
        cell->word = 0;
      }
    }
  }
  return base;
}

static size_t nodebytes (int lsize) {
  if (lsize < 0) return 0;
  return cast_sizet(twoto(lsize)) * sizeof(Node) +
         (lsize >= LIMFORLAST ? sizeof(Limbox) : 0);
}

static int setnodevector (lua_State *L, Table *t, int lsize, int cells) {
  char *storage = NULL;
  if (lsize >= 0) {
    size_t bytes = nodebytes(lsize);
    if (cells) bytes += luaH_hashcellbytes(twoto(lsize));
    storage = luaM_realloc_(L, NULL, 0, bytes);
    if (storage == NULL) return 0;
  }
  __atomic_store_n(&t->node, initnodes(storage, lsize, cells ? LUA_HASH_CELLS : 0),
                   __ATOMIC_RELEASE);
  return 1;
}

/* Promote a shared image without relocating its keys relative to one
** another. In particular, a deleted key may still be a valid next cursor. */
static void addhashcells (lua_State *L, Table *table) {
  Node *old = table->node;
  unsigned i, count = luaH_nodesize(old);
  size_t prefix = extraLastfree(old);
  size_t bytes = sizehash(old);
  LuaTableRetirement *retirement = NULL;
  char *storage;
  Node *nodes;
  lua_assert(count != 0 && !(old->u.hashflags & LUA_HASH_CELLS));
  if (separate(table, hashbase(old))) {
    retirement = luaM_realloc_(L, NULL, 0, sizeof(*retirement));
    if (retirement == NULL) return;
  }
  storage = luaM_realloc_(L, NULL, 0, bytes + luaH_hashcellbytes(count));
  if (storage == NULL) {
    if (retirement != NULL) luaM_free(L, retirement);
    return;
  }
  nodes = cast(Node *, storage + prefix);
  memcpy(nodes, old, count * sizeof(Node));
  nodes->u.hashflags |= LUA_HASH_CELLS;
  if (prefix != 0) {
    const Limbox *previous = cast(Limbox *, hashbase(old));
    cast(Limbox *, storage)->lastfree = nodes + (previous->lastfree - old);
  }
  for (i = 0; i < count; i++) {
    LuaHashCell *cell = luaH_hashcell(nodes, nodes + i);
    cell->word = 0;
  }
  __atomic_store_n(&table->node, nodes, __ATOMIC_RELEASE);
  if (retirement != NULL) {
    retirement->array = NULL;
    retirement->array_bytes = 0;
    retirement->nodes = hashbase(old);
    retirement->node_bytes = bytes;
    luaHS_publish(L, retirement, 0);
  }
}


l_sinline int reinsertkey (Node *nodes, const TValue *key, TValue *value,
                           const Node *base, const Node *old) {
  if (ttisshrstring(key)) {
    unsigned hash = shortnodehash(base, old, nodes->u.lsize);
    Node *mp = nodes + lmod(hash, nodesteps(nodes));
    return insertat(NULL, nodes, key, value, mp, hash);
  }
  return insertkey(NULL, nodes, key, value);
}

/*
** (Re)insert all elements from the hash part of 'ot' into table 't'.
*/
static void reinserthash (lua_State *L, Table *ot, Table *t) {
  unsigned j;
  unsigned size = sizenode(ot);
  Node *nodes = t->node;
  lua_assert(luaH_hashdir(nodes) == NULL);
  for (j = 0; j < size; j++) {
    Node *old = gnode(ot, j);
    if (!isempty(gval(old))) {
      /* doesn't need barrier/invalidate cache, as entry was
         already present in the table */
      TValue k;
      getnodekey(L, &k, old);
      /* Only integer keys can migrate to the array. All other keys
      ** have a reserved slot in this fresh flat hash. */
      if (ttisinteger(&k)) newcheckedkey(t, &k, gval(old));
      else {
        int done = reinsertkey(nodes, &k, gval(old), ot->node, old);
        lua_assert(done);
        UNUSED(done);
      }
    }
  }
}


/*
** Exchange hash images. Each allocation carries its capacity, and the
** pointer identifies the dummy image. Metamethod flags belong to the table.
*/
static void exchangehashpart (Table *t1, Table *t2) {
  Node *node = t1->node;
  __atomic_store_n(&t1->node, t2->node, __ATOMIC_RELEASE);
  __atomic_store_n(&t2->node, node, __ATOMIC_RELEASE);
}


/*
** Re-insert into the new hash part of a table the elements from the
** vanishing slice of the array part.
*/
static void reinsertOldSlice (Table *t, Node *nodes, unsigned oldasize,
                                        unsigned newasize) {
  unsigned i;
  for (i = newasize; i < oldasize; i++) {  /* traverse vanishing slice */
    lu_byte tag = *getArrTag(t, i);
    if (!tagisempty(tag)) {  /* a non-empty entry? */
      TValue key, aux;
      setivalue(&key, l_castU2S(i) + 1);  /* make the key */
      farr2val(t, i, tag, &aux);  /* copy value into 'aux' */
      insertkey(NULL, nodes, &key, &aux);
    }
  }
}

/* Start freezing only after both replacement allocations succeeded. The
** atomic exchange supplies the last value even when a writer overlaps the
** layout close. Restore the tags before using the new general backing. */
static void resizeintegerarray (Value *old, unsigned oldsize, Value *array,
                                 unsigned size, Node *nodes) {
  unsigned i, retained = oldsize < size ? oldsize : size;
  for (i = 0; i < retained; ++i) {
    lua_Integer integer = freezeinteger(luaH_integercell(old, i));
    arrayval(array, i)->i = integer;
    *arraytag(array, i) = luaH_arrayintpresent(integer) ? LUA_VNUMINT : LUA_VEMPTY;
  }
  for (; i < oldsize; ++i) {
    lua_Integer integer = freezeinteger(luaH_integercell(old, i));
    if (luaH_arrayintpresent(integer)) {
      TValue key, value;
      setivalue(&key, cast(lua_Integer, i) + 1);
      setivalue(&value, integer);
      insertkey(NULL, nodes, &key, &value);
    }
  }
}

/* Full groups have the same physical order in either backing. The last
** partial group may move when it becomes full. Keep the new tag lane free
** of edges so a dense growth needs no unpack or second promotion pass. */
static void growintegerarray (Table *table, Value *old, unsigned oldsize,
                              Value *array, unsigned size, int freeze) {
  lua_Integer empty = table->metatable == NULL ? LUA_PART_EMPTY : LUA_ARRAY_SEALED;
  unsigned i, full = oldsize - oldsize % LUA_ARRAY_STRIPE;
  unsigned boundary = full + LUA_ARRAY_STRIPE;
  if (freeze) {
    for (i = 0; i < full; ++i)
      arrayval(array, i)->i = freezeinteger(arrayval(old, i));
    for (; i < oldsize; ++i)
      luaH_integercell(array, i)->i = freezeinteger(arrayval(old, i));
  }
  else {
    for (i = 0; i < oldsize; ++i)
      luaH_integercell(array, i)->i = tagisempty(*arraytag(old, i))
        ? empty : arrayval(old, i)->i;
  }
  for (; i < size && i < boundary; ++i)
    luaH_integercell(array, i)->i = empty;
  for (; i < size; ++i)
    arrayval(array, i)->i = empty;
}

/* Both resize images have the same owner. While it belongs to a task
** the root directory already retains all shared keys and values. Backing
** allocation can seal that heap, so check again for the second image. */
static void traceresize (lua_State *L, Table *owner, const Table *view) {
  if (luaC_tracing(L) && !luaC_tasktable(owner)) luaC_traceview(L, view);
}

/*
** Prepare both replacement images before moving entries. An allocation
** failure leaves the old layout installed, including its integer mode.
** A hash-only resize leaves the array backing in place.
*/
static void rawresize (lua_State *L, Table *t, unsigned newasize,
                                          unsigned nhsize, int packed) {
  Table newt;  /* to keep the new hash part */
  LuaNativeRoot image;
  unsigned oldasize = t->asize;
  int freeze = newasize != oldasize && luaH_integerarray(t);
  Value *newarray;
  Value *oldarray = luaH_array(t);
  Node *oldnodes = t->node;
  void *retired_array = oldasize != newasize && oldasize != 0 &&
    separate(t, oldarray - oldasize) ? oldarray - oldasize : NULL;
  void *retired_nodes = luaH_nodesize(oldnodes) != 0 && separate(t, hashbase(oldnodes))
    ? hashbase(oldnodes) : NULL;
  int replace = retired_array != NULL || retired_nodes != NULL;
  int local = (__atomic_load_n(&t->sequence, __ATOMIC_RELAXED) & 1) &&
    __atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) == cast(uintptr_t, L);
  int defer = replace && (!local || luaHS_scanning(L));
  LuaTableRetirement *retirement = NULL;
  int lsize = nhsize == 0 ? -1 : luaO_ceillog2(nhsize);
  lua_assert(luaH_hashdir(t->node) == NULL);
  if (!local || defer) luaHS_reclaim(L, LUAHS_ASSIST);
  traceresize(L, t, t);
  if (newasize > MAXASIZE)
    luaG_runerror(L, "table overflow");
  if (lsize > MAXHBITS || (lsize >= 0 && (1u << lsize) > MAXHSIZE))
    luaG_runerror(L, "table overflow");
  if (luaC_hastaskheap(L) && lsize >= 0)
    luaC_taskbacking(L, t, nodebytes(lsize));
  /* create new hash part with appropriate size into 'newt' */
  newt.flags = 0;
  newt.inline_bytes = 0;
  newt.arraydata = t->arraydata;
  newt.asize = oldasize;
  newt.node = NULL;
  luaR_pushroot(L, &image);
  image.table_view = &newt;
  traceresize(L, t, &newt);
  if (defer)
    retirement = luaM_new(L, LuaTableRetirement);
  /* Once the descriptor exists, allocations report failure without throwing:
  ** every error releases it and leaves the original image installed. */
  if (!setnodevector(L, &newt, lsize, oldnodes->u.hashflags & LUA_HASH_CELLS)) {
    if (retirement != NULL) luaM_free(L, retirement);
    luaR_poproot(L, &image);
    luaM_error(L);
  }
  /* allocate new array */
  newarray = resizearray(L, t, oldasize, newasize, packed);
  newt.arraydata = 0;
  newt.asize = 0;
  if (l_unlikely(newarray == NULL && newasize > 0)) {  /* allocation failed? */
    if (retirement != NULL) luaM_free(L, retirement);
    freehash(L, &newt, newt.node, 0);
    luaR_poproot(L, &image);
    luaM_error(L);  /* raise error (with array unchanged) */
  }
  if (packed) {
    lua_assert(newasize > oldasize);
    growintegerarray(t, oldarray, oldasize, newarray, newasize, freeze);
    __atomic_fetch_or(&t->sequence, LUA_TABLE_INTEGER_ARRAY, __ATOMIC_RELAXED);
  }
  else if (freeze) {
    resizeintegerarray(oldarray, oldasize, newarray, newasize, newt.node);
    __atomic_fetch_and(&t->sequence, ~cast(uint64_t, LUA_TABLE_INTEGER_ARRAY),
                       __ATOMIC_RELAXED);
  }
  else if (newasize < oldasize)
    reinsertOldSlice(t, newt.node, oldasize, newasize);
  /* allocation ok; initialize new part of the array */
  exchangehashpart(t, &newt);  /* 't' has the new hash ('newt' has the old) */
  __atomic_store_n(&t->arraydata, cast(uintptr_t, newarray), __ATOMIC_RELEASE);
  __atomic_store_n(&t->asize, newasize, __ATOMIC_RELEASE);
  if (newarray != NULL && oldasize == newasize)
    luaH_setarrayhint(newarray, newasize / 2u);
  /* re-insert elements from old hash part into new parts */
  reinserthash(L, &newt, t);  /* 'newt' now has the old hash */
  if (luaC_hastaskheap(L) && luaC_tasktable(t)) {
    /* Only the installed layout belongs to the nursery. Allocations that
    ** fail, retire an older layout, or seal the region use normal accounting
    ** until the replacement is installed. */
    l_mem change = cast(l_mem, nodebytes(lsize));
    if (oldasize != newasize) change += cast(l_mem, luaH_arraybytes(newasize));
    if (retired_array != NULL) change -= cast(l_mem, luaH_arraybytes(oldasize));
    if (retired_nodes != NULL) change -= cast(l_mem, sizehash(newt.node));
    luaC_taskresize(L, t, change);
  }
  luaR_poproot(L, &image);
  if (retirement != NULL) {
    retirement->array = retired_array;
    retirement->array_bytes = retirement->array != NULL ? luaH_arraybytes(oldasize) : 0;
    retirement->nodes = retired_nodes;
    retirement->node_bytes = retirement->nodes != NULL ? sizehash(newt.node) : 0;
    luaHS_publish(L, retirement, local);
  }
  else {
    if (retired_array != NULL)
      luaM_free_(L, retired_array, luaH_arraybytes(oldasize));
    if (retired_nodes != NULL)
      luaM_free_(L, retired_nodes, sizehash(newt.node));
  }
}


static void rawresizearray (lua_State *L, Table *t, unsigned int nasize) {
  unsigned nsize = luaH_nodesize(t->node);
  rawresize(L, t, nasize, nsize, 0);
}

static void destroyparts (LuaHashDirectory *directory, unsigned count) {
  while (count != 0) {
    LuaHashPart *part = &directory->parts[--count];
    lua_assert(part->waiters == NULL && part->gate == 0);
    luaX_checksync(pthread_cond_destroy(&part->changed));
  }
}

static const LuaIntHash emptyints = {.first = LUA_IHASH_PROBED};
static const LuaIntHash emptyintpages = {.flags = LUA_INT_DIRECTORY};
static const LuaIntHash emptyintranges = {.flags = LUA_INT_DIRECTORY | LUA_INT_RANGE};

static size_t intbytes (const LuaIntHash *hash) {
  return sizeof(*hash) + cast_sizet(hash->size) *
    (sizeof(uint64_t) + ((hash->flags & LUA_INT_WIDE) ? sizeof(TValue) : 0));
}

static void freeinthash (lua_State *L, LuaIntHash *root, int private) {
  if (root == NULL || root->size == 0) return;
  if (root->flags & LUA_INT_DIRECTORY) {
    unsigned i;
    for (i = 0; i < root->size; ++i) {
      LuaIntHash *page = luaH_intpageat(root, i);
      if (page != NULL) freepart(L, page, intbytes(page), private);
    }
  }
  freepart(L, root, intbytes(root), private);
}

/* Reference directories have no integer map. The main stack can reuse
** the position of its most recent reference. Growth appends blocks and
** registry partitions never use replaceable integer blocks. */
typedef struct ReferenceSlot {
  Value *block;
  unsigned index, rank;
  int key;
} ReferenceSlot;

l_sinline ReferenceSlot *mainhint (LuaHashDirectory *dir) {
  return cast(ReferenceSlot *, dir + 1);
}

static size_t hashdirbytes (int references) {
  size_t tail = references ? sizeof(ReferenceSlot)
                           : (LUA_HASH_PARTS - 1) * sizeof(LuaIntHash *);
  return sizeof(LuaHashDirectory) + tail;
}

l_sinline LuaIntHash **intmap (const Table *table, const LuaHashPart *part,
                               lua_Integer key) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *dir = luaH_hashdir(image);
  return !luaH_isrefdir(image) && luaH_intkey(dir->intbase, key)
    ? &dir->integers[part - dir->parts] : NULL;
}

static LuaIntHash *newinthash (lua_State *L, unsigned size, unsigned flags) {
  LuaIntHash layout = {.size = size, .flags = flags};
  size_t bytes = intbytes(&layout);
  LuaIntHash *hash = luaM_realloc_(L, NULL, 0, bytes);
  if (hash != NULL) {
    hash->size = size;
    hash->used = 0;
    hash->flags = flags;
    hash->first = LUA_IHASH_PROBED;
    hash->base = 0;
    memset(hash->slots, 0, bytes - sizeof(*hash));
  }
  return hash;
}

static void putintword (LuaIntHash *hash, uint64_t word, const TValue *value) {
  uint64_t old;
  uint64_t *slot = luaH_intprobe(hash, luaH_intkeyof(hash, word), &old);
  lua_assert(slot != NULL && !(old & LUA_IHASH_KIND));
  if ((word & LUA_IHASH_KIND) == LUA_IHASH_WIDE)
    setobj(cast(lua_State *, NULL), luaH_intpayload(hash, slot), value);
  *slot = word;
  if (!luaH_intdirect(hash)) ++hash->used;
}

l_sinline int fullinthash (const LuaIntHash *hash) {
  return !luaH_intdirect(hash) &&
    __atomic_load_n(&hash->used, __ATOMIC_RELAXED) >= hash->size - hash->size / 4;
}

/* A page can start in any aligned subrange. A sparse mix uses a small
** probe image until its capacity covers the entire page directly. */
l_sinline unsigned intpagefirst (const LuaIntHash *page, lua_Integer key,
                                  unsigned capacity) {
  unsigned offset = luaH_intpageoffset(key);
  unsigned first = offset & ~(capacity - 1);
  if (page == NULL || capacity == LUA_INT_PAGE_SIZE ||
      (luaH_intdirect(page) && (page->first & ~(capacity - 1)) == first))
    return first;
  return LUA_IHASH_PROBED;
}

l_sinline uint64_t intpageaddress (LuaIntHash *page) {
  return cast(uint64_t, cast(uintptr_t, page));
}

l_sinline unsigned intleafcapacity (unsigned hint) {
  return hint != 0 ? twoto(LUA_INT_RANGE_SHIFT - luaH_intstride(hint)) : 8;
}

/* Plan with scalar placeholders. Allocation can run an emergency collection
** that clears weak values from the source before the new image is installed. */
static int prepareintleaf (lua_State *L, LuaIntHash *root, lua_Unsigned layout,
                            lua_Integer key, const TValue *value) {
  LuaIntHash *page;
  unsigned bucket = luaH_intdirbucket(root, key, &page);
  uint64_t encoded = luaH_intword(key, value);
  unsigned format = root->flags & LUA_INT_RANGE ? LUA_INT_RANGE : LUA_INT_PAGE;
  unsigned hint = format == LUA_INT_RANGE ? luaH_intstridehint(layout, key) : 0;
  unsigned flags = format | (encoded != 0 ? 0 : LUA_INT_WIDE);
  unsigned size = page != NULL ? page->size : 0;
  unsigned capacity = page != NULL ? size : intleafcapacity(hint);
  if (page != NULL) {
    uint64_t word;
    if (luaH_intprobe(page, key, &word) == NULL || fullinthash(page))
      capacity = size * 2;
    flags |= page->flags;
  }
  if (page == NULL || size != capacity || flags != page->flags) {
    LuaIntHash *next = newinthash(L, capacity, flags);
    unsigned i;
    if (next == NULL) return 0;
    next->base = luaH_intleafbase(root, key);
    if (format == LUA_INT_PAGE)
      next->first = size == capacity ? page->first : intpagefirst(page, key, capacity);
    else if (hint != 0)
      next->first = hint;
    for (i = 0; i < size; ++i) {
      uint64_t word = page->slots[i];
      if ((word & LUA_IHASH_KIND) == LUA_IHASH_VALUE)
        putintword(next, word, NULL);
    }
    if (page != NULL) luaM_freemem(L, page, intbytes(page));
    else ++root->used;
    page = next;
    root->slots[bucket] = intpageaddress(page);
  }
  putintword(page, LUA_IHASH_VALUE | cast(uint32_t, key), NULL);
  return 1;
}

/* Only a probing map needs an occupancy counter. */
l_sinline void countintinsert (LuaIntHash *hash, uint64_t kind) {
  if (kind == 0 && !luaH_intdirect(hash))
    __atomic_fetch_add(&hash->used, 1, __ATOMIC_RELAXED);
}

/* A metatable publication seals absent slots before it publishes the new
** lookup rules. Inserts racing a seal either precede it or fail their CAS. */
static void sealinthash (Table *table, int sealed) {
  LuaHashDirectory *directory = luaH_hashdir(table->node);
  unsigned i;
  if (directory == NULL || luaH_isrefdir(table->node)) return;
  for (i = 1; i < LUA_HASH_PARTS; ++i) {
    LuaIntHash *root = directory->integers[i - 1];
    unsigned index, count = luaH_intleafcount(root);
    for (index = 0; index < count; ++index) {
      LuaIntHash *hash = luaH_intscanleaf(root, index);
      unsigned j;
      if (hash == NULL) continue;
      for (j = 0; j < hash->size; ++j) {
        uint64_t *slot = &hash->slots[j];
        uint64_t word = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        while (!(word & LUA_IHASH_KIND) &&
               ((word & LUA_IHASH_SEAL) != 0) != sealed &&
               !__atomic_compare_exchange_n(slot, &word, word ^ LUA_IHASH_SEAL,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
          /* A racing insertion may have supplied this slot. */
        }
      }
    }
  }
}

/* An insertion into an empty integer slot races this exchange. It either
** publishes before the metatable changes or sees a sealed, absent slot. */
static void sealintegerblock (Value *array, int sealed) {
  unsigned i;
  lua_Integer from = sealed ? LUA_PART_EMPTY : LUA_ARRAY_SEALED;
  lua_Integer to = sealed ? LUA_ARRAY_SEALED : LUA_PART_EMPTY;
  for (i = 0; i < luaH_arraycapacity(array); ++i) {
    Value *cell = arrayval(array, i);
    lua_Integer expected = luaH_partintload(cell);
    if (expected == from)
      __atomic_compare_exchange_n(&cell->i, &expected, to, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
}

static void sealintegerarray (Table *table, int sealed) {
  LuaHashDirectory *directory = luaH_hashdir(table->node);
  unsigned i;
  if (luaH_integerarray(table)) sealintegerblock(luaH_array(table), sealed);
  if (directory != NULL && !luaH_isrefdir(table->node)) {
    for (i = 1; i < LUA_HASH_PARTS; ++i) {
      const LuaPartArray *array = luaH_part(directory, i)->array;
      unsigned block, count = luaH_partblockcount(array);
      for (block = 0; block < count; ++block) {
        Value *values = luaH_partblockview(array, block);
        if (values != NULL && luaH_partinteger(values))
          sealintegerblock(values, sealed);
      }
    }
  }
}

void luaH_storemetatable (lua_State *L, Table *table, Table *mt) {
  int unseal = mt == NULL && table->metatable != NULL;
  if (gettableflags(table) & LUA_TABLE_DIRECT_INDEX)
    luaA_invalidatedirectindex(L, table);
  if (mt != NULL) {
    if (table->metatable == NULL) sealintegerarray(table, 1);
    sealinthash(table, 1);
  }
  __atomic_store_n(&table->metatable, mt, __ATOMIC_RELEASE);
  if (unseal) {
    sealintegerarray(table, 0);
    sealinthash(table, 0);
  }
}

l_sinline void notehashindex (LuaHashPart *part, unsigned index) {
  if (index != 0 && index < part->firsthashindex) part->firsthashindex = index;
  if (index > part->lasthashindex) part->lasthashindex = index;
}

static int packarraygrowth (const Table *table, unsigned capacity,
                             const TValue *key, const TValue *value);

typedef struct LuaIntPartitionPlan {
  unsigned count, first, last, wide, halves;
} LuaIntPartitionPlan;

/* A directory pays off when the partitioning sample already has runs.
** Stop counting as soon as scattered groups rule out direct pages. */
enum { LUA_INT_SAMPLE_PAGES = 16, LUA_INT_MIN_PER_PAGE = 8 };

typedef struct LuaIntPageSample {
  lua_Unsigned bases[LUA_INT_SAMPLE_PAGES];
  unsigned groups, keys;
} LuaIntPageSample;

static void sampleintpage (LuaIntPageSample *sample, lua_Unsigned base) {
  unsigned i;
  if (sample->groups > LUA_INT_SAMPLE_PAGES) return;
  ++sample->keys;
  for (i = 0; i < sample->groups; ++i)
    if (sample->bases[i] == base) return;
  if (i < LUA_INT_SAMPLE_PAGES) sample->bases[i] = base;
  ++sample->groups;
}

static int intpagesdense (const LuaIntPageSample *sample) {
  return sample->groups != 0 && sample->groups <= LUA_INT_SAMPLE_PAGES &&
    sample->keys / sample->groups >= LUA_INT_MIN_PER_PAGE;
}

static void planintkey (LuaIntPartitionPlan *plan, lua_Integer key,
                        const TValue *value) {
  unsigned rank = luaH_intrank(key);
  if (plan->count == 0 || rank < plan->first) plan->first = rank;
  if (rank > plan->last) plan->last = rank;
  plan->halves |= 1u << (cast(uint32_t, key) >> 31);
  plan->wide |= luaH_intword(key, value) == 0;
  ++plan->count;
}

static Value *allocintegerblock (lua_State *L, unsigned size);

static void discardarrayreserve (lua_State *L, LuaPartArray *array) {
  unsigned i, count = luaH_partblockcount(array);
  for (i = 0; i < count; ++i) {
    Value *block = array->blocks[i];
    unsigned size = luaH_arraycapacity(block);
    if (block != NULL) luaM_freemem(L, block - size, luaH_partblockbytes(size));
  }
  if (array != NULL) luaM_freemem(L, array, partarraybytes(count));
}

static LuaPartArray *reservearraylane (lua_State *L, unsigned size) {
  unsigned count = size / LUA_PART_BLOCK_SIZE;
  LuaPartArray *array = luaM_realloc_(L, NULL, 0, partarraybytes(count));
  lua_assert(size % LUA_PART_BLOCK_SIZE == 0);
  if (array == NULL) return NULL;
  array->size = array->reserved = size;
  array->slots = 0;
  memset(array->blocks, 0, count * sizeof(Value *));
  return array;
}

static int reservearraykey (lua_State *L, LuaHashDirectory *directory,
                            lua_Integer key, int sealed) {
  LuaHashPart *part = luaH_part(directory, integerpart(key));
  LuaPartArray *array = part->array;
  unsigned block = luaH_partblock(partarrayindex(key) - 1, part->array_reserved);
  Value *values;
  if (array == NULL) {
    array = reservearraylane(L, part->array_reserved);
    if (array == NULL) return 0;
    part->array = array;
  }
  values = array->blocks[block];
  if (values != NULL) return 1;
  values = allocintegerblock(L, LUA_PART_BLOCK_SIZE);
  if (values == NULL) return 0;
  if (sealed) sealintegerblock(values, 1);
  array->blocks[block] = values;
  array->slots += LUA_PART_BLOCK_SIZE;
  return 1;
}

static int initpartition (LuaHashPart *part, unsigned reserve,
                          int references, unsigned refend) {
  part->array = NULL;
  part->array_reserved = reserve;
  part->general_array = references;
  part->refend = refend;
  part->reffree = 0;
  part->version = 0;
  part->block_version = 0;
  part->gate = 0;
  part->firsthashindex = UINT_MAX;
  part->lasthashindex = 0;
  part->waiters = NULL;
  return pthread_cond_init(&part->changed, NULL) == 0;
}

/* The registry starts partitioned. Other shared hashes switch once large
** enough to amortize the directory. Prepare every lane before publication. */
static void partitionhash (lua_State *L, Table *table, const TValue *extra,
                           const TValue *extra_value, unsigned reserve) {
  unsigned counts[LUA_HASH_PARTS] = {0};
  LuaIntPartitionPlan integers[LUA_HASH_PARTS] = {{0}};
  LuaIntPageSample sample = {0}, ranges = {0};
  Node *source = table->node;
  unsigned oldsize = table->asize;
  unsigned i, size = luaH_nodesize(source);
  Value *oldarray = NULL, *stripe = NULL;
  int stripesmall = extra != NULL && oldsize != 0 && oldsize < LUA_ARRAY_STRIPE &&
    packarraygrowth(table, LUA_ARRAY_STRIPE, extra, extra_value);
  unsigned arraybound = reserve != 0 ? reserve : stripesmall ? LUA_ARRAY_STRIPE : 0;
  int indexed = 0;
  lua_Unsigned intbase = extra != NULL && ttisinteger(extra) &&
    luaH_intcandidate(ivalue(extra)) ? luaH_intbase(ivalue(extra)) : 0;
  int widekeys = l_castU2S(intbase) > cast(lua_Integer, UINT_MAX);
  unsigned residue = widekeys ? cast_uint(ivalue(extra)) : 0;
  unsigned varying = 0, stridehint = 0;
  unsigned paged, ranged, directoryslots = 0;
  const LuaIntHash *empty;
  LuaHashDirectory *directory;
  LuaTableRetirement *retirement;
  size_t directorybytes = hashdirbytes(extra == NULL);
  if (extra != NULL) {
    unsigned part = hashpart(NULL, extra);
    if (ttisinteger(extra) && luaH_intkey(intbase, ivalue(extra))) {
      planintkey(&integers[part], ivalue(extra), extra_value);
      sampleintpage(&sample, luaH_intpagebase(ivalue(extra)));
      if (widekeys) sampleintpage(&ranges, luaH_intrangebase(ivalue(extra)));
      indexed = 1;
    }
    else if (!ttisinteger(extra) ||
             l_castS2U(ivalue(extra)) - 1u >= arraybound)
      counts[part]++;
  }
  for (i = 0; i < size; ++i) {
    Node *node = source + i;
    if (!isempty(gval(node))) {
      TValue key;
      unsigned part;
      getnodekey(L, &key, node);
      if (ttisinteger(&key) &&
          l_castS2U(ivalue(&key)) - 1u < arraybound) continue;
      part = hashpart(NULL, &key);
      if (extra != NULL && ttisinteger(&key) && luaH_intkey(intbase, ivalue(&key))) {
        planintkey(&integers[part], ivalue(&key), gval(node));
        sampleintpage(&sample, luaH_intpagebase(ivalue(&key)));
        if (widekeys) {
          sampleintpage(&ranges, luaH_intrangebase(ivalue(&key)));
          varying |= residue ^ cast_uint(ivalue(&key));
        }
        indexed = 1;
        continue;
      }
      counts[part]++;
    }
  }
  paged = intpagesdense(&sample);
  ranged = !paged && intpagesdense(&ranges);
  empty = paged ? &emptyintpages : ranged ? &emptyintranges : &emptyints;
  if (ranged) {
    /* Concurrent writers can spread the initial sample across many ranges.
    ** Allow up to 16 slots per sampled key for small direct leaves (2 KiB
    ** of compact cells). Keep the tighter density bound for larger leaves.
    ** Each leaf can independently switch to probes if the pattern changes. */
    if (varying != 0) {
      unsigned shift = cast_uint(__builtin_ctz(varying));
      if (shift >= 6 && shift < LUA_INT_RANGE_SHIFT) {
        unsigned slots = twoto(LUA_INT_RANGE_SHIFT - shift);
        unsigned limit = slots <= 256 ? 16 : 8;
        if (ranges.groups * slots <= limit * ranges.keys)
          stridehint = (shift << LUA_INT_HINT_STRIDE_SHIFT) |
            ((residue & (twoto(shift) - 1)) << LUA_INT_HINT_RESIDUE_SHIFT);
      }
    }
    memset(integers, 0, sizeof(integers));
    for (i = 0; i < ranges.groups; ++i)
      ++integers[rangepart(l_castU2S(ranges.bases[i]))].count;
  }
  if (paged || ranged) {
    unsigned groups = paged ? sample.groups : ranges.groups;
    directoryslots = twoto(luaO_ceillog2(2 * groups));
    if (directoryslots < 8) directoryslots = 8;
  }
  lua_assert(counts[0] == 0);
  for (i = 1; i < LUA_HASH_PARTS; ++i)
    if (counts[i] > MAXHSIZE) luaG_runerror(L, "table overflow");
  retirement = luaM_new(L, LuaTableRetirement);
  directory = luaM_realloc_(L, NULL, 0, directorybytes);
  if (directory == NULL) {
    luaM_free(L, retirement);
    luaM_error(L);
  }
  if (extra == NULL) *mainhint(directory) = (ReferenceSlot){0};
  directory->intbase = intbase | stridehint | (ranged ? LUA_INTBASE_RANGE : 0);
  for (i = 1; i < LUA_HASH_PARTS; ++i) {
    unsigned count = counts[i];
    LuaHashPart *part = luaH_part(directory, i);
    LuaIntHash *intpart = indexed ? cast(LuaIntHash *, empty) : NULL;
    int log = count != 0 ? luaO_ceillog2(count) : -1;
    char *storage = log >= 0 ? luaM_realloc_(L, NULL, 0, nodebytes(log)) : NULL;
    if (log >= 0 && storage == NULL) break;
    part->nodes = initnodes(storage, log, 1);
    if (integers[i].count != 0) {
      const LuaIntPartitionPlan *plan = &integers[i];
      unsigned slots = directoryslots != 0 ? directoryslots :
        twoto(luaO_ceillog2(2 * plan->count));
      intpart = newinthash(L, slots, directoryslots != 0 ? empty->flags : plan->wide);
      if (intpart == NULL) {
        freehash(L, table, part->nodes, 0);
        break;
      }
      intpart->base = intbase;
      /* Within one signed half of the window, distinct keys in this
      ** partition have distinct quotients of the folded key. */
      if (directoryslots == 0 && plan->count >= 4 && plan->halves != 3 &&
          plan->last - plan->first < 2 * plan->count)
        intpart->first = plan->first;
    }
    if (extra != NULL) directory->integers[i - 1] = intpart;
    if (!initpartition(part, reserve / LUA_ARRAY_SHARDS, extra == NULL,
                       extra == NULL && i == 1 ? LUA_RIDX_LAST : 0)) {
      freehash(L, table, part->nodes, 0);
      if (intpart != NULL && intpart->size != 0)
        luaM_freemem(L, intpart, intbytes(intpart));
      break;
    }
  }
  /* An even layout must never expose a partly filled stripe. Allocate it
  ** before changing the prefix or any old hash slot. */
  if (i == LUA_HASH_PARTS && stripesmall)
    stripe = resizearray(L, table, oldsize, LUA_ARRAY_STRIPE, 1);
  if (i == LUA_HASH_PARTS && reserve != 0 && (!stripesmall || stripe != NULL)) {
    unsigned j, prefix = stripesmall ? LUA_ARRAY_STRIPE : oldsize;
    for (j = 0; j < size; ++j) {
      Node *node = source + j;
      if (keyisinteger(node) && !isempty(gval(node)) &&
          l_castS2U(keyival(node)) - prefix - 1 < reserve - prefix &&
          !reservearraykey(L, directory, keyival(node), table->metatable != NULL))
        goto failed;
    }
    if (l_castS2U(ivalue(extra)) - prefix - 1 < reserve - prefix &&
        !reservearraykey(L, directory, ivalue(extra), table->metatable != NULL))
      goto failed;
  }
  if (i == LUA_HASH_PARTS && directoryslots != 0 && (!stripesmall || stripe != NULL)) {
    unsigned j;
    for (j = 0; j < size; ++j) {
      Node *node = source + j;
      if (keyisinteger(node) && !isempty(gval(node)) &&
          luaH_intkey(intbase, keyival(node)) &&
          !prepareintleaf(L, directory->integers[intkeypart(directory, keyival(node)) - 1],
                          directory->intbase, keyival(node), gval(node))) break;
    }
    if (j != size ||
        !prepareintleaf(L, directory->integers[intkeypart(directory, ivalue(extra)) - 1],
                        directory->intbase, ivalue(extra), extra_value)) goto failed;
    for (j = 1; j < LUA_HASH_PARTS; ++j) {
      LuaIntHash *root = directory->integers[j - 1];
      unsigned k;
      for (k = 0; k < root->size; ++k) {
        LuaIntHash *page = luaH_intpageat(root, k);
        if (page != NULL) {
          memset(page->slots, 0, page->size * sizeof(uint64_t));
          page->used = 0;
        }
      }
    }
  }
  if (i != LUA_HASH_PARTS || (stripesmall && stripe == NULL)) {
 failed:
    if (stripe != NULL)
      luaM_freemem(L, stripe - LUA_ARRAY_STRIPE, luaH_arraybytes(LUA_ARRAY_STRIPE));
    destroyparts(directory, i - 1);
    while (i > 1) {
      LuaHashPart *part = luaH_part(directory, --i);
      LuaIntHash *ints = extra != NULL ? directory->integers[i - 1] : NULL;
      freehash(L, table, part->nodes, 0);
      freeinthash(L, ints, 0);
      discardarrayreserve(L, part->array);
    }
    luaM_freemem(L, directory, directorybytes);
    luaM_free(L, retirement);
    luaM_error(L);
  }
  luaC_traceview(L, table);
  if (stripe != NULL) {
    oldarray = luaH_array(table);
    growintegerarray(table, oldarray, oldsize, stripe, LUA_ARRAY_STRIPE,
                     luaH_integerarray(table));
  }
  for (i = 0; i < size; ++i) {
    Node *node = source + i;
    if (!isempty(gval(node))) {
      TValue key;
      LuaHashPart *part;
      unsigned partition;
      int inserted;
      getnodekey(L, &key, node);
      if (stripe != NULL && ttisinteger(&key) &&
          l_castS2U(ivalue(&key)) - 1u < LUA_ARRAY_STRIPE) {
        lua_assert(luaH_arrayintfits(gval(node)));
        luaH_integercell(stripe, cast_uint(ivalue(&key)) - 1)->i = ivalue(gval(node));
        continue;
      }
      partition = hashpart(directory, &key);
      part = luaH_part(directory, partition);
      if (keyisinteger(node)) {
        if (l_castS2U(ivalue(&key)) - 1u < reserve) {
          unsigned index = partarrayindex(ivalue(&key)) - 1;
          Value *block = luaH_partslot(part->array, &index);
          lua_assert(luaH_arrayintfits(gval(node)));
          arrayval(block, index)->i = ivalue(gval(node));
          continue;
        }
        if (indexed && luaH_intkey(intbase, ivalue(&key))) {
          uint64_t word = luaH_intword(ivalue(&key), gval(node));
          LuaIntHash *leaf = luaH_intleaf(directory->integers[partition - 1],
                                          ivalue(&key));
          putintword(leaf, word != 0 ? word : LUA_IHASH_WIDE |
                     cast(uint32_t, ivalue(&key)), gval(node));
          continue;
        }
        notehashindex(part, partarrayindex(keyival(node)));
      }
      inserted = insertkey(NULL, part->nodes, &key, gval(node));
      lua_assert(inserted);
      UNUSED(inserted);
    }
  }
  if (extra != NULL && ttisinteger(extra) &&
      l_castS2U(ivalue(extra)) - 1u >= arraybound)
    notehashindex(luaH_part(directory, hashpart(directory, extra)),
                  partarrayindex(ivalue(extra)));
  if (stripe != NULL) {
    __atomic_store_n(&table->arraydata, cast(uintptr_t, stripe), __ATOMIC_RELEASE);
    __atomic_store_n(&table->asize, LUA_ARRAY_STRIPE, __ATOMIC_RELEASE);
    __atomic_fetch_or(&table->sequence, LUA_TABLE_INTEGER_ARRAY, __ATOMIC_RELAXED);
  }
  __atomic_store_n(&table->node,
    cast(Node *, cast(uintptr_t, directory) |
         (extra == NULL ? LUA_HASH_DIRECTORY_MASK : LUA_HASH_DIRECTORY_TAG)),
    __ATOMIC_RELEASE);
  retirement->array = oldarray != NULL && separate(table, oldarray - oldsize)
    ? oldarray - oldsize : NULL;
  retirement->array_bytes = retirement->array != NULL ? luaH_arraybytes(oldsize) : 0;
  retirement->nodes = size != 0 && separate(table, hashbase(source))
    ? hashbase(source) : NULL;
  retirement->node_bytes = retirement->nodes != NULL ? sizehash(source) : 0;
  if (retirement->array != NULL || retirement->nodes != NULL)
    luaHS_publish(L, retirement, 0);
  else luaM_free(L, retirement);
}

void luaH_initrefs (lua_State *L, Table *registry) {
  partitionhash(L, registry, NULL, NULL, 0);
}

static int compactintegernodes (const Node *nodes, lua_Unsigned base) {
  unsigned size = luaH_nodesize(nodes);
  unsigned i;
  for (i = 0; i < size; ++i) {
    const Node *node = nodes + i;
    if (!isempty(gval(node)) &&
        (!keyisinteger(node) || !luaH_intkey(base, keyival(node)) ||
         luaH_intword(keyival(node), gval(node)) == 0))
      return 0;
  }
  return 1;
}

/* Choose the destination before moving either image. A hash entry only
** affects the decision if it will become an array element. */
static int packarraygrowth (const Table *table, unsigned capacity,
                            const TValue *key, const TValue *value) {
  const Node *nodes = table->node;
  unsigned i, size = luaH_nodesize(nodes), used;
  if (ttisinteger(key) && l_castS2U(ivalue(key)) - 1u < capacity &&
      !luaH_arrayintfits(value)) return 0;
  if (!luaH_integerarray(table) &&
      !arrayintegercount(luaH_array(table), table->asize, &used)) return 0;
  for (i = 0; i < size; ++i) {
    const Node *node = nodes + i;
    if (keyisinteger(node) && l_castS2U(keyival(node)) - 1u < capacity &&
        !isempty(gval(node)) && !luaH_arrayintfits(gval(node)))
      return 0;
  }
  return 1;
}

/* A run beyond the flat array can use packed blocks even when the gaps
** make the full array too sparse. Inspect it only at a hash resize. */
static int packedhashrun (const Table *table, const TValue *key,
                          const TValue *value) {
  lua_Integer index = ivalue(key);
  unsigned i;
  if (!luaH_arrayintfits(value) || index <= table->asize + LUA_PART_GROW_RUN)
    return 0;
  for (i = 1; i < LUA_PART_GROW_RUN; ++i)
    if (!luaH_arrayintfits(getintfromhash(table->node, index - i))) return 0;
  return 1;
}

static unsigned packedarrayreserve (const Table *table, const TValue *key,
                                     const TValue *value) {
  /* Reserve directory entries for a bounded span. Blocks are allocated
  ** only for populated parts of the span, including after partitioning. */
  LuaIntPageSample sample = {0};
  unsigned i, last = arrayindex(ivalue(key));
  unsigned size = luaH_nodesize(table->node);
  if (!luaH_arrayintfits(value) || last > MAX_ARRAY_RESERVE ||
      last <= table->asize || size < 64 || table->asize >= MAX_ARRAY_RESERVE)
    return 0;
  for (i = 0; i < size; ++i) {
    Node *node = table->node + i;
    if (keyisinteger(node) && !isempty(gval(node))) {
      unsigned index = arrayindex(keyival(node));
      if (index == 0 || index > MAX_ARRAY_RESERVE) continue;
      if (!luaH_arrayintfits(gval(node))) return 0;
      if (index > last) last = index;
      sampleintpage(&sample, (index - 1) & ~(LUA_ARRAY_BLOCK - 1u));
    }
  }
  if (!intpagesdense(&sample)) return 0;
  last = last < LUA_ARRAY_BLOCK * LUA_ARRAY_SHARDS ?
    LUA_ARRAY_BLOCK * LUA_ARRAY_SHARDS : twoto(luaO_ceillog2(last));
  return last < MAX_ARRAY_RESERVE ? 2 * last : last;
}

enum { HOST_HASH_LOG = 3, HOST_HASH_GROUP = 1 << HOST_HASH_LOG };

/*
** Rehash a table. First, count its keys. If there are array indices
** outside the array part, compute the new best size for that part.
** Then, resize the table.
*/
static void rehash (lua_State *L, Table *t, const TValue *ek, const TValue *value) {
  unsigned asize;  /* optimal size for array part */
  Counters ct;
  unsigned i;
  unsigned nsize, reserve;  /* size for the hash part and array reserve */
  int arraykey = ttisinteger(ek) && arrayindex(ivalue(ek)) != 0;
  int compact;
  int shared;
  lua_assert(luaH_hashdir(t->node) == NULL);
  if (t->node == &luaH_dummynode && t->asize == 1 && arraykey &&
      ivalue(ek) == 2 && luaH_array(t) == luaH_firstarray(t)) {
    unsigned size = LUA_SHARED_INTEGER_ARRAY_MIN;
    int packed = (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) &&
      packarraygrowth(t, size, ek, value);
    rawresize(L, t, size, 0, packed);
    return;
  }
  /* Start a sequence with one small block. There are no entries to migrate.
  ** Shared integer arrays start in the same format used for later growth. */
  if (t->node == &luaH_dummynode && t->asize == 0 && arraykey &&
      ivalue(ek) == 1) {
    enum { SMALL_ARRAY = LUA_SHARED_INTEGER_ARRAY_MIN };
    int packed = luaH_arrayintfits(value) &&
      (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED);
    Value *array = resizearray(L, t, 0, SMALL_ARRAY, packed);
    if (l_unlikely(array == NULL)) luaM_error(L);
    if (packed) {
      growintegerarray(t, NULL, 0, array, SMALL_ARRAY, 0);
      __atomic_fetch_or(&t->sequence, LUA_TABLE_INTEGER_ARRAY, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&t->arraydata, cast(uintptr_t, array), __ATOMIC_RELEASE);
    __atomic_store_n(&t->asize, SMALL_ARRAY, __ATOMIC_RELEASE);
    if (luaC_tasktable(t)) luaC_taskresize(L, t, cast(l_mem, luaH_arraybytes(SMALL_ARRAY)));
    return;
  }
 countkeys:
  /* reset counts */
  for (i = 0; i <= MAXABITS; i++) ct.nums[i] = 0;
  ct.na = 0;
  ct.deleted = 0;
  ct.total = 1;  /* count extra key */
  if (ttisinteger(ek))
    countint(ivalue(ek), &ct);  /* extra key may go to array */
  numusehash(t->node, &ct);  /* count keys in the flat hash */
  if (ct.na == 0) {
    /* no new keys to enter array part; keep it with the same size */
    asize = t->asize;
  }
  else {  /* compute best size for array part */
    numusearray(t, &ct);  /* count keys in array part */
    asize = computesizes(&ct);  /* compute new size for array part */
  }
  /* A late insertion can still fill a hole in the retired slice. Freeze
  ** before sizing the destination hash so every such value fits there. */
  if (asize < t->asize && luaH_integerarray(t)) {
    luaH_widenintegerarray(L, t);
    goto countkeys;
  }
  /* all keys not in the array part go to the hash part */
  nsize = ct.total - ct.na;
  if (ct.deleted) {  /* table has deleted entries? */
    /* insertion-deletion-insertion: give hash some extra size to
       avoid repeated resizings */
    nsize += nsize >> 2;
  }
  /* Select compact storage at an insertion resize, so a table can be built
  ** before publication without changing the order of an existing traversal.
  ** Nursery tables use the flat resize path's backing accounting. */
  compact = asize == 0 && nsize >= HASH_PARTITION_THRESHOLD &&
    ttisinteger(ek) && luaH_intcandidate(ivalue(ek)) &&
    luaH_intword(ivalue(ek), value) != 0 && !luaC_tasktable(t) &&
    compactintegernodes(t->node, luaH_intbase(ivalue(ek)));
  shared = (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) != 0;
  reserve = shared && arraykey ? packedarrayreserve(t, ek, value) : 0;
  /* Keep a large packed prefix in place. New ranges can grow independently
  ** once the existing array is large enough to amortize the directory. */
  if (reserve != 0 || compact || (shared &&
       ((asize == t->asize && nsize >= HASH_PARTITION_THRESHOLD &&
         luaH_nodesize(t->node) >= HASH_PARTITION_THRESHOLD &&
         (!arraykey || luaA_lockwatched(&t->access) || packedhashrun(t, ek, value))) ||
        (asize > t->asize && asize >= HASH_PARTITION_THRESHOLD &&
         (luaA_lockwatched(&t->access) ||
          (t->asize >= 8 * HASH_PARTITION_THRESHOLD && luaH_integerarray(t) &&
           luaH_arrayintfits(value)))))))
    partitionhash(L, t, ek, value, reserve);
  else {
    int packed = asize > t->asize && asize >= LUA_SHARED_INTEGER_ARRAY_MIN &&
      shared &&
      packarraygrowth(t, asize, ek, value);
    /* Once a private host table outgrows its inline hash, pay for one
    ** small group instead of repeatedly moving the first few entries. */
    if (!shared && L->host_cache && nsize > 1 && nsize < HOST_HASH_GROUP &&
        nsize > luaH_nodesize(t->node) && asize == t->asize)
      nsize = HOST_HASH_GROUP;
    rawresize(L, t, asize, nsize, packed);
  }
}

/*
** }=============================================================
*/


_Static_assert(sizeof(Table) <= LUA_TABLE_INLINE_LIMIT &&
               LUA_TABLE_INLINE_LIMIT - sizeof(Table) < LUA_TABLE_LARGE_INLINE,
               "inline table payload fits its size field");
_Static_assert(sizeof(Limbox) == _Alignof(Node) &&
               LUA_TABLE_FIXED_HASH_BYTES > LUA_TABLE_LARGE_INLINE &&
               sizeof(Table) + LUA_TABLE_FIXED_HASH_BYTES <= LUA_ALLOC_MAX,
               "fixed hash extent fits an allocation class");
_Static_assert(sizeof(Table) + 8 * sizeof(Node) + sizeof(Limbox) <=
               LUA_TABLE_INLINE_LIMIT, "eight inline hash nodes");
_Static_assert(sizeof(Table) % _Alignof(Value) == 0 &&
               sizeof(Table) % _Alignof(Node) == 0 &&
               sizeof(Value) % _Alignof(Node) == 0, "inline table alignment");

l_sinline void inittable (Table *t, size_t bytes, uintptr_t sharing) {
  luaA_initlock(&t->access);
  t->sharing = sharing;
  t->sequence = 0;
  t->metatable = NULL;
  lua_assert(bytes < LUA_TABLE_LARGE_INLINE ||
             bytes == LUA_TABLE_FIXED_HASH_BYTES);
  t->inline_bytes = bytes == LUA_TABLE_FIXED_HASH_BYTES
    ? LUA_TABLE_LARGE_INLINE : cast_byte(bytes);
  t->flags = maskflags;
  t->arraydata = 0;
  t->asize = 0;
}

l_sinline Table *newtable (lua_State *L, size_t bytes, int tasklocal,
                            int cached) {
  size_t size = sizeof(Table) + bytes;
  GCObject *o;
  Table *t;
  if (cached) {
    o = L->host_cache ? luaC_tryhostobject(L, size, LUA_VTABLE)
                      : luaC_trytasktable(L, size, 0);
    if (o == NULL) return NULL;
  }
  else o = luaC_newtable(L, size, tasklocal);
  t = gco2t(o);
  inittable(t, bytes, cast(uintptr_t, L));
  return t;
}

/* The reserved array holds exact addresses for this range. Merge adjoining
** batches if they extend the same page run, otherwise retain the longer
** range in the card. New values clear any cached young-scan epoch. */
static void recordrowrun (Table *table, unsigned index,
                           const LuaTableRun *run) {
  uint64_t *cards = luaH_arraycards(table);
  unsigned first = run->first, count = run->count;
  size_t stride = sizeof(LuaAllocBlock) + run->page->blockbytes;
  while (count != 0) {
    unsigned offset = index % LUA_ARRAY_CARD_SLOTS;
    unsigned width = LUA_ARRAY_CARD_SLOTS - offset;
    uint64_t *card = &cards[index / LUA_ARRAY_CARD_SLOTS];
    uint64_t old = __atomic_load_n(card, __ATOMIC_RELAXED);
    unsigned start = offset, length;
    if (width > count) width = count;
    length = width;
    if (luaH_cardhasrun(old)) {
      unsigned previous = luaH_cardrunstart(old), kept = luaH_cardruncount(old);
      lua_assert(previous + kept <= offset || previous >= offset + width);
      if (previous + kept == offset && kept <= first &&
          cast(uintptr_t, getArrVal(table, index - kept)->gc) ==
          cast(uintptr_t, getArrVal(table, index)->gc) - stride * kept) {
        start = previous;
        length += kept;
      }
      else if (kept >= width) {
        start = previous;
        length = kept;
      }
    }
    __atomic_store_n(card, LUA_ARRAY_CARD_RUN | start |
                     ((length - 1) * LUA_ARRAY_CARD_SLOTS), __ATOMIC_RELEASE);
    index += width;
    first += width;
    count -= width;
  }
}

/* Initialize the allocation header and table together while the whole
** range belongs to this execution. The reservation cannot poll. */
l_sinline Table *initrow (LuaAllocBlock *block, uintptr_t sharing,
                           uintptr_t state, lu_byte mark, size_t bytes,
                           const LuaRecordFill *plan, unsigned key) {
  Table *row = cast(Table *, block + 1);
  __atomic_store_n(&row->marked, mark, __ATOMIC_RELAXED);
  row->tt = LUA_VTABLE;
  row->next = NULL;
  row->gcstate = state;
  inittable(row, bytes, sharing);
  if (plan == NULL)
    row->node = cast(Node *, &luaH_dummynode);
  else {
    unsigned i;
    uintptr_t image = LUA_RECORD_TAGS;
    Value *values = luaH_inlinerecordvalues(row);
    for (i = 0; i < bytes / sizeof(Value); i++) {
      values[i].i = l_castU2S(plan->fields[i].multiplier * key +
                              plan->fields[i].addend);
      image |= luaH_recordtagbits(i, LUA_VNUMINT);
    }
    row->node = cast(Node *, plan->keys);
    row->flags = 0;  /* populated without individual key stores */
    row->arraydata = image;
  }
  return row;
}

static void dirtyrowcards (Table *table, unsigned index, unsigned count) {
  uint64_t *cards = luaH_arraycards(table);
  unsigned i, last = (index + count - 1) / LUA_ARRAY_CARD_SLOTS;
  for (i = index / LUA_ARRAY_CARD_SLOTS; i <= last; i++)
    __atomic_store_n(&cards[i], 0, __ATOMIC_RELEASE);
}

static unsigned __attribute__((noinline)) filltaskrows (
    lua_State *L, Table *table, unsigned index, unsigned count, StkId result,
    size_t bytes, const LuaRecordFill *plan) {
  LuaTableRun run;
  char *next;
  size_t stride;
  uintptr_t page;
  unsigned i;
  TValue value;
  if (plan != NULL && !luaC_trytasklayout(L, luaH_recordobject(plan->keys)))
    return 0;
  count = luaC_trytasktablerun(L, sizeof(Table) + bytes, count, &run);
  if (count == 0) return 0;
  next = cast_charp(luaMP_slotblock(run.page, run.first));
  stride = sizeof(LuaAllocBlock) + run.page->blockbytes;
  page = cast(uintptr_t, run.page);
  for (i = 0; i < count; i++, next += stride) {
    LuaAllocBlock *block = cast(LuaAllocBlock *, next);
    uintptr_t sharing = plan == NULL ? page | LUA_OBJECT_PAGE : cast(uintptr_t, L);
    Table *row = initrow(block, sharing, LUA_TASK_PAGE_STATE,
                          LUA_TASK_PAGE_MARK, bytes, plan, index + i + 1);
    __atomic_store_n(&block->block.page, page | LUA_BLOCK_COLLECTABLE,
                      __ATOMIC_RELAXED);
    sethvalue(L, &value, row);
    storearraycell(table, index + i, &value);
  }
  if (table->asize >= LUA_ARRAY_CARD_MIN) {
    if (plan == NULL) recordrowrun(table, index, &run);
    else dirtyrowcards(table, index, count);
  }
  luaC_linktasktablerun(L, table, &run);
  setobj2s(L, result, &value);
  return count;
}

static unsigned __attribute__((noinline)) fillcachedrows (
    lua_State *L, Table *table, unsigned index, unsigned count,
    uintptr_t sharing, StkId result, size_t bytes, const LuaRecordFill *plan) {
  LuaTableRun run;
  LuaTableBirth birth;
  GCObject *head = L->new_tables;
  char *next;
  size_t stride;
  unsigned i;
  TValue value;
  count = luaC_trycachedtables(L, sizeof(Table) + bytes, count, sharing,
                              &run, &birth);
  if (count == 0) return 0;
  next = cast_charp(luaMP_slotblock(run.page, run.first));
  stride = sizeof(LuaAllocBlock) + run.page->blockbytes;
  for (i = 0; i < count; i++, next += stride) {
    LuaAllocBlock *block = cast(LuaAllocBlock *, next);
    Table *row = initrow(block, birth.sharing, birth.nursery, birth.mark,
                          bytes, plan, index + i + 1);
    if (birth.nursery != 0) {
      luaC_allocnext(obj2gco(row)) = head;
      head = obj2gco(row);
    }
    __atomic_store_n(&block->block.page, birth.header, __ATOMIC_RELEASE);
    if (plan != NULL) luaC_objbarrier(L, row, luaH_recordobject(plan->keys));
    sethvalue(L, &value, row);
    if (birth.mark != LUA_TASK_PAGE_MARK) luaC_tracevalue(L, &value);
    storearraycell(table, index + i, &value);
    if (birth.mark != LUA_TASK_PAGE_MARK)
      luaC_barrierback(L, obj2gco(table), &value);
  }
  luaC_linkcachedtablerun(L, table, &run, &birth, head);
  if (table->asize >= LUA_ARRAY_CARD_MIN) {
    if (birth.mark == LUA_TASK_PAGE_MARK) recordrowrun(table, index, &run);
    else dirtyrowcards(table, index, count);
  }
  setobj2s(L, result, &value);
  return count;
}

/* Fill vacant array slots under one layout reservation. Rows use the
** receiver's ownership and nursery so creating them cannot seal a cohort.
** Return the completed prefix, zero to retry after one ordinary iteration,
** or -1 if this layout or slot requires a different loop path. */
int luaH_fillnewtables (lua_State *L, Table *table, lua_Integer key,
                        unsigned count, StkId result, const LuaRecordFill *plan) {
  unsigned index = arrayindex(key);
  uintptr_t sharing = __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE);
  int local = sharing == cast(uintptr_t, L);
  int reservation, result_count = -1;
  size_t bytes = plan == NULL ? LUA_TABLE_FIRST_BYTES
                              : luaH_recordcount(plan->keys) * sizeof(Value);
  lua_assert(count <= LUA_TABLE_FILL_BATCH);
  if (index == 0 ||
      (!local && (sharing != LUA_OBJECT_SHARED || plan != NULL)) ||
      __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&table->node, __ATOMIC_ACQUIRE) != &luaH_dummynode ||
      !luaH_sharedwriteallowed(L, table)) return -1;
  if (index > __atomic_load_n(&table->asize, __ATOMIC_ACQUIRE)) return 0;
  reservation = luaA_tryscan(L, obj2gco(table));
  if (reservation == 0) return 0;
  if (table->metatable == NULL && table->node == &luaH_dummynode &&
      !luaH_integerarray(table) && luaH_strongaccess(L, table) &&
      index <= table->asize) {
    unsigned vacant = 0;
    unsigned capacity = table->asize - index + 1;
    if (count > capacity) count = capacity;
    --index;
    while (vacant < count && tagisempty(*getArrTag(table, index + vacant)))
      ++vacant;
    if (vacant != 0 && local && luaC_tasktable(table))
      result_count = cast_int(filltaskrows(L, table, index, vacant, result,
                                           bytes, plan));
    else if (vacant != 0)
      result_count = cast_int(fillcachedrows(L, table, index, vacant, sharing,
                                              result, bytes, plan));
  }
  luaA_endscan(L, obj2gco(table), reservation);
  return result_count;
}

luaAT_entry(, Table *, luaH_newrecord,
            (lua_State *L, LuaRecordShape keys, int tasklocal),
            (L, keys, tasklocal)) {
  Table *t = newtable(L, luaH_recordcount(keys) * sizeof(Value), tasklocal, 0);
  lua_assert(luaH_recordcount(keys) <= LUA_RECORD_MAX_FIELDS);
  t->node = cast(Node *, keys);
  t->arraydata = luaH_emptyrecordtags();
  if (!luaC_tasklayout(L, t, luaH_recordobject(keys)))
    luaC_objbarrier(L, t, luaH_recordobject(keys));
  return t;
}

/* Both cached constructors install a complete layout before publishing
** the table. A task may reuse its layout root until the next safepoint. */
l_sinline Table *tryrecord (lua_State *L, LuaRecordShape keys, int shared,
                            LuaRecordShape *retained) {
  size_t bytes = luaH_recordcount(keys) * sizeof(Value);
  size_t size = sizeof(Table) + bytes;
  GCObject *shape = luaH_recordobject(keys);
  GCObject *object;
  Table *table;
  if (!shared && L->task_owner != NULL) {
    if (L->task_nursery != LUA_NURSERY_OPEN || !luaC_hastaskheap(L)) return NULL;
    if (retained == NULL || *retained != keys) {
      if (!luaC_trytasklayout(L, shape)) return NULL;
      if (retained != NULL) *retained = keys;
    }
    object = luaC_trytasktable(L, size, 0);
  }
  else object = luaC_trycachedtable(L, size);
  if (object == NULL) return NULL;
  table = gco2t(object);
  inittable(table, bytes, shared ? LUA_OBJECT_SHARED : cast(uintptr_t, L));
  table->node = cast(Node *, keys);
  table->flags = 0;  /* allow constructor stores without individual invalidation */
  return table;
}

/* Wait for a repeated layout before binding a page. A different layout
** closes the batch first. Refills and missing roots resume at NEWTABLE. */
static __attribute__((noinline)) int startrecord (
    lua_State *L, StkId dst, LuaRecordShape keys, LuaTableBatch *batch) {
  Table *table;
  LuaRecordShape *retained = batch ? &batch->retained : NULL;
  int repeated = retained && *retained == keys;
  if (batch && batch->page) luaC_endtablebatch(L, batch);
  if ((!retained || !*retained) && luaW_iscollector(L)) return 0;
  table = tryrecord(L, keys, 0, retained);
  if (table == NULL) return 0;
  table->arraydata = luaH_emptyrecordtags();
  if (L->task_owner == NULL) luaC_objbarrier(L, table, luaH_recordobject(keys));
  else if (repeated)
    luaC_begintablebatch(L, batch, keys);
  sethvalue2s(L, dst, table);
  return 1;
}

int luaH_tryemptyrecord (lua_State *L, StkId dst, LuaRecordShape keys,
                         LuaTableBatch *batch) {
  GCObject *object;
  Table *table;
  if (!batch || !batch->page || batch->retained != keys ||
      gethookmask(L) || !gcrunning(G(L)))
    return startrecord(L, dst, keys, batch);
  if (batch->cursor) {
    LuaAllocBlock *block = batch->cursor;
    luaMP_inittaskblock(batch->page, block);
    batch->cursor = cast(LuaAllocBlock *, cast_charp(block + 1) +
                                        batch->page->blockbytes);
    object = cast(GCObject *, block + 1);
  }
  else object = luaMP_taketaskslot(batch->page, 1);
  luaC_inittasktable(object);
  table = gco2t(object);
  inittable(table, batch->size - sizeof(Table), cast(uintptr_t, L));
  table->node = cast(Node *, keys);
  table->flags = 0;
  table->arraydata = luaH_emptyrecordtags();
  sethvalue2s(L, dst, table);
  if (++batch->count == batch->limit) luaC_endtablebatch(L, batch);
  return 1;
}

/* Both endpoints are shared. Neither can need a task root or a
** construction pin. Outside tracing, a touched owner already covers
** the next two minor scans. Keep the full barrier during tracing. */
l_sinline void sharedbarrier (lua_State *L, Table *table, GCObject *value) {
  lua_assert(!luaC_tasktable(table) && !luaC_taskobject(value));
  if (!luaC_tracing(L)) {
    unsigned age;
    if (luaC_kind(G(L)) != KGC_GENMINOR) return;
    age = getage(table);
    if (age <= G_SURVIVAL || age == G_TOUCHED1) return;
  }
  luaC_syncbarrier(L, obj2gco(table), value);
}

Table *luaH_trynewrecord (lua_State *L, LuaRecordShape keys,
                          const TValue *fields, int shared) {
  Table *table = tryrecord(L, keys, shared, NULL);
  unsigned count = luaH_recordcount(keys), i;
  uintptr_t tags = LUA_RECORD_TAGS;
  Value *values;
  if (table == NULL) return NULL;
  values = luaH_inlinerecordvalues(table);
  for (i = 0; i < count; ++i) {
    const TValue *field = fields + i;
    lu_byte tag = rawtt(field);
    lua_assert(!iscollectable(field));
    if (ttisnil(field)) tag = LUA_VABSTKEY;
    else if (shared && ttisfloat(field) &&
             val_(field).bits < LUA_RECORD_FLOAT_EMPTY) {
      values[i] = val_(field);
      tag = LUA_RECORD_FLOAT;
    }
    else {
      uint64_t packed = shared ? luaH_packrecord(field) : LUA_RECORD_FROZEN;
      if (packed != LUA_RECORD_FROZEN) {
        values[i].bits = packed;
        tag = LUA_RECORD_PACKED;
      }
      else values[i] = val_(field);
    }
    tags |= luaH_recordtagbits(i, tag);
  }
  table->arraydata = tags;
  if (shared) sharedbarrier(L, table, luaH_recordobject(keys));
  else if (!luaC_tasktable(table))
    luaC_objbarrier(L, table, luaH_recordobject(keys));
  return table;
}

/* A new hash-only table has no old edges or readers to retire. Root the
** receiver while allocating its empty image so a failed allocation can
** unwind through the normal protected call. */
static void __attribute__((noinline)) initfreshhash (lua_State *L, Table *t,
                                                    unsigned hsize) {
  LuaNativeRoot root;
  ptrdiff_t top = savestack(L, L->top.p);
  int lsize = luaO_ceillog2(hsize);
  size_t bytes;
  if (lsize > MAXHBITS || (1u << lsize) > MAXHSIZE)
    luaG_runerror(L, "table overflow");
  bytes = nodebytes(lsize);
  luaR_pushroot(L, &root);
  sethvalue(L, &root.value, t);
  luaC_tracepointer(L, obj2gco(t));
  if (isLua(L->ci) && L->top.p < L->ci->top.p) L->top.p = L->ci->top.p;
  if (luaC_hastaskheap(L)) luaC_taskbacking(L, t, bytes);
  if (!setnodevector(L, t, lsize, 0)) luaM_error(L);
  if (luaC_tasktable(t)) luaC_taskresize(L, t, cast(l_mem, bytes));
  L->top.p = restorestack(L, top);
  luaR_poproot(L, &root);
}

/* Native constructors without hints reserve inline space. Leave it unused
** until a private store supplies the first key. The collector sees an
** ordinary empty table in the meantime. */
enum { HOST_ARRAY = 2, TASK_ARRAY = 6, HOST_BYTES = 2 * sizeof(Node) };

Table *luaH_newnative (lua_State *L, int cached) {
  size_t bytes = L->host_cache ? HOST_BYTES : arraypayload(TASK_ARRAY);
  Table *t = newtable(L, bytes, 1, cached);
  if (t != NULL) t->node = cast(Node *, &luaH_dummynode);
  return t;
}

l_sinline Value *initinlinearray (Table *t, unsigned asize) {
  Value *array = t->inline_bytes == LUA_TABLE_FIRST_BYTES
    ? luaH_firstarray(t) : cast(Value *, t + 1) + asize;
  arraycapacity(array) = asize;
  luaH_setarrayhint(array, asize / 2u);
  memset(arraytag(array, 0), LUA_VEMPTY, asize);
  return array;
}

l_sinline Table *createtable (lua_State *L, unsigned asize, unsigned hsize,
                               int tasklocal, int cached) {
  const size_t limit = LUA_TABLE_INLINE_LIMIT - sizeof(Table);
  size_t bytes = 0, arraybytes = 0;
  int lsize = -1;
  Table *t;
  if (asize == 0 && hsize == 0) {
    t = newtable(L, LUA_TABLE_FIRST_BYTES, tasklocal, cached);
    if (t != NULL) t->node = cast(Node *, &luaH_dummynode);
    return t;
  }
  /* A small empty layout can be fully initialized before another execution
  ** can see it. Its construction needs neither a layout lock nor retirement. */
  if (asize <= limit / (sizeof(Value) + 1) && hsize <= limit / sizeof(Node)) {
    size_t hashbytes;
    lsize = hsize != 0 ? luaO_ceillog2(hsize) : -1;
    hashbytes = nodebytes(lsize);
    arraybytes = luaH_arraybytes(asize);
    if (hashbytes != 0)
      arraybytes = (arraybytes + sizeof(Value) - 1) & ~(sizeof(Value) - 1);
    if (arraybytes + hashbytes <= limit) bytes = arraybytes + hashbytes;
  }
  if (cached && bytes == 0 && (asize != 0 || hsize != 0)) return NULL;
  t = newtable(L, bytes, tasklocal, cached);
  if (cached && t == NULL) return NULL;
  if (bytes != 0) {
    char *storage = cast_charp(t + 1);
    if (asize != 0) {
      t->arraydata = cast(uintptr_t, initinlinearray(t, asize));
      t->asize = asize;
    }
    t->node = initnodes(storage + arraybytes, lsize, 0);
  }
  else {
    t->node = initnodes(NULL, -1, 0);
    if (asize != 0) {
      /* luaH_resize roots its receiver across larger backing allocations. */
      luaH_resize(L, t, asize, hsize);
    }
    else if (hsize != 0) initfreshhash(L, t, hsize);
  }
  return t;
}

Table *luaH_newtable (lua_State *L, unsigned asize, unsigned hsize,
                      int tasklocal) {
  return createtable(L, asize, hsize, tasklocal, 0);
}

Table *luaH_trycachedtable (lua_State *L, unsigned asize, unsigned hsize) {
  return createtable(L, asize, hsize, 1, 1);
}


l_sinline lu_mem hashbytes (const Table *owner, Node *nodes) {
  return (nodes != &luaH_dummynode && luaH_recordshape(nodes) == 0 &&
          separate(owner, hashbase(nodes)))
    ? sizehash(nodes) : 0;
}

/* The caller holds the layout or provides a validated snapshot. */
lu_mem luaH_size (const Table *owner, const Table *layout) {
  lu_mem sz = cast(lu_mem, sizeof(Table) + luaH_inlinebytes(owner));
  Node *image = layout->node;
  LuaHashDirectory *directory = luaH_hashdir(image);
  if (luaH_recordbacking(layout->arraydata) != NULL)
    return sz + sizeof(LuaRecordStorage);
  if (layout->asize != 0 && separate(owner, luaH_array(layout) - layout->asize))
    sz += luaH_arraybytes(layout->asize);
  if (directory == NULL) sz += hashbytes(owner, image);
  else {
    unsigned i;
    sz += hashdirbytes(luaH_isrefdir(image));
    for (i = 1; i < LUA_HASH_PARTS; ++i) {
      const LuaHashPart *part = luaH_part(directory, i);
      Node *nodes = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
      const LuaPartArray *array = __atomic_load_n(&part->array, __ATOMIC_ACQUIRE);
      const LuaIntHash *integers = luaH_partintegers(layout, i);
      sz += hashbytes(owner, nodes);
      if (integers != NULL && integers->size != 0) {
        sz += intbytes(integers);
        if (integers->flags & LUA_INT_DIRECTORY) {
          unsigned j;
          for (j = 0; j < integers->size; ++j) {
            LuaIntHash *page = luaH_intpageat(integers, j);
            if (page != NULL) sz += intbytes(page);
          }
        }
      }
      if (array != NULL) {
        unsigned block, count = luaH_partblockcount(array);
        sz += partarraybytes(count);
        for (block = 0; block < count; ++block) {
          Value *slots = luaH_partblockview(array, block);
          if (slots != NULL) sz += luaH_partblockbytes(luaH_arraycapacity(slots));
        }
      }
    }
  }
  return sz;
}

l_mem luaH_tablework (const Table *table) {
  l_mem size = 1 + table->asize;
  unsigned i, parts = luaH_hashparts(table);
  for (i = 0; i < parts; ++i) {
    size += 2 * cast(l_mem, luaH_nodesize(luaH_hashnodes(table, i)));
    if (i != 0) {
      LuaIntHash *integers = luaH_partintegers(table, i);
      if (integers != NULL) {
        size += integers->size;
        if (integers->flags & LUA_INT_DIRECTORY) {
          unsigned j;
          for (j = 0; j < integers->size; ++j) {
            LuaIntHash *page = luaH_intpageat(integers, j);
            if (page != NULL) size += page->size;
          }
        }
      }
      size += luaH_partslots(luaH_partarray(table, i));
    }
  }
  return size;
}

l_mem luaH_arrayslots (const Table *table) {
  l_mem size = table->asize;
  unsigned i, parts = luaH_hashparts(table);
  for (i = 1; i < parts; ++i) size += luaH_partslots(luaH_partarray(table, i));
  return size;
}


/* Every external part at most this size comes from a pool. A sweep batch
** never enters the host allocator while a collector could wait on it. */
size_t luaH_pooledparts (Table *t) {
  size_t size = sizeof(*t) + luaH_inlinebytes(t);
  if (luaH_recordbacking(t->arraydata) != NULL)
    return size + sizeof(LuaRecordStorage);
  if (luaH_hashdir(t->node) != NULL) return 0;
  if (t->asize != 0 && separate(t, luaH_array(t) - t->asize)) {
    size_t bytes = luaH_arraybytes(t->asize);
    if (bytes > LUA_ALLOC_MAX) return 0;
    size += bytes;
  }
  if (!isdummy(t) && separate(t, hashbase(t->node))) {
    size_t bytes = sizehash(t->node);
    if (bytes > LUA_ALLOC_MAX) return 0;
    size += bytes;
  }
  lua_assert(luaA_lockowner(&t->access) == NULL);
  return size;
}

void luaH_retire (lua_State *L, Table *t) {
  unsigned i, parts = luaH_hashparts(t);
  LuaRecordStorage *backing = luaH_recordbacking(t->arraydata);
  if (backing != NULL) luaM_retire_(L, backing, sizeof(*backing));
  for (i = 0; i < parts; ++i) {
    Node *nodes = luaH_hashnodes(t, i);
    const LuaPartArray *array = i != 0 ? luaH_partarray(t, i) : NULL;
    LuaIntHash *integers = luaH_partintegers(t, i);
    if (luaH_nodesize(nodes) != 0 && separate(t, hashbase(nodes)))
      luaM_retire_(L, hashbase(nodes), sizehash(nodes));
    if (integers != NULL && integers->size != 0) {
      if (integers->flags & LUA_INT_DIRECTORY) {
        unsigned j;
        for (j = 0; j < integers->size; ++j) {
          LuaIntHash *page = luaH_intpageat(integers, j);
          if (page != NULL) luaM_retire_(L, page, intbytes(page));
        }
      }
      luaM_retire_(L, integers, intbytes(integers));
    }
    if (array != NULL) {
      unsigned block, count = luaH_partblockcount(array);
      for (block = 0; block < count; ++block) {
        Value *slots = array->blocks[block];
        unsigned size = luaH_arraycapacity(slots);
        if (slots != NULL) luaM_retire_(L, slots - size, luaH_partblockbytes(size));
      }
      luaM_retire_(L, cast_voidp(array), partarraybytes(count));
    }
  }
  if (parts > 1)
    luaM_retire_(L, luaH_hashdir(t->node), hashdirbytes(luaH_isrefdir(t->node)));
  if (t->asize != 0 && separate(t, luaH_array(t) - t->asize))
    luaM_retire_(L, luaH_array(t) - t->asize, luaH_arraybytes(t->asize));
  luaM_retire_(L, t, sizeof(*t) + luaH_inlinebytes(t));
}

void luaH_freeparts (lua_State *L, Table *t, int private) {
  unsigned i, parts = luaH_hashparts(t);
  LuaRecordStorage *backing = luaH_recordbacking(t->arraydata);
  if (backing != NULL) freepart(L, backing, sizeof(*backing), private);
  for (i = 0; i < parts; ++i) {
    const LuaPartArray *array = i != 0 ? luaH_partarray(t, i) : NULL;
    LuaIntHash *integers = luaH_partintegers(t, i);
    freehash(L, t, luaH_hashnodes(t, i), private);
    freeinthash(L, integers, private);
    if (array != NULL) {
      unsigned block, count = luaH_partblockcount(array);
      for (block = 0; block < count; ++block) {
        Value *slots = array->blocks[block];
        unsigned size = luaH_arraycapacity(slots);
        if (slots != NULL) freepart(L, slots - size, luaH_partblockbytes(size), private);
      }
      freepart(L, cast_voidp(array), partarraybytes(count), private);
    }
  }
  if (parts > 1) {
    LuaHashDirectory *directory = luaH_hashdir(t->node);
    destroyparts(directory, parts - 1);
    freepart(L, directory, hashdirbytes(luaH_isrefdir(t->node)), private);
  }
  if (t->asize != 0 && separate(t, luaH_array(t) - t->asize))
    freepart(L, luaH_array(t) - t->asize, luaH_arraybytes(t->asize), private);
}

void luaH_free (lua_State *L, Table *t) {
  lua_assert(luaA_lockowner(&t->access) == NULL);
  luaH_freeparts(L, t, 0);
  luaM_freemem(L, t, sizeof(*t) + luaH_inlinebytes(t));
}


static Node *getfreepos (Node *nodes) {
  if (haslastfree(nodes)) {  /* does it have 'lastfree' information? */
    /* look for a spot before 'lastfree', updating 'lastfree' */
    while (getlastfree(nodes) > nodes) {
      Node *free = --getlastfree(nodes);
      if (keyisnil(free))
        return free;
    }
  }
  else {  /* no 'lastfree' information */
    unsigned i = luaH_nodesize(nodes);
    while (i--) {  /* do a linear search */
      Node *free = nodes + i;
      if (keyisnil(free))
        return free;
    }
  }
  return NULL;  /* could not find a free place */
}



l_sinline void fillnode (Node *nodes, Node *node, const TValue *key,
                         const TValue *value, unsigned hash) {
  lua_assert(isempty(gval(node)));
  setnodehash(nodes, node, hash);
  setnodekey(node, key);
  setobj2t(cast(lua_State *, 0), gval(node), value);
}


/*
** Inserts a new key into a hash table; first, check whether key's main
** position is free. If not, check whether colliding node is in its main
** position or not: if it is not, move colliding node to an empty place
** and put new key in its main position; otherwise (colliding node is in
** its main position), new key goes to an empty position. Return 0 if
** could not insert key (could not find a free space).
*/
static int insertat (lua_State *L, Node *nodes, const TValue *key, TValue *value,
                     Node *mp, unsigned hash) {
  /* table cannot already contain the key */
  lua_assert(isabstkey(getgeneric(nodes, key, 0)));
  if (!isempty(gval(mp)) || nodes == &luaH_dummynode) {
    Node *othern;
    unsigned movedhash = 0;
    Node *f = getfreepos(nodes);  /* get a free place */
    if (f == NULL)  /* cannot find a free place? */
      return 0;
    if (keyisshrstr(mp)) {
      movedhash = shortnodehash(nodes, mp, nodes->u.lsize);
      othern = nodes + lmod(movedhash, nodesteps(nodes));
    }
    else {
      TValue other;
      getnodekey(cast(lua_State *, NULL), &other, mp);
      othern = mainpositionTV(nodes, &other);
    }
    if (othern != mp) {  /* is colliding node out of its main position? */
      /* A streaming marker may already have visited the destination. Resize
      ** shades its entire old image; an in-place relocation shades this pair. */
      if (L != NULL && luaC_tracing(L)) {
        if (keyiscollectable(mp)) luaC_traceobject(L, gckey(mp));
        luaC_tracevalue(L, gval(mp));
      }
      if (L != NULL && L->task_mark_scan != 0)
        luaC_taskrelocate(L, nodes, mp);
      /* yes; move colliding node into free position */
      while (othern + gnext(othern) != mp)  /* find previous */
        othern += gnext(othern);
      setnext(othern, cast_int(f - othern));
      __atomic_store(&f->u.value_, &mp->u.value_, __ATOMIC_RELEASE);
      __atomic_store_n(&f->u.tt_, mp->u.tt_, __ATOMIC_RELEASE);
      __atomic_store(&f->u.key_val, &mp->u.key_val, __ATOMIC_RELEASE);
      setnodehash(nodes, f, movedhash);
      __atomic_store_n(&f->u.key_tt, mp->u.key_tt, __ATOMIC_RELEASE);
      setnext(f, gnext(mp));
      if (gnext(mp) != 0) {
        setnext(f, gnext(f) + cast_int(mp - f));
        setnext(mp, 0);
      }
      setempty(gval(mp));
    }
    else {  /* colliding node is in its own main position */
      /* new node will go into free position */
      if (gnext(mp) != 0)
        setnext(f, cast_int((mp + gnext(mp)) - f));
      else lua_assert(gnext(f) == 0);
      setnext(mp, cast_int(f - mp));
      mp = f;
    }
  }
  fillnode(nodes, mp, key, value, hash);
  return 1;
}

static int insertkey (lua_State *L, Node *nodes, const TValue *key, TValue *value) {
  return insertat(L, nodes, key, value, mainpositionTV(nodes, key),
                  ttisshrstring(key) ? tsvalue(key)->hash : 0);
}

enum { NAMED_SLOT_BITS = 4, NAMED_HASH_NODES = 1 << NAMED_SLOT_BITS };
_Static_assert(NAMED_HASH_NODES == LUA_TABLE_FIXED_HASH_NODES, "fixed hash class");

/* Keep the ordinary Lua hash layout, including collisions. Fixed library
** records can place their already rooted keys without probing each time. */
void luaH_planfields (TString *const *keys, uint16_t *fields, unsigned count) {
  struct HashScratch {
    Limbox prefix;
    Node nodes[NAMED_HASH_NODES];
  } scratch;
  _Static_assert(offsetof(struct HashScratch, nodes) == sizeof(Limbox),
                 "scratch hash nodes follow the free cursor");
  Node *nodes;
  int lsize;
  char *storage;
  unsigned i;
  lua_assert(count > 0 && count <= NAMED_HASH_NODES);
  lsize = luaO_ceillog2(count);
  storage = lsize >= LIMFORLAST ? cast_charp(&scratch) : cast_charp(scratch.nodes);
  nodes = initnodes(storage, lsize, 0);
  for (i = 0; i < count; i++) {
    TString *name = __atomic_load_n(&keys[i], __ATOMIC_ACQUIRE);
    TValue key, value;
    int inserted;
    setsvalue(cast(lua_State *, NULL), &key, name);
    setivalue(&value, i);
    inserted = insertkey(NULL, nodes, &key, &value);
    lua_assert(inserted);
    UNUSED(inserted);
  }
  for (i = 0; i < luaH_nodesize(nodes); i++) {
    const Node *node = nodes + i;
    if (!isempty(gval(node))) {
      unsigned link = cast_uint(gnext(node) + NAMED_HASH_NODES);
      uint16_t field = cast(uint16_t, (link << NAMED_SLOT_BITS) | i);
      /* Reopening a library can compute the identical plan concurrently. */
      __atomic_store_n(&fields[ivalue(gval(node))], field, __ATOMIC_RELEASE);
    }
  }
}

Table *luaH_newfields (lua_State *L, TString *const *keys,
                       const uint16_t *fields, const TValue *values,
                       unsigned count) {
  Table *t;
  int lsize;
  unsigned i;
  lua_assert(count > 0 && count <= NAMED_HASH_NODES);
  lsize = luaO_ceillog2(count);
  t = newtable(L, nodebytes(lsize), 1, 0);
  t->node = initnodes(cast_charp(t + 1), lsize, 0);
  for (i = 0; i < count; i++) {
    TString *name = __atomic_load_n(&keys[i], __ATOMIC_ACQUIRE);
    unsigned field = __atomic_load_n(&fields[i], __ATOMIC_ACQUIRE);
    unsigned slot = field & (NAMED_HASH_NODES - 1);
    Node *node = t->node + slot;
    TValue key;
    lua_assert(strisshr(name) && !iscollectable(&values[i]) &&
               !ttisnil(&values[i]) && slot < luaH_nodesize(t->node) &&
               isempty(gval(node)));
    setsvalue(L, &key, name);
    setnext(node, cast_int(field >> NAMED_SLOT_BITS) - NAMED_HASH_NODES);
    fillnode(t->node, node, &key, &values[i], name->hash);
  }
  return t;
}

/* Stop stale atomic writers at the old address. Any writer winning before
** the exchange contributes its value to the replacement. All allocation
** must be complete before the first exchange. */
static lu_byte freezerecordslot (Table *table, uintptr_t image, uintptr_t tags,
                                  unsigned index, TValue *value) {
  lu_byte tag = luaH_recordtag(tags, index);
  if (luaH_recordinline(tag)) {
    Value *payload = luaH_inlinerecordvalues(table) + index;
    return luaH_unpackinlinerecord(tag,
        __atomic_exchange_n(&payload->bits, LUA_RECORD_FROZEN, __ATOMIC_ACQ_REL),
        value);
  }
  if (tag == LUA_RECORD_WIDE) {
    LuaRecordStorage *backing = luaH_recordbacking(image);
    return luaH_unpackwide(luaH_exchangewide(&backing->fields[index],
                                            LUA_RECORD_WIDE_FROZEN, 0), value);
  }
  return luaH_recordlocalvalue(luaH_inlinerecordvalues(table) + index, tag,
                                value);
}

static void materializerecord (lua_State *L, Table *t) {
  Table image;
  LuaRecordShape keys = luaH_recordshape(t->node);
  uintptr_t previous = t->arraydata;
  LuaRecordStorage *backing = luaH_recordbacking(previous);
  LuaTableRetirement *retirement = NULL;
  uintptr_t tags;
  unsigned i;
  int logsize;
  size_t bytes;
  if (keys == 0) return;
  logsize = luaO_ceillog2(luaH_recordcount(keys));
  bytes = nodebytes(logsize);
  luaC_taskbacking(L, t, bytes);
  if (backing != NULL) retirement = luaM_new(L, LuaTableRetirement);
  if (!setnodevector(L, &image, logsize, 0)) {
    if (retirement != NULL) luaM_free(L, retirement);
    luaM_error(L);
  }
  /* Keep the installed image visible throughout the allocation. */
  luaC_traceview(L, t);
  previous = t->arraydata;  /* an allocation retry may have cleared weak values */
  lua_assert(luaH_recordbacking(previous) == backing);
  tags = luaH_recordtags(previous);
  for (i = 0; i < luaH_recordcount(keys); i++) {
    TValue value;
    if (!tagisempty(freezerecordslot(t, previous, tags, i, &value))) {
      TValue key;
      int inserted;
      setsvalue(L, &key, luaH_recordname(keys, i));
      inserted = insertkey(NULL, image.node, &key, &value);
      lua_assert(inserted);
      UNUSED(inserted);
      luaC_barrierback(L, obj2gco(t), &key);
    }
  }
  __atomic_store_n(&t->arraydata, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&t->node, image.node, __ATOMIC_RELEASE);
  if (luaC_tasktable(t)) luaC_taskresize(L, t, cast(l_mem, bytes));
  if (retirement != NULL) {
    retirement->array = backing;
    retirement->array_bytes = sizeof(*backing);
    retirement->nodes = NULL;
    retirement->node_bytes = 0;
    luaHS_publish(L, retirement, 0);
  }
}

/*
** Insert a key in a table where there is space for that key, the
** key is valid, and the value is not nil.
*/
static void newcheckedkey (Table *t, const TValue *key, TValue *value) {
  unsigned i = keyinarray(t, key);
  if (i > 0) {
    if (luaH_integerarray(t)) {
      lua_assert(luaH_arrayintfits(value));
      __atomic_store_n(&luaH_integercell(luaH_array(t), i - 1)->i, ivalue(value),
                       __ATOMIC_RELEASE);
    }
    else obj2arr(t, i - 1, value);
  }
  else {
    LuaHashDirectory *directory = luaH_hashdir(t->node);
    if (directory != NULL && ttisinteger(key)) {
      unsigned index = partarrayindex(ivalue(key)) - 1;
      LuaHashPart *part = luaH_part(directory, hashpart(directory, key));
      Value *block = luaH_partslot(part->array, &index);
      if (block != NULL) {
        lua_assert(luaH_partinteger(block) && luaH_arrayintfits(value));
        __atomic_store_n(&arrayval(block, index)->i, ivalue(value), __ATOMIC_RELEASE);
        return;
      }
    }
    if (directory != NULL && ttisinteger(key) &&
        luaH_intkey(directory->intbase, ivalue(key))) {
      LuaIntHash *integers = luaH_partintegers(t, hashpart(directory, key));
      if (integers != NULL) {
        uint64_t word = luaH_intword(ivalue(key), value);
        LuaIntHash *leaf = luaH_intleaf(integers, ivalue(key));
        putintword(leaf, word != 0 ? word : LUA_IHASH_WIDE |
                   cast(uint32_t, ivalue(key)), value);
        return;
      }
    }
    int done = insertkey(NULL, keynodes(t, key), key, value);
    lua_assert(done);  /* it cannot fail */
    cast(void, done);  /* to avoid warnings */
  }
}


/* A retired short key keeps its full hash in the empty payload. Even if
** allocation reuses the old string address, matching the hash guarantees
** that the new key belongs to the same chain. Never dereference the old key. */
l_sinline int reusableshortkey (const Node *node, const TValue *key) {
  return keytt(node) == LUA_TDEADSTR && ttisshrstring(key) &&
         gckey(node) == gcvalue(key) && node->u.value_.bits == tsvalue(key)->hash;
}

static int restoreshortkey (Table *t, const TValue *key, TValue *value) {
  Node *node = luaH_shortposition(t->node, tsvalue(key));
  for (;;) {
    int next;
    if (reusableshortkey(node, key)) {
      lua_assert(isempty(gval(node)));
      __atomic_store_n(&node->u.key_tt, ctb(LUA_VSHRSTR), __ATOMIC_RELEASE);
      setobj2t(cast(lua_State *, NULL), gval(node), value);
      return 1;
    }
    next = gnext(node);
    if (next == 0) return 0;
    node += next;
  }
}

static void luaH_newkey (lua_State *L, Table *t, const TValue *key,
                                                 TValue *value) {
  lua_assert(luaH_hashdir(t->node) == NULL);
  luaC_tracevalue(L, key);
  luaC_tracevalue(L, value);
  if (!ttisnil(value)) {  /* do not insert nil values */
    int done = (ttisshrstring(key) &&
                (__atomic_load_n(&t->sharing, __ATOMIC_RELAXED) & LUA_OBJECT_SHARED) &&
                restoreshortkey(t, key, value)) || insertkey(L, t->node, key, value);
    if (!done) {  /* could not find a free place? */
      rehash(L, t, key, value);  /* grow table */
      newcheckedkey(t, key, value);  /* insert key in grown table */
    }
    luaC_barrierback(L, obj2gco(t), key);
    /* for debugging only: any new key may force an emergency collection */
    condchangemem(L, (void)0, (void)0, 1);
  }
}


l_sinline const TValue *findinteger (Node *n, lua_Integer key) {
  for (;;) {  /* check whether 'key' is somewhere in the chain */
    if (keyisinteger(n) && keyival(n) == key)
      return gval(n);  /* that's it */
    else {
      int nx = gnext(n);
      if (nx == 0) break;
      n += nx;
    }
  }
  return &luaH_absentkey;
}

static const TValue *getintfromhash (Node *nodes, lua_Integer key) {
  if (luaH_recordshape(nodes) != 0) return &luaH_absentkey;
  return findinteger(nodes + hashint(nodesteps(nodes), key,
                                    nodes->u.hashflags & LUA_HASH_PARTITIONED),
                     key);
}

static int hashkeyisempty (Table *t, lua_Unsigned key) {
  TValue value;
  return tagisempty(luaH_getinthash(t, l_castU2S(key), &value));
}


lu_byte luaH_getinthash (Table *t, lua_Integer key, TValue *res) {
  Node *nodes = t->node;
  LuaHashDirectory *directory = luaH_hashdir(nodes);
  if (directory != NULL) {
    unsigned partition = intkeypart(directory, key);
    LuaHashPart *part = luaH_part(directory, partition);
    unsigned i = partarrayindex(key);
    const LuaPartArray *segments = part->array;
    if (!luaH_isrefdir(nodes) && luaH_intkey(directory->intbase, key) &&
        directory->integers[partition - 1] != NULL) {
      LuaIntHash *integers = luaH_intleaf(directory->integers[partition - 1], key);
      uint64_t word;
      if (integers == NULL) return LUA_VABSTKEY;
      uint64_t *slot = luaH_intprobe(integers, key, &word);
      if ((word & LUA_IHASH_KIND) == LUA_IHASH_VALUE) {
        setivalue(res, luaH_intvalueof(word));
        return LUA_VNUMINT;
      }
      if ((word & LUA_IHASH_KIND) == LUA_IHASH_WIDE)
        return luaH_hashvalue(luaH_intpayload(integers, slot), res);
      return LUA_VABSTKEY;
    }
    if (i != 0) {
      Value *array;
      lu_byte tag;
      --i;
      array = luaH_partslot(segments, &i);
      if (array == NULL) goto partnodes;
      if (luaH_partinteger(array)) {
        lua_Integer value = luaH_partintload(arrayval(array, i));
        lua_assert(value != LUA_PART_FROZEN);
        if (!luaH_arrayintpresent(value)) return LUA_VEMPTY;
        setivalue(res, value);
        return LUA_VNUMINT;
      }
      tag = *arraytag(array, i);
      if (!tagisempty(tag)) {
        res->tt_ = tag;
        res->value_ = *arrayval(array, i);
      }
      return tag;
    }
   partnodes:
    nodes = part->nodes;
  }
  return luaH_hashvalue(getintfromhash(nodes, key), res);
}


static lu_byte rawgetint (Table *t, lua_Integer key, TValue *res) {
  unsigned k = ikeyinarray(t, key);
  return k != 0 ? readownedarray(t, k - 1, res, luaH_integerarray(t))
                : luaH_getinthash(t, key, res);
}

static const TValue *gethashshortstr (Table *t, TString *key) {
  Node *nodes = t->node;
  LuaHashDirectory *directory = luaH_hashdir(nodes);
  if (directory != NULL)
    nodes = luaH_part(directory, distributedpart(key->hash))->nodes;
  return luaH_shortslot(luaH_shortposition(nodes, key), key);
}

lu_byte luaH_getshortowned (Table *t, TString *key, TValue *res) {
  LuaRecordShape keys = luaH_recordshape(t->node);
  if (keys != 0) {
    unsigned index = luaH_recordindex(keys, key);
    return index < luaH_recordcount(keys) ? withvariant(luaH_recordvalue(t, index, res))
                              : LUA_VABSTKEY;
  }
  return luaH_hashvalue(gethashshortstr(t, key), res);
}


static unsigned recordlongindex (LuaRecordShape keys, TString *key) {
  unsigned i;
  if (tsslen(key) <= LUAI_MAXSHORTLEN)
    for (i = 0; i < luaH_recordcount(keys); i++)
      if (luaS_eqstr(key, luaH_recordname(keys, i))) return i;
  return luaH_recordcount(keys);
}

static const TValue *gethashlongstr (Table *t, TString *key) {
  TValue ko;
  lua_assert(!strisinterned(key));
  setsvalue(cast(lua_State *, NULL), &ko, key);
  return getgeneric(keynodes(t, &ko), &ko, 0);
}

static lu_byte rawgetlongstr (Table *t, TString *key, TValue *result) {
  LuaRecordShape keys = luaH_recordshape(t->node);
  if (keys != 0) {
    unsigned index = recordlongindex(keys, key);
    return index < luaH_recordcount(keys) ? withvariant(luaH_recordvalue(t, index, result))
                              : LUA_VABSTKEY;
  }
  return luaH_hashvalue(gethashlongstr(t, key), result);
}


/*
** main search function
*/
lu_byte luaH_getowned (Table *t, const TValue *key, TValue *res) {
  const TValue *slot;
  switch (ttypetag(key)) {
    case LUA_VSHRSTR:
      return luaH_getshortowned(t, tsvalue(key), res);
    case LUA_VLNGSTR:
      return rawgetlongstr(t, tsvalue(key), res);
    case LUA_VNUMINT:
      return rawgetint(t, ivalue(key), res);
    case LUA_VNIL:
      slot = &luaH_absentkey;
      break;
    case LUA_VNUMFLT: {
      lua_Integer k;
      if (luaV_flttointeger(fltvalue(key), &k, F2Ieq)) /* integral index? */
        return rawgetint(t, k, res);  /* use specialized version */
      /* else... */
    }  /* FALLTHROUGH */
    default:
      slot = getgeneric(keynodes(t, key), key, 0);
      break;
  }
  return luaH_hashvalue(slot, res);
}


/*
** When a 'pset' cannot be completed, this function returns an encoding
** of its result, to be used by 'rawfinishset'.
*/
/* Private slot encodings remain valid only while ownership is retained. */
#define HOK 0
#define HNOTFOUND 1
#define HFIRSTNODE 3

static int retpsetcode (Table *t, const TValue *slot) {
  if (isabstkey(slot))
    return HNOTFOUND;  /* no slot with that key */
  else  /* return node encoded */
    return cast_int(cast(Node *, slot) - t->node) + HFIRSTNODE;
}


static void tracenodewrite (lua_State *L, const TValue *slot, TValue *val) {
  if (luaC_tracing(L)) {
    const Node *node = cast(const Node *, slot);
    if (keyiscollectable(node)) luaC_traceobject(L, gckey(node));
    luaC_prewrite(L, slot, val);
  }
}

static void setnodevalue (lua_State *L, Node *node, TValue *value) {
  setobj2t(L, gval(node), value);
  /* Read-only markers never edit hash storage. Retire the key tag as part of
  ** deletion, before an empty slot could retain a dangling collectable key. */
  if (ttisnil(value) && keyiscollectable(node)) setdeadkey(node);
}

static int finishnodeset (lua_State *L, Table *t, const TValue *slot, TValue *val) {
  if (!ttisnil(slot)) {
    tracenodewrite(L, slot, val);
    setnodevalue(NULL, cast(Node*, slot), val);
    return HOK;  /* success */
  }
  else
    return retpsetcode(t, slot);
}


static int rawfinishnodeset (lua_State *L, const TValue *slot, TValue *val) {
  if (isabstkey(slot))
    return 0;  /* no slot with that key */
  else {
    tracenodewrite(L, slot, val);
    setnodevalue(NULL, cast(Node*, slot), val);
    return 1;  /* success */
  }
}


static int rawpsetint (lua_State *L, Table *t, lua_Integer key, TValue *val) {
  lua_assert(!ikeyinarray(t, key));
  return finishnodeset(L, t, getintfromhash(t->node, key), val);
}


static void tracearraywrite (lua_State *L, Table *t, unsigned i, TValue *val) {
  if (luaC_tracing(L)) {
    if (*getArrTag(t, i) & BIT_ISCOLLECTABLE)
      luaC_traceobject(L, getArrVal(t, i)->gc);
    luaC_tracevalue(L, val);
  }
}

l_sinline void storearrayinteger (const Table *table, Value *cell,
                                   const TValue *value) {
  lua_Integer integer = !ttisnil(value) ? ivalue(value) :
    table->metatable == NULL ? LUA_PART_EMPTY : LUA_ARRAY_SEALED;
  __atomic_store_n(&cell->i, integer, __ATOMIC_RELEASE);
}

/* The closed layout serializes presence changes. A previously admitted
** scalar writer can still replace a present integer until the cell changes. */
l_sinline void storearrayowned (lua_State *L, Table *table, unsigned index,
                                TValue *value) {
  if (luaH_integerarray(table)) {
    if (ttisnil(value) || luaH_arrayintfits(value)) {
      storearrayinteger(table, luaH_integercell(luaH_array(table), index), value);
      return;
    }
    luaH_widenintegerarray(L, table);
  }
  tracearraywrite(L, table, index, value);
  obj2arr(table, index, value);
}

static int psetint (lua_State *L, Table *t, lua_Integer key, TValue *val) {
  lua_Unsigned u = l_castS2U(key) - 1u;
  if (u < t->asize) {
    if (!arraykeyisempty(t, cast_uint(u) + 1, luaH_integerarray(t))) {
      storearrayowned(L, t, cast_uint(u), val);
      return HOK;
    }
    return ~cast_int(u);
  }
  return rawpsetint(L, t, key, val);
}


static int rawpset (lua_State *L, Table *t, const TValue *key, TValue *val) {
  lua_assert(luaH_recordshape(t->node) == 0);
  luaC_tracevalue(L, key);
  switch (ttypetag(key)) {
    case LUA_VSHRSTR:
      return finishnodeset(L, t, gethashshortstr(t, tsvalue(key)), val);
    case LUA_VLNGSTR:
      return finishnodeset(L, t, gethashlongstr(t, tsvalue(key)), val);
    case LUA_VNUMINT: return psetint(L, t, ivalue(key), val);
    case LUA_VNIL: return HNOTFOUND;
    case LUA_VNUMFLT: {
      lua_Integer k;
      if (luaV_flttointeger(fltvalue(key), &k, F2Ieq)) /* integral index? */
        return psetint(L, t, k, val);  /* use specialized version */
      /* else... */
    }  /* FALLTHROUGH */
    default:
      return finishnodeset(L, t, getgeneric(keynodes(t, key), key, 0), val);
  }
}

/* Short keys use the canonical representation even when their values were
** formed as regular strings. External keys keep the ordinary owned path. */
l_sinline int needsstringkey (const TValue *key) {
  return ttislngstring(key) &&
    (tsvalue(key)->shrlen != LSTRREG || tsslen(tsvalue(key)) <= LUAI_MAXSHORTLEN);
}

/*
** Finish a raw "set table" operation, where 'hres' encodes where the
** value should have been (the result of a previous 'pset' operation).
** Beware: when using this function the caller probably need to check a
** GC barrier and invalidate the TM cache.
*/
static void rawfinishset (lua_State *L, Table *t, const TValue *key,
                                    TValue *value, int hres) {
  lua_assert(hres != HOK);
  if (hres == HNOTFOUND) {
    TValue aux;
    const TValue *actk = key;  /* actual key to insert */
    if (l_unlikely(ttisnil(key)))
      luaG_runerror(L, "table index is nil");
    else if (ttisfloat(key)) {
      lua_Number f = fltvalue(key);
      lua_Integer k;
      if (luaV_flttointeger(f, &k, F2Ieq)) {  /* is key equal to an integer? */
        setivalue(&aux, k);
        actk = &aux;  /* use the integer as the key */
      }
      else if (l_unlikely(luai_numisnan(f)))
        luaG_runerror(L, "table index is NaN");
    }
    else if (needsstringkey(key)) {
      /* If string is short, must internalize it to be used as table key */
      TString *ts = luaS_normstr(L, tsvalue(key));
      setsvalue2s(L, L->top.p++, ts);  /* anchor 'ts' (EXTRA_STACK) */
      luaH_newkey(L, t, s2v(L->top.p - 1), value);
      L->top.p--;
      return;
    }
    luaH_newkey(L, t, actk, value);
  }
  else if (hres > 0) {  /* regular Node? */
    Node *node = t->node + hres - HFIRSTNODE;
    tracenodewrite(L, gval(node), value);
    setnodevalue(L, node, value);
  }
  else {  /* array entry */
    storearrayowned(L, t, cast_uint(~hres), value);
  }
}


static int published (const TValue *value) {
  uintptr_t *sharing;
  if (!iscollectable(value) || (sharing = luaA_sharing(gcvalue(value))) == NULL)
    return 1;
  return (luaA_resolveowner(__atomic_load_n(sharing, __ATOMIC_ACQUIRE)) &
          LUA_OBJECT_SHARED) != 0;
}

typedef struct LuaTableSlot {
  Value *payload;
  lu_byte *tag;
  Node *node;
  const Node *nodes;  /* image containing this node */
  LuaHashPart *part;
  uint64_t intword;
  union {
    uint64_t revision;  /* hash part read */
    unsigned *occupied;  /* array part write */
  };
} LuaTableSlot;

l_sinline int samepartversion (Table *table, uint64_t layout,
                               const LuaHashPart *part, uint64_t revision) {
  return luaH_samelayout(table, layout) && (part == NULL ||
    __atomic_load_n(&part->version, __ATOMIC_ACQUIRE) == revision);
}

enum { HASH_LIVE, HASH_CURSOR, HASH_WRITE };

/* Admission retains the image and its immutable capacity. Compare scalar
** and interned keys as raw bits. Validate before comparing a candidate that
** might require dereferencing it, and bound every link to the retained image. */
l_sinline int __attribute__((always_inline)) probehash (
    Table *table, Node *base, const TValue *key, lu_byte scalar, uint64_t layout,
    LuaTableSlot *slot, const LuaHashPart *part, uint64_t revision, int mode) {
  unsigned size = nodesteps(base);
  unsigned index, steps;
  if (scalar == LUA_VNUMINT) index = hashint(size, ivalue(key), part != NULL);
  else if (scalar == ctb(LUA_VSHRSTR)) index = lmod(tsvalue(key)->hash, size);
  else index = mainindex(base, size, key);
  for (steps = 0; steps < size &&
       (mode != HASH_CURSOR || steps < LUA_NEXT_PROBE_LIMIT);
       steps++) {
    Node *node = base + index;
    lu_byte tag = luaH_readhashkey(base, node, part != NULL ? 0 : layout);
    int next;
    if (!scalar || tag == scalar || (scalar == ctb(LUA_VSHRSTR) &&
        ((mode == HASH_CURSOR && keytagisdead(tag)) ||
         (mode == HASH_WRITE && tag == LUA_TDEADSTR)))) {
      Value bits;
      int match;
      __atomic_load(&node->u.key_val, &bits, __ATOMIC_ACQUIRE);
      if (scalar == LUA_VNUMINT)
        match = ivalueraw(bits) == ivalue(key);
      else if (scalar == ctb(LUA_VSHRSTR))
        match = memcmp(&bits, &val_(key).gc, sizeof(bits.gc)) == 0;
      else if (scalar == LUA_VLIGHTUSERDATA)
        match = bits.p == pvalue(key);
      else {
        if (!samepartversion(table, layout, part, revision)) return 0;
        match = equalkeybits(key, tag, bits, mode == HASH_CURSOR);
      }
      if (match) {
        /* The result is an address in retained storage. Its caller checks
        ** the version after reading the value or claiming the slot. */
        slot->payload = &node->u.value_;
        slot->tag = &node->u.tt_;
        slot->node = node;
        slot->nodes = base;
        return 1;
      }
    }
    next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    if (!samepartversion(table, layout, part, revision)) return 0;
    if (next == 0) return 1;
    index += cast_uint(next);
    if (index >= size) return 0;
  }
  return 0;
}

l_sinline int __attribute__((always_inline)) findhashslot (
    Table *table, const TValue *key, lu_byte scalar, uint64_t layout,
    LuaTableSlot *slot, int writing) {
  Node *base = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *directory = luaH_hashdir(base);
  LuaRecordShape keys = luaH_recordshape(base);
  uint64_t revision = 0;
  if (keys != 0) return writing || !ttisstring(key);
  if (directory != NULL) {
    unsigned index = scalar == LUA_VNUMINT ? intkeypart(directory, ivalue(key)) :
      scalar == ctb(LUA_VSHRSTR) ? distributedpart(tsvalue(key)->hash) :
      hashpart(directory, key);
    LuaHashPart *part = luaH_part(directory, index);
    lua_assert(index != 0);
    slot->part = part;
    if (!writing && scalar == LUA_VNUMINT &&
        luaH_intkey(directory->intbase, ivalue(key)) &&
        !luaH_isrefdir(base)) {
      LuaIntHash *hash;
      revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
      if (revision & 1) return 0;
      hash = __atomic_load_n(&directory->integers[index - 1], __ATOMIC_ACQUIRE);
      if (hash != NULL) {
        LuaIntHash *leaf = luaH_intleaf(hash, ivalue(key));
        slot->revision = revision;
        slot->intword = 0;
        if (leaf != NULL) {
          uint64_t *cell = luaH_intprobe(leaf, ivalue(key), &slot->intword);
          if ((slot->intword & LUA_IHASH_KIND) == LUA_IHASH_WIDE) {
            TValue *wide = luaH_intpayload(leaf, cell);
            slot->payload = &val_(wide);
            slot->tag = &wide->tt_;
          }
        }
        return samepartversion(table, layout, part, revision);
      }
    }
    if (scalar == LUA_VNUMINT) {
      unsigned i = partarrayindex(ivalue(key));
      if (i != 0) {
        const LuaPartArray *segments;
        Value *array;
        if (luaH_isrefdir(base) && !writing) {
          slot->revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
          if (slot->revision & 1) return 0;
        }
        segments = __atomic_load_n(&part->array, __ATOMIC_ACQUIRE);
        --i;
        array = luaH_partslot(segments, &i);
        if (array != NULL) {
          slot->payload = arrayval(array, i);
          slot->tag = luaH_partinteger(array) ? NULL : arraytag(array, i);
          if (writing && slot->tag != NULL) slot->occupied = luaH_partcount(array, i);
          return 1;
        }
      }
    }
    if (writing) return 1;  /* probe hash keys after claiming the partition */
    revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
    if (revision & 1) return 0;
    slot->revision = revision;
    if (scalar == LUA_VNUMINT) {
      unsigned i = partarrayindex(ivalue(key));
      /* The read that missed the array is only valid for this revision.
      ** If growth just added its block, repeat from the new directory. */
      if (luaH_partcontains(__atomic_load_n(&part->array, __ATOMIC_ACQUIRE), i))
        return 0;
    }
    base = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
  }
  return probehash(table, base, key, scalar, layout, slot, slot->part, revision,
                   writing ? HASH_WRITE : HASH_LIVE);
}

/* Storage admission retains the backing image until both the slot and the
** layout have been validated. Its bound stays valid during a resize. */
l_sinline unsigned retainedarrayindex (Value *array, lua_Integer key) {
  return array != NULL ? luaH_indexin(key, arraycapacity(array)) : 0;
}

l_sinline Value *packedpartblock (const Table *table, unsigned index,
                                  unsigned *offset) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *directory = luaH_hashdir(image);
  if (directory != NULL && !luaH_isrefdir(image)) {
    unsigned part = 1 + ((index - 1) / LUA_ARRAY_BLOCK) % LUA_ARRAY_SHARDS;
    unsigned rank = luaH_partindex(index) - 1;
    const LuaPartArray *array = __atomic_load_n(&luaH_part(directory, part)->array,
                                               __ATOMIC_ACQUIRE);
    Value *block = luaH_partslot(array, &rank);
    if (block != NULL && luaH_partinteger(block)) {
      *offset = rank;
      return block;
    }
  }
  return NULL;
}

l_sinline Value *packedpartcell (const Table *table, unsigned index) {
  unsigned offset;
  Value *block = packedpartblock(table, index, &offset);
  return block != NULL ? arrayval(block, offset) : NULL;
}

int luaH_borrowarray (Table *table, lua_Integer key, LuaArrayBorrow *borrow) {
  unsigned index = arrayindex(key), capacity, size;
  uint64_t layout;
  Value *array, *first;
  lu_byte transposed = 0;
  _Static_assert(LUA_PART_BLOCK_SIZE <= USHRT_MAX &&
                   LUA_ARRAY_STRIPE <= USHRT_MAX, "borrow size holds a full block");
  if (index == 0 ||
      !(__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED))
    return 0;
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (layout & 1) return 0;
  array = luaH_readarray(table);
  capacity = luaH_arraycapacity(array);
  if (index <= capacity) {
    unsigned start = (index - 1) / LUA_ARRAY_STRIPE * LUA_ARRAY_STRIPE;
    if (!(layout & LUA_TABLE_INTEGER_ARRAY)) return 0;
    index = start + 1;
    first = arrayval(array, start);
    size = capacity - start;
    if (size >= LUA_ARRAY_STRIPE) {
      size = LUA_ARRAY_STRIPE;
      transposed = 1;
    }
  }
  else {
    unsigned offset;
    Value *block = packedpartblock(table, index, &offset);
    if (block == NULL) return 0;
    index -= offset;
    size = luaH_arraycapacity(block);
    first = arrayval(block, 0);
    if (index <= capacity) {
      unsigned covered = capacity - index + 1;
      index += covered;
      first -= covered;
      size -= covered;
    }
  }
  if (!luaH_samelayout(table, layout)) return 0;
  *borrow = (LuaArrayBorrow){table, first, layout, index, cast(unsigned short, size),
                             transposed};
  return 1;
}

l_sinline int locateprefix (Table *table, lua_Integer key, uint64_t layout,
                             LuaTableSlot *slot) {
  Value *array = luaH_readarray(table);
  unsigned k = retainedarrayindex(array, key);
  if (k != 0) {
    slot->payload = layout & LUA_TABLE_INTEGER_ARRAY
      ? luaH_integercell(array, k - 1) : array - k;
    slot->tag = arraytag(array, k - 1);
    return 1;
  }
  return 0;
}

l_sinline int locateinteger (Table *table, const TValue *key, uint64_t layout,
                             LuaTableSlot *slot, int writing) {
  if (locateprefix(table, ivalue(key), layout, slot)) return 1;
  return findhashslot(table, key, LUA_VNUMINT, layout, slot, writing);
}

static int __attribute__((noinline)) locategeneric (
    Table *table, const TValue *key, uint64_t layout, LuaTableSlot *slot,
    int writing) {
  lua_Integer integer;
  if (ttisnil(key)) return 1;
  if (ttisfloat(key) && luaV_flttointeger(fltvalue(key), &integer, F2Ieq)) {
    TValue normalized;
    setivalue(&normalized, integer);
    return locateinteger(table, &normalized, layout, slot, writing);
  }
  return findhashslot(table, key, 0, layout, slot, writing);
}

/* Route each access to one retained image. A writer in an independent hash
** partition resolves its slot under the partition claim. */
l_sinline int __attribute__((always_inline)) locateslot (
    Table *table, const TValue *key, lu_byte type, uint64_t layout,
    LuaTableSlot *slot, int writing) {
  slot->payload = NULL;
  slot->node = NULL;
  slot->part = NULL;
  slot->intword = 0;
  if (type == LUA_VNUMINT) return locateinteger(table, key, layout, slot, writing);
  if (type == ctb(LUA_VSHRSTR))
    return findhashslot(table, key, ctb(LUA_VSHRSTR), layout, slot, writing);
  return locategeneric(table, key, layout, slot, writing);
}

enum { LUA_PART_KEEP_HASH = -2 };

typedef struct LuaPartSize {
  unsigned array;
  unsigned previous;
  int log;
  int integer;
  unsigned integers;
  unsigned intflags;
  unsigned page;  /* one-based block number for an isolated insertion */
} LuaPartSize;

typedef struct LuaHashGrowth {
  Node *nodes;
  LuaPartArray *array;
  LuaPartArray *previous;
  LuaIntHash *integers;
  Value *page;
  uint64_t block_version;
  LuaTableRetirement *retirement;
  LuaPartSize size;
} LuaHashGrowth;

static void freegrowtharray (lua_State *L, LuaPartArray *array,
                              unsigned first, unsigned last) {
  for (; first < last; ++first) {
    Value *block = array->blocks[first];
    unsigned size = luaH_arraycapacity(block);
    luaM_freemem(L, block - size, luaH_partblockbytes(size));
  }
  luaM_freemem(L, array, partarraybytes(luaH_partblockcount(array)));
}

static Value *allocpartblock (lua_State *L, unsigned capacity) {
  Value *block = luaM_realloc_(L, NULL, 0, luaH_partblockbytes(capacity));
  if (block != NULL) {
    block += capacity;
    arraycapacity(block) = capacity;
    *arrayhint(block) = 0;
    memset(arraytag(block, 0), LUA_VEMPTY, capacity);
    memset(luaH_partcountbase(block, capacity), 0,
           luaH_partcounts(capacity) * sizeof(unsigned));
  }
  return block;
}

static Value *allocintegerblock (lua_State *L, unsigned size) {
  Value *values = allocpartblock(L, size);
  if (values != NULL) {
    unsigned i;
    *arrayhint(values) = 1;
    for (i = 0; i < size; ++i) arrayval(values, i)->i = LUA_PART_EMPTY;
  }
  return values;
}

static void preparegrowth (lua_State *L, LuaHashPart *part,
                            LuaHashGrowth *growth, LuaPartSize size) {
  char *storage = NULL;
  /* The reservation is set when the hash directory is published and stays
  ** fixed for this partition, even if an allocation drops admission. */
  unsigned reserved = part->array_reserved;
  unsigned kept = size.previous != 0 ? size.previous : reserved;
  unsigned first = luaH_partblocks(kept, reserved), next = first;
  int replaces = size.previous != 0 && size.array != size.previous;
  if (size.log > MAXHBITS || (size.log >= 0 && (1u << size.log) > MAXHSIZE))
    luaG_runerror(L, "table overflow");
  if (size.integers > MAXHSIZE ||
      ((size.intflags & LUA_INT_DIRECTORY) &&
       size.integers > MAXHSIZE / LUA_INT_PAGE_SIZE))
    luaG_runerror(L, "table overflow");
  if (size.page == 0 || replaces)
    luaHS_reclaim(L, LUAHS_ASSIST);
  growth->size = size;
  growth->array = NULL;
  growth->previous = NULL;
  growth->integers = NULL;
  growth->page = NULL;
  growth->block_version = 0;
  growth->retirement = size.page == 0 || replaces ?
    luaM_new(L, LuaTableRetirement) : NULL;
  if (size.log >= 0) {
    storage = luaM_realloc_(L, NULL, 0, nodebytes(size.log));
    if (storage == NULL) goto failed;
  }
  growth->nodes = size.log == LUA_PART_KEEP_HASH ? NULL : initnodes(storage, size.log, 1);
  if (size.integers != 0) {
    growth->integers = newinthash(L, size.integers, size.intflags);
    if (growth->integers == NULL) goto failed;
  }
  if (size.page != 0) {
    unsigned capacity = luaH_partblocksize(size.page - 1, reserved);
    growth->page = size.integer ? allocintegerblock(L, capacity)
                                : allocpartblock(L, capacity);
    if (growth->page == NULL) goto failed;
  }
  if (size.array != 0 && (size.page == 0 || size.array != size.previous)) {
    unsigned count = luaH_partblocks(size.array, reserved);
    growth->array = luaM_realloc_(L, NULL, 0, partarraybytes(count));
    if (growth->array == NULL) goto failed;
    growth->array->size = size.array;
    growth->array->reserved = reserved;
    if (size.page != 0)
      memset(growth->array->blocks + next, 0, (count - next) * sizeof(Value *));
    for (; size.page == 0 && next < count; ++next) {
      unsigned capacity = luaH_partblocksize(next, reserved);
      Value *block = size.integer ? allocintegerblock(L, capacity)
                                  : allocpartblock(L, capacity);
      if (block == NULL) goto failed;
      growth->array->blocks[next] = block;
    }
    /* Copy the directory after the last allocation and before acquiring
    ** a shared partition. The storage epoch retains the sampled directory.
    ** Commit checks both the directory and its block replacement version. */
    growth->block_version = __atomic_load_n(&part->block_version, __ATOMIC_ACQUIRE);
    growth->previous = __atomic_load_n(&part->array, __ATOMIC_ACQUIRE);
    if (size.previous == 0)
      memset(growth->array->blocks, 0, first * sizeof(Value *));
    else if (growth->previous != NULL && growth->previous->size == size.previous) {
      unsigned i;
      lua_assert(growth->previous->reserved == reserved);
      for (i = 0; i < first; ++i)
        growth->array->blocks[i] = luaH_partblockview(growth->previous, i);
    }
  }
  if (growth->retirement != NULL) {
    growth->retirement->array = growth->retirement->nodes = NULL;
    growth->retirement->array_bytes = growth->retirement->node_bytes = 0;
  }
  return;
 failed:
  if (growth->page != NULL) {
    unsigned size = luaH_arraycapacity(growth->page);
    luaM_freemem(L, growth->page - size, luaH_partblockbytes(size));
  }
  if (growth->integers != NULL)
    luaM_freemem(L, growth->integers, intbytes(growth->integers));
  if (growth->array != NULL) freegrowtharray(L, growth->array, first, next);
  if (storage != NULL) luaM_freemem(L, storage, nodebytes(size.log));
  if (growth->retirement != NULL) luaM_free(L, growth->retirement);
  luaM_error(L);
}

static void finishgrowth (lua_State *L, LuaHashGrowth *growth) {
  if (growth->page != NULL) {
    unsigned size = luaH_arraycapacity(growth->page);
    luaM_freemem(L, growth->page - size, luaH_partblockbytes(size));
  }
  if (growth->integers != NULL)
    luaM_freemem(L, growth->integers, intbytes(growth->integers));
  if (growth->array != NULL) {
    unsigned reserved = growth->array->reserved;
    unsigned kept = growth->size.previous != 0 ? growth->size.previous : reserved;
    unsigned first = luaH_partblocks(kept, reserved);
    freegrowtharray(L, growth->array, first,
                     growth->size.page == 0 ? luaH_partblockcount(growth->array) : first);
  }
  if (growth->nodes != NULL && growth->size.log >= 0)
    luaM_freemem(L, hashbase(growth->nodes), sizehash(growth->nodes));
  if (growth->retirement != NULL) {
    if (growth->retirement->nodes != NULL || growth->retirement->array != NULL)
      luaHS_publish(L, growth->retirement, 0);
    else luaM_free(L, growth->retirement);
  }
}

static unsigned partlive (const LuaPartArray *array) {
  unsigned total = 0, block, count = luaH_partblockcount(array);
  for (block = 0; block < count; ++block) {
    const Value *values = luaH_partblockview(array, block);
    if (values == NULL) continue;
    unsigned size = luaH_arraycapacity(values);
    unsigned i;
    if (luaH_partinteger(values)) {
      /* A packed slot carries both presence and value. Sample density only
      ** when sizing a new image, without serializing inserts on a counter. */
      for (i = 0; i < size; ++i)
        total += luaH_arrayintpresent(luaH_partintload(arrayval(values, i)));
    }
    else {
      const unsigned *counters = luaH_partcountbase(values, size);
      for (i = 0; i < luaH_partcounts(size); ++i)
        total += __atomic_load_n(&counters[i], __ATOMIC_RELAXED);
    }
  }
  return total;
}

static LuaPartSize __attribute__((noinline)) partsize (
    Table *table, LuaHashPart *part, const TValue *key, const TValue *value) {
  Counters ct = {0};
  LuaPartSize result = {0};
  Node *nodes = part->nodes;
  unsigned count = luaH_nodesize(nodes), i;
  unsigned previous = luaH_partcapacity(part->array);
  unsigned oldsize = previous != 0 ? previous : part->array_reserved;
  unsigned index = ttisinteger(key) ? partarrayindex(ivalue(key)) : 0;
  unsigned oldlive = index != 0 ? partlive(part->array) : 0;
  unsigned firstwide = index != 0 && !luaH_arrayintfits(value) ? index : UINT_MAX;
  /* A non-array insertion needs only free hash capacity. */
  if (index != 0) {
    /* Every candidate that grows this partition includes all old slots. */
    if (oldsize != 0) ct.nums[luaO_ceillog2(oldsize)] = oldlive;
    ct.na = oldlive;
    if (index > oldsize) countint(index, &ct);
  }
  ct.total = 1;
  for (i = 0; i < count; ++i) {
    Node *node = nodes + i;
    if (!isempty(gval(node))) {
      ct.total++;
      if (index != 0 && keyisinteger(node)) {
        unsigned rank = partarrayindex(keyival(node));
        if (rank > oldsize) countint(rank, &ct);
        if (rank != 0 && rank < firstwide && !luaH_arrayintfits(gval(node)))
          firstwide = rank;
      }
    }
  }
  result.array = 0;
  result.previous = previous;
  if (index != 0) {
    unsigned capacity = computesizes(&ct);
    if (capacity > oldsize) {
      result.array = capacity;
      result.integer = capacity < firstwide && !luaH_isrefdir(table->node) &&
        !__atomic_load_n(&part->general_array, __ATOMIC_RELAXED);
      ct.total -= ct.na - oldlive;
    }
  }
  result.log = ct.total != 0 ? luaO_ceillog2(ct.total) : -1;
  return result;
}

l_sinline void setpartarray (Value *array, unsigned index, const TValue *value) {
  unsigned delta = cast_uint(tagisempty(*arraytag(array, index))) -
                   cast_uint(ttisnil(value));
  luaO_storevalue(arrayval(array, index), value->value_);
  __atomic_store_n(arraytag(array, index), rawtt(value), __ATOMIC_RELEASE);
  if (delta != 0)
    __atomic_fetch_add(luaH_partcount(array, index), delta, __ATOMIC_RELAXED);
}

l_sinline int currentblocks (const LuaHashPart *part, const LuaHashGrowth *growth) {
  return growth->array == NULL || (part->array == growth->previous &&
         luaH_partcapacity(growth->previous) == growth->size.previous &&
         __atomic_load_n(&part->block_version, __ATOMIC_RELAXED) == growth->block_version);
}

static void publishpartblocks (const Table *table, LuaHashPart *part,
                               LuaHashGrowth *growth) {
  unsigned previous = growth->size.previous != 0 ?
    growth->size.previous : part->array_reserved;
  lua_assert(currentblocks(part, growth));
  if (growth->size.page == 0 && growth->size.integer && table->metatable != NULL) {
    unsigned i = luaH_partblocks(previous, growth->array->reserved);
    unsigned end = luaH_partblockcount(growth->array);
    for (; i < end; ++i)
      sealintegerblock(growth->array->blocks[i], 1);
  }
  growth->array->slots = luaH_partslots(growth->previous) +
    (growth->size.page != 0 ? LUA_PART_BLOCK_SIZE :
      growth->size.array - previous);
  if (growth->previous != NULL) {
    growth->retirement->array = growth->previous;
    growth->retirement->array_bytes =
      partarraybytes(luaH_partblockcount(growth->previous));
  }
  __atomic_store_n(&part->array, growth->array, __ATOMIC_RELEASE);
  growth->array = NULL;
}

/* A newly appended range below every eligible hash key changes only the
** array bound. There are no hash entries to move or retire. */
static int __attribute__((noinline)) appendpartarray (lua_State *L, Table *table,
    LuaHashPart *part, unsigned index, const TValue *value,
    LuaHashGrowth *growth, LuaPartSize *needed) {
  unsigned oldsize = luaH_partcapacity(part->array);
  unsigned capacity = oldsize != 0 ? oldsize * 2 : 1;
  Value *block;
  int integer = luaH_arrayintfits(value) && !luaH_isrefdir(table->node) &&
    !__atomic_load_n(&part->general_array, __ATOMIC_RELAXED);
  if (capacity <= oldsize || capacity > MAXASIZE || capacity >= part->firsthashindex)
    return 0;
  if (partlive(part->array) < oldsize / 2) return 0;
  if (needed != NULL)
    *needed = (LuaPartSize){capacity, oldsize, LUA_PART_KEEP_HASH, integer, 0, 0, 0};
  if (growth == NULL || growth->size.page != 0 || growth->size.array != capacity ||
      growth->size.previous != oldsize || growth->size.log != LUA_PART_KEEP_HASH ||
      growth->size.integer != integer || !currentblocks(part, growth))
    return -1;
  --index;
  block = luaH_partslot(growth->array, &index);
  luaC_tracevalue(L, value);
  if (luaH_partinteger(block))
    storearrayinteger(table, arrayval(block, index), value);
  else setpartarray(block, index, value);
  publishpartblocks(table, part, growth);
  luaC_barrierback(L, obj2gco(table), value);
  return 1;
}

typedef struct LuaBlockMoves {
  Node *nodes[LUA_PART_BLOCK_SIZE];
  unsigned count;
  unsigned run;
} LuaBlockMoves;

l_sinline int addblockmove (LuaBlockMoves *moves, Node *node,
                            unsigned offset, unsigned trigger) {
  if (!luaH_arrayintfits(gval(node))) return 0;
  moves->nodes[moves->count++] = node;
  moves->run += trigger - offset - 1 < LUA_PART_GROW_RUN - 1;
  return 1;
}

/* Prove the run and collect the live entries in the same traversal. Scan
** small hash images in storage order. In a large image probe only the keys
** that can be present, with one hash fold for the entire aligned block. */
static int blockmoves (const LuaHashPart *part, unsigned count, unsigned start,
                       lua_Unsigned first, unsigned trigger,
                       LuaBlockMoves *moves) {
  Node *nodes = part->nodes;
  unsigned lo, hi, i;
  if (part->lasthashindex <= start ||
      part->firsthashindex > start + LUA_PART_BLOCK_SIZE)
    return trigger == 0;
  lo = part->firsthashindex > start ? part->firsthashindex - start - 1 : 0;
  hi = part->lasthashindex - start;
  if (hi > LUA_PART_BLOCK_SIZE) hi = LUA_PART_BLOCK_SIZE;
  if (count <= hi - lo) {
    for (i = 0; i < count; ++i) {
      Node *node = nodes + i;
      if (keyisinteger(node) && !isempty(gval(node))) {
        lua_Unsigned offset = l_castS2U(keyival(node)) - first;
        if (offset < LUA_PART_BLOCK_SIZE &&
            !addblockmove(moves, node, cast_uint(offset), trigger)) return 0;
      }
    }
  }
  else {
    unsigned salt = foldint(start, count) ^ lmod(start, count);
    /* Every rank in the block has the same high bits in foldint. */
    for (i = lo; i < hi; ++i) {
      const TValue *entry = findinteger(nodes + lmod((start + i) ^ salt, count),
                                        l_castU2S(first + i));
      if (!isempty(entry) && !addblockmove(moves, nodefromval(entry), i, trigger))
        return 0;
    }
  }
  return trigger == 0 || moves->run == LUA_PART_GROW_RUN - 1;
}

/* A run can start beyond the dense prefix, then open its successor block.
** Bound directory growth by installed storage for distant sparse keys. */
static int __attribute__((noinline)) growsparseblock (
    Table *table, LuaHashPart *part, unsigned index, const TValue *value,
    LuaHashGrowth *growth, LuaPartSize *needed) {
  const LuaPartArray *old = part->array;
  unsigned reserved = part->array_reserved;
  unsigned block = luaH_partblock(index - 1, reserved);
  unsigned start = luaH_partblockstart(block, reserved);
  unsigned offset = index - 1 - start;
  unsigned capacity = luaH_partcapacity(old);
  unsigned wanted = capacity != 0 ? capacity : reserved;
  unsigned count = luaH_nodesize(part->nodes), i;
  LuaBlockMoves moves;
  lua_Integer first;
  unsigned lane;
  uint64_t revision;
  Value *page;
  if (luaH_isrefdir(table->node)) return 0;
  if (offset == 0) {
    Value *before;
    unsigned previous = start - 1;
    before = luaH_partslot(old, &previous);
    if (before == NULL || !luaH_partinteger(before)) return 0;
    for (i = 0; i < LUA_PART_GROW_RUN / 2; ++i)
      if (!luaH_arrayintpresent(luaH_partintload(arrayval(before, previous - i))))
        return 0;
  }
  else if (count < LUA_PART_GROW_RUN) return 0;
  if (start >= wanted) {
    wanted = 1u << luaO_ceillog2(start + LUA_PART_BLOCK_SIZE);
    if (wanted > MAXASIZE ||
        luaH_partblocks(wanted, reserved) > 4 * (cast_sizet(count) +
          luaH_partblocks(luaH_partslots(old), reserved) + 1)) return 0;
  }
  lane = cast_uint(part - luaH_hashdir(table->node)->parts) + 1;
  first = luaH_indexfrompart(lane, start + 1);
  if (first + LUA_PART_BLOCK_SIZE - 1 > MAXASIZE) return 0;
  moves.count = moves.run = 0;
  if (!blockmoves(part, count, start, l_castS2U(first), offset, &moves)) return 0;
  if (needed != NULL)
    *needed = (LuaPartSize){wanted, capacity, LUA_PART_KEEP_HASH, 1, 0, 0, block + 1};
  if (growth == NULL || growth->size.page != block + 1 ||
      growth->size.previous != capacity || growth->size.array != wanted ||
      !currentblocks(part, growth)) return -1;

  page = growth->page;
  revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
  __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
  for (i = 0; i < moves.count; ++i) {
    Node *node = moves.nodes[i];
    arrayval(page, cast_uint(keyival(node) - first))->i = ivalue(gval(node));
    __atomic_store_n(&node->u.tt_, LUA_VEMPTY, __ATOMIC_RELEASE);
  }
  arrayval(page, offset)->i = ivalue(value);
  if (table->metatable != NULL) sealintegerblock(page, 1);
  if (growth->array != NULL) {
    growth->array->blocks[block] = page;
    publishpartblocks(table, part, growth);
  }
  else {
    __atomic_store_n(&part->array->blocks[block], page, __ATOMIC_RELEASE);
    __atomic_add_fetch(&part->array->slots, LUA_PART_BLOCK_SIZE, __ATOMIC_RELAXED);
    __atomic_fetch_add(&part->block_version, 1, __ATOMIC_RELEASE);
  }
  growth->page = NULL;
  __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
  return 1;
}

static void __attribute__((noinline)) growpart (
    lua_State *L, Table *table, LuaHashPart *part, LuaHashGrowth *growth,
    const TValue *key, TValue *value) {
  unsigned i, size = luaH_nodesize(part->nodes);
  unsigned capacity = growth->size.array;
  unsigned firsthashindex = UINT_MAX;
  unsigned lasthashindex = 0;
  for (i = 0; i <= size; ++i) {
    const TValue *index = key, *item = value;
    TValue source;
    unsigned slot;
    if (i != size) {
      Node *entry = part->nodes + i;
      if (isempty(gval(entry))) continue;
      getnodekey(L, &source, entry);
      index = &source;
      item = gval(entry);
      luaC_tracevalue(L, index);
      luaC_tracevalue(L, item);
    }
    slot = ttisinteger(index) ? partarrayindex(ivalue(index)) : 0;
    if (slot > growth->size.previous && slot <= capacity) {
      Value *block;
      --slot;
      block = luaH_partslot(growth->array, &slot);
      if (!luaH_arrayintfits(item))
        __atomic_store_n(&part->general_array, 1, __ATOMIC_RELAXED);
      if (luaH_partinteger(block)) {
        lua_assert(luaH_arrayintfits(item));
        storearrayinteger(table, arrayval(block, slot), item);
      }
      else setpartarray(block, slot, item);
    }
    else {
      int inserted = i == size
        ? insertkey(NULL, growth->nodes, key, value)
        : reinsertkey(growth->nodes, index, cast(TValue *, item),
                      part->nodes, part->nodes + i);
      if (slot != 0 && slot < firsthashindex) firsthashindex = slot;
      if (slot > lasthashindex) lasthashindex = slot;
      lua_assert(inserted);
      UNUSED(inserted);
    }
  }
  if (capacity != 0) publishpartblocks(table, part, growth);
  part->firsthashindex = firsthashindex;
  part->lasthashindex = lasthashindex;
  growth->retirement->nodes = size != 0 ? hashbase(part->nodes) : NULL;
  growth->retirement->node_bytes = sizehash(part->nodes);
  __atomic_store_n(&part->nodes, growth->nodes, __ATOMIC_RELEASE);
  growth->nodes = NULL;
}

l_sinline void invalidatemethod (Table *table, TString *name) {
  lua_assert(strisinterned(name));
  if (l_unlikely(name->extra & LUA_METHOD_NAME))
    __atomic_fetch_and(&table->flags, cast_byte(~(name->extra & maskflags)),
                       __ATOMIC_RELAXED);
}

/* Layout ownership excludes every presence-changing write. A scalar writer
** already holding the old address either finishes before the exchange of
** its cell, or sees the frozen value and resolves the new image. */
static Value *generalizepartblock (lua_State *L, LuaHashPart *part,
                                   unsigned block) {
  unsigned i, size = luaH_partblocksize(block, part->array->reserved);
  LuaTableRetirement *retirement = luaM_new(L, LuaTableRetirement);
  Value *replacement = allocpartblock(L, size);
  LuaPartArray *array;
  Value *old;
  if (replacement == NULL) {
    luaM_free(L, retirement);
    luaM_error(L);
  }
  array = part->array;
  old = luaH_partblockview(array, block);
  if (!luaH_partinteger(old)) {
    luaM_freemem(L, replacement - size, luaH_partblockbytes(size));
    luaM_free(L, retirement);
    return old;
  }
  __atomic_store_n(&part->general_array, 1, __ATOMIC_RELAXED);
  for (i = 0; i < size; ++i) {
    lua_Integer integer = __atomic_exchange_n(&arrayval(old, i)->i,
        LUA_PART_FROZEN, __ATOMIC_ACQ_REL);
    if (luaH_arrayintpresent(integer)) {
      TValue value;
      setivalue(&value, integer);
      setpartarray(replacement, i, &value);
    }
  }
  retirement->array = old - size;
  retirement->array_bytes = luaH_partblockbytes(size);
  retirement->nodes = NULL;
  retirement->node_bytes = 0;
  __atomic_store_n(&array->blocks[block], replacement, __ATOMIC_RELEASE);
  __atomic_fetch_add(&part->block_version, 1, __ATOMIC_RELEASE);
  luaHS_publish(L, retirement, 0);
  return replacement;
}

static LuaPartSize arrayblocksize (const LuaHashPart *part,
    const LuaPartArray *array, unsigned index, const TValue *value) {
  unsigned previous = luaH_partcapacity(array), reserved = part->array_reserved;
  return (LuaPartSize){previous != 0 ? previous : reserved, previous,
    LUA_PART_KEEP_HASH, luaH_arrayintfits(value), 0, 0,
    luaH_partblock(index - 1, reserved) + 1};
}

/* The reservation assigns this range to the array before any insertions.
** A missing block has no hash entries to move and no old image to retire. */
static int __attribute__((noinline)) openarrayblock (
    lua_State *L, Table *table, LuaHashPart *part, unsigned index,
    const TValue *value, int raw, LuaHashGrowth *growth, LuaPartSize *needed) {
  LuaPartArray *array = part->array;
  LuaPartSize size = arrayblocksize(part, array, index, value);
  unsigned block = size.page - 1;
  unsigned offset = index - 1 - luaH_partblockstart(block, part->array_reserved);
  Value *page;
  uint64_t revision;
  if (!raw && table->metatable != NULL) return 0;
  if (ttisnil(value)) return 1;
  if (needed != NULL) *needed = size;
  if (growth == NULL || growth->size.page != size.page ||
      growth->size.array != size.array || growth->size.previous != size.previous ||
      growth->size.integer != size.integer || !currentblocks(part, growth)) return -1;
  page = growth->page;
  if (size.integer) {
    if (table->metatable != NULL) sealintegerblock(page, 1);
    arrayval(page, offset)->i = ivalue(value);
  }
  else {
    __atomic_store_n(&part->general_array, 1, __ATOMIC_RELAXED);
    luaC_tracevalue(L, value);
    setpartarray(page, offset, value);
  }
  revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
  __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
  if (array == NULL) {
    growth->array->blocks[block] = page;
    publishpartblocks(table, part, growth);
  }
  else {
    __atomic_store_n(&array->blocks[block], page, __ATOMIC_RELEASE);
    __atomic_add_fetch(&array->slots, luaH_arraycapacity(page), __ATOMIC_RELAXED);
    __atomic_fetch_add(&part->block_version, 1, __ATOMIC_RELEASE);
  }
  growth->page = NULL;
  __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
  luaC_barrierback(L, obj2gco(table), value);
  return 1;
}

/* The partition owner replaces one cell without crossing a safepoint.
** A tag change requires a version transition around both stores. */
l_sinline void writepartvalue (lua_State *L, Table *table, LuaHashPart *part,
                                Value *array, unsigned index, const TValue *value) {
  TValue old;
  old.tt_ = *arraytag(array, index);
  /* Only the deletion barrier needs the displaced payload. Preserve
  ** both edges before publishing even a same-tag replacement. */
  if (l_unlikely(luaC_tracing(L))) {
    if (iscollectable(&old)) old.value_ = *arrayval(array, index);
    luaC_tracevalue(L, &old);
    luaC_tracevalue(L, value);
  }
  if (old.tt_ != value->tt_) {
    uint64_t revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
    __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
    setpartarray(array, index, value);
    __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
  }
  else luaO_storevalue(arrayval(array, index), value->value_);
  /* Outside marking, an already remembered partitioned table covers
  ** both young scans. Task and nursery edges still need their own work. */
  if (iscollectable(value) &&
      (ttistable(value) || luaC_hastaskheap(L) || luaC_tracing(L) ||
       getage(table) != G_TOUCHED1))
    luaC_objbarrierback(L, obj2gco(table), gcvalue(value));
}

static int writepartplain (lua_State *L, Table *table, LuaHashPart *part,
                           const TValue *key, TValue *value, int raw,
                           LuaHashGrowth *growth, LuaPartSize *needed) {
  Node *nodes = part->nodes;
  Node *position;
  const TValue *slot;
  int existing;
  unsigned arrayindex = 0;
  uint64_t revision;
  if (ttisinteger(key)) {
    lua_Integer integer = ivalue(key);
    const LuaPartArray *segments = part->array;
    unsigned capacity = luaH_partcapacity(segments);
    arrayindex = partarrayindex(integer);
    unsigned index = arrayindex - 1;
    Value *array = luaH_partslot(segments, &index);
    if (array != NULL) {
      lua_assert(luaH_isrefdir(table->node) ||
                 (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1));
      if (luaH_partinteger(array)) {
        Value *cell = arrayval(array, index);
        lua_Integer integer = luaH_partintload(cell);
        if (!raw && !luaH_arrayintpresent(integer) && table->metatable != NULL)
          return 0;
        if (ttisnil(value) || luaH_arrayintfits(value)) {
          storearrayinteger(table, cell, value);
          return 1;
        }
        array = generalizepartblock(L, part, luaH_partblock(arrayindex - 1,
                                                           segments->reserved));
      }
      if (!ttisnil(value) && !luaH_arrayintfits(value))
        __atomic_store_n(&part->general_array, 1, __ATOMIC_RELAXED);
      if (!raw && tagisempty(*arraytag(array, index)) && table->metatable != NULL)
        return 0;
      writepartvalue(L, table, part, array, index, value);
      return 1;
    }
    if (arrayindex != 0 && arrayindex <= part->array_reserved)
      return openarrayblock(L, table, part, arrayindex, value, raw, growth, needed);
    if (arrayindex == capacity + 1 &&
        !ttisnil(value) && (raw || table->metatable == NULL)) {
      int appended = appendpartarray(L, table, part, arrayindex, value, growth, needed);
      if (appended != 0) return appended;
    }
    position = nodes + hashint(nodesteps(nodes), integer, 1);
    slot = findinteger(position, integer);
  }
  else if (ttisshrstring(key)) {
    TString *name = tsvalue(key);
    position = luaH_shortposition(nodes, name);
    slot = luaH_shortslot(position, name);
  }
  else {
    position = mainpositionTV(nodes, key);
    slot = findkey(position, key, 0);
  }
  existing = !isabstkey(slot);
  if (isempty(slot)) {
    if (!raw && table->metatable != NULL) return 0;
    if (ttisnil(value)) return 1;
  }
  if (!existing && arrayindex > LUA_PART_BLOCK_SIZE &&
      ((arrayindex - 1) % LUA_PART_BLOCK_SIZE == 0 ||
       arrayindex % LUA_PART_GROW_RUN == 0) && luaH_arrayintfits(value)) {
    int promoted = growsparseblock(table, part, arrayindex, value, growth, needed);
    if (promoted != 0) return promoted;
  }
  /* Registry readers can cache the value until this partition changes. */
  if (existing && rawtt(slot) == rawtt(value) &&
      !(ttisshrstring(key) && luaH_isrefdir(table->node))) {
    Node *node = nodefromval(slot);
    tracenodewrite(L, slot, value);
    luaO_storevalue(&node->u.value_, value->value_);
    if (keyisshrstr(node)) invalidatemethod(table, keystrval(node));
    luaC_barrierback(L, obj2gco(table), value);
    return 1;
  }
  revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
  __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
  luaC_tracevalue(L, key);
  luaC_tracevalue(L, value);
  if (existing) {
    Node *node = nodefromval(slot);
    tracenodewrite(L, slot, value);
    if (keyisshrstr(node)) invalidatemethod(table, keystrval(node));
    setnodevalue(L, node, value);
  }
  else {
    if (!insertat(L, nodes, key, value, position,
                  ttisshrstring(key) ? tsvalue(key)->hash : 0)) {
      if (needed != NULL) *needed = partsize(table, part, key, value);
      if (growth == NULL || growth->size.page != 0 || growth->size.array != needed->array ||
          growth->size.previous != needed->previous ||
          growth->size.integer != needed->integer ||
          growth->size.log < needed->log || !currentblocks(part, growth)) {
        __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
        return -1;
      }
      growpart(L, table, part, growth, key, value);
    }
    else notehashindex(part, arrayindex);
    if (ttisshrstring(key)) invalidatemethod(table, tsvalue(key));
    luaC_barrierback(L, obj2gco(table), key);
  }
  luaC_barrierback(L, obj2gco(table), value);
  __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
  return 1;
}

static void growinthash (lua_State *L, LuaHashPart *part, LuaIntHash **map,
                         uint64_t *bucket, LuaIntHash *old,
                         LuaHashGrowth *growth, lua_Unsigned base,
                         unsigned first) {
  LuaIntHash *next = growth->integers;
  uint64_t revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
  int same = first == old->first &&
    (next->size == old->size || luaH_intdirect(old));
  unsigned i;
  next->base = base;
  next->first = first;
  __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
  for (i = 0; i < old->size; ++i) {
    uint64_t word = __atomic_fetch_or(&old->slots[i], LUA_IHASH_SEAL, __ATOMIC_ACQ_REL);
    uint64_t kind = word & LUA_IHASH_KIND;
    const TValue *value = kind == LUA_IHASH_WIDE ? luaH_intpayload(old, &old->slots[i]) : NULL;
    if (value != NULL) luaC_tracevalue(L, value);
    if (same) {
      next->slots[i] = kind == LUA_IHASH_DEAD ? word | LUA_IHASH_SEAL
                                             : word & ~LUA_IHASH_SEAL;
      if (!luaH_intdirect(next)) next->used += kind != 0;
      if (value != NULL)
        setobj(L, luaH_intpayload(next, &next->slots[i]), value);
    }
    else if (kind == LUA_IHASH_VALUE || kind == LUA_IHASH_WIDE)
      putintword(next, word & ~LUA_IHASH_SEAL, value);
  }
  if (bucket == NULL) __atomic_store_n(map, next, __ATOMIC_RELEASE);
  else __atomic_store_n(bucket, intpageaddress(next), __ATOMIC_RELEASE);
  __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
  growth->integers = NULL;
  if (old->size != 0) {
    growth->retirement->nodes = old;
    growth->retirement->node_bytes = intbytes(old);
  }
}

/* Choose a direct directory when the populated span fits a bounded fraction
** of its leaves' backing storage. Compute ranks relative to the signed
** 32-bit key window, which can cross zero in unsigned coordinates. */
static unsigned intdirectorygrowth (const LuaIntHash *root, lua_Integer key,
                                     lua_Unsigned *base, unsigned *flags) {
  unsigned shift = luaH_intpageshift(root);
  lua_Unsigned origin = luaH_intbase(key) - (UINT64_C(1) << 31);
  unsigned rank = cast_uint((luaH_intleafbase(root, key) - origin) >> shift);
  unsigned first = rank, last = rank;
  lua_Unsigned cells = 0;
  unsigned capacity;
  *flags = root->flags & ~LUA_INT_DIRECT_DIRECTORY;
  if (root->size == 0) return 8;
  for (unsigned i = 0; i < root->size; ++i) {
    const LuaIntHash *leaf = luaH_intpageat(root, i);
    if (leaf != NULL) {
      unsigned group = cast_uint((leaf->base - origin) >> shift);
      if (group < first) first = group;
      if (group > last) last = group;
      cells += leaf->size;
    }
  }
  capacity = twoto(luaO_ceillog2(last - first + 1));
  if (capacity <= MAXHSIZE / LUA_INT_PAGE_SIZE &&
      capacity <= cells / 4 &&
      capacity <= 2 * LUA_HASH_SHARDS * cast(lua_Unsigned, root->used + 1)) {
    /* Leave headroom on the side where the new groups are appearing. */
    if (rank == first && last + 1 >= capacity) first = last + 1 - capacity;
    *base = origin + (cast(lua_Unsigned, first) << shift);
    *flags |= LUA_INT_DIRECT_DIRECTORY;
    return capacity;
  }
  capacity = twoto(luaO_ceillog2(2 * (root->used + 1)));
  return capacity < 8 ? 8 : capacity;
}

/* Only installation and page-image replacement take the partition claim.
** Growing the directory moves pointers, leaving old readers and CAS
** writers on the same cell images. */
static int addintleaf (const Table *table, LuaHashPart *part, LuaIntHash **map,
                       LuaIntHash *root,
                       unsigned index, lua_Integer key, unsigned wide,
                       LuaHashGrowth *growth, LuaPartSize *needed) {
  unsigned format = root->flags & LUA_INT_RANGE ? LUA_INT_RANGE : LUA_INT_PAGE;
  int resize = (root->flags & LUA_INT_DIRECT_DIRECTORY) ? index == root->size :
    root->used >= root->size - root->size / 4;
  unsigned hint = !resize && format == LUA_INT_RANGE ?
    luaH_intstridehint(luaH_hashdir(table->node)->intbase, key) : 0;
  lua_Unsigned base = luaH_intbase(key);
  unsigned flags = format | wide;
  unsigned capacity = resize ? intdirectorygrowth(root, key, &base, &flags) :
    intleafcapacity(hint);
  LuaIntHash *next;
  uint64_t revision;
  if (growth == NULL || (next = growth->integers) == NULL ||
      next->size != capacity || next->flags != flags) {
    if (needed != NULL)
      *needed = (LuaPartSize){0, 0, LUA_PART_KEEP_HASH, 0, capacity, flags, 0};
    return -1;
  }
  revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
  __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
  if (resize) {
    unsigned i;
    next->base = base;
    next->used = root->used;
    for (i = 0; i < root->size; ++i) {
      LuaIntHash *page = luaH_intpageat(root, i);
      if (page != NULL) {
        LuaIntHash *entry;
        unsigned target = luaH_intpagebucket(next, page->base, &entry);
        lua_assert(target < next->size && entry == NULL);
        next->slots[target] = intpageaddress(page);
      }
    }
    __atomic_store_n(map, next, __ATOMIC_RELEASE);
    if (root->size != 0) {
      growth->retirement->nodes = root;
      growth->retirement->node_bytes = intbytes(root);
    }
  }
  else {
    next->base = luaH_intleafbase(root, key);
    if (format == LUA_INT_PAGE)
      next->first = intpagefirst(NULL, key, capacity);
    else if (hint != 0)
      next->first = hint;
    __atomic_store_n(&root->slots[index], intpageaddress(next), __ATOMIC_RELEASE);
    ++root->used;
  }
  growth->integers = NULL;
  __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
  return 1;
}

/* Nearby ranks can extend a direct window. A colliding rank or a distant
** key needs the ordinary probe layout to keep allocation bounded. */
l_sinline unsigned grownintfirst (const LuaIntHash *hash, lua_Integer key,
                                  unsigned capacity) {
  unsigned rank = luaH_intrank(key);
  unsigned offset = rank - hash->first;
  unsigned growth = capacity - hash->size;
  if (offset >= hash->size && offset < capacity) return hash->first;
  /* Reserve the added slots on the side where the window is growing. */
  if (rank < hash->first && hash->first - rank <= growth)
    return hash->first > growth ? hash->first - growth : 0;
  return LUA_IHASH_PROBED;
}

static int writeinthash (lua_State *L, Table *table, LuaHashPart *part,
                         LuaIntHash **map,
                         const TValue *key, TValue *value, int raw,
                         LuaHashGrowth *growth, LuaPartSize *needed) {
  lua_Integer integer = ivalue(key);
  uint64_t packed = luaH_intword(integer, value);
  for (;;) {
    LuaIntHash *root = *map, *hash = root;
    uint64_t *bucket = NULL;
    uint64_t word, revision;
    if (root->flags & LUA_INT_DIRECTORY) {
      unsigned index = 0;
      hash = NULL;
      if (root->size != 0)
        index = luaH_intdirbucket(root, integer, &hash);
      if (hash == NULL) {
        if (!raw && table->metatable != NULL) return 0;
        if (ttisnil(value)) return 1;
        if (addintleaf(table, part, map, root, index, integer,
                       packed != 0 ? 0 : LUA_INT_WIDE, growth, needed) < 0)
          return -1;
        continue;
      }
      bucket = &root->slots[index];
    }
    uint64_t *slot = luaH_intprobe(hash, integer, &word);
    uint64_t kind = word & LUA_IHASH_KIND;
    int present = kind == LUA_IHASH_VALUE || kind == LUA_IHASH_WIDE;
    unsigned flags = hash->flags | ((packed == 0 && !ttisnil(value)) ? LUA_INT_WIDE : 0);
    int expand;
    if (!present) {
      if (!raw && table->metatable != NULL) return 0;
      if (ttisnil(value)) return 1;
    }
    expand = slot == NULL || (kind == 0 && fullinthash(hash));
    if (expand || flags != hash->flags) {
      unsigned capacity = expand ? (hash->size != 0 ? hash->size * 2 : 8) : hash->size;
      unsigned first = hash->first;
      if (growth == NULL || growth->integers == NULL || growth->integers->size != capacity ||
          growth->integers->flags != flags) {
        if (needed != NULL)
          *needed = (LuaPartSize){0, 0, LUA_PART_KEEP_HASH, 0, capacity, flags, 0};
        return -1;
      }
      if (expand) {
        if (hash->flags & LUA_INT_PAGE) first = intpagefirst(hash, integer, capacity);
        else if (hash->flags & LUA_INT_RANGE) first = LUA_IHASH_PROBED;
        else if (luaH_intdirect(hash)) first = grownintfirst(hash, integer, capacity);
        else if (hash->size == 0 && luaH_sparseshift(integer) != 0)
          first = luaH_intrank(integer) & ~(capacity - 1);
      }
      growinthash(L, part, map, bucket, hash, growth,
                   bucket != NULL ? hash->base : luaH_intbase(integer), first);
      continue;
    }
    if (kind != LUA_IHASH_WIDE && (packed != 0 || ttisnil(value))) {
      uint64_t replacement = packed != 0 ? packed : LUA_IHASH_SEAL |
        LUA_IHASH_DEAD | cast(uint32_t, integer);
      if (!__atomic_compare_exchange_n(slot, &word, replacement, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        continue;
      countintinsert(hash, kind);
      return 1;
    }
    if (kind == 0 || kind == LUA_IHASH_DEAD) {
      uint64_t reserved = LUA_IHASH_SEAL | LUA_IHASH_DEAD | cast(uint32_t, integer);
      if (!__atomic_compare_exchange_n(slot, &word, reserved, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        continue;
      countintinsert(hash, kind);
    }
    /* The partition version covers the wide tag/payload and its index word.
    ** Compact readers see either the old scalar or the final wide value. */
    revision = __atomic_load_n(&part->version, __ATOMIC_RELAXED);
    __atomic_store_n(&part->version, revision + 1, __ATOMIC_RELEASE);
    {
      TValue *target = luaH_intpayload(hash, slot);
      uint64_t replacement = packed != 0 ? packed : cast(uint32_t, integer) |
        (ttisnil(value) ? LUA_IHASH_DEAD | LUA_IHASH_SEAL : LUA_IHASH_WIDE);
      luaC_prewrite(L, target, value);
      if (packed != 0) __atomic_store_n(&target->tt_, LUA_VNIL, __ATOMIC_RELEASE);
      else setobj2t(L, target, value);
      __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
      luaC_barrierback(L, obj2gco(table), value);
    }
    __atomic_store_n(&part->version, revision + 2, __ATOMIC_RELEASE);
    return 1;
  }
}

static int writepart (lua_State *L, Table *table, LuaHashPart *part,
                      const TValue *key, TValue *value, int raw,
                      LuaHashGrowth *growth, LuaPartSize *needed) {
  if (ttisinteger(key) && luaH_intcandidate(ivalue(key))) {
    LuaIntHash **map = intmap(table, part, ivalue(key));
    if (map != NULL && *map != NULL)
      return writeinthash(L, table, part, map, key, value, raw, growth, needed);
  }
  return writepartplain(L, table, part, key, value, raw, growth, needed);
}

static LuaHashPart *keypart (Table *table, const TValue *key) {
  LuaHashDirectory *directory = luaH_hashdir(
    __atomic_load_n(&table->node, __ATOMIC_ACQUIRE));
  unsigned index;
  if (directory == NULL) return NULL;
  if (keyinarray(table, key)) return NULL;
  if (ttisfloat(key)) {
    lua_Integer integer;
    if (luaV_flttointeger(fltvalue(key), &integer, F2Ieq) &&
        ikeyinarray(table, integer))
      return NULL;
  }
  index = hashpart(directory, key);
  return index != 0 ? luaH_part(directory, index) : NULL;
}

static int partassignment (lua_State *L, Table *table, LuaHashPart *part,
                           const TValue *key, TValue *value, int raw) {
  LuaHashGrowth growth;
  LuaPartSize needed;
  int result = writepart(L, table, part, key, value, raw, NULL, &needed);
  while (result < 0) {
    preparegrowth(L, part, &growth, needed);
    result = writepart(L, table, part, key, value, raw, &growth, &needed);
    finishgrowth(L, &growth);
  }
  return result;
}

static int __attribute__((noinline)) sharedpartset (
    lua_State *L, Table *table, LuaHashPart *part, const TValue *key,
    TValue *value, int raw, uint64_t layout, LuaHashPart **blocked,
    LuaHashGrowth *growth, LuaPartSize *needed) {
  TValue normalized;
  lua_Integer integer;
  int result;
  if ((layout & 1) || part == NULL || needsstringkey(key)) return 0;
  if (ttisfloat(key)) {
    if (luai_numisnan(fltvalue(key))) return 0;
    if (luaV_flttointeger(fltvalue(key), &integer, F2Ieq)) {
      setivalue(&normalized, integer);
      key = &normalized;
    }
  }
  result = luaH_claimpart(L, table, part, layout);
  if (result <= 0) {
    if (result < 0 && blocked != NULL) *blocked = part;
    return 0;
  }
  /* A concurrent append may have supplied the slot before we acquired the
  ** shape lock. Its mutations now belong to the element writer protocol. */
  if (ttisinteger(key) &&
      !luaH_isrefdir(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE))) {
    unsigned index = partarrayindex(ivalue(key));
    if (luaH_partcontains(part->array, index)) {
      luaH_releasepart(L, table, part);
      return 0;
    }
  }
  result = writepart(L, table, part, key, value, raw, growth, needed);
  luaH_releasepart(L, table, part);
  if (result < 0 && blocked != NULL) *blocked = part;
  return result;
}

static LuaHashDirectory *referencedirectory (Table *table) {
  Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  return luaH_isrefdir(image) ? luaH_hashdir(image) : NULL;
}

static unsigned referencelane (lua_State *L) {
  LuaExecution *execution = luaQ_current();
  if (execution != NULL && execution->scheduler != NULL &&
      execution->allocation_cache != NULL) {
    LuaScheduledTask *task = execution->context;
    return 1 + cast_uint(task->slot - task->scheduler->slots) % LUA_ARRAY_SHARDS;
  }
  return distributedpart(cast(uintptr_t, L) >> 6);
}

/* A reference transaction owns the same state under either admission.
** Arbitrary table mutations, weak tables and stopped GC use layout ownership. */
static int beginreferences (lua_State *L, Table *table, LuaHashPart *part,
                             LuaObjectScope *scope) {
  for (;;) {
    uint64_t layout;
    int claimed;
    if (!luaH_sharedwriteallowed(L, table)) break;
    if (luaH_waitlayout(L, table)) continue;
    layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    if (layout & 1) break;
    claimed = luaH_claimpart(L, table, part, layout);
    if (claimed > 0) return 1;
    if (claimed == 0) break;
    luaH_waitpart(L, part);
  }
  luaA_begin(L, obj2gco(table), scope);
  return 0;
}

static void endreferences (lua_State *L, Table *table, LuaHashPart *part,
                            LuaObjectScope *scope, int partition) {
  if (partition) luaH_releasepart(L, table, part);
  else luaA_end(L, scope);
}

l_sinline ReferenceSlot referenceslot (LuaHashPart *part, unsigned rank,
                                        int key) {
  unsigned index = rank - 1;
  Value *block = luaH_partslot(part->array, &index);
  return (ReferenceSlot){block, index, rank, key};
}

/* The free list lives in the registry. Even on a hit, read its current
** link under the same claim that protects the replacement. */
l_sinline __attribute__((always_inline)) int fillreference (
    lua_State *L, Table *table, LuaHashPart *part, ReferenceSlot slot,
    const TValue *value) {
  if (part->reffree != 0) {
    lua_assert(part->reffree == slot.rank);
    lua_assert(*arraytag(slot.block, slot.index) == LUA_VNUMINT);
    part->reffree = cast_uint(arrayval(slot.block, slot.index)->i);
  }
  else part->refend = slot.rank;
  writepartvalue(L, table, part, slot.block, slot.index, value);
  return slot.key;
}

/* Return zero when the caller must prepare more storage without the claim.
** Released slots keep their next local index in the table's integer cell. */
l_sinline __attribute__((always_inline)) int assignreference (
    lua_State *L, Table *table, LuaHashPart *part, unsigned lane,
    const TValue *value, LuaHashGrowth *growth, LuaPartSize *needed) {
  unsigned rank = part->reffree != 0 ? part->reffree : part->refend + 1;
  lua_Integer key = luaH_indexfrompart(lane, rank);
  unsigned capacity = luaH_partcapacity(part->array);
  if (key > INT_MAX || key > MAXASIZE) return -1;
  if (rank > capacity) {
    if (needed == NULL) return 0;
    unsigned next = capacity == 0 ? 4 : capacity * 2;
    *needed = (LuaPartSize){next, capacity, LUA_PART_KEEP_HASH, 0, 0, 0, 0};
    if (growth == NULL || growth->size.array != next || !currentblocks(part, growth))
      return 0;
    publishpartblocks(table, part, growth);
  }
  return fillreference(L, table, part, referenceslot(part, rank, cast_int(key)),
                       value);
}

int luaH_ref (lua_State *L, Table *table, TValue *value) {
  LuaHashDirectory *dir = referencedirectory(table);
  LuaHashGrowth growth;
  LuaHashPart *part;
  LuaPartSize needed;
  LuaObjectScope scope;
  unsigned lane;
  int result, partition;
  if (dir == NULL) return 0;
  luaA_sharevalue(L, value);
  lane = L == mainthread(G(L)) ? LUA_MAIN_REFS : referencelane(L);
  part = luaH_part(dir, lane);
  partition = beginreferences(L, table, part, &scope);
  result = assignreference(L, table, part, lane, value, NULL, &needed);
  endreferences(L, table, part, &scope, partition);
  while (result == 0) {
    preparegrowth(L, part, &growth, needed);
    partition = beginreferences(L, table, part, &scope);
    result = assignreference(L, table, part, lane, value, &growth, &needed);
    endreferences(L, table, part, &scope, partition);
    finishgrowth(L, &growth);
  }
  if (result < 0) luaG_runerror(L, "too many registry references");
  return result;
}

l_sinline void freereference (lua_State *L, Table *table, LuaHashPart *part,
                              ReferenceSlot slot) {
  TValue link;
  setivalue(&link, part->reffree);
  writepartvalue(L, table, part, slot.block, slot.index, &link);
  part->reffree = slot.rank;
}

/* The directory is fixed and no array location has been borrowed yet.
** Both kinds of reservation can check the current layout after closing
** admission, before reading the free list or resolving a block. */
l_sinline int referenceallowed (lua_State *L, Table *table) {
  return luaA_lockowner(&table->access) == NULL &&
         luaH_sharedwriteallowed(L, table) &&
         !(__atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE) & 1);
}

l_sinline int tryreferencepart (lua_State *L, Table *table,
                                LuaHashDirectory *dir, LuaHashPart *part,
                                LuaPartNotice *notice) {
  if (!luaH_tryclosepart(part)) return 0;
  if ((part != luaH_part(dir, LUA_MAIN_REFS) || !luaH_mainrefs(G(L))) &&
      referenceallowed(L, table)) return 1;
  luaH_openpart(table, part, notice);
  return 0;
}

/* The storage ticket retains the directory and its blocks. A reference
** occupies one partition cell. Validate the same versions as readslot,
** leaving holes, conversions and any concurrent edits to the full lookup. */
int luaH_readref (lua_State *L, lua_Integer key, TValue *value) {
  global_State *g = G(L);
  LuaRegistryReference *hint = luaH_refhint(L);
  uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
  Table *table;
  TValue registry;
  LuaHashDirectory *dir;
  LuaHashPart *part;
  unsigned index;
  uint64_t layout, revision, blocks;
  Value *block;
  if (binding & 1) return 0;
  if (!luaA_tryregistry(g, &registry) || !ttistable(&registry)) return 0;
  table = hvalue(&registry);
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  index = partarrayindex(key);
  if ((layout & 1) || index == 0 || (dir = referencedirectory(table)) == NULL)
    return 0;
  part = luaH_part(dir, integerpart(key));
  revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
  if (revision & 1) return 0;
  blocks = __atomic_load_n(&part->block_version, __ATOMIC_ACQUIRE);
  index--;
  block = luaH_partslot(__atomic_load_n(&part->array, __ATOMIC_ACQUIRE), &index);
  if (block == NULL || luaH_partinteger(block)) return 0;
  luaH_readvalue(g, arrayval(block, index), arraytag(block, index), value, 0);
  if (!samepartversion(table, layout, part, revision) || isempty(value)) return 0;
  if (hint != NULL &&
      __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE) == binding)
    *hint = (LuaRegistryReference){key, binding, layout, blocks, table, part,
                                   arrayval(block, index), arraytag(block, index)};
  return 1;
}

/* The SC main stack claim precedes both owner observations. A conflicting
** ordinary writer checks that claim after acquiring its own gate. */
l_sinline int mainreference (lua_State *L, Table *table, LuaHashPart *part) {
  lua_assert(luaH_mainrefs(G(L)));
  return !(__atomic_load_n(&part->gate, __ATOMIC_SEQ_CST) & LUA_HASH_WRITING) &&
         referenceallowed(L, table);
}

int luaH_tryref (lua_State *L, Table *table, const TValue *value,
                  LuaPartNotice *notice) {
  LuaHashDirectory *dir = referencedirectory(table);
  unsigned offer, lane;
  LuaHashPart *part;
  int result;
  if (dir == NULL) return 0;
  /* Threads have no sharing word and never live in a task nursery.
  ** Their registry edges still use the ordinary write barriers. */
  if (iscollectable(value) && !ttisthread(value) &&
      (!published(value) || luaC_taskobject(gcvalue(value)))) return 0;
  if (L == mainthread(G(L))) {
    ReferenceSlot *hint = mainhint(dir);
    part = luaH_part(dir, LUA_MAIN_REFS);
    if (!mainreference(L, table, part)) return 0;
    if (l_likely(part->reffree && part->reffree == hint->rank))
      return fillreference(L, table, part, *hint, value);
    result = assignreference(L, table, part, LUA_MAIN_REFS, value, NULL, NULL);
    return result > 0 ? result : 0;
  }
  offer = cast_uint((__atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED) &
                     LUA_GATE_OFFER_MASK) >> LUA_GATE_OFFER_SHIFT);
  lane = offer != 0 ? 1 + (offer - 1) % (LUA_HASH_PARTS - 1) : referencelane(L);
  part = luaH_part(dir, lane);
  if (!tryreferencepart(L, table, dir, part, notice)) return 0;
  result = assignreference(L, table, part, lane, value, NULL, NULL);
  luaH_openpart(table, part, notice);
  return result > 0 ? result : 0;
}

int luaH_tryunref (lua_State *L, Table *table, int ref, LuaPartNotice *notice) {
  LuaHashDirectory *dir = referencedirectory(table);
  LuaHashPart *part;
  unsigned rank;
  if (dir == NULL) return 0;
  if (ref <= LUA_RIDX_LAST || (rank = partarrayindex(ref)) == 0) return 1;
  part = luaH_part(dir, integerpart(ref));
  if (L == mainthread(G(L)) && part == luaH_part(dir, LUA_MAIN_REFS)) {
    if (!mainreference(L, table, part)) return 0;
    if (rank <= part->refend) {
      ReferenceSlot *hint = mainhint(dir);
      if (l_unlikely(hint->rank != rank))
        *hint = referenceslot(part, rank, ref);
      freereference(L, table, part, *hint);
    }
    return 1;
  }
  if (!tryreferencepart(L, table, dir, part, notice)) return 0;
  if (rank <= part->refend)
    freereference(L, table, part, referenceslot(part, rank, ref));
  luaH_openpart(table, part, notice);
  return 1;
}

int luaH_unref (lua_State *L, Table *table, int ref) {
  LuaHashDirectory *dir = referencedirectory(table);
  LuaObjectScope scope;
  LuaHashPart *part;
  unsigned rank;
  int partition;
  if (dir == NULL) return 0;
  if (ref <= LUA_RIDX_LAST || (rank = partarrayindex(ref)) == 0) return 1;
  part = luaH_part(dir, integerpart(ref));
  partition = beginreferences(L, table, part, &scope);
  if (rank <= part->refend)
    freereference(L, table, part, referenceslot(part, rank, ref));
  endreferences(L, table, part, &scope, partition);
  return 1;
}

l_sinline uint64_t sharedlayout (lua_State *L, Table *table,
                                 const TValue *key) {
  return luaH_sharedwriteallowed(L, table) && published(key)
    ? __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE) : 1;
}

typedef struct LuaTableWriteRetry {
  LuaTableWriter *writer;
  LuaHashPart *part;
  LuaPartSize needed;
} LuaTableWriteRetry;

l_sinline LuaTableWriter *claimslot (lua_State *L, Table *table, Value *payload,
                                    uint64_t layout, LuaTableWriteRetry *retry) {
  LuaTableWriter *writer = luaH_claimwriter(L, table, payload, layout);
  if (writer == NULL && retry != NULL) {
    LuaTableWriter *row = luaH_writer(G(L), payload);
    if (luaA_lockowner(&row->access) == table)
      retry->writer = row;
  }
  return writer;
}

static int __attribute__((noinline)) sharedrecordset (lua_State *L, Table *table,
    TString *name, unsigned field, const TValue *value, int raw,
    LuaTableWriteRetry *retry) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  uintptr_t image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
  LuaTableWriter *writer;
  uintptr_t *tags;
  Value *payload;
  lu_byte oldtag, newtag;
  int assigned = 0;
  if (!(image & LUA_RECORD_TAGS) || luaH_recordbacking(image) != NULL) return 0;
  payload = luaH_inlinerecordvalues(table) + field;
  if ((layout & 1) || !luaH_sharedwriteallowed(L, table)) return 0;
  if (!published(value) &&
      ((!raw && table->metatable != NULL) || !ttistable(value) ||
       !luaA_tryshareleaf(L, hvalue(value))))
    return 0;
  writer = claimslot(L, table, payload, layout, retry);
  if (writer == NULL) return 0;
  /* A successful claim pins the sampled address. Other fields can still
  ** change their tag bytes through the same word. */
  tags = &table->arraydata;
  oldtag = luaH_recordtag(__atomic_load_n(tags, __ATOMIC_ACQUIRE), field);
  newtag = ttisnil(value) ? LUA_VEMPTY : rawtt(value);
  if (!luaH_recordinline(oldtag) &&
      (!tagisempty(oldtag) || raw || table->metatable == NULL)) {
    if (tagisempty(oldtag) && ttisnil(value)) assigned = 1;
    else if (oldtag == newtag || luaH_beginsplit(table, writer, payload, layout)) {
      luaH_recordstore(L, table, payload, tags, field, oldtag, value);
      invalidatemethod(table, name);
      assigned = 1;
    }
  }
  luaH_releasewriter(L, table, writer);
  return assigned;
}

/* The prefix address is retained by the storage epoch. The element writer
** validates its layout and excludes tag changes before the payload store. */
l_sinline int setflatint (lua_State *L, Table *table, const LuaTableSlot *slot,
                           const TValue *value, uint64_t layout,
                           LuaTableWriteRetry *retry) {
  LuaTableWriter *writer;
  int assigned;
  if (__atomic_load_n(slot->tag, __ATOMIC_ACQUIRE) != LUA_VNUMINT) return -1;
  writer = claimslot(L, table, slot->payload, layout, retry);
  if (writer == NULL) return 0;
  assigned = *slot->tag == LUA_VNUMINT;
  if (assigned) luaH_elementstore(L, table, slot->payload, slot->tag, value);
  luaH_releasewriter(L, table, writer);
  return assigned ? 1 : -1;
}

/* Deletions hold a row so a metatable transition can seal all absent slots
** before allowing more deletions. Raw writes can also fill a sealed slot. */
static int __attribute__((noinline)) storearraypresence (
    lua_State *L, Table *table, const LuaTableSlot *slot, const TValue *value,
    int raw, uint64_t layout, LuaTableWriteRetry *retry) {
  Value *cell = slot->payload;
  LuaTableWriter *writer = claimslot(L, table, cell, layout, retry);
  lua_Integer old;
  int assigned = 0;
  if (writer == NULL) return 0;
  old = luaH_partintload(cell);
  if (old != LUA_PART_FROZEN &&
      (raw || luaH_arrayintpresent(old) || table->metatable == NULL)) {
    storearrayinteger(table, cell, value);
    assigned = 1;
  }
  luaH_releasewriter(L, table, writer);
  return assigned;
}

l_sinline int replacearrayinteger (lua_State *L, Table *table,
    const LuaTableSlot *slot, const TValue *value, int raw, uint64_t layout,
    LuaTableWriteRetry *retry) {
  if (!ttisnil(value)) {
    if (!luaH_arrayintfits(value) || !luaH_samelayout(table, layout)) return 0;
    if (luaH_casarrayinteger(slot->payload, ivalue(value))) return 1;
  }
  return storearraypresence(L, table, slot, value, raw, layout, retry);
}

/* Packed array values have no separately published tag or GC edge. Resolve
** the cell directly and use the same layout check and CAS as a mixed write. */
static int __attribute__((noinline)) trypositiveinteger (
    lua_State *L, Table *table, unsigned index, lua_Integer value) {
  uint64_t layout;
  Value *array, *cell;
  if (!luaH_sharedwriteallowed(L, table)) return 0;
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (layout & 1) return 0;
  array = luaH_readarray(table);
  if (index <= luaH_arraycapacity(array)) {
    if (!(layout & LUA_TABLE_INTEGER_ARRAY)) return 0;
    cell = luaH_integercell(array, index - 1);
  }
  else cell = packedpartcell(table, index);
  return cell != NULL && luaH_samelayout(table, layout) && luaH_casarrayinteger(cell, value);
}

l_sinline int virginarray (Table *table, uint64_t sequence) {
  return __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE) == sequence &&
    __atomic_load_n(&table->asize, __ATOMIC_ACQUIRE) == 0 &&
    __atomic_load_n(&table->node, __ATOMIC_ACQUIRE) == &luaH_dummynode &&
    __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL &&
    !(gettableflags(table) & (LUA_TABLE_DIRECT_INDEX | LUA_TABLE_STRING_RANGES));
}

/* Build the first array image while its layout is reserved. The loop has
** only scalar writes, and taking a cached backing block cannot park. */
static unsigned fillfirstindices (lua_State *L, Table *table, unsigned count,
                                   int shared) {
  enum { size = LUA_SHARED_INTEGER_ARRAY_MIN };
  size_t bytes = luaH_arraybytes(size);
  int task = !shared && luaC_tasktable(table);
  int reservation;
  Value *backing, *array;
  unsigned i;
  if (task && !luaC_tasktableeligible(L, bytes)) return 0;
  backing = luaM_trycachedbytes(L, bytes);
  if (backing == NULL) return 0;
  reservation = luaA_tryscan(L, obj2gco(table));
  if (reservation == 0 || !virginarray(table, 1) || !luaH_strongaccess(L, table)) {
    if (reservation != 0) luaA_endscan(L, obj2gco(table), reservation);
    luaM_free_(L, backing, bytes);
    return 0;
  }
  array = backing + size;
  if (count > size) count = size;
  luaA_mutabletable(L, table);
  if (task) luaC_taskbacking(L, table, bytes);
  arraycapacity(array) = size;
  luaH_setarrayhint(array, count);
  if (shared) {
    for (i = 0; i < size; i++)
      luaH_integercell(array, i)->i = i < count ? cast(lua_Integer, i + 1)
                                                 : LUA_PART_EMPTY;
    memset(arraytag(array, 0), LUA_VEMPTY, size);
    __atomic_fetch_or(&table->sequence, LUA_TABLE_INTEGER_ARRAY, __ATOMIC_RELAXED);
  }
  else {
    for (i = 0; i < count; i++) arrayval(array, i)->i = cast(lua_Integer, i + 1);
    memset(arraytag(array, 0), LUA_VNUMINT, count);
    memset(arraytag(array, count), LUA_VEMPTY, size - count);
  }
  __atomic_store_n(&table->arraydata, cast(uintptr_t, array), __ATOMIC_RELEASE);
  __atomic_store_n(&table->asize, size, __ATOMIC_RELEASE);
  if (task) luaC_taskresize(L, table, cast(l_mem, bytes));
  luaA_endscan(L, obj2gco(table), reservation);
  return count;
}

/* Reuse one packed block while installing an admitted prefix. A layout
** owner drains the batch before moving cells or installing a metatable.
** If the block cannot be admitted, scalar CAS still orders each store
** against freezing and sealing. */
unsigned luaH_fillindices (lua_State *L, Table *table, lua_Integer key,
                            unsigned count) {
  uintptr_t sharing = __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE);
  unsigned i, first;
  LuaArrayBorrow block;
  if (!luaH_sharedwriteallowed(L, table)) return 0;
  if (key == 1 && virginarray(table, 0)) {
    uintptr_t owner = luaA_resolveowner(sharing);
    if (owner == LUA_OBJECT_SHARED || owner == cast(uintptr_t, L))
      return fillfirstindices(L, table, count, owner == LUA_OBJECT_SHARED);
  }
  if (sharing == cast(uintptr_t, L)) {
    Value *array;
    unsigned index = arrayindex(key);
    if (index == 0 || index > table->asize || table->metatable != NULL ||
        (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1))
      return 0;
    array = luaH_array(table);
    if (count > table->asize - index + 1) count = table->asize - index + 1;
    for (i = 0; i < count; i++) {
      unsigned slot = index - 1 + i;
      lu_byte tag = *arraytag(array, slot);
      if (tag != LUA_VNUMINT && !tagisempty(tag)) break;
      __atomic_store_n(&arrayval(array, slot)->i, key + i, __ATOMIC_RELEASE);
      if (tag != LUA_VNUMINT)
        __atomic_store_n(arraytag(array, slot), LUA_VNUMINT, __ATOMIC_RELEASE);
    }
    return i;
  }
  if (sharing != LUA_OBJECT_SHARED || !luaH_borrowarray(table, key, &block) ||
      __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL)
    return 0;
  first = cast_uint(key) - block.index;
  lua_assert(first < block.size);
  if (count > block.size - first) count = block.size - first;
  if (count >= LUA_TABLE_FILL_BATCH / 2) {
    LuaTableWriter *writer = luaH_claimwriter(L, table, block.first, block.layout);
    if (writer != NULL) {
      lua_assert(__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL);
      if (block.transposed) {
        for (i = 0; i < count; i++) {
          Value *cell = block.first - luaH_stripeoffset(first + i);
          __atomic_store_n(&cell->i, key + i, __ATOMIC_RELEASE);
        }
      }
      else {
        Value *cell = block.first - first;
        for (i = 0; i < count; i++)
          __atomic_store_n(&(cell - i)->i, key + i, __ATOMIC_RELEASE);
      }
      luaH_releasewriter(L, table, writer);
      return count;
    }
  }
  for (i = 0; i < count; i++) {
    unsigned offset = first + i;
    Value *cell = block.first - (block.transposed ? luaH_stripeoffset(offset) : offset);
    if (!luaH_samelayout(table, block.layout) || !luaH_casarrayinteger(cell, key + i))
      break;
  }
  return i;
}

/* A successful insert publishes both identity and value at once. Closing
** the old image or adding a metatable seals its absent slots before the new
** layout becomes visible. */
l_sinline int trysetintleaf (Table *table, LuaIntHash *hash, lua_Integer key,
                              uint64_t replacement, uint64_t layout) {
  uint64_t word;
  uint64_t *slot = luaH_intprobe(hash, key, &word);
  uint64_t kind = word & LUA_IHASH_KIND;
  if (slot == NULL || (word & LUA_IHASH_SEAL) ||
      (kind != LUA_IHASH_VALUE && (kind != 0 || fullinthash(hash) ||
        __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL)) ||
      !luaH_samelayout(table, layout) ||
      !__atomic_compare_exchange_n(slot, &word, replacement, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return 0;
  countintinsert(hash, kind);
  return 1;
}

l_sinline int trysetinthash (Table *table, LuaIntHash **map, lua_Integer key,
                             const TValue *value, uint64_t layout) {
  uint64_t replacement = luaH_intword(key, value);
  LuaIntHash *hash;
  lua_assert(luaH_intcandidate(key));
  if (replacement == 0) return 0;
  hash = __atomic_load_n(map, __ATOMIC_ACQUIRE);
  if (hash == NULL || (hash = luaH_intleaf(hash, key)) == NULL) return 0;
  return trysetintleaf(table, hash, key, replacement, layout);
}

l_sinline int atomichashname (TString *name) {
  return name->shrlen < 2 || getstr(name)[0] != '_' || getstr(name)[1] != '_';
}

/* The stack is admitted throughout this transaction. A trace already in
** progress uses the usual deletion barrier before publication. If tracing
** starts here, its arm rendezvous still owes this stack's acknowledgement,
** so shading after the compare precedes the first payload scan. */
static void __attribute__((noinline)) finishpublishedhash (
    lua_State *L, Table *table, TString *name, GCObject *object, uint64_t old) {
  lu_byte tag = cast_byte(old & LUA_HASH_CELL_TAG);
  if (luaC_tracing(L)) {
    if (tag & BIT_ISCOLLECTABLE)
      luaC_traceobject(L, cast(GCObject *, cast(uintptr_t, luaH_hashcellbody(old) << 3)));
    luaC_traceobject(L, obj2gco(name));
  }
  if (tag == LUA_VEMPTY) luaC_syncbarrier(L, obj2gco(table), obj2gco(name));
  if (object != NULL) luaC_syncbarrier(L, obj2gco(table), object);
}

/* A populated compact cell, an ordinary scalar or published table, and
** an inactive marker need neither graph promotion nor the generic barrier. */
l_sinline int __attribute__((always_inline)) replacepublishedhash (
    lua_State *L, Table *table, LuaHashCell *cell, TString *name,
    const TValue *value, uint64_t replacement, uint64_t layout) {
  global_State *g = G(L);
  GCObject *object = NULL;
  uint64_t old;
  unsigned attempt;
  if (iscollectable(value)) {
    Table *referent;
    if (!ttistable(value)) return 0;
    referent = hvalue(value);
    if (luaA_tableowner(referent) != LUA_OBJECT_SHARED)
      return 0;
    object = obj2gco(referent);
  }
  old = __atomic_load_n(&cell->word, __ATOMIC_ACQUIRE);
  for (attempt = 0; attempt < 16; ++attempt) {
    uint64_t epoch = old & LUA_HASH_CELL_EPOCH;
    lu_byte tag = cast_byte(old & LUA_HASH_CELL_TAG);
    if (tag == 0 || epoch == LUA_HASH_CELL_EPOCH ||
        (tag == LUA_VEMPTY && luaH_hashcellbody(old) != name->hash) ||
        !luaH_samelayout(table, layout) || luaC_tracing(L))
      return 0;
    if ((old & ~LUA_HASH_CELL_EPOCH) == replacement) return 1;
    if (luaH_replacehashcell(cell, &old, epoch | replacement)) {
      if (luaC_tracing(L) ||
          (luaC_kind(g) == KGC_GENMINOR &&
           ((object != NULL && !isold(object)) ||
            (tag == LUA_VEMPTY && !isold(obj2gco(name))))))
        finishpublishedhash(L, table, name, object, old);
      return 1;
    }
    if ((old & LUA_HASH_CELL_EPOCH) == epoch)
      luaSC_writeconflict(L, cell);
  }
  return 0;
}

/* Publish through a slot checked against the current hash image. */
l_sinline LUA_ARM_INLINE int storeshortcell (lua_State *L, Table *table, Node *nodes, Node *node,
                              TString *name, const TValue *value,
                              uint64_t replacement, uint64_t layout) {
  LuaHashCell *cell = luaH_hashcell(nodes, node);
  unsigned attempt;
  if (!(layout & LUA_TABLE_SPLIT_VALUES) && !luaH_offeratomic(table, layout))
    return 0;
  layout |= LUA_TABLE_SPLIT_VALUES;
  if (ttislngstring(value) && luaC_taskstring(gcvalue(value))) return 0;
  if (!published(value) &&
      (!ttistable(value) || !luaA_tryshareleaf(L, hvalue(value)))) return 0;
  for (attempt = 0; attempt < 16; ++attempt) {
    uint64_t old = __atomic_load_n(&cell->word, __ATOMIC_ACQUIRE);
    uint64_t epoch = old & LUA_HASH_CELL_EPOCH;
    lu_byte tag = cast_byte(old & LUA_HASH_CELL_TAG);
    int tracing = luaC_tracing(L);
    GCObject *edge = NULL;
    if (tracing) {
      if (tag & BIT_ISCOLLECTABLE)
        edge = cast(GCObject *, cast(uintptr_t, luaH_hashcellbody(old) << 3));
      else if (tag == 0 && (__atomic_load_n(&node->u.tt_, __ATOMIC_ACQUIRE) &
                             BIT_ISCOLLECTABLE))
        edge = __atomic_load_n(&node->u.value_.gc, __ATOMIC_ACQUIRE);
    }
    if (!luaH_samelayout(table, layout)) return 0;
    if (epoch == LUA_HASH_CELL_EPOCH ||
        (tag == LUA_VEMPTY && luaH_hashcellbody(old) != name->hash)) return 0;
    if ((old & ~LUA_HASH_CELL_EPOCH) == replacement) return 1;
    if (tracing) {
      if (edge != NULL) luaC_traceobject(L, edge);
      luaC_traceobject(L, obj2gco(name));
      luaC_tracevalue(L, value);
    }
    if (luaH_replacehashcell(cell, &old, epoch | replacement)) {
      if (tag == LUA_VEMPTY)
        luaC_objbarrierback(L, obj2gco(table), obj2gco(name));
      luaC_barrierback(L, obj2gco(table), value);
      return 1;
    }
    if ((old & LUA_HASH_CELL_EPOCH) == epoch)
      luaSC_writeconflict(L, cell);
  }
  return 0;
}

/* The value changes either before the layout owner invalidates this
** cell, or fails its comparison. In particular, a retired short key never
** needs a separate publication of its value tag and its cursor identity. */
luaAT_entry(static __attribute__((noinline)), int, trysetshorthash,
    (lua_State *L, Table *table, Node *nodes, TString *name, const TValue *value,
     uint64_t replacement), (L, table, nodes, name, value, replacement)) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  unsigned count, index, step;
  if ((layout & 1) || !luaH_sharedwriteallowed(L, table) ||
      __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&table->node, __ATOMIC_ACQUIRE) != nodes)
    return 0;
  count = luaH_nodesize(nodes);
  if (count == 0) return 0;
  index = lmod(name->hash, count);
  for (step = 0; step < count; step++) {
    Node *node = nodes + index;
    lu_byte keytag = __atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE);
    int next;
    if (keytag == ctb(LUA_VSHRSTR) &&
        __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE) == obj2gco(name)) {
      return storeshortcell(L, table, nodes, node, name, value, replacement,
                             layout);
    }
    next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    if (next == 0 || !luaH_samelayout(table, layout)) return 0;
    index += cast_uint(next);
    if (index >= count) return 0;
  }
  return 0;
}

/* Keep the shared snapshot's frame out of ordinary private assignments. */
static int __attribute__((noinline)) sharedarrayhashset (lua_State *L, Table *table,
                       const TValue *key, TValue *value, int raw,
                       LuaTableWriteRetry *retry) {
  LuaTableSlot slot;
  LuaTableWriter *writer;
  Node *node;
  lu_byte oldtag;
  uint64_t layout = sharedlayout(L, table, key);
  int publish, revive;
  if (layout & 1) return 0;
  publish = !published(value);
  if (publish && !ttistable(value)) return 0;
  if (ttisinteger(key)) {
    lua_Integer integer = ivalue(key);
    if (luaH_intcandidate(integer)) {
      Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
      LuaHashDirectory *directory = luaH_hashdir(image);
      if (directory != NULL && !luaH_isrefdir(image) &&
          luaH_intkey(directory->intbase, integer)) {
        unsigned index = intkeypart(directory, integer);
        LuaHashPart *part = luaH_part(directory, index);
        if (publish) return 0;
        if (trysetinthash(table, &directory->integers[index - 1], integer,
                          value, layout)) return 1;
        return sharedpartset(L, table, part, key, value, raw, layout,
                             retry != NULL ? &retry->part : NULL, NULL,
                             retry != NULL ? &retry->needed : NULL);
      }
    }
    slot.payload = NULL;
    slot.node = NULL;
    slot.part = NULL;
    slot.intword = 0;
    if (locateprefix(table, integer, layout, &slot)) {
      if (layout & LUA_TABLE_INTEGER_ARRAY)
        return replacearrayinteger(L, table, &slot, value, raw, layout, retry);
      if (ttisinteger(value)) {
        int result = setflatint(L, table, &slot, value, layout, retry);
        if (result >= 0) return result;
      }
    }
    else if (!findhashslot(table, key, LUA_VNUMINT, layout, &slot, 1)) return 0;
  }
  else if (!locateslot(table, key, rawtt(key), layout, &slot, 1)) return 0;
  if ((layout & LUA_TABLE_INTEGER_ARRAY) && slot.part == NULL &&
      slot.node == NULL && slot.payload != NULL)
    return replacearrayinteger(L, table, &slot, value, raw, layout, retry);
  if (slot.part != NULL) {
    if (slot.payload == NULL ||
        luaH_isrefdir(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE))) {
      if (publish) return 0;  /* growth may need transitive promotion */
      /* Prepare storage before taking the partition claim. Publication
      ** rechecks the current directory. */
      if (slot.payload == NULL && ttisinteger(key) && !ttisnil(value) &&
          (raw || __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL)) {
        unsigned index = partarrayindex(ivalue(key));
        const LuaPartArray *array = __atomic_load_n(&slot.part->array, __ATOMIC_ACQUIRE);
        if (index != 0 && index <= slot.part->array_reserved &&
            !luaH_partcontains(array, index) && luaH_samelayout(table, layout)) {
          if (retry == NULL) return 0;
          retry->part = slot.part;
          retry->needed = arrayblocksize(slot.part, array, index, value);
          return -1;
        }
      }
      return sharedpartset(L, table, slot.part, key, value, raw, layout,
                         retry != NULL ? &retry->part : NULL, NULL,
                         retry != NULL ? &retry->needed : NULL);
    }
    if (slot.tag == NULL)
      return replacearrayinteger(L, table, &slot, value, raw, layout, retry);
  }
  if (slot.payload == NULL) return 0;
  node = slot.node;
  if (node != NULL && slot.part == NULL && (slot.nodes->u.hashflags & LUA_HASH_CELLS)) {
    lu_byte keytag = __atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE);
    if (keytag == ctb(LUA_VSHRSTR) || keytag == LUA_TDEADSTR) return 0;
  }
  writer = claimslot(L, table, slot.payload, layout, retry);
  if (writer == NULL) return 0;
  /* Revalidate a retired key under the row claim. A missing value can still
  ** invoke __newindex under ordered metatable ownership. */
  oldtag = *slot.tag;
  revive = node != NULL && keyisdead(node);
  if ((!raw && tagisempty(oldtag) && table->metatable != NULL) ||
      (revive && !reusableshortkey(node, key)) ||
      (publish && !luaA_tryshareleaf(L, hvalue(value))) ||
      (oldtag != rawtt(value) && (slot.part == NULL || !tagisempty(oldtag)) &&
       !luaH_beginsplit(table, writer, slot.payload, layout))) {
    luaH_releasewriter(L, table, writer);
    return 0;
  }
  /* Cached pointer keys and light function bindings validate this row
  ** even when replacement does not change the tag or table layout. */
  if (oldtag == rawtt(value) && slot.part == NULL &&
      (ttislightuserdata(key) || (node != NULL && tagislcf(oldtag))))
    luaH_beginrow(writer, slot.payload);
  if (l_unlikely(revive)) {
    if (ttisnil(value)) {
      luaH_releasewriter(L, table, writer);
      return 1;
    }
    lua_assert(tagisempty(oldtag));
    luaC_barrierback(L, obj2gco(table), key);
    __atomic_store_n(&node->u.key_tt, ctb(LUA_VSHRSTR), __ATOMIC_RELEASE);
  }
  if (node != NULL) {
    luaC_tracevalue(L, key);
    if (luaC_tracing(L) && keyiscollectable(node))
      luaC_traceobject(L, gckey(node));
  }
  if (slot.part == NULL && node == NULL)
    luaH_invalidaterowrun(table, cast_uint(luaH_array(table) - 1 - slot.payload),
                          oldtag);
  luaH_elementstore(L, table, slot.payload, slot.tag, value);
  if (slot.part != NULL) {
    unsigned delta = cast_uint(tagisempty(oldtag)) - cast_uint(ttisnil(value));
    if (!ttisnil(value) && !luaH_arrayintfits(value))
      __atomic_store_n(&slot.part->general_array, 1, __ATOMIC_RELAXED);
    if (delta != 0) __atomic_fetch_add(slot.occupied, delta, __ATOMIC_RELAXED);
  }
  else if (node == NULL && iscollectable(value))
    luaH_dirtyarray(table, cast_uint(luaH_array(table) - 1 - slot.payload), value);
  if (node != NULL) {
    /* The row protects the value and tombstone publication. Leave the
    ** key bits and collision chain in place for an existing next cursor. */
    if (keyisshrstr(node)) {
      TString *name = keystrval(node);
      invalidatemethod(table, name);
      if (ttisnil(value)) {
        __atomic_store_n(&node->u.value_.bits, name->hash, __ATOMIC_RELEASE);
        __atomic_store_n(&node->u.key_tt, LUA_TDEADSTR, __ATOMIC_RELEASE);
      }
    }
    else if (ttisnil(value) && keyiscollectable(node)) setdeadkey(node);
  }
  luaH_releasewriter(L, table, writer);
  return 1;
}

static int __attribute__((noinline)) sharedwideset (lua_State *L, Table *table,
    LuaRecordField *slot, const TValue *value, int raw, LuaTableWriteRetry *retry) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  uint64_t stamp;
  lu_byte tag;
  int tracing;
  LuaTableWriter *writer = NULL;
  GCObject *displaced = NULL;
  int assigned;
  if ((layout & 1) || !luaH_sharedwriteallowed(L, table) || ttisnil(value)) return 0;
  if (!published(value) &&
      ((!raw && table->metatable != NULL) || !ttistable(value) ||
       !luaA_tryshareleaf(L, hvalue(value)))) return 0;
  /* Task-private strings must be published by the rooted path before the
  ** new field is visible to another execution. */
  if (ttislngstring(value) && luaC_taskstring(gcvalue(value))) return 0;
  tracing = luaC_tracing(L);
  if (tracing) {
    LuaRecordField old;
    writer = claimslot(L, table, &slot->payload, layout, retry);
    if (writer == NULL) return 0;
    /* An admission from before trace arming may still finish an unclaimed
    ** write. Validate its tag and payload together before following an edge. */
    if (!luaH_tryloadwide(slot, &old)) {
      luaH_releasewriter(L, table, writer);
      return 0;
    }
    stamp = old.stamp;
    if (cast_byte(stamp) & BIT_ISCOLLECTABLE) displaced = old.payload.gc;
  }
  else stamp = __atomic_load_n(&slot->stamp, __ATOMIC_ACQUIRE);
  tag = cast_byte(stamp);
  assigned = 0;
  if (!(stamp & LUA_RECORD_BUSY) && !tagisempty(tag) &&
      tag != LUA_RECORD_WIDE_FROZEN) {
    if (tracing) {
      luaC_tracepointer(L, displaced);
      luaC_tracevalue(L, value);
    }
    assigned = luaH_replacewide(slot, stamp, rawtt(value), val_(value).bits);
    if (assigned && iscollectable(value)) {
      if (ttistable(value)) sharedbarrier(L, table, gcvalue(value));
      else luaC_objbarrier(L, table, gcvalue(value));
    }
  }
  if (writer != NULL) luaH_releasewriter(L, table, writer);
  return assigned;
}

luaAT_entry(static __attribute__((noinline)), int, sharedset,
    (lua_State *L, Table *table, const TValue *key, TValue *value, int raw,
     LuaTableWriteRetry *retry), (L, table, key, value, raw, retry)) {
  if (ttisshrstring(key)) {
    TString *name = tsvalue(key);
    Node *nodes;
    LuaRecordShape keys;
    /* Finalizer registrations serialize or validate against layout changes. */
    if (name->extra == luaS_methodname(TM_GC)) return 0;
    nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    keys = luaH_recordshape(nodes);
    if (keys != 0) {
      unsigned field = luaH_recordindex(keys, name);
      uintptr_t image;
      lu_byte kind;
      if (field >= luaH_recordcount(keys)) return 0;
      image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
      kind = (image & LUA_RECORD_TAGS)
        ? luaH_recordtag(luaH_recordtags(image), field) : LUA_VABSTKEY;
      /* A packed field's CAS orders it against the freeze of its inline
      ** word. Updating a present scalar changes neither membership nor edges. */
      if (luaH_recordinline(kind)) {
        Value *payload = luaH_inlinerecordvalues(table) + field;
        uint64_t next = kind == LUA_RECORD_FLOAT ? luaH_packfloatrecord(value)
                                                : luaH_packrecord(value);
        uint64_t old = __atomic_load_n(&payload->bits, __ATOMIC_ACQUIRE);
        if (next == LUA_RECORD_FROZEN || tagisempty(rawtt(value)) ||
            old == LUA_RECORD_FROZEN || luaH_inlinerecordempty(kind, old) ||
            (gettableflags(table) & (LUA_TABLE_DIRECT_INDEX | LUA_TABLE_STRING_RANGES)) ||
            !__atomic_compare_exchange_n(&payload->bits, &old, next, 0,
                                         __ATOMIC_RELEASE, __ATOMIC_RELAXED))
          return 0;
        invalidatemethod(table, name);
        return 1;
      }
      /* The storage epoch retains this image. Conversion freezes each
      ** wide field's stamp before retiring the backing, so its CAS can
      ** validate the original slot without a second layout lookup. */
      if (kind == LUA_RECORD_WIDE) {
        LuaRecordStorage *backing = luaH_recordbacking(image);
        if (backing == NULL ||
            !sharedwideset(L, table, &backing->fields[field], value, raw, retry))
          return 0;
        invalidatemethod(table, name);
        return 1;
      }
      return sharedrecordset(L, table, name, field, value, raw, retry);
    }
    if (atomichashname(name) && luaH_hashdir(nodes) == NULL &&
        __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL) {
      uint64_t replacement = luaH_packhash(value, name->hash);
      if (nodes->u.hashflags & LUA_HASH_CELLS)
        return replacement != 0 &&
          trysetshorthash(L, table, nodes, name, value, replacement);
      if (replacement != 0 && !luaC_tracing(L) && published(value)) return 0;
    }
  }
  else if (ttislngstring(key) && tsslen(tsvalue(key)) == 4 &&
           memcmp(getstr(tsvalue(key)), "__gc", 4) == 0) return 0;
  return sharedarrayhashset(L, table, key, value, raw, retry);
}

static int __attribute__((noinline)) assignpackedrecord (lua_State *L,
    Table *table, unsigned index, lu_byte kind, const TValue *value, int raw) {
  Value *payload = luaH_inlinerecordvalues(table) + index;
  uint64_t old = __atomic_load_n(&payload->bits, __ATOMIC_ACQUIRE);
  uint64_t next;
  lua_assert(old != LUA_RECORD_FROZEN);
  if (luaH_inlinerecordempty(kind, old)) {
    if (!raw && table->metatable != NULL) return 0;
    if (ttisnil(value)) return 1;  /* preserve a never-present field */
  }
  next = kind == LUA_RECORD_FLOAT ? luaH_packfloatrecord(value)
                                  : luaH_packrecord(value);
  if (next != LUA_RECORD_FROZEN) {
    __atomic_store_n(&payload->bits, next, __ATOMIC_RELEASE);
  }
  else {
    LuaRecordStorage *backing = luaH_recordbacking(table->arraydata);
    int install = backing == NULL;
    if (install) {
      unsigned i, fields = luaH_recordcount(luaH_recordshape(table->node));
      backing = luaM_new(L, LuaRecordStorage);
      backing->tags = table->arraydata;  /* allocation can clear weak entries */
      for (i = 0; i < fields; i++) {
        lu_byte tag = luaH_recordtag(backing->tags, i);
        if (!luaH_recordinline(tag)) {
          LuaRecordField *slot = &backing->fields[i];
          slot->payload.bits = !tagisempty(tag)
            ? luaH_inlinerecordvalues(table)[i].bits : 0;
          slot->stamp = tag;
          luaH_setrecordtag(&backing->tags, i, LUA_RECORD_WIDE);
        }
      }
    }
    /* Writers of other packed fields keep their inline addresses. A writer
    ** retaining this address must see the freeze before using the new tag. */
    __atomic_exchange_n(&payload->bits, LUA_RECORD_FROZEN, __ATOMIC_ACQ_REL);
    backing->fields[index].payload = val_(value);
    backing->fields[index].stamp = rawtt(value);
    luaH_setrecordtag(&backing->tags, index, LUA_RECORD_WIDE);
    if (install)
      __atomic_store_n(&table->arraydata, cast(uintptr_t, backing) |
                       LUA_RECORD_TAGS | LUA_RECORD_BACKING, __ATOMIC_RELEASE);
  }
  return 1;
}

/* Under the table's mutation boundary, shade the displaced edge
** here. The common assignment barrier shades the incoming value before
** reopening the layout to the concurrent marker. */
l_sinline int storeownedrecord (lua_State *L, Table *table, Value *payload,
                                 uintptr_t *tags, unsigned index, TValue *value,
                                 int raw, int tracing) {
  lu_byte tag = luaH_recordtag(*tags, index);
  if (tagisempty(tag) && !raw && table->metatable != NULL) return 0;
  if (tracing && (tag & BIT_ISCOLLECTABLE))
    luaC_traceobject(L, payload->gc);
  if (ttisnil(value)) {
    if (tag != LUA_VABSTKEY) luaH_setrecordtag(tags, index, LUA_VEMPTY);
  }
  else {
    luaO_storevalue(payload, val_(value));
    luaH_setrecordtag(tags, index, rawtt(value));
  }
  return 1;
}

l_sinline unsigned recordwriteindex (LuaRecordShape keys, const TValue *key) {
  if (ttisshrstring(key)) return luaH_recordindex(keys, tsvalue(key));
  if (ttislngstring(key)) return recordlongindex(keys, tsvalue(key));
  return luaH_recordcount(keys);
}

l_sinline int ignorerecordmiss (Table *table, const TValue *key,
                                 const TValue *value, int raw) {
  return ttisnil(value) && (raw || table->metatable == NULL) &&
         !ttisnil(key) && !(ttisfloat(key) && luai_numisnan(fltvalue(key)));
}

l_sinline int assignrecord (lua_State *L, Table *table, LuaRecordShape keys,
                             const TValue *key, TValue *value, int raw) {
  unsigned index = recordwriteindex(keys, key);
  uintptr_t image;
  LuaRecordStorage *backing;
  lu_byte tag;
  if (index == luaH_recordcount(keys)) return ignorerecordmiss(table, key, value, raw);
  image = table->arraydata;
  backing = luaH_recordbacking(image);
  tag = luaH_recordtag(luaH_recordtags(image), index);
  if (luaH_recordinline(tag))
    return assignpackedrecord(L, table, index, tag, value, raw);
  if (tag == LUA_RECORD_WIDE) {
    LuaRecordField *slot = &backing->fields[index];
    LuaRecordField old;
    lu_byte oldtag = cast_byte(__atomic_load_n(&slot->stamp, __ATOMIC_ACQUIRE));
    if (tagisempty(oldtag) && !raw && table->metatable != NULL) return 0;
    if (oldtag == LUA_VABSTKEY && ttisnil(value)) return 1;
    old = luaH_exchangewide(slot,
        ttisnil(value) ? LUA_VEMPTY : rawtt(value),
        ttisnil(value) ? 0 : val_(value).bits);
    if (cast_byte(old.stamp) & BIT_ISCOLLECTABLE)
      luaC_tracepointer(L, old.payload.gc);
    return 1;
  }
  return storeownedrecord(L, table, luaH_inlinerecordvalues(table) + index,
                          &table->arraydata, index, value, raw, luaC_tracing(L));
}

/* Neither an integer nor an interned key changes the receiver's nursery
** flags. Both edges can use the same validated state without a safepoint. */
l_sinline int retaintaskentry (lua_State *L, Table *table, uint64_t state,
                              const TValue *key, const TValue *value) {
  lua_assert(luaC_tasktablestate(table, state));
  lua_assert(ttisshrstring(key) || ttisinteger(key));
  return (!iscollectable(key) || luaC_retainedname(L, gcvalue(key)) ||
          luaC_trytaskedge(L, table, state, gcvalue(key))) &&
         (!iscollectable(value) || luaC_trytaskedge(L, table, state, gcvalue(value)));
}

/* Success with a new short-string key. The caller must retain both
** edges unless it already did so before entering the store. */
enum { PRIVATE_NEW_NAME = 2 };

l_sinline int privatefield (lua_State *L, Table *table, const TValue *key,
                           TValue *value, int raw, int tracing, int retained) {
  Node *nodes = table->node;
  TString *name = tsvalue(key);
  Node *position = luaH_shortposition(nodes, name);
  /* An unused main position with no chain proves absence. A deleted
  ** entry can still link to a live key and needs the full lookup. */
  if (nodes != &luaH_dummynode && keyisnil(position) &&
      gnext(position) == 0 && (raw || table->metatable == NULL)) {
    if (ttisnil(value)) return 1;
    fillnode(nodes, position, key, value, name->hash);
    return PRIVATE_NEW_NAME;
  }
  const TValue *slot = luaH_shortslot(position, name);
  /* The receiver is private. A validated absence of __newindex
  ** lets the owner insert without acquiring the shared metatable. */
  if (isempty(slot) && !raw && table->metatable != NULL &&
      !luaH_absentmethod(L, table->metatable, TM_NEWINDEX)) return 0;
  if (isabstkey(slot)) {
    if (ttisnil(value)) return 1;
    if (!insertat(L, table->node, key, value, position, name->hash)) return 0;
    return PRIVATE_NEW_NAME;
  }
  /* Replacing a value leaves its key in place. Deletion removes both. */
  if (tracing) {
    if (ttisnil(value)) luaC_traceobject(L, obj2gco(name));
    luaC_tracevalue(L, slot);
  }
  if (!retained && isempty(slot) && !ttisnil(value))
    luaC_barrierback(L, obj2gco(table), key);
  setnodevalue(NULL, nodefromval(slot), value);
  return 1;
}

l_sinline int privatestoreslot (lua_State *L, Table *table, const TValue *key,
                               TValue *value, int raw, int tracing,
                               int retained) {
  Node *nodes = table->node;
  LuaRecordShape keys = luaH_recordshape(nodes);
  LuaHashDirectory *directory;
  unsigned index;
  int result;
  if (keys != 0) {
    index = recordwriteindex(keys, key);
    if (index == luaH_recordcount(keys)) return ignorerecordmiss(table, key, value, raw);
    return storeownedrecord(L, table, luaH_inlinerecordvalues(table) + index,
                            &table->arraydata, index, value, raw, tracing);
  }
  index = keyinarray(table, key);
  if (index != 0) {
    lu_byte *tag = getArrTag(table, index - 1);
    if (tagisempty(*tag) && !raw && table->metatable != NULL) return 0;
    if (tracing && (*tag & BIT_ISCOLLECTABLE))
      luaC_traceobject(L, getArrVal(table, index - 1)->gc);
    fval2arr(table, index - 1, tag, value);
    return 1;
  }
  directory = luaH_hashdir(nodes);
  if (directory != NULL) {
    if (!luaH_isrefdir(nodes) && ttisinteger(key) &&
        luaH_intkey(directory->intbase, ivalue(key))) {
      unsigned partindex = intkeypart(directory, ivalue(key));
      LuaHashPart *part = luaH_part(directory, partindex);
      LuaIntHash **map = &directory->integers[partindex - 1];
      if (*map != NULL)
        return writeinthash(L, table, part, map, key, value, raw,
                            NULL, NULL) > 0;
    }
    return 0;
  }
  if (ttisshrstring(key))
    return privatefield(L, table, key, value, raw, tracing, retained);
  result = rawpset(L, table, key, value);
  if (result == HOK) return 1;
  if (!raw && table->metatable != NULL) return 0;
  if (result == HNOTFOUND) {
    if (ttisnil(key) || ttisfloat(key) || needsstringkey(key)) return 0;
    if (!ttisnil(value)) {
      if (!insertkey(L, table->node, key, value)) return 0;
      luaC_barrierback(L, obj2gco(table), key);
    }
  }
  else rawfinishset(L, table, key, value, result);
  return 1;
}

/* The current gate is the private graph's only mutator. With no allocation,
** wait or callback, its live operands need no additional native root records.
** The collector only reads strong storage and validates our sequence. */
l_sinline __attribute__((always_inline)) int tryprivatewrite (
    lua_State *L, Table *t, const TValue *key, TValue *value, int raw,
    unsigned index) {
  uint64_t sequence;
  int tracing, done;
  sequence = __atomic_load_n(&t->sequence, __ATOMIC_RELAXED);
  if (sequence & 1) return 0;  /* an enclosing borrowed operation owns it */
  /* Only the owner and a concurrent marker can read these slots. Sweep
  ** reads the stable storage pointers and capacities. A new trace requires
  ** quiescence, and the write completes before reaching a safepoint. */
  tracing = luaC_tracing(L);
  if (tracing) {
    if (!luaH_strongaccess(L, t)) return 0;
    __atomic_store_n(&t->sequence, sequence + 1, __ATOMIC_RELEASE);
  }
  done = key == NULL
    ? storeownedrecord(L, t, luaH_inlinerecordvalues(t) + index,
                       &t->arraydata, index, value, raw, tracing)
    : privatestoreslot(L, t, key, value, raw, tracing, 0);
  if (done) {
    /* A new interned key can introduce only the method it names.
    ** Preserve other known absences if this becomes a shared metatable. */
    if (done == PRIVATE_NEW_NAME && !(gettableflags(t) & LUA_TABLE_STRING_RANGES))
      invalidatemethod(t, tsvalue(key));
    else
      settableflags(t, gettableflags(t) &
                       cast_byte(~(maskflags | LUA_TABLE_STRING_RANGES)));
    if (done == PRIVATE_NEW_NAME) {
      uint64_t state = luaC_tablestate(t);
      if (!luaC_tasktablestate(t, state) ||
          !retaintaskentry(L, t, state, key, value)) {
        luaC_barrierback(L, obj2gco(t), key);
        luaC_barrierback(L, obj2gco(t), value);
      }
    }
    else luaC_barrierback(L, obj2gco(t), value);
  }
  /* Failure has not changed any key, value or image. Restore that version;
  ** the rooted fallback will publish the operation's single committed image. */
  if (tracing)
    __atomic_store_n(&t->sequence, sequence + (done ? LUA_TABLE_VERSION_STEP : 0),
                     __ATOMIC_RELEASE);
  return done != 0;
}

/* The caller retained both edges. Install the first entry while building
** the layout, before publishing its version. A fresh hash has no collisions. */
static int firstnativekey (Table *t, const TValue *key, TValue *value) {
  char *storage = cast_charp(t + 1);
  unsigned count, index;
  _Static_assert(HOST_ARRAY * (sizeof(Value) + 1) + LUA_ARRAY_HEADER_BYTES
                   <= sizeof(Node), "host array fits alongside a hash slot");
  if (t->inline_bytes == HOST_BYTES) count = HOST_ARRAY;
  else if (t->inline_bytes == arraypayload(TASK_ARRAY)) count = TASK_ARRAY;
  else return 0;
  if (!virginarray(t, 0) || t->arraydata != 0) return 0;
  index = ttisinteger(key) ? luaH_indexin(ivalue(key), count) : 0;
  if (index == 0 && t->inline_bytes < nodebytes(1)) return 0;
  __atomic_store_n(&t->sequence, 1, __ATOMIC_RELEASE);
  if (index != 0) {
    Value *slots = initinlinearray(t, count);
    if (count == HOST_ARRAY) {
      Node *node = initnodes(storage + sizeof(Node), 0, 0);
      __atomic_store_n(&t->node, node, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&t->arraydata, cast(uintptr_t, slots), __ATOMIC_RELEASE);
    __atomic_store_n(&t->asize, count, __ATOMIC_RELEASE);
    obj2arr(t, index - 1, value);
  }
  else {
    Node *nodes = initnodes(storage, 1, 0);
    /* A native store supplies only integer and short string keys. */
    unsigned slot = ttisinteger(key) ? hashint(2, ivalue(key), 0)
                                     : lmod(tsvalue(key)->hash, 2);
    fillnode(nodes, nodes + slot, key, value,
             ttisshrstring(key) ? tsvalue(key)->hash : 0);
    __atomic_store_n(&t->node, nodes, __ATOMIC_RELEASE);
  }
  __atomic_store_n(&t->sequence, LUA_TABLE_VERSION_STEP, __ATOMIC_RELEASE);
  return 1;
}

/* A full inline hash can move into the ordinary first host group without
** parking. There is no backing to retire. Reject holes, array candidates
** and keys that could need unbounded string work before reserving a slot.
** With no keys to migrate, any existing array stays in place. */
static int growlocalhash (lua_State *L, Table *t, const TValue *key,
                          TValue *value) {
  Node *old = t->node;
  unsigned count = luaH_nodesize(old);
  size_t bytes = nodebytes(HOST_HASH_LOG);
  if (!L->host_cache || count == 0 || count >= HOST_HASH_GROUP ||
      (ttisinteger(key) && arrayindex(ivalue(key)) != 0) ||
      old->u.hashflags != 0 || separate(t, old)) return 0;
  for (unsigned i = 0; i < count; ++i) {
    Node *node = old + i;
    if (isempty(gval(node)) || (!keyisshrstr(node) &&
        !(keyisinteger(node) && arrayindex(keyival(node)) == 0))) return 0;
  }
  char *storage = luaM_tryhostbytes(L, bytes);
  if (storage == NULL) return 0;
  Table image = {0};
  image.node = initnodes(storage, HOST_HASH_LOG, 0);
  reinserthash(L, t, &image);
  newcheckedkey(&image, key, value);
  uint64_t sequence = __atomic_load_n(&t->sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&t->sequence, sequence + 1, __ATOMIC_RELEASE);
  __atomic_store_n(&t->node, image.node, __ATOMIC_RELEASE);
  __atomic_store_n(&t->sequence, sequence + LUA_TABLE_VERSION_STEP, __ATOMIC_RELEASE);
  return 1;
}

/* A native caller has a short stack claim, a private receiver, and raw
** access or a validated absence of __newindex. Only a task table needs
** its edges retained here. The other receiver is a new nursery object.
** Keep the key kind visible through the store so the usual named write
** bypasses the integer and general key paths. */
l_sinline __attribute__((always_inline)) int localstore (
    lua_State *L, Table *t, uint64_t state, const TValue *key, TValue *value,
    int named) {
  Node *nodes = t->node;
  int record = luaH_recordshape(nodes) != 0;
  lua_assert(named ? ttisshrstring(key) : ttisinteger(key));
  lua_assert(state || (luaC_nurserytable(L, t) && getage(t) == G_NEW));
  if ((gettableflags(t) & LUA_TABLE_DIRECT_INDEX) ||
      (record ? !named : !luaH_smallhash(nodes))) return 0;
  if (state && !retaintaskentry(L, t, state, key, value)) return 0;
  if (nodes == &luaH_dummynode && !ttisnil(value)) {
    if (!firstnativekey(t, key, value)) return 0;
  }
  else {
    int stored = named && !record ? privatefield(L, t, key, value, 1, 0, 1)
                                  : privatestoreslot(L, t, key, value, 1, 0, 1);
    if (!stored && (state || record || !growlocalhash(L, t, key, value))) return 0;
  }
  settableflags(t, gettableflags(t) &
                   cast_byte(~(maskflags | LUA_TABLE_STRING_RANGES)));
  return 1;
}

int luaH_trylocalfield (lua_State *L, Table *t, uint64_t state,
                        TString *name, TValue *value) {
  TValue key;
  lua_assert(strisinterned(name));
  setsvalue(L, &key, name);
  return localstore(L, t, state, &key, value, 1);
}

int luaH_trylocalint (lua_State *L, Table *t, uint64_t state,
                      lua_Integer n, TValue *value) {
  TValue key;
  setivalue(&key, n);
  return localstore(L, t, state, &key, value, 0);
}

l_sinline int firstscalarcandidate (const Table *table, const TValue *key,
                                    const TValue *value) {
  return table->inline_bytes == LUA_TABLE_FIRST_BYTES &&
    ttisinteger(key) && ivalue(key) == 1 && !iscollectable(value);
}

/* Install the first array once. Resizes leave the displaced storage in the
** table, so both old backing pointers and saved layout generations stay valid. */
l_sinline void installfirstscalar (Table *table, const TValue *value) {
  Value *array = luaH_firstarray(table);
  arraycapacity(array) = 1;
  *arrayhint(array) = 1;
  *arrayval(array, 0) = val_(value);
  *arraytag(array, 0) = rawtt(value);
  __atomic_store_n(&table->arraydata, cast(uintptr_t, array), __ATOMIC_RELEASE);
  __atomic_store_n(&table->asize, 1, __ATOMIC_RELEASE);
}

l_sinline int firstscalar (Table *table, const TValue *key, const TValue *value) {
  if (!firstscalarcandidate(table, key, value) || !virginarray(table, 0)) return 0;
  if (ttisnil(value)) return 1;
  __atomic_store_n(&table->sequence, 1, __ATOMIC_RELEASE);
  installfirstscalar(table, value);
  __atomic_store_n(&table->sequence, LUA_TABLE_VERSION_STEP, __ATOMIC_RELEASE);
  return 1;
}

/* First shared stores need only a bounded layout claim. There is no backing
** allocation, outgoing graph or old array image that can require a wait. */
static int __attribute__((noinline)) firstsharedscalar (
    lua_State *L, Table *table, const TValue *value) {
  int reservation, assigned;
  if (!virginarray(table, 0) || !luaH_sharedwriteallowed(L, table)) return 0;
  reservation = luaA_tryscan(L, obj2gco(table));
  if (reservation == 0) return 0;
  assigned = virginarray(table, 1);
  if (assigned && !ttisnil(value)) installfirstscalar(table, value);
  luaA_endscan(L, obj2gco(table), reservation);
  return assigned;
}

luaAT_entry(, int, luaH_tryset,
    (lua_State *L, Table *t, const TValue *key, TValue *value, int raw),
    (L, t, key, value, raw)) {
  uintptr_t sharing = __atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE);
  LuaAllocPage *page = luaA_ownerpage(sharing);
  if (l_unlikely(page != NULL)) {
    if (luaMP_rowowner(page) == L && firstscalar(t, key, value)) return 1;
    sharing = luaA_untagtable(L, t, sharing);
  }
  if (sharing & LUA_OBJECT_SHARED) {
    if (sharing == LUA_OBJECT_SHARED && firstscalarcandidate(t, key, value) &&
        firstsharedscalar(L, t, value)) return 1;
    if (ttisinteger(key) && luaH_arrayintfits(value)) {
      unsigned index = arrayindex(ivalue(key));
      if (index != 0 && trypositiveinteger(L, t, index, ivalue(value))) return 1;
    }
    return sharedset(L, t, key, value, raw, NULL) > 0;
  }
  return sharing == cast(uintptr_t, L) &&
    (tryprivatewrite(L, t, key, value, raw, 0) || firstscalar(t, key, value));
}

/* A lookup is worth repeating once a burst has used the same field twice.
** Only the compiled caller needs this resolution, so ordinary assignments
** keep their original path through the shared setter. */
static int __attribute__((noinline)) resolveloopfield (
    Table *table, const TValue *key, LuaHashBorrow *borrow) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaTableSlot slot = {0};
  TString *name = tsvalue(key);
  if ((layout & (LUA_TABLE_SPLIT_VALUES | 1)) != LUA_TABLE_SPLIT_VALUES ||
      luaH_recordshape(nodes) != 0 || luaH_hashdir(nodes) != NULL ||
      !(nodes->u.hashflags & LUA_HASH_CELLS) || !atomichashname(name) ||
      __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL ||
      !probehash(table, nodes, key, ctb(LUA_VSHRSTR), layout,
                 &slot, NULL, 0, HASH_WRITE) || slot.node == NULL ||
      __atomic_load_n(&slot.node->u.key_tt, __ATOMIC_ACQUIRE) != ctb(LUA_VSHRSTR) ||
      !luaH_samelayout(table, layout))
    return 0;
  borrow->cell = luaH_hashcell(nodes, slot.node);
  borrow->layout = layout;
  return 1;
}

/* Scalar updates can use the packed map before dispatching general
** assignments. Both paths use the same layout and insertion checks. */
l_sinline int setloopcompact (lua_State *L, Table *t, lua_Integer key,
                              const TValue *value, LuaHashBorrow *borrow) {
  uint64_t replacement = luaH_intword(key, value);
  if (replacement == 0 || !luaH_sharedwriteallowed(L, t)) return 0;
  if (borrow->table == t && borrow->name == NULL &&
      borrow->page->base == luaH_intleafbase(borrow->page, key)) {
    /* Page growth seals the old cells. A retained page cannot absorb a
    ** store after it has been replaced, even across a directory resize. */
    if (trysetintleaf(t, borrow->page, key, replacement, borrow->layout))
      return 1;
    borrow->table = NULL;
  }
  uint64_t layout = __atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE);
  Node *image = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *directory = luaH_hashdir(image);
  LuaIntHash *hash;
  if ((layout & 1) || directory == NULL || luaH_isrefdir(image) ||
      !luaH_intkey(directory->intbase, key) ||
      !(__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED)) return 0;
  hash = __atomic_load_n(&directory->integers[intkeypart(directory, key) - 1],
                         __ATOMIC_ACQUIRE);
  if (hash == NULL || (hash = luaH_intleaf(hash, key)) == NULL ||
      !trysetintleaf(t, hash, key, replacement, layout)) return 0;
  /* A small negative page is striped across partitions. A matching page
  ** base proves membership only for the range-partitioned keys. */
  if ((hash->flags & (LUA_INT_PAGE | LUA_INT_RANGE)) &&
      luaH_sparseshift(key) != 0)
    *borrow = (LuaHashBorrow){ .table = t, .page = hash, .layout = layout };
  return 1;
}

int luaH_tryloopset (lua_State *L, Table *t, const TValue *key, TValue *value,
                      LuaHashBorrow *borrow) {
  TString *name;
  if (ttisinteger(key) && luaH_intcandidate(ivalue(key)) &&
      ttisinteger(value) && setloopcompact(L, t, ivalue(key), value, borrow))
    return 1;
  if (!ttisshrstring(key)) return luaH_tryset(L, t, key, value, 0);
  name = tsvalue(key);
  if (borrow->table == t && borrow->name == name) {
    uint64_t word = luaH_packhash(value, name->hash);
    if (word != 0 && !(gettableflags(t) &
                      (LUA_TABLE_DIRECT_INDEX | LUA_TABLE_STRING_RANGES)) &&
        !luaW_stopped(&G(L)->world) &&
        (borrow->cell != NULL || resolveloopfield(t, key, borrow))) {
      if (replacepublishedhash(L, t, borrow->cell, name, value, word,
                               borrow->layout))
        return 1;
      borrow->cell = NULL;
    }
  }
  else if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) == LUA_OBJECT_SHARED) {
    /* A record has no hash cell to borrow. The setter checks the live
    ** layout again, including a concurrent conversion to a hash table. */
    if (luaH_recordshape(__atomic_load_n(&t->node, __ATOMIC_ACQUIRE)) != 0)
      return sharedset(L, t, key, value, 0, NULL) > 0;
    *borrow = (LuaHashBorrow){ .table = t, .name = name };
  }
  return luaH_tryset(L, t, key, value, 0);
}

static int readsequence (lua_State *L, Table *table, uint64_t *sequence);

/* Retain the directory for this layout, but resolve the live page on each
** span miss. Page replacement seals the old slots before copying them. */
uint64_t *luaH_borrowintegers (Table *table, lua_Integer key,
                                LuaIntegerBorrow *borrow) {
  uint64_t layout;
  LuaHashDirectory *directory;
  LuaIntHash *leaf;
  unsigned lane;
  if (borrow->table == table && luaH_samelayout(table, borrow->layout)) {
    directory = borrow->directory;
    layout = borrow->layout;
  }
  else {
    layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    Node *image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    directory = luaH_hashdir(image);
    if ((layout & 1) || directory == NULL || luaH_isrefdir(image) ||
        __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED)
      return NULL;
  }
  if (!luaH_intkey(directory->intbase, key)) return NULL;
  lane = directory->intbase & LUA_INTBASE_RANGE ? rangepart(key) :
         luaH_inthashpart(key);
  leaf = __atomic_load_n(&directory->integers[lane - 1], __ATOMIC_ACQUIRE);
  if (leaf != NULL) leaf = luaH_intleaf(leaf, key);
  if (leaf != NULL && luaH_intdirect(leaf)) {
    unsigned first, shift, width;
    if (leaf->flags & LUA_INT_RANGE) {
      first = leaf->first >> LUA_INT_HINT_RESIDUE_SHIFT;
      shift = luaH_intstride(leaf->first);
      width = LUA_INT_RANGE_SIZE;
    }
    else if ((leaf->flags & LUA_INT_PAGE) && luaH_sparseshift(key) != 0) {
      first = leaf->first;
      shift = 0;
      width = LUA_INT_PAGE_SIZE;
    }
    else return NULL;
    lua_assert(first < width);
    lua_Unsigned extent = cast(lua_Unsigned, leaf->size) << shift;
    if (extent > width - first) extent = width - first;
    LuaIntegerBorrow span = {table, directory, leaf->slots, leaf->base + first,
                              layout, cast_uint(extent), (1u << shift) - 1,
                              shift, lane};
    uint64_t *slot = luaH_intborrowcell(&span, table, key);
    if (slot == NULL) return NULL;
    *borrow = span;
    return slot;
  }
  return NULL;
}

LuaHashPart *luaH_claimintegers (lua_State *L, const LuaIntegerBorrow *borrow) {
  LuaHashPart *part = luaH_part(borrow->directory, borrow->partition);
  LuaPartNotice notice = {0};
  if (luaH_tryclaimpart(L, borrow->table, part, borrow->layout, &notice))
    return part;
  if (notice.flags != 0) luaH_notifypart(L, &notice);
  return NULL;
}

/* A replacement map seals each old slot before publication. An unsealed
** scalar was present when its word was read, even if another slot in this
** partition is changing. Wide values still need revision validation. */
l_sinline int readcompactinteger (Table *t, lua_Integer key, TValue *res,
                                  uint64_t sequence) {
  Node *image = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *directory = luaH_hashdir(image);
  unsigned partition;
  uint64_t word;
  LuaIntHash *hash;
  if (directory == NULL || luaH_isrefdir(image) ||
      !luaH_intkey(directory->intbase, key)) return 0;
  partition = intkeypart(directory, key);
  hash = __atomic_load_n(&directory->integers[partition - 1], __ATOMIC_ACQUIRE);
  if (hash == NULL) return 0;
  hash = luaH_intleaf(hash, key);
  if (hash == NULL) return 0;
  luaH_intprobe(hash, key, &word);
  if ((word & (LUA_IHASH_KIND | LUA_IHASH_SEAL)) != LUA_IHASH_VALUE ||
      !luaH_samelayout(t, sequence)) return 0;
  setivalue(res, luaH_intvalueof(word));
  return 1;
}

/* Reuse the address only. An independent load still sees writes from
** another execution, and a layout change falls back to normal indexing. */
int luaH_tryloopget (lua_State *L, Table *t, const TValue *key, TValue *result,
                     const LuaHashBorrow *borrow) {
  uint64_t word;
  lu_byte tag;
  if (ttisinteger(key) && luaH_intcandidate(ivalue(key)))
    return readsequence(L, t, &word) &&
      readcompactinteger(t, ivalue(key), result, word);
  if (borrow->table != t || !ttisshrstring(key) ||
      borrow->name != tsvalue(key) || borrow->cell == NULL)
    return 0;
  word = __atomic_load_n(&borrow->cell->word, __ATOMIC_ACQUIRE);
  tag = cast_byte(word & LUA_HASH_CELL_TAG);
  if (tag == 0 || !luaH_strongaccess(L, t) ||
      !luaH_samelayout(t, borrow->layout))
    return 0;
  if (tag == LUA_VEMPTY) setnilvalue(result);
  else {
    luaH_unpackhash(word, result);
    luaC_tracevalue(L, result);
  }
  return 1;
}

luaAT_entry(, int, luaH_trysetrecord,
    (lua_State *L, Table *t, TString *key, unsigned index, TValue *value),
    (L, t, key, index, value)) {
  LuaRecordShape keys;
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L))
    return 0;
  keys = luaH_recordshape(t->node);
  /* A hook can replace the constructor's receiver. Its live layout must
  ** confirm the field name at the selected slot before the direct store. */
  if (keys == 0 || index >= luaH_recordcount(keys) ||
      luaH_recordname(keys, index) != key) return 0;
  return tryprivatewrite(L, t, NULL, value, 0, index);
}

/* Prepare a segmented tail while the existing packed prefix is still open.
** The new page and directory have no managed references. The installation
** only moves the small prefix, if it is not already striped. */
static int __attribute__((noinline)) installarraytail (
    lua_State *L, Table *table, unsigned prefix, lua_Integer key,
    lua_Integer value) {
  const size_t bytes = hashdirbytes(0);
  const unsigned reserved = MAX_ARRAY_RESERVE / LUA_ARRAY_SHARDS;
  LuaHashDirectory *directory = luaM_realloc_(L, NULL, 0, bytes);
  LuaTableRetirement *retirement = NULL;
  Value *stripe = NULL, *block;
  LuaObjectScope scope;
  unsigned parts = 0, offset;
  int installed = 0, failed = 0;
  if (directory == NULL) luaM_error(L);
  directory->intbase = 0;
  for (; parts < LUA_ARRAY_SHARDS; ++parts) {
    LuaHashPart *part = luaH_part(directory, parts + 1);
    part->nodes = cast(Node *, &luaH_dummynode);
    directory->integers[parts] = NULL;
    if (!initpartition(part, reserved, 0, 0)) goto failed;
  }
  if (!reservearraykey(L, directory, key, 0)) goto failed;
  offset = partarrayindex(key) - 1;
  block = luaH_partslot(luaH_part(directory, integerpart(key))->array, &offset);
  arrayval(block, offset)->i = value;
  if (prefix < LUA_ARRAY_STRIPE) {
    stripe = resizearray(L, table, 0, LUA_ARRAY_STRIPE, 1);
    if (stripe == NULL) goto failed;
    retirement = luaM_realloc_(L, NULL, 0, sizeof(*retirement));
    if (retirement == NULL) goto failed;
  }

  /* A competing writer may already have installed the tail while we
  ** allocated. Discard its losing image without closing the live layout. */
  if (__atomic_load_n(&table->node, __ATOMIC_ACQUIRE) != &luaH_dummynode)
    goto discard;
  luaA_begin(L, obj2gco(table), &scope);
  if (table->node == &luaH_dummynode && table->asize == prefix &&
      luaH_integerarray(table) && table->metatable == NULL &&
      !(gettableflags(table) & (LUA_TABLE_DIRECT_INDEX | LUA_TABLE_STRING_RANGES))) {
    if (stripe != NULL) {
      Value *old = luaH_array(table);
      growintegerarray(table, old, prefix, stripe, LUA_ARRAY_STRIPE, 1);
      __atomic_store_n(&table->arraydata, cast(uintptr_t, stripe), __ATOMIC_RELEASE);
      __atomic_store_n(&table->asize, LUA_ARRAY_STRIPE, __ATOMIC_RELEASE);
      stripe = NULL;
      if (separate(table, old - prefix)) {
        retirement->array = old - prefix;
        retirement->array_bytes = luaH_arraybytes(prefix);
        retirement->nodes = NULL;
        retirement->node_bytes = 0;
        luaHS_publish(L, retirement, 0);
        retirement = NULL;
      }
    }
    __atomic_store_n(&table->node,
      cast(Node *, cast(uintptr_t, directory) | LUA_HASH_DIRECTORY_TAG),
      __ATOMIC_RELEASE);
    installed = 1;
  }
  luaA_end(L, &scope);
  if (installed) {
    if (retirement != NULL) luaM_free(L, retirement);
    return 1;
  }
  goto discard;

 failed:
  failed = 1;
 discard:
  if (retirement != NULL) luaM_free(L, retirement);
  if (stripe != NULL)
    luaM_freemem(L, stripe - LUA_ARRAY_STRIPE, luaH_arraybytes(LUA_ARRAY_STRIPE));
  destroyparts(directory, parts);
  while (parts != 0)
    discardarrayreserve(L, luaH_part(directory, parts--)->array);
  luaM_freemem(L, directory, bytes);
  if (failed) luaM_error(L);
  return 0;
}

/* The receiver and arguments are rooted and already published. Each retry
** discards its old storage view before a possible wait or stack relocation. */
int luaH_setshared (lua_State *L, Table *table, const TValue *key,
                     TValue *value, int raw) {
  for (;;) {
    LuaTableWriteRetry retry = {0};
    int result;
    uint64_t sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    if (luaH_waitlayout(L, table)) continue;
    result = sharedset(L, table, key, value, raw, &retry);
    if (result > 0) return 1;
    if (result < 0) {
      LuaHashGrowth growth;
      LuaHashPart *part = retry.part;
      retry.part = NULL;
      preparegrowth(L, part, &growth, retry.needed);
      result = sharedpartset(L, table, part, key, value, raw,
                             sharedlayout(L, table, key), &retry.part,
                             &growth, &retry.needed);
      finishgrowth(L, &growth);
      if (result > 0) return 1;
      if (result < 0) continue;  /* another writer changed the needed capacity */
    }
    if (retry.part != NULL) luaH_waitpart(L, retry.part);
    else if (retry.writer != NULL) luaH_waitwriters(L, table, retry.writer);
    else {
      if ((sequence & (LUA_TABLE_INTEGER_ARRAY | 1)) == LUA_TABLE_INTEGER_ARRAY &&
          ttisinteger(key) && luaH_arrayintfits(value) &&
          ivalue(key) > LUA_ARRAY_STRIPE && ivalue(key) <= MAX_ARRAY_RESERVE &&
          luaH_sharedwriteallowed(L, table) &&
          __atomic_load_n(&table->node, __ATOMIC_ACQUIRE) == &luaH_dummynode &&
          __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL) {
        unsigned prefix = __atomic_load_n(&table->asize, __ATOMIC_ACQUIRE);
        if (prefix != 0 && prefix <= LUA_ARRAY_STRIPE &&
            luaH_samelayout(table, sequence) &&
            installarraytail(L, table, prefix, ivalue(key), ivalue(value)))
          return 1;
      }
      if (luaH_waitlayout(L, table)) continue;
      if (luaH_samelayout(table, sequence))
        return 0;
    }
  }
}

/* An interned key can name at most one method. Other string forms can
** still be normalized by the store, so invalidate those conservatively. */
static void invalidatekey (Table *t, const TValue *key) {
  if (ttisshrstring(key)) invalidatemethod(t, tsvalue(key));
  else invalidateTMcache(t);
}

/* The ordinary no-metatable insertion needs no second ownership or lookup. */
int luaH_assignowned (lua_State *L, Table *t, const TValue *key, TValue *value,
                       int raw) {
  int hres;
  LuaHashPart *part;
  LuaRecordShape keys;
  if (gettableflags(t) & LUA_TABLE_DIRECT_INDEX)
    luaA_invalidatedirectindex(L, t);
  if (gettableflags(t) & LUA_TABLE_STRING_RANGES)
    __atomic_fetch_and(&t->flags, cast_byte(~LUA_TABLE_STRING_RANGES),
                       __ATOMIC_RELEASE);
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) {
    luaA_sharevalue(L, key);
    luaA_sharevalue(L, value);
  }
  keys = luaH_recordshape(t->node);
  if (keys != 0) {
    if (assignrecord(L, t, keys, key, value, raw)) {
      invalidatekey(t, key);
      luaC_barrierback(L, obj2gco(t), value);
      return 1;
    }
    if (!raw && t->metatable != NULL) return 0;
    if (ttisnil(key) || (ttisfloat(key) && luai_numisnan(fltvalue(key))))
      rawfinishset(L, t, key, value, HNOTFOUND);  /* raises the key error */
    materializerecord(L, t);
  }
  invalidatekey(t, key);
  part = keypart(t, key);
  if (part != NULL) {
    TValue normalized;
    LuaNativeRoot anchor;
    lua_Integer integer;
    int assigned;
    if (ttisfloat(key)) {
      if (luai_numisnan(fltvalue(key))) {
        if (!raw && t->metatable != NULL) return 0;
        luaG_runerror(L, "table index is NaN");
      }
      if (luaV_flttointeger(fltvalue(key), &integer, F2Ieq)) {
        setivalue(&normalized, integer);
        key = &normalized;
      }
    }
    if (!needsstringkey(key)) return partassignment(L, t, part, key, value, raw);
    luaR_pushroot(L, &anchor);
    setsvalue(L, &anchor.value, luaS_normstr(L, tsvalue(key)));
    luaC_tracevalue(L, &anchor.value);
    assigned = partassignment(L, t, part, &anchor.value, value, raw);
    luaR_poproot(L, &anchor);
    return assigned;
  }
  if (ttisshrstring(key) && t->metatable == NULL &&
      !luaC_tasktable(t) && !luaW_iscollector(L) &&
      (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) &&
      !(t->node->u.hashflags & LUA_HASH_CELLS) &&
      atomichashname(tsvalue(key)) &&
      luaH_packhash(value, tsvalue(key)->hash) != 0 &&
      !isabstkey(gethashshortstr(t, tsvalue(key))))
    addhashcells(L, t);
  hres = rawpset(L, t, key, value);
  if (hres != HOK) {
    if (!raw && t->metatable != NULL) return 0;
    rawfinishset(L, t, key, value, hres);
  }
  invalidatekey(t, key);
  luaC_barrierback(L, obj2gco(t), value);
  return 1;
}


/*
** Ditto for a GC barrier. (No need to invalidate the TM cache, as
** integers cannot be keys to metamethods.)
*/
static void rawsetint (lua_State *L, Table *t, lua_Integer key, TValue *value) {
  unsigned ik = ikeyinarray(t, key);
  if (ik == 0 && luaH_hashdir(t->node) != NULL) {
    TValue index;
    setivalue(&index, key);
    luaH_assignowned(L, t, &index, value, 1);
    return;
  }
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED)
    luaA_sharevalue(L, value);
  if (ik > 0) storearrayowned(L, t, ik - 1, value);
  else {
    int ok = rawfinishnodeset(L, getintfromhash(t->node, key), value);
    if (!ok) {
      TValue k;
      setivalue(&k, key);
      luaH_newkey(L, t, &k, value);
    }
  }
}


/*
** Try to find a boundary in the hash part of table 't'. From the
** caller, we know that 'asize + 1' is present. We want to find a larger
** key that is absent from the table, so that we can do a binary search
** between the two keys to find a boundary. We keep doubling 'j' until
** we get an absent index.  If the doubling would overflow, we try
** LUA_MAXINTEGER. If it is absent, we are ready for the binary search.
** ('j', being max integer, is larger or equal to 'i', but it cannot be
** equal because it is absent while 'i' is present.) Otherwise, 'j' is a
** boundary. ('j + 1' cannot be a present integer key because it is not
** a valid integer in Lua.)
** About 'rnd': If we used a fixed algorithm, a bad actor could fill
** a table with only the keys that would be probed, in such a way that
** a small table could result in a huge length. To avoid that, we use
** the state's seed as a source of randomness. For the first probe,
** we "randomly double" 'i' by adding to it a random number roughly its
** width.
*/
static lua_Unsigned hash_search (lua_State *L, Table *t, unsigned asize) {
  lua_Unsigned i = asize + 1;  /* caller ensures t[i] is present */
  unsigned rnd = G(L)->seed;
  int n = (asize > 0) ? luaO_ceillog2(asize) : 0;  /* width of 'asize' */
  unsigned mask = (1u << n) - 1;  /* 11...111 with the width of 'asize' */
  unsigned incr = (rnd & mask) + 1;  /* first increment (at least 1) */
  lua_Unsigned j = (incr <= l_castS2U(LUA_MAXINTEGER) - i) ? i + incr : i + 1;
  rnd >>= n;  /* used 'n' bits from 'rnd' */
  while (!hashkeyisempty(t, j)) {  /* repeat until an absent t[j] */
    i = j;  /* 'i' is a present index */
    if (j <= l_castS2U(LUA_MAXINTEGER)/2 - 1) {
      j = j*2 + (rnd & 1);  /* try again with 2j or 2j+1 */
      rnd >>= 1;
    }
    else {
      j = LUA_MAXINTEGER;
      if (hashkeyisempty(t, j))  /* t[j] not present? */
        break;  /* 'j' now is an absent index */
      else  /* weird case */
        return j;  /* well, max integer is a boundary... */
    }
  }
  /* i < j  &&  t[i] present  &&  t[j] absent */
  while (j - i > 1u) {  /* do a binary search between them */
    lua_Unsigned m = (i + j) / 2;
    if (hashkeyisempty(t, m)) j = m;
    else i = m;
  }
  return i;
}


static unsigned int binsearch (Table *array, unsigned int i, unsigned int j,
                               int integers) {
  lua_assert(i <= j);
  while (j - i > 1u) {  /* binary search */
    unsigned int m = (i + j) / 2;
    if (arraykeyisempty(array, m, integers)) j = m;
    else i = m;
  }
  return i;
}


/* return a border, saving it as a hint for next call */
static lua_Unsigned newhint (Table *t, unsigned hint) {
  lua_assert(hint <= t->asize);
  luaH_setarrayhint(luaH_array(t), hint);
  return hint;
}


/*
** Try to find a border in table 't'. (A 'border' is an integer index
** such that t[i] is present and t[i+1] is absent, or 0 if t[1] is absent,
** or 'maxinteger' if t[maxinteger] is present.)
** If there is an array part, try to find a border there. First try
** to find it in the vicinity of the previous result (hint), to handle
** cases like 't[#t + 1] = val' or 't[#t] = nil', that move the border
** by one entry. Otherwise, do a binary search to find the border.
** If there is no array part, or its last element is non empty, the
** border may be in the hash part.
*/
static lua_Unsigned rawgetn (lua_State *L, Table *t) {
  unsigned asize = t->asize;
  int integers = luaH_integerarray(t);
  if (asize > 0) {  /* is there an array part? */
    const unsigned maxvicinity = 4;
    unsigned limit = luaH_arrayhint(luaH_array(t));
    if (limit == 0)
      limit = 1;  /* make limit a valid index in the array */
    if (arraykeyisempty(t, limit, integers)) {  /* t[limit] empty? */
      /* there must be a border before 'limit' */
      unsigned i;
      /* look for a border in the vicinity of the hint */
      for (i = 0; i < maxvicinity && limit > 1; i++) {
        limit--;
        if (!arraykeyisempty(t, limit, integers))
          return newhint(t, limit);  /* 'limit' is a border */
      }
      /* t[limit] still empty; search for a border in [0, limit) */
      return newhint(t, binsearch(t, 0, limit, integers));
    }
    else {  /* 'limit' is present in table; look for a border after it */
      unsigned i;
      /* look for a border in the vicinity of the hint */
      for (i = 0; i < maxvicinity && limit < asize; i++) {
        limit++;
        if (arraykeyisempty(t, limit, integers))
          return newhint(t, limit - 1);  /* 'limit - 1' is a border */
      }
      if (arraykeyisempty(t, asize, integers)) {  /* last element empty? */
        /* t[limit] not empty; search for a border in [limit, asize) */
        return newhint(t, binsearch(t, limit, asize, integers));
      }
    }
    /* last element non empty; set a hint to speed up finding that again */
    /* (keys in the hash part cannot be hints) */
    luaH_setarrayhint(luaH_array(t), asize);
  }
  /* no array part or t[asize] is not empty; check the hash part */
  lua_assert(asize == 0 || !arraykeyisempty(t, asize, integers));
  if (isdummy(t) || hashkeyisempty(t, asize + 1))
    return asize;  /* 'asize + 1' is empty */
  else  /* 'asize + 1' is also non empty */
    return hash_search(L, t, asize);
}



l_sinline int __attribute__((always_inline)) availableread (
    lua_State *L, Table *table, uint64_t sequence) {
  return !(sequence & 1) &&
    !(L != NULL && luaC_tracing(L) &&
      luaC_weakmode(luaC_tablestate(table)));
}

static int readsequence (lua_State *L, Table *table, uint64_t *sequence) {
  *sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  return availableread(L, table, *sequence);
}

l_sinline int readarrayinteger (Table *table, const Value *cell, TValue *result,
                                  lu_byte *tag, uint64_t sequence) {
  lua_Integer integer;
  if (!luaH_samelayout(table, sequence)) return 0;
  integer = luaH_partintload(cell);
  if (integer == LUA_PART_FROZEN) return 0;
  if (luaH_arrayintpresent(integer)) {
    setivalue(result, integer);
    *tag = LUA_VNUMINT;
  }
  else *tag = LUA_VEMPTY;
  return 1;
}

l_sinline int readslot (global_State *g, lua_State *L, Table *table,
                        const LuaTableSlot *slot, uint64_t sequence,
                        TValue *result, lu_byte *tag) {
  TValue value;
  if ((slot->intword & LUA_IHASH_KIND) == LUA_IHASH_VALUE) {
    setivalue(result, luaH_intvalueof(slot->intword));
    *tag = LUA_VNUMINT;
    return 1;
  }
  if (slot->payload == NULL) {
    *tag = LUA_VABSTKEY;
    return 1;
  }
  if ((sequence & LUA_TABLE_INTEGER_ARRAY) &&
      slot->part == NULL && slot->node == NULL)
    return readarrayinteger(table, slot->payload, result, tag, sequence);
  if (slot->tag == NULL) {
    lua_Integer integer = luaH_partintload(slot->payload);
    if (integer == LUA_PART_FROZEN || !luaH_samelayout(table, sequence)) return 0;
    *tag = luaH_arrayintpresent(integer) ? LUA_VNUMINT : LUA_VEMPTY;
    if (luaH_arrayintpresent(integer)) setivalue(result, integer);
    return 1;
  }
  if (slot->part != NULL && (slot->node != NULL || slot->intword != 0 ||
      luaH_isrefdir(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE)))) {
    luaH_readvalue(g, slot->payload, slot->tag, &value, 0);
    if (!samepartversion(table, sequence, slot->part, slot->revision)) return 0;
  }
  else if (!(slot->node != NULL
               ? luaH_readhashvalue(g, slot->nodes, slot->node, &value, sequence)
               : luaH_readvalue(g, slot->payload, slot->tag, &value, sequence)) ||
           !luaH_samelayout(table, sequence)) return 0;
  if (slot->node != NULL) *tag = luaH_hashvalue(&value, result);
  else {
    *tag = rawtt(&value);
    if (!tagisempty(*tag)) setobj(L, result, &value);
  }
  return 1;
}

/* Interned strings and light userdata compare by pointer identity. */
l_sinline LUA_ARM_INLINE int samehashkey (const Node *node, const void *key, lu_byte tag) {
  return __atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) == tag &&
    (tag == ctb(LUA_VSHRSTR)
      ? cast(const void *, __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE))
      : __atomic_load_n(&node->u.key_val.p, __ATOMIC_ACQUIRE)) == key;
}

/* Read the value from the retained image that located its key. */
l_sinline int __attribute__((always_inline)) readidentityhash (
    global_State *g, Table *table, Node *nodes,
    const void *key, lu_byte keytag, unsigned hash, TValue *result,
    lu_byte *tag, uint64_t layout, const LuaHashPart *part, uint64_t revision,
    int cells, LuaPointerRead *hint, LuaNamedBorrow *borrow, unsigned *slot,
    unsigned limit) {
  unsigned size = nodesteps(nodes);
  unsigned index = keytag == ctb(LUA_VSHRSTR) ? lmod(hash, size)
                                               : hashmod(size, hash);
  unsigned steps;
  for (steps = 0; steps < size && steps < limit; steps++) {
    Node *node = nodes + index;
    int next;
    if (samehashkey(node, key, keytag)) {
      TValue value;
      LuaTableWriter *writer = hint ? luaH_writer(g, &node->u.value_) : NULL;
      uint64_t before = writer != NULL
        ? __atomic_load_n(&writer->sequence, __ATOMIC_ACQUIRE) : 0;
      if (!(cells ? luaH_readhashvalue(g, nodes, node, &value, layout)
                  : luaH_readvalue(g, &node->u.value_, &node->u.tt_, &value,
                                   part != NULL ? 0 : layout)) ||
          !samepartversion(table, layout, part, revision)) return 0;
      *tag = luaH_hashvalue(&value, result);
      if (slot != NULL && *slot != index + 1) *slot = index + 1;
      if (borrow != NULL && !isempty(&value))
        *borrow = (LuaNamedBorrow){{nodes}, {.node = node}, layout};
      if (writer != NULL && !tagisempty(*tag) && !(before & 1) &&
          luaH_samerow(writer, before)) {
        *hint = (LuaPointerRead){.table = cast(uintptr_t, table),
          .key = cast(uintptr_t, key), .writer = writer,
          .epoch = g->strcache_epoch, .layout = layout, .revision = before,
          .value = *result};
      }
      return 1;
    }
    next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    if (!samepartversion(table, layout, part, revision)) return 0;
    if (next == 0) {
      *tag = LUA_VABSTKEY;
      return 1;
    }
    index += cast_uint(next);
    if (index >= size) return 0;
  }
  return 0;
}

/* Only the strong reference directory versions every named value write.
** Recheck the table, partition, and registry after sampling the value. */
l_sinline void saveregistrybinding (global_State *g, Table *table,
                                    const LuaHashPart *part, uint64_t layout,
                                    uint64_t revision, const TValue *value,
                                    LuaRegistryBinding *field) {
  if (__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL &&
      samepartversion(table, layout, part, revision) &&
      __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE) == field->binding) {
    field->table = table;
    field->layout = layout;
    field->revision = revision;
    field->value = *value;
    field->partition_version = &part->version;
  }
}

l_sinline int __attribute__((always_inline)) readshortpartition (
    global_State *g, Table *table, LuaHashDirectory *directory, TString *key,
    TValue *result, lu_byte *tag, uint64_t layout, LuaRegistryBinding *field) {
  LuaHashPart *part = luaH_part(directory, distributedpart(key->hash));
  uint64_t revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
  Node *nodes;
  if (revision & 1) return 0;
  nodes = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
  if (!readidentityhash(g, table, nodes, obj2gco(key), ctb(LUA_VSHRSTR),
                        key->hash, result, tag, layout, part, revision, 0, NULL,
                        NULL, NULL, UINT_MAX)) return 0;
  if (field != NULL && !tagisempty(*tag))
    saveregistrybinding(g, table, part, layout, revision, result, field);
  return 1;
}

static int __attribute__((noinline)) readshortpart (
    global_State *g, Table *table, LuaHashDirectory *directory, TString *key,
    TValue *result, lu_byte *tag, uint64_t layout) {
  return readshortpartition(g, table, directory, key, result, tag, layout, NULL);
}

/* Keep the compact decoder outside readers of ordinary hash storage. */
static int __attribute__((noinline)) readshortcells (
    global_State *g, Table *table, Node *nodes, TString *key, TValue *result,
    lu_byte *tag, uint64_t layout, LuaNamedBorrow *borrow) {
  return readidentityhash(g, table, nodes, obj2gco(key), ctb(LUA_VSHRSTR),
                          key->hash, result, tag, layout, NULL, 0, 1, NULL, borrow,
                          NULL, UINT_MAX);
}

l_sinline int __attribute__((always_inline)) readshortimage (
    global_State *g, lua_State *L, Table *table, TString *key, TValue *result,
    lu_byte *tag, uint64_t sequence, Node *nodes, LuaNamedBorrow *borrow) {
  {
    LuaRecordShape keys = luaH_recordshape(nodes);
    if (keys != 0) {
      unsigned index = luaH_recordindex(keys, key);
      TValue value = {0};
      if (index < luaH_recordcount(keys)) {
        uintptr_t image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
        LuaRecordStorage *backing;
        lu_byte found;
        if (!(image & LUA_RECORD_TAGS)) return 0;
        backing = luaH_recordbacking(image);
        found = luaH_recordtag(backing != NULL
                                ? __atomic_load_n(&backing->tags, __ATOMIC_ACQUIRE)
                                : image, index);
        /* A tag change advertises split storage before changing a plain
        ** payload. Packed fields carry the live tag in the payload. */
        if (borrow != NULL && backing == NULL && !tagisempty(found) &&
            !(sequence & (1 | LUA_TABLE_SPLIT_VALUES)))
          *borrow = (LuaNamedBorrow){{nodes}, {.record = {cast_byte(index), found}},
                                     sequence};
        if (luaH_recordinline(found)) {
          if (!luaH_readpackedrecord(table, index, found, &value)) return 0;
          if (!isempty(&value)) {
            *tag = luaH_hashvalue(&value, result);
            return 1;
          }
          if (!availableread(L, table, sequence)) return 0;
        }
        else if (!availableread(L, table, sequence) ||
                 !luaH_readsplitrecord(g, table, backing, index, found,
                                        &value, sequence)) return 0;
      }
      else {
        if (!availableread(L, table, sequence)) return 0;
        settt_(&value, LUA_VABSTKEY);
      }
      if (!luaH_samelayout(table, sequence)) return 0;
      *tag = luaH_hashvalue(&value, result);
      return 1;
    }
  }
  if (!availableread(L, table, sequence)) return 0;
  {
    LuaHashDirectory *directory = luaH_hashdir(nodes);
    if (directory != NULL)
      return readshortpart(g, table, directory, key, result, tag, sequence);
  }
  if ((sequence & LUA_TABLE_SPLIT_VALUES) && (nodes->u.hashflags & LUA_HASH_CELLS))
    return readshortcells(g, table, nodes, key, result, tag, sequence, borrow);
  return readidentityhash(g, table, nodes, obj2gco(key), ctb(LUA_VSHRSTR),
                          key->hash, result, tag, sequence, NULL, 0, 0, NULL,
                          borrow, NULL, UINT_MAX);
}

l_sinline LUA_ARM_INLINE int readflatshort (Table *table, Node *nodes, TString *key,
                              uint64_t layout, TValue *value) {
  return luaH_scanflatshort(table, nodes, key, layout, value, 0);
}

/* Under a storage ticket, prove absence from a flat hash by inspecting
** only the key chain. Even a matching tombstone takes the ordinary path.
** A shared writer must change the layout to add a key to this chain. */
int luaH_absentshort (Table *table, TString *key) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  unsigned i, size;
  if ((layout & 1) || luaH_recordshape(nodes) || luaH_hashdir(nodes)) return 0;
  size = nodesteps(nodes);
  i = lmod(key->hash, size);
  for (unsigned steps = 0; steps < 4 && i < size; ++steps) {
    Node *node = nodes + i;
    int next;
    if (samehashkey(node, obj2gco(key), ctb(LUA_VSHRSTR))) return 0;
    next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    if (!next) return luaH_samelayout(table, layout);
    i += cast_uint(next);
  }
  return 0;
}

/* A short storage ticket cannot wait for a writer or walk a collision
** chain of arbitrary length. A miss may need a Lua metamethod. */
int luaH_probeshort (global_State *g, Table *table, TString *key, TValue *value) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaHashDirectory *dir;
  LuaHashPart *part = NULL;
  uint64_t revision = 0;
  lu_byte tag;
  LuaRecordShape keys = luaH_recordshape(nodes);
  if (keys != 0)
    return luaH_readplainrecord(g, table, keys, key, value, &tag, layout, NULL) ? -1 : 0;
  if (layout & 1) return 0;
  dir = luaH_hashdir(nodes);
  if (dir != NULL) {
    part = luaH_part(dir, distributedpart(key->hash));
    revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
    if (revision & 1) return 0;
    nodes = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
  }
  else if (!(layout & LUA_TABLE_SPLIT_VALUES))
    return readflatshort(table, nodes, key, layout, value);
  return readidentityhash(g, table, nodes, obj2gco(key), ctb(LUA_VSHRSTR),
                          key->hash, value, &tag, layout, part, revision,
                          part == NULL, NULL, NULL, NULL, 4) && !tagisempty(tag) ? -1 : 0;
}

/* A userdata metatable often serves as its own __index table. Validate both
** reads against the same flat image and the receiver's binding. For the
** original channel methods the direct-index flag proves both reads until
** the first write, including a replacement with the same value tag. */
int luaH_readselfmethod (lua_State *L, Udata *object, TString *key,
                         TValue *result) {
  uint32_t version = __atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE);
  Table *mt;
  uint64_t layout;
  Node *nodes;
  TValue index, method;
  if ((version & 1) || !strisinterned(key)) return 0;
  mt = __atomic_load_n(&object->metatable, __ATOMIC_ACQUIRE);
  if (mt == NULL) return 0;
  if (key->shrlen == 4 &&
      mt == __atomic_load_n(&G(L)->channel_meta, __ATOMIC_ACQUIRE) &&
      (gettableflags(mt) & LUA_TABLE_DIRECT_INDEX) &&
      __atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE) == version) {
    if (memcmp(getstr(key), "recv", 4) == 0) {
      setmcfvalue(result, luaB_receivemethod);
      return 1;
    }
    if (memcmp(getstr(key), "send", 4) == 0) {
      setmcfvalue(result, luaB_sendvalue);
      return 1;
    }
  }
  layout = __atomic_load_n(&mt->sequence, __ATOMIC_ACQUIRE);
  if ((layout & LUA_TABLE_SPLIT_VALUES) || !availableread(L, mt, layout))
    return 0;
  nodes = __atomic_load_n(&mt->node, __ATOMIC_ACQUIRE);
  if (cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG))
    return 0;
  if (!readflatshort(mt, nodes, G(L)->tmname[TM_INDEX], layout, &index) ||
      !ttistable(&index) || gcvalue(&index) != obj2gco(mt) ||
      !readflatshort(mt, nodes, key, layout, &method) || !ttislcf(&method) ||
      __atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE) != version)
    return 0;
  /* The metatable is already retained by the receiver. Only return a
  ** noncollectable value, including during concurrent marking. */
  setobj(L, result, &method);
  return 1;
}

l_sinline LUA_ARM_INLINE int readshortslot (global_State *g, lua_State *L, Table *table,
                             TString *key, TValue *result, lu_byte *tag,
                             uint64_t *sequence, LuaNamedBorrow *borrow) {
  *sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
#if defined(__arm__) && UINTPTR_MAX == UINT32_MAX
  if (borrow == NULL && !(*sequence & (1 | LUA_TABLE_SPLIT_VALUES)) &&
      !(cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG))) {
    TValue value;
    if (readflatshort(table, nodes, key, *sequence, &value) &&
        (L == NULL || !luaC_tracing(L))) {
      *tag = luaH_hashvalue(&value, result);
      return 1;
    }
  }
#endif
  return readshortimage(g, L, table, key, result, tag, *sequence, nodes, borrow);
}

lua_CFunction luaH_readlightmethod (Udata *object, TString *key, unsigned *hint) {
  uint32_t version = __atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE);
  Table *table;
  TValue function;
  if (version & 1) return NULL;
  table = __atomic_load_n(&object->metatable, __ATOMIC_ACQUIRE);
  if (table == NULL) return NULL;
  if (!luaH_readcallfield(table, key, hint, &function, 1)) return NULL;
  if (__atomic_load_n(&object->metatable_version, __ATOMIC_ACQUIRE) != version)
    return NULL;
  return fvalue(&function);
}

luaAT_entry(, int, luaH_readshortstr,
    (global_State *g, lua_State *L, Table *table, TString *key, TValue *result),
    (g, L, table, key, result)) {
  lu_byte tag;
  uint64_t sequence;
  if (!readshortslot(g, L, table, key, result, &tag, &sequence, NULL)) return 0;
  if (tagisempty(tag)) setnilvalue(result);
  return 1;
}

/* A string cannot be in the array. While the dummy hash is installed,
** inserting the key or replacing the metatable requires a layout change.
** Validate that interval around the metatable's own snapshot. */
int luaH_readproxyindex (lua_State *L, Table *table, TValue *method) {
  uint64_t layout;
  Table *mt;
  TValue value;
  if (!readsequence(L, table, &layout) ||
      __atomic_load_n(&table->node, __ATOMIC_ACQUIRE) != &luaH_dummynode)
    return 0;
  mt = __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE);
  if (mt == NULL || !luaH_readshortstr(G(L), L, mt, G(L)->tmname[TM_INDEX], &value) ||
      !luaH_samelayout(table, layout)) return 0;
  setobj(L, method, &value);
  return 1;
}

int luaH_readsharedname (lua_State *L, Table *table, const char *name,
                         size_t len, TValue *result, LuaRegistryField *field) {
  global_State *g = G(L);
  LuaHashDirectory *directory;
  LuaHashPart *part;
  uint64_t layout, revision, guess = 0;
  uint64_t *hint = NULL;
  Node *image, *nodes;
  unsigned hash, size, index, steps;
  lua_assert((__atomic_load_n(&L->stack_gate.values, __ATOMIC_RELAXED) &
              LUA_GATE_SHARED_READ) ||
             luaX_nativestorage(__atomic_load_n(&L->stack_gate.native_state,
                                               __ATOMIC_RELAXED)) ||
             (__atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED) &
              LUA_GATE_MANAGED));
  lua_assert(len <= LUAI_MAXSHORTLEN);
  lua_assert(field == NULL || len < sizeof(field->name));
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED)
    return 0;
  layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if ((layout & 1) || !luaC_strongtable(g, table)) return 0;
  image = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (luaH_recordshape(image) != 0) return 0;
  directory = luaH_hashdir(image);
  if (L->strcache != NULL) {
    /* The address selects a hint. The retained table image and complete
    ** key still have to match, including when the caller reuses a buffer. */
    uintptr_t address = cast(uintptr_t, name);
    unsigned set = cast_uint((address >> 3) ^ (address >> 13)) % LUA_FIELD_HINTS;
    hint = &L->strcache->field_hints[set];
    guess = *hint;
  }
  hash = guess != 0 ? cast_uint(guess >> 32) : luaS_hash(name, len, g->seed);
 lookup:
  nodes = image;
  part = NULL;
  revision = 0;
  if (directory != NULL) {
    part = luaH_part(directory, distributedpart(hash));
    revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
    if (revision & 1) goto miss;
    nodes = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
  }
  size = nodesteps(nodes);
  index = guess != 0 ? cast_uint(guess) - 1 : lmod(hash, size);
  for (steps = 0; steps < 8 && index < size; steps++) {
    Node *node = nodes + index;
    int next;
    if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) == ctb(LUA_VSHRSTR)) {
      GCObject *key = __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE);
      TValue value;
      if (!luaH_readhashvalue(g, nodes, node, &value, part != NULL ? 0 : layout) ||
          !samepartversion(table, layout, part, revision)) goto miss;
      /* A published nonempty key belongs to this strong layout. Deleting
      ** the entry shades the key, and the ticket retains the layout. */
      if (!isempty(&value)) {
        TString *str = gco2ts(key);
        if (str->hash == hash && cast_sizet(str->shrlen) == len &&
            memcmp(getshrstr(str), name, len) == 0) {
          if (hint != NULL && guess == 0)
            *hint = (cast(uint64_t, hash) << 32) | cast_uint(index + 1);
          setobj(L, result, &value);
          if (field != NULL && luaH_isrefdir(image)) {
            saveregistrybinding(g, table, part, layout, revision, &value,
                                &field->snapshot);
            if (field->snapshot.partition_version != NULL)
              memcpy(field->name, name, len + 1);
          }
          return 1;
        }
      }
    }
    if (guess != 0) break;
    next = __atomic_load_n(&node->u.next, __ATOMIC_ACQUIRE);
    if (next == 0) return 0;
    index += cast_uint(next);
    if (index >= size) return 0;
  }
 miss:
  if (guess != 0) {
    guess = 0;
    hash = luaS_hash(name, len, g->seed);
    goto lookup;
  }
  return 0;
}

/* These are raw pointer representations until the caller validates the table
** sequence. Empty keys are retired by writers; scanning never edits storage. */
l_sinline unsigned __attribute__((always_inline)) tracechunk (
    global_State *g, const Table *view, unsigned first, unsigned count,
    int hash, GCObject **edges) {
  unsigned i, found = 0;
  for (i = first; i < first + count; i++) {
    const Node *node = hash ? gnode(view, i) : NULL;
    const Value *payload = hash ? &node->u.value_ : getArrVal(view, i);
    const lu_byte *tag = hash ? &node->u.tt_ : getArrTag(view, i);
    LuaTableWriter *writer = g != NULL ? luaH_writer(g, payload) : NULL;
    uint64_t sequence = 0;
    lu_byte valuetag;
    if (writer != NULL) {
      sequence = __atomic_load_n(&writer->sequence, __ATOMIC_ACQUIRE);
      if ((sequence & 1) &&
          __atomic_load_n(&writer->slot, __ATOMIC_ACQUIRE) == cast(uintptr_t, payload))
        return UINT_MAX;
    }
    /* GC needs raw edges, not numeric payloads or complete mutator values.
    ** They remain representations until both row and layout are validated. */
    valuetag = __atomic_load_n(tag, __ATOMIC_ACQUIRE);
    if (hash && !tagisempty(valuetag)) {
      lu_byte keytag = __atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE);
      if (keytag & BIT_ISCOLLECTABLE)
        __atomic_load(&node->u.key_val.gc, &edges[found++], __ATOMIC_ACQUIRE);
    }
    if (valuetag & BIT_ISCOLLECTABLE)
      __atomic_load(&payload->gc, &edges[found++], __ATOMIC_ACQUIRE);
    if (writer != NULL &&
        __atomic_load_n(&writer->sequence, __ATOMIC_ACQUIRE) != sequence)
      return UINT_MAX;
  }
  return found;
}

luaAT_entry(, unsigned, luaH_tracechunk,
            (global_State *g, const Table *view, unsigned first, unsigned count,
             int hash, uint64_t layout, GCObject **edges),
            (g, view, first, count, hash, layout, edges)) {
  if (hash && (layout & LUA_TABLE_SPLIT_VALUES) &&
      (view->node->u.hashflags & LUA_HASH_CELLS)) {
    unsigned i, found = 0;
    for (i = first; i < first + count; ++i) {
      const Node *node = view->node + i;
      TValue value;
      if (!luaH_readhashvalue(g, view->node, node, &value, layout))
        return UINT_MAX;
      if (isempty(&value)) continue;
      if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) & BIT_ISCOLLECTABLE)
        __atomic_load(&node->u.key_val.gc, &edges[found++], __ATOMIC_ACQUIRE);
      if (iscollectable(&value)) edges[found++] = gcvalue(&value);
    }
    return found;
  }
  /* Select the slot layout once when there are no split writes to validate. */
  if (g == NULL) {
    if (hash) return tracechunk(NULL, view, first, count, 1, edges);
    else return tracechunk(NULL, view, first, count, 0, edges);
  }
  return tracechunk(g, view, first, count, hash, edges);
}

/* Keep roots and parking out of private read frames. A caller's result may
** name a Lua register, so rebase it after waits which can relocate the stack. */
static lu_byte __attribute__((noinline)) getrooted (lua_State *L, Table *table,
                                      const TValue *key, TValue *result) {
  LuaNativeRoot rooted_key, owner, value;
  LuaObjectScope scope;
  uintptr_t address = cast(uintptr_t, result);
  uintptr_t base = cast(uintptr_t, L->stack.p);
  uintptr_t limit = cast(uintptr_t, L->stack_last.p + EXTRA_STACK);
  ptrdiff_t offset = address >= base && address < limit
    ? cast(ptrdiff_t, address - base) : -1;
  unsigned retries;
  lu_byte tag;
  luaR_pushroot(L, &rooted_key);
  luaR_setroot(L, &rooted_key, key);
  luaR_pushroot(L, &owner);
  sethvalue(L, &owner.value, table);
  luaC_tracepointer(L, table);
  luaR_pushroot(L, &value);
  for (retries = 0; retries < 8; retries++) {
    LuaTableSlot slot;
    LuaTableWriter *writer;
    TValue snapshot;
    uint64_t sequence;
    if (luaH_recordshape(__atomic_load_n(&table->node, __ATOMIC_ACQUIRE))) break;
    if (!luaH_strongaccess(L, table)) break;
    if (luaH_waitlayout(L, table)) continue;
    if (!readsequence(L, table, &sequence)) {
      if (luaA_lockowner(&table->access) == luaX_token(L))
        break;
      continue;
    }
    if (locateslot(table, &rooted_key.value, rawtt(&rooted_key.value),
                   sequence, &slot, 0) &&
        readslot(G(L), L, table, &slot, sequence, &snapshot, &tag)) {
      if (!tagisempty(tag)) luaR_setroot(L, &value, &snapshot);
      goto done;
    }
    if (slot.part != NULL) {
      luaH_waitpart(L, slot.part);
      continue;
    }
    if (slot.payload == NULL) continue;
    writer = luaH_claimwriter(L, table, slot.payload, sequence);
    if (writer != NULL) {
      /* A failed optimistic read needs the element guard, not ownership of
      ** every element. Root the stable value before releasing that guard. */
      __atomic_load(slot.payload, &snapshot.value_, __ATOMIC_ACQUIRE);
      snapshot.tt_ = __atomic_load_n(slot.tag, __ATOMIC_ACQUIRE);
      tag = slot.node != NULL ? luaH_hashvalue(&snapshot, &snapshot)
                             : rawtt(&snapshot);
      if (!tagisempty(tag)) luaR_setroot(L, &value, &snapshot);
      luaH_releasewriter(L, table, writer);
      goto done;
    }
    writer = luaH_writer(G(L), slot.payload);
    if (luaA_lockowner(&writer->access) == table)
      luaH_waitwriters(L, table, writer);
  }
  luaA_begin(L, obj2gco(table), &scope);
  tag = luaH_getowned(table, &rooted_key.value, &value.value);
  if (!tagisempty(tag)) luaC_tracevalue(L, &value.value);
  luaA_end(L, &scope);
 done:
  if (!tagisempty(tag)) {
    luaC_tracevalue(L, &value.value);
    if (offset >= 0) result = s2v(restorestack(L, offset));
    setobj(L, result, &value.value);
  }
  luaR_poproot(L, &value);
  luaR_poproot(L, &owner);
  luaR_poproot(L, &rooted_key);
  return tagisempty(tag) ? LUA_VABSTKEY : tag;
}

/* A miss completes indexing if the same view also has no metatable.
** An unresolved miss must leave the key intact if it aliases the result. */
l_sinline LUA_ARM_INLINE lu_byte finishsharedread (
    lua_State *L, Table *t, TValue *res, lu_byte tag, uint64_t sequence) {
  if (!tagisempty(tag)) {
    luaC_tracevalue(L, res);
    return tag;
  }
  if (__atomic_load_n(&t->metatable, __ATOMIC_ACQUIRE) == NULL &&
      luaH_samelayout(t, sequence)) {
    setnilvalue(res);
    return LUA_VNIL;
  }
  return LUA_VABSTKEY;
}

l_sinline int __attribute__((always_inline)) trygetshared (
    lua_State *L, Table *t, const TValue *key, lu_byte type, TValue *res,
    lu_byte *tag) {
  LuaTableSlot slot;
  uint64_t sequence;
  if (!readsequence(L, t, &sequence)) return 0;
  if (!locateslot(t, key, type, sequence, &slot, 0) ||
      !readslot(G(L), L, t, &slot, sequence, res, tag)) return 0;
  *tag = finishsharedread(L, t, res, *tag, sequence);
  return 1;
}

/* The caller joins stack snapshots and storage reclamation with its ticket.
** No read barrier is needed: any mark started since entry joins that ticket
** before using this stack's initial roots. */
int luaH_readsharedpointer (lua_State *L, Table *t, void *pointer,
                            TValue *res) {
  Node *nodes;
  LuaHashDirectory *directory;
  LuaHashPart *part = NULL;
  LuaPointerRead *hint = NULL;
  uint64_t sequence, revision = 0;
  unsigned hash = point2uint(pointer);
  lu_byte tag;
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED ||
      !readsequence(L, t, &sequence)) return 0;
  nodes = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  directory = luaH_hashdir(nodes);
  if (directory != NULL) {
    part = luaH_part(directory, distributedpart(hash));
    revision = __atomic_load_n(&part->version, __ATOMIC_ACQUIRE);
    if (revision & 1) return 0;
    nodes = __atomic_load_n(&part->nodes, __ATOMIC_ACQUIRE);
  }
  if (luaH_recordshape(nodes) != 0) {
    if (!luaH_samelayout(t, sequence)) return 0;
    setnilvalue(res);
    return 1;
  }
  if (part == NULL && L->strcache != NULL)
    hint = &L->strcache->pointer;
  if (!readidentityhash(G(L), t, nodes, pointer, LUA_VLIGHTUSERDATA, hash,
                        res, &tag, sequence, part, revision, 0, hint, NULL, NULL, UINT_MAX))
    return 0;
  if (tagisempty(tag)) setnilvalue(res);
  return 1;
}

int luaH_trygetkey (lua_State *L, Table *t, const TValue *key, TValue *res,
                    lu_byte *tag) {
  if (luaA_localtable(L, t)) {
    *tag = luaH_privatevalue(L, t, res, luaH_getowned(t, key, res));
    return 1;
  }
  return trygetshared(L, t, key, rawtt(key), res, tag);
}

/* Complete mutator operations. Encoded slots never cross an unlock. */
lu_byte luaH_get (lua_State *L, Table *t, const TValue *key, TValue *res) {
  lu_byte tag;
  if (luaH_tryget(L, t, key, res, &tag)) return tag;
  return getrooted(L, t, key, res);
}

static int __attribute__((noinline)) readsharedinthash (
    lua_State *L, Table *t, lua_Integer key, TValue *res, lu_byte *tag,
    uint64_t sequence) {
  TValue index;
  LuaTableSlot slot = {0};
  if (luaH_intcandidate(key) && readcompactinteger(t, key, res, sequence)) {
    *tag = LUA_VNUMINT;
    return 1;
  }
  setivalue(&index, key);
  if (!findhashslot(t, &index, LUA_VNUMINT, sequence, &slot, 0) ||
      !readslot(G(L), L, t, &slot, sequence, res, tag)) return 0;
  *tag = finishsharedread(L, t, res, *tag, sequence);
  return 1;
}

luaAT_entry(, int, luaH_trygetsharedint,
    (lua_State *L, Table *t, lua_Integer key, TValue *res, lu_byte *tag),
    (L, t, key, res, tag)) {
  uint64_t sequence;
  Value *array;
  unsigned index;
  TValue value;
  lu_byte found;
  if (!readsequence(L, t, &sequence)) return 0;
  if (key <= 0) return readsharedinthash(L, t, key, res, tag, sequence);
  array = luaH_readarray(t);
  index = retainedarrayindex(array, key);
  if (index == 0) {
    unsigned arraykey = arrayindex(key);
    Value *cell = arraykey != 0 ? packedpartcell(t, arraykey) : NULL;
    if (cell == NULL) return readsharedinthash(L, t, key, res, tag, sequence);
    if (!readarrayinteger(t, cell, res, tag, sequence)) return 0;
    if (*tag == LUA_VEMPTY) *tag = finishsharedread(L, t, res, *tag, sequence);
    return 1;
  }
  if (sequence & LUA_TABLE_INTEGER_ARRAY) {
    if (!readarrayinteger(t, luaH_integercell(array, index - 1), res, tag,
                          sequence)) return 0;
    if (*tag == LUA_VEMPTY) *tag = finishsharedread(L, t, res, *tag, sequence);
    return 1;
  }
  if (!luaH_readvalue(G(L), array - index, arraytag(array, index - 1),
                      &value, sequence) || !luaH_samelayout(t, sequence)) return 0;
  found = rawtt(&value);
  if (!tagisempty(found)) setobj(L, res, &value);
  *tag = finishsharedread(L, t, res, found, sequence);
  return 1;
}

lu_byte luaH_getint (lua_State *L, Table *t, lua_Integer key, TValue *res) {
  lu_byte tag;
  TValue index;
  if (luaH_trygetint(L, t, key, res, &tag)) return tag;
  setivalue(&index, key);
  return getrooted(L, t, &index, res);
}

#if LUA_ARM_VARIANTS
l_sinline LUA_ARM_INLINE
#else
static __attribute__((noinline))
#endif
int readsharedshortstr (
    lua_State *L, Table *t, TString *key, TValue *res, lu_byte *tag,
    uint64_t sequence, Node *nodes) {
  if (!readshortimage(G(L), L, t, key, res, tag, sequence, nodes, NULL)) return 0;
  *tag = finishsharedread(L, t, res, *tag, sequence);
  return 1;
}

#if defined(__aarch64__) && !defined(__ARM_FEATURE_RCPC)
/* A first insertion publishes its payload through the tag. A writer that
** reuses a slot changes the layout before publishing either component. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic warning "-Wtsan"
#endif
l_sinline __attribute__((always_inline)) int readprimaryshortstr (
    const Node *node, TString *key, TValue *value, int rcpc) {
#if LUA_AARCH64_RCPC
  if (rcpc) {
    /* Each acquired component joins the publication that supplied it.
    ** The value tag also orders the subsequent payload read. */
    if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) != ctb(LUA_VSHRSTR) ||
        __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE) != obj2gco(key))
      return 0;
    value->tt_ = __atomic_load_n(&node->u.tt_, __ATOMIC_ACQUIRE);
    if (isempty(value)) return 0;
    __atomic_load(&node->u.value_, &value->value_, __ATOMIC_ACQUIRE);
    return 1;
  }
#else
  UNUSED(rcpc);
#endif
  if (__atomic_load_n(&node->u.key_tt, __ATOMIC_RELAXED) != ctb(LUA_VSHRSTR))
    return 0;
  value->tt_ = __atomic_load_n(&node->u.tt_, __ATOMIC_RELAXED);
  if (isempty(value)) return 0;
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  if (__atomic_load_n(&node->u.key_val.gc, __ATOMIC_RELAXED) != obj2gco(key))
    return 0;
  __atomic_load(&node->u.value_, &value->value_, __ATOMIC_RELAXED);
  /* Observe the preceding layout change if a component came from a writer
  ** that reused the slot. The caller retains the image until validation. */
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return 1;
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

l_sinline __attribute__((always_inline)) int readarm64shortstr (
    lua_State *L, Table *t, TString *key, TValue *res, lu_byte *tag, int rcpc) {
  uint64_t layout = __atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  lua_assert(strisinterned(key));
  if (!(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
      !(cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG))) {
    TValue value;
    if (readprimaryshortstr(luaH_shortposition(nodes, key), key, &value, rcpc) &&
        luaH_equallayout(__atomic_load_n(&t->sequence, __ATOMIC_RELAXED), layout) &&
        !luaC_tracing(L)) {
      setobj(L, res, &value);
      *tag = rawtt(&value);
      return 1;
    }
  }
  return readsharedshortstr(L, t, key, res, tag, layout, nodes);
}

#if LUA_AARCH64_RCPC
LUA_AARCH64_RCPC_TARGET int luaH_trygetsharedshortstr_ordered (
    lua_State *L, Table *t, TString *key, TValue *res, lu_byte *tag) {
  return readarm64shortstr(L, t, key, res, tag, 1);
}
#endif
#endif

/* Probe a flat, unsplit image with a bounded read. A version check validates
** the sampled key and value. Active marking needs the general read barrier
** and weak-table checks before publishing a value. */
luaAT_sharedentry(int, luaH_trygetsharedshortstr,
            (lua_State *L, Table *t, TString *key, TValue *res, lu_byte *tag),
            (L, t, key, res, tag)) {
#if defined(__aarch64__) && !defined(__ARM_FEATURE_RCPC)
  return readarm64shortstr(L, t, key, res, tag, 0);
#else
  uint64_t layout = __atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  lua_assert(strisinterned(key));
  LuaRecordShape keys = luaH_recordshape(nodes);
  if (keys != 0 && !luaC_tracing(L) &&
      luaH_readplainrecord(G(L), t, keys, key, res, tag, layout, NULL)) return 1;
  if (!(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
      !(cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG))) {
#if (defined(__arm__) && UINTPTR_MAX == UINT32_MAX) || defined(__x86_64__) || \
    (defined(__aarch64__) && defined(__ARM_FEATURE_RCPC))
    /* A baseline with RCpc can acquire each component directly, including
    ** in collision chains, without a pair of load barriers per probe. */
    TValue value;
    if (readflatshort(t, nodes, key, layout, &value) && !luaC_tracing(L)) {
      *tag = luaH_hashvalue(&value, res);
      return 1;
    }
#else
    const Node *node = luaH_shortposition(nodes, key);
    if (__atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) == ctb(LUA_VSHRSTR) &&
        __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE) == obj2gco(key)) {
      TValue value;
      luaH_readvalue(G(L), &node->u.value_, &node->u.tt_, &value, 0);
      if (!isempty(&value) && luaH_samelayout(t, layout) && !luaC_tracing(L)) {
        setobj(L, res, &value);
        *tag = rawtt(&value);
        return 1;
      }
    }
#endif
  }
  return readsharedshortstr(L, t, key, res, tag, layout, nodes);
#endif
}

/* The hint is a one-based bucket index. The table image and key are
** checked on each access, so changing layouts or keys needs no invalidation. */
luaAT_entry(, int, luaH_trygetshortslot,
            (lua_State *L, Table *t, TString *key, TValue *res, lu_byte *tag, unsigned *hint),
            (L, t, key, res, tag, hint)) {
  uint64_t layout = __atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  unsigned index = *hint - 1u;
  lua_assert(strisinterned(key));
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED ||
      (layout & (1 | LUA_TABLE_SPLIT_VALUES)) != LUA_TABLE_SPLIT_VALUES ||
      (cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG)) ||
      !(nodes->u.hashflags & LUA_HASH_CELLS))
    return luaH_trygetshortstr(L, t, key, res, tag);
  if (index < nodesteps(nodes)) {
    const Node *node = nodes + index;
    if (samehashkey(node, obj2gco(key), ctb(LUA_VSHRSTR))) {
      uint64_t word = __atomic_load_n(&luaH_hashcell(nodes, node)->word,
                                        __ATOMIC_ACQUIRE);
      if ((word & LUA_HASH_CELL_TAG) && luaH_samelayout(t, layout) &&
          !luaC_tracing(L)) {
        TValue value;
        luaH_unpackhash(word, &value);
        *tag = luaH_hashvalue(&value, res);
        if (tagisempty(*tag)) *tag = finishsharedread(L, t, res, *tag, layout);
        return 1;
      }
    }
  }
  if (!availableread(L, t, layout) ||
      !readidentityhash(G(L), t, nodes, obj2gco(key), ctb(LUA_VSHRSTR),
                       key->hash, res, tag, layout, NULL, 0, 1, NULL, NULL, hint, UINT_MAX))
    return 0;
  *tag = finishsharedread(L, t, res, *tag, layout);
  return 1;
}

/* Use the same retained hash image for a module assignment and its readback.
** A concurrent layout change can invalidate the read after the write commits. */
luaAT_entry(, int, luaH_trysetshortslotread,
    (lua_State *L, Table *table, TString *key, TValue *value, unsigned hint),
    (L, table, key, value, hint)) {
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE), *node;
  uint64_t word, replacement;
  TValue result;
  lua_assert(strisinterned(key));
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED ||
      (layout & (1 | LUA_TABLE_SPLIT_VALUES)) != LUA_TABLE_SPLIT_VALUES ||
      (cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG)) ||
      !(nodes->u.hashflags & LUA_HASH_CELLS) || hint - 1u >= nodesteps(nodes) ||
      !atomichashname(key) ||
      __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL ||
      !luaH_sharedwriteallowed(L, table)) return 0;
  node = nodes + (hint - 1u);
  if (!samehashkey(node, obj2gco(key), ctb(LUA_VSHRSTR))) return 0;
  replacement = luaH_packhash(value, key->hash);
  if (replacement == 0 ||
      !storeshortcell(L, table, nodes, node, key, value, replacement, layout))
    return 0;
  word = __atomic_load_n(&luaH_hashcell(nodes, node)->word, __ATOMIC_ACQUIRE);
  if (!(word & LUA_HASH_CELL_TAG) || !luaH_samelayout(table, layout) ||
      !availableread(L, table, layout)) return -1;
  luaH_unpackhash(word, &result);
  if (!isempty(&result)) {
    luaC_tracevalue(L, &result);
    setobj(L, value, &result);
    return 1;
  }
  return finishsharedread(L, table, value, rawtt(&result), layout) == LUA_VNIL
    ? 1 : -1;
}

/* Package keys are permanently interned. A successful probe can seed a
** binding hint directly from the versioned registry partition. */
luaAT_entry(, int, luaH_readregistrykey,
    (lua_State *L, Table *t, TString *key, TValue *result, LuaRegistryBinding *field),
    (L, t, key, result, field)) {
  global_State *g = G(L);
  uint64_t layout = __atomic_load_n(&t->sequence, __ATOMIC_ACQUIRE);
  Node *image = __atomic_load_n(&t->node, __ATOMIC_ACQUIRE);
  lu_byte tag;
  if (!luaH_isrefdir(image) || !luaC_strongtable(g, t))
    return luaH_trygetshortstr(L, t, key, result, &tag) && !tagisempty(tag);
  if ((layout & 1) ||
      !readshortpartition(g, t, luaH_hashdir(image), key, result, &tag,
                           layout, field) || tagisempty(tag)) return 0;
  luaC_tracevalue(L, result);
  return 1;
}

/* Retain a named field location for the current admitted bytecode burst.
** Its address must be dropped before the next safepoint. */
int luaH_trygetloophash (lua_State *L, Table *t, TString *key,
                         TValue *res, lu_byte *tag, LuaNamedBorrow *borrow) {
  uint64_t sequence;
  if (luaA_localtable(L, t)) return luaH_trygetshortstr(L, t, key, res, tag);
  if (!readshortslot(G(L), L, t, key, res, tag, &sequence, borrow)) return 0;
  *tag = finishsharedread(L, t, res, *tag, sequence);
  return 1;
}

static int trygetstr (lua_State *L, Table *t, TString *key, TValue *res,
                       lu_byte *tag) {
  TValue index;
  if (strisinterned(key)) return luaH_trygetshortstr(L, t, key, res, tag);
  if (luaA_localtable(L, t)) {
    *tag = luaH_privatevalue(L, t, res, rawgetlongstr(t, key, res));
    return 1;
  }
  setsvalue(L, &index, key);
  return trygetshared(L, t, &index, ctb(LUA_VLNGSTR), res, tag);
}

lu_byte luaH_getstr (lua_State *L, Table *t, TString *key, TValue *res) {
  lu_byte tag;
  TValue index;
  if (trygetstr(L, t, key, res, &tag)) return tag;
  setsvalue(L, &index, key);
  return getrooted(L, t, &index, res);
}

void luaH_set (lua_State *L, Table *t, const TValue *key, TValue *value) {
  LuaNativeRoot rooted_key, rooted_value, owner;
  LuaObjectScope scope;
  if (luaH_tryset(L, t, key, value, 1)) return;
  luaR_pushroot(L, &rooted_key);
  luaR_setroot(L, &rooted_key, key);
  luaR_pushroot(L, &rooted_value);
  luaR_setroot(L, &rooted_value, value);
  luaR_pushroot(L, &owner);
  sethvalue(L, &owner.value, t);
  luaC_tracepointer(L, t);
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) {
    luaA_sharevalue(L, &rooted_key.value);
    luaA_sharevalue(L, &rooted_value.value);
    if (luaH_setshared(L, t, &rooted_key.value, &rooted_value.value, 1)) goto done;
  }
  luaA_begin(L, obj2gco(t), &scope);
  luaH_assignowned(L, t, &rooted_key.value, &rooted_value.value, 1);
  luaA_end(L, &scope);
 done:
  luaR_poproot(L, &owner);
  luaR_poproot(L, &rooted_value);
  luaR_poproot(L, &rooted_key);
}

void luaH_setint (lua_State *L, Table *t, lua_Integer key, TValue *value) {
  LuaNativeRoot rooted_value, owner;
  LuaObjectScope scope;
  TValue index;
  setivalue(&index, key);
  if (luaH_tryset(L, t, &index, value, 1)) return;
  luaR_pushroot(L, &rooted_value);
  luaR_setroot(L, &rooted_value, value);
  luaR_pushroot(L, &owner);
  sethvalue(L, &owner.value, t);
  luaC_tracepointer(L, t);
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED) {
    luaA_sharevalue(L, &rooted_value.value);
    if (luaH_setshared(L, t, &index, &rooted_value.value, 1)) goto done;
  }
  luaA_begin(L, obj2gco(t), &scope);
  if (!ttisnil(&rooted_value.value)) materializerecord(L, t);
  rawsetint(L, t, key, &rooted_value.value);
  luaC_barrierback(L, obj2gco(t), &rooted_value.value);
  luaA_end(L, &scope);
 done:
  luaR_poproot(L, &owner);
  luaR_poproot(L, &rooted_value);
}

void luaH_resize (lua_State *L, Table *t, unsigned asize, unsigned hsize) {
  LuaObjectScope scope;
  luaA_begin(L, obj2gco(t), &scope);
  materializerecord(L, t);
  rawresize(L, t, asize, hsize, 0);
  luaA_end(L, &scope);
}

void luaH_resizearray (lua_State *L, Table *t, unsigned asize) {
  LuaObjectScope scope;
  luaA_begin(L, obj2gco(t), &scope);
  materializerecord(L, t);
  rawresizearray(L, t, asize);
  luaA_end(L, &scope);
}

static int nextrecord (lua_State *L, Table *t, LuaRecordShape keys, StkId key) {
  unsigned i = 0;
  TValue value;
  if (!ttisnil(s2v(key))) {
    const TValue *previous = s2v(key);
    if (ttisshrstring(previous)) i = luaH_recordindex(keys, tsvalue(previous));
    else if (ttislngstring(previous)) i = recordlongindex(keys, tsvalue(previous));
    else i = luaH_recordcount(keys);
    if (i == luaH_recordcount(keys) || luaH_recordvalue(t, i, &value) == LUA_VABSTKEY)
      luaG_runerror(L, "invalid key to 'next'");
    i++;
  }
  for (; i < luaH_recordcount(keys); i++) {
    if (tagisempty(luaH_recordvalue(t, i, &value))) continue;
    setsvalue2s(L, key, luaH_recordname(keys, i));
    setobj2s(L, key + 1, &value);
    return 1;
  }
  return 0;
}

int luaH_nextlocked (lua_State *L, Table *t, StkId key) {
  LuaObjectScope scope;
  LuaRecordShape keys;
  int result;
  luaA_begin(L, obj2gco(t), &scope);
  keys = luaH_recordshape(t->node);
  result = keys != 0 ? nextrecord(L, t, keys, key) : rawnext(L, t, key);
  if (result) {
    luaC_tracevalue(L, s2v(key));
    luaC_tracevalue(L, s2v(key + 1));
  }
  luaA_end(L, &scope);
  return result;
}

/* With no array prefix, the owned search first tests the hash's key 1.
** The ordinary read admission retains the sampled hash or partition image.
** A miss is already a border, so it needs no exclusive layout claim. */
static int emptyborder (lua_State *L, Table *t) {
  LuaTableSlot slot = {0};
  uint64_t layout;
  TValue key, ignored;
  lu_byte tag;
  if (!readsequence(L, t, &layout) ||
      __atomic_load_n(&t->asize, __ATOMIC_ACQUIRE) != 0)
    return 0;
  setivalue(&key, 1);
  return findhashslot(t, &key, LUA_VNUMINT, layout, &slot, 0) &&
         readslot(G(L), L, t, &slot, layout, &ignored, &tag) &&
         tagisempty(tag) && luaH_samelayout(t, layout);
}

lua_Unsigned luaH_getn (lua_State *L, Table *t) {
  LuaObjectScope scope;
  lua_Unsigned result = luaH_cachedborder(L, t, 0);
  if (result != 0) return result;
  if (emptyborder(L, t)) return 0;
  luaA_begin(L, obj2gco(t), &scope);
  /* A previously admitted insertion may fill the last hole we observed.
  ** Deletions are drained by layout ownership, so a present lower bound
  ** remains present while we recheck its successor. */
  do {
    result = rawgetn(L, t);
  } while (luaH_integerarray(t) && result < t->asize &&
           !arraykeyisempty(t, cast_uint(result) + 1, 1));
  luaA_end(L, &scope);
  return result;
}

/* Resume in the retained image using the normal hash probe. Accept a
** deleted cursor as 'next' does, and leave unbounded string comparisons to
** the owned path. */
int luaH_hashresume (Table *t, const LuaHashDirectory *dir, const TValue *key,
                      uint64_t layout, LuaHashCursor *cursor) {
  LuaTableSlot slot = {0};
  lua_Unsigned capacity;
  lu_byte scalar;
  if (ttislngstring(key)) return 0;
  if (dir != NULL) {
    cursor->partition = hashpart(dir, key);
    if (!luaH_cursorpart(cursor, dir)) return 0;
    cursor->integers = luaH_partintegers(t, cursor->partition);
  }
  capacity = luaH_partcapacity(cursor->array);
  if (capacity != 0) {
    unsigned index = ttisinteger(key) ? partarrayindex(ivalue(key)) : 0;
    if (luaH_partcontains(cursor->array, index)) {
      cursor->index = index;
      return 1;
    }
  }
  if (dir != NULL && cursor->integers != NULL && cursor->integers->size != 0 &&
      ttisinteger(key) && luaH_intkey(dir->intbase, ivalue(key))) {
    lua_Unsigned offset;
    if (!intcursor(cursor->integers, ivalue(key), &offset) ||
        !samepartversion(t, layout, cursor->part, cursor->version)) return 0;
    cursor->index = capacity + offset + 1;
    return 1;
  }
  capacity += luaH_intspan(cursor->integers);
  if (luaH_nodesize(cursor->nodes) == 0) return 0;
  scalar = ttisshrstring(key) ? ctb(LUA_VSHRSTR) :
    ttisinteger(key) ? LUA_VNUMINT : 0;
  if (!probehash(t, cursor->nodes, key, scalar, layout, &slot, cursor->part,
                 cursor->version, HASH_CURSOR) || slot.node == NULL)
    return 0;
  cursor->index = capacity + cast_uint(slot.node - cursor->nodes) + 1;
  return 1;
}

#if defined(LUA_DEBUG)

/* export this function for the test library */

Node *luaH_mainposition (const Table *t, const TValue *key) {
  return mainpositionTV(keynodes(t, key), key);
}

#endif
