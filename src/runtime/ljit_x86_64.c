/* System V x86-64 loop emitter. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "laccess.h"
#include "lbuiltin.h"
#include "ldebug.h"
#include "lfunc.h"
#include "ljit.h"
#include "ljitcall.h"
#include "lopcodes.h"
#include "lscheduler.h"
#include "ltableaccess.h"
#include "ltask.h"
#include "lvm.h"

/* r12 = frame, r13 = Lua registers, r14 = thread, r15d = poll budget,
** ebx = side-exit PC.
** Generated code uses the interpreter's publication protocol for shared
** cell reads and its C accessors for operations with barriers. */
typedef struct Emitter {
  unsigned char *next, *end;
  unsigned char *exits[384];
  unsigned nexits;
  unsigned array_borrows, capture_borrows;
  int failed, table_writes, integer_reads, array_batch, iteration_budget, scan;
} Emitter;

typedef struct LoopBorrows {
  LuaHashBorrow hash;
  Table *array_table;
  LuaTableWriter *array_writer;
  LuaIntegerBorrow integer_read;
  LuaIntegerBorrow integer_write;
  LuaHashPart *integer_part;
  uintptr_t previous_integer_slot;
  uint64_t integer_misses;
  int integer_tried;
  _Alignas(16) LuaArrayBorrow arrays[];
} LoopBorrows;

typedef struct LuaCapturedField {
  UpVal *cell;
  uint64_t binding;
  Table *table;
  LuaNamedBorrow field;
} LuaCapturedField;

typedef struct NativeJump {
  unsigned char *patch;
  unsigned target;
} NativeJump;

static void writebytes (Emitter *e, const void *bytes, size_t count) {
  if (count > cast_sizet(e->end - e->next)) e->failed = 1;
  if (!e->failed) {
    memcpy(e->next, bytes, count);
    e->next += count;
  }
}

#define emit(e, ...) \
  writebytes((e), (const unsigned char[]){__VA_ARGS__}, \
             sizeof((const unsigned char[]){__VA_ARGS__}))

static void word (Emitter *e, unsigned value) {
  writebytes(e, &value, sizeof(value));
}

static void immediate (Emitter *e, unsigned reg, uint64_t value) {
  emit(e, 0x48 | (reg >> 3), 0xb8 + (reg & 7));  /* movabs reg, imm64 */
  writebytes(e, &value, sizeof(value));
}

static unsigned char *branch (Emitter *e, unsigned condition) {
  unsigned char *patch;
  if (condition == 0) emit(e, 0xe9);         /* jmp rel32 */
  else emit(e, 0x0f, condition);             /* jcc rel32 */
  patch = e->next;
  word(e, 0);
  return patch;
}

enum {
  ABOVE_EQUAL = 0x83, EQUAL = 0x84, NOT_EQUAL = 0x85, BE = 0x86,
  NEGATIVE = 0x88, NONNEGATIVE = 0x89, LESS_EQUAL = 0x8e
};

static void linkbranch (Emitter *e, unsigned char *patch,
                        const unsigned char *target) {
  if (!e->failed) {
    int32_t displacement = cast(int32_t, target - (patch + sizeof(int32_t)));
    memcpy(patch, &displacement, sizeof(displacement));
  }
}

static void exitif (Emitter *e, unsigned condition) {
  if (e->nexits == sizeof(e->exits) / sizeof(e->exits[0])) {
    e->failed = 1;
    return;
  }
  e->exits[e->nexits++] = branch(e, condition);
}

static unsigned slot (unsigned reg) {
  return reg * sizeof(StackValue);
}

static unsigned tagoffset (unsigned reg) {
  return slot(reg) + offsetof(TValue, tt_);
}

static void loadvalue (Emitter *e, unsigned reg) {
  emit(e, 0x49, 0x8b, 0x85);  /* mov rax, [r13 + payload] */
  word(e, slot(reg));
}

static void storevalue (Emitter *e, unsigned reg) {
  emit(e, 0x49, 0x89, 0x85);  /* mov [r13 + payload], rax */
  word(e, slot(reg));
}

static void storetag (Emitter *e, unsigned reg, unsigned tag) {
  emit(e, 0x41, 0xc6, 0x85);  /* mov byte [r13 + tag], imm8 */
  word(e, tagoffset(reg));
  emit(e, tag);
}

static void comparetag (Emitter *e, unsigned reg, unsigned tag) {
  emit(e, 0x41, 0x80, 0xbd);  /* cmp byte [r13 + tag], imm8 */
  word(e, tagoffset(reg));
  emit(e, tag);
}

static void negate (Emitter *e, unsigned a, unsigned b) {
  unsigned char *floating, *done;
  comparetag(e, b, LUA_VNUMINT);
  floating = branch(e, NOT_EQUAL);
  loadvalue(e, b);
  emit(e, 0x48, 0xf7, 0xd8);  /* neg rax, with Lua's integer wraparound */
  storevalue(e, a);
  storetag(e, a, LUA_VNUMINT);
  done = branch(e, 0);
  linkbranch(e, floating, e->next);
  comparetag(e, b, LUA_VNUMFLT);
  exitif(e, NOT_EQUAL);
  loadvalue(e, b);
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63);  /* btc rax, 63: flip the double sign */
  storevalue(e, a);
  storetag(e, a, LUA_VNUMFLT);
  linkbranch(e, done, e->next);
}

static void opcodepc (Emitter *e, unsigned offset) {
  emit(e, 0xbb);  /* mov ebx, imm32 */
  word(e, offset);
}

static void checkbudget (Emitter *e, unsigned instructions) {
  _Static_assert(LUA_LOOP_MAX_WORDS <= INT8_MAX, "loop budget fits an immediate");
  emit(e, 0x41, 0x83, 0xff, instructions);  /* cmp r15d, work */
  exitif(e, BE);
}

static void beginstep (Emitter *e, unsigned offset) {
  opcodepc(e, offset);
  if (!e->iteration_budget) checkbudget(e, 1);
}

static void charge (Emitter *e) {
  emit(e, 0x41, 0xff, 0xcf);  /* dec r15d */
}

static void loadbudget (Emitter *e) {
  emit(e, 0x45, 0x8b, 0xbe);  /* mov r15d, [r14 + poll_remaining] */
  word(e, offsetof(lua_State, poll_remaining));
}

static void savebudget (Emitter *e) {
  emit(e, 0x45, 0x89, 0xbe);  /* mov [r14 + poll_remaining], r15d */
  word(e, offsetof(lua_State, poll_remaining));
}

static void checkhooks (Emitter *e) {
  _Static_assert(sizeof(l_signalT) == 4, "x86 hook test loads a dword");
  emit(e, 0x41, 0x83, 0xbe);  /* cmp dword [r14 + hookmask], 0 */
  word(e, offsetof(lua_State, hookmask));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
}


static void loadfloat (Emitter *e, unsigned reg, unsigned xmm) {
  unsigned char *numeric, *done;
  comparetag(e, reg, LUA_VNUMFLT);
  numeric = branch(e, NOT_EQUAL);
  emit(e, 0xf2, 0x41, 0x0f, 0x10, 0x85 + 8 * xmm);  /* movsd xmm, m64 */
  word(e, slot(reg));
  done = branch(e, 0);
  linkbranch(e, numeric, e->next);
  comparetag(e, reg, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  emit(e, 0xf2, 0x49, 0x0f, 0x2a, 0x85 + 8 * xmm);  /* cvtsi2sd xmm, m64 */
  word(e, slot(reg));
  linkbranch(e, done, e->next);
}

static void arith (Emitter *e, OpCode op, unsigned a, unsigned b, unsigned c,
                   uint64_t bits, int constant, int floating) {
  unsigned char *asfloat = NULL, *rightfloat = NULL, *done = NULL;
  unsigned action = op == OP_SUB || op == OP_SUBK ? 1u :
                    (op == OP_MUL || op == OP_MULK ? 2u : 0u);
  if (!floating) {
    comparetag(e, b, LUA_VNUMINT);
    asfloat = branch(e, NOT_EQUAL);
    if (!constant) {
      comparetag(e, c, LUA_VNUMINT);
      rightfloat = branch(e, NOT_EQUAL);
    }
    loadvalue(e, b);
    if (constant) { immediate(e, 2, bits); } /* rdx */
    else {
      emit(e, 0x49, 0x8b, 0x95);  /* mov rdx, [r13 + payload] */
      word(e, slot(c));
    }
    if (action == 2) { emit(e, 0x48, 0x0f, 0xaf, 0xc2); } /* imul rax, rdx */
    else { emit(e, 0x48, action == 0 ? 0x01 : 0x29, 0xd0); } /* add/sub */
    storevalue(e, a);
    storetag(e, a, LUA_VNUMINT);
    done = branch(e, 0);
    linkbranch(e, asfloat, e->next);
    if (rightfloat != NULL) linkbranch(e, rightfloat, e->next);
  }
  loadfloat(e, b, 0);
  if (constant) {
    immediate(e, 2, bits);
    if (floating) { emit(e, 0x66, 0x48, 0x0f, 0x6e, 0xca); }  /* movq xmm1, rdx */
    else { emit(e, 0xf2, 0x48, 0x0f, 0x2a, 0xca); }  /* cvtsi2sd xmm1, rdx */
  }
  else loadfloat(e, c, 1);
  emit(e, 0xf2, 0x0f, action == 0 ? 0x58 : action == 1 ? 0x5c : 0x59, 0xc1);
  emit(e, 0xf2, 0x41, 0x0f, 0x11, 0x85);  /* movsd [r13 + payload], xmm0 */
  word(e, slot(a));
  storetag(e, a, LUA_VNUMFLT);
  if (done != NULL) linkbranch(e, done, e->next);
}


static void divide (Emitter *e, OpCode op, unsigned a, unsigned b,
                    lua_Unsigned divisor) {
  comparetag(e, b, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  loadvalue(e, b);
  if (op == OP_MODK && (divisor & (divisor - 1)) == 0) {
    immediate(e, 2, divisor - 1);
    emit(e, 0x48, 0x21, 0xd0);  /* and rax, rdx */
  }
  else {
    immediate(e, 1, divisor);  /* rcx */
    emit(e, 0x48, 0x99, 0x48, 0xf7, 0xf9);  /* cqo; idiv rcx */
    if (op == OP_IDIVK) {
      /* Lua rounds toward minus infinity for a positive divisor. */
      emit(e, 0x48, 0xc1, 0xea, 63, 0x48, 0x29, 0xd0);  /* shr rdx; sub */
    }
    else {
      unsigned char *positive;
      emit(e, 0x48, 0x85, 0xd2);  /* test rdx, rdx */
      positive = branch(e, NONNEGATIVE);
      emit(e, 0x48, 0x01, 0xca);  /* add rdx, rcx */
      linkbranch(e, positive, e->next);
      emit(e, 0x48, 0x89, 0xd0);  /* mov rax, rdx */
    }
  }
  storevalue(e, a);
  storetag(e, a, LUA_VNUMINT);
}


/* A method hit resolves entirely under the loop's existing stack and
** storage claim. Retry misses and function-valued __index in the VM before
** writing either destination. */
static int getself (lua_State *L, StkId dst, StkId receiver,
                     const TValue *key) {
  const TValue *object = s2v(receiver);
  TValue index, method;
  Table *table;
  lu_byte tag;
  if (ttistable(object)) table = hvalue(object);
  else {
    if (!ttisfulluserdata(object)) return 0;
    if (luaH_readselfmethod(L, uvalue(object), tsvalue(key), &method))
      goto found;
    if (luaC_tracing(L) ||
        !luaA_readobjectfield(L, object, G(L)->tmname[TM_INDEX], &index) ||
        !ttistable(&index)) return 0;
    table = hvalue(&index);
  }
  if (!luaH_trygetshortstr(L, table, tsvalue(key), &method, &tag) ||
      luaV_needsindex(tag) || !ttislcf(&method)) return 0;
 found:
  setobj2s(L, dst + 1, object);
  setobj2s(L, dst, &method);
  return 1;
}

/* The method can change between iterations. Resolve it each time against
** the live table. A compiled read-only body has no observable writes, so
** a side exit can retry the entire lookup through the interpreter. */
static int getfieldormethod (LuaLoopFrame *frame, TValue *dst,
                              const TValue *receiver, const TValue *key) {
  lua_State *L = frame->thread;
  TValue result, method;
  lu_byte tag;
  LClosure *closure;
  const Proto *p;
  LuaLoopSite *site;
  StkId base, slot;
  uintptr_t address;
  unsigned budget, resume;
  Instruction ret;
  Table *table, *mt;
  if (!ttistable(receiver)) return 0;
  table = hvalue(receiver);
  /* No safepoint separates a private field miss from the metatable read.
  ** Shared or traced fields still use the ordinary validated lookup. */
  if (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
      luaC_tracing(L))
    return getfield(L, dst, receiver, key);
  tag = luaH_localshort(table, tsvalue(key), &result);
  if (!tagisempty(tag)) {
    setobj(L, dst, &result);
    return 1;
  }
  mt = __atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE);
  if (mt == NULL) {
    setnilvalue(dst);
    return 1;
  }
  if (frame->detached != NULL || gethookmask(L) ||
      luaTK_hasstops(L) || L->policy != NULL ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) ||
      !luaH_readindex(L, mt, &method) || !ttisLclosure(&method))
    return 0;
  closure = clLvalue(&method);
  p = closure->p;
  site = p->loops;
  if (site == NULL || !(site->flags & LUA_CALL_MANAGED)) return 0;
  budget = L->poll_remaining;
  base = frame->call->top.p;
  if (budget <= site->words + 1 || L->stack_last.p - base <= p->maxstacksize)
    return 0;
  address = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
  if (address <= LUA_LOOP_UNAVAILABLE) return 0;
  luaC_tracevalue(L, &method);
  /* No helper can park. The scratch registers are above the live frame. */
  slot = base;
  if (p->numparams > 0) { setobj2s(L, slot, receiver); slot++; }
  if (p->numparams > 1) { setobj2s(L, slot, key); slot++; }
  for (; slot < base + p->maxstacksize; slot++) setnilvalue2s(slot);
  resume = cast(LuaCallCode, address)(L, base, closure);
  ret = p->code[resume];
  if (!gethookmask(L) && !frame->call->u.l.trap && !luaTK_hasstops(L)) {
    if (GET_OPCODE(ret) == OP_RETURN1) {
      const TValue *value = s2v(base + GETARG_A(ret));
      luaC_tracevalue(L, value);
      setobj(L, dst, value);
      --L->poll_remaining;
      return 1;
    }
    if (GET_OPCODE(ret) == OP_RETURN0) {
      setnilvalue(dst);
      --L->poll_remaining;
      return 1;
    }
  }
  L->poll_remaining = budget;
  return 0;
}

static int gettable (lua_State *L, TValue *dst, const TValue *table,
                     const TValue *key) {
  TValue result;
  lu_byte tag;
  if (!ttistable(table) ||
      !luaH_tryget(L, hvalue(table), key, &result, &tag) || luaV_needsindex(tag))
    return 0;
  setobj(L, dst, &result);
  return 1;
}

/* Resolve storage once per index site and block. Each access still samples
** the live cell. Layout changes or a frozen cell force ordinary indexing. */
l_sinline Value *borrowedarraycell (Table *table, lua_Integer key,
                                    LuaArrayBorrow *borrow) {
  lua_Unsigned offset;
  if ((borrow->table != table || l_castS2U(key) - borrow->index >= borrow->size ||
       !luaH_samelayout(table, borrow->layout)) &&
      !luaH_borrowarray(table, key, borrow))
    return NULL;
  offset = l_castS2U(key) - borrow->index;
  return borrow->first - (borrow->transposed ? luaH_stripeoffset(cast_uint(offset)) : offset);
}

static int getloopindex (lua_State *L, TValue *dst, const TValue *table,
                          const TValue *key, LoopBorrows *borrows,
                          LuaArrayBorrow *array) {
  if (ttistable(table)) {
    Table *t = hvalue(table);
    if (ttisinteger(key)) {
      lua_Integer index = ivalue(key);
      if (luaH_sparseshift(index) != 0) {
        LuaIntegerBorrow *borrow = &borrows->integer_read;
        uint64_t *slot = luaH_intborrowcell(borrow, t, index);
        if (slot == NULL) {
          if (borrow->table != t && luaA_localtable(L, t)) {
            TValue value;
            /* The sparse key lies outside the array index range. */
            lu_byte tag = luaH_getinthash(t, index, &value);
            if (luaV_needsindex(luaH_privatevalue(L, t, &value, tag))) return 0;
            setobj(L, dst, &value);
            return 1;
          }
          slot = luaH_borrowintegers(t, index, borrow);
        }
        if (slot != NULL) {
          uint64_t word = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
          if ((word & (LUA_IHASH_KIND | LUA_IHASH_SEAL)) == LUA_IHASH_VALUE &&
              cast(uint32_t, word) == cast(uint32_t, index) &&
              luaH_samelayout(t, borrow->layout)) {
            setivalue(dst, luaH_intvalueof(word));
            return 1;
          }
          borrow->table = NULL;
        }
      }
      else if (index > 0 && array != NULL) {
        Value *cell = borrowedarraycell(t, index, array);
        if (cell != NULL) {
          lua_Integer integer = luaH_partintload(cell);
          if (luaH_arrayintpresent(integer) && luaH_strongaccess(L, t)) {
            setivalue(dst, integer);
            return 1;
          }
        }
      }
    }
    if (array != NULL && luaH_tryloopget(L, t, key, dst, &borrows->hash)) return 1;
  }
  return gettable(L, dst, table, key);
}

static int getinteger (lua_State *L, TValue *dst, const TValue *table,
                       lua_Integer key) {
  TValue result;
  lu_byte tag;
  if (!ttistable(table) ||
      !luaH_trygetint(L, hvalue(table), key, &result, &tag) || luaV_needsindex(tag))
    return 0;
  setobj(L, dst, &result);
  return 1;
}

/* A present numeric field in an owned record needs neither a shared slot
** snapshot nor a Lua call. Retain the array's row with its usual read
** barrier. A rejected probe leaves both original instructions untouched. */
static int getownedrowfield (lua_State *L, TValue *row, const TValue *table,
                              const TValue *key, TString *name,
                              TValue *result) {
  Table *array, *record;
  LuaRecordShape keys;
  unsigned index, field;
  TValue retained;
  lu_byte tag;
  if (L->poll_remaining <= 2 || !ttistable(table) || !ttisinteger(key))
    return 0;
  array = hvalue(table);
  if (!luaA_localtable(L, array)) return 0;
  index = luaH_indexin(ivalue(key), array->asize);
  if (index == 0 || *getArrTag(array, index - 1) != ctb(LUA_VTABLE))
    return 0;
  record = gco2t(getArrVal(array, index - 1)->gc);
  if (!luaA_localtable(L, record)) return 0;
  keys = luaH_recordshape(record->node);
  if (keys == 0) return 0;
  field = luaH_recordindex(keys, name);
  if (field == luaH_recordcount(keys)) return 0;
  tag = luaH_recordtag(record->arraydata, field);
  if (tag != LUA_VNUMINT && tag != LUA_VNUMFLT) return 0;
  sethvalue(L, &retained, record);
  luaH_privatevalue(L, array, &retained, ctb(LUA_VTABLE));
  setobj(L, row, &retained);
  luaH_recordlocalvalue(luaH_inlinerecordvalues(record) + field, tag, result);
  L->poll_remaining -= 2;
  return 1;
}

static int getupval (LuaLoopFrame *frame, TValue *dst, unsigned index) {
  if (frame->detached != NULL)
    return readcapture(frame->thread, frame->closure, dst, index);
  luaF_loadupval(frame->thread, luaF_capturecell(frame->closure, index), dst);
  return 1;
}

/* The store batch cannot stay live during a contended upvalue load. */
static int tryloopupval (LuaLoopFrame *frame, TValue *dst, unsigned index) {
  return readcapture(frame->thread, frame->closure, dst, index);
}

#if !defined(HARDSTACKTESTS)
/* This form returns no values and cannot allocate or run user code. A
** miss resumes the untranslated CALL with the original operands. */
static int tryloopassert (lua_State *L, StkId func) {
  if (!checktag(s2v(func), LUA_VBCF) ||
      bcfindex(s2v(func)) != LUA_LEAF_ASSERT || l_isfalse(s2v(func + 1)) ||
      gethookmask(L) || L->ci->u.l.captures != 0 ||
      L->policy != NULL || luaTK_hasstops(L))
    return 0;
  L->top.p = func;
  return 1;
}
#endif

static int gettabup (LuaLoopFrame *frame, TValue *dst, unsigned index,
                     const TValue *key) {
  TValue table;
  return readcapture(frame->thread, frame->closure, &table, index) &&
         getfield(frame->thread, dst, &table, key);
}

/* A bounded burst retains the captured cell and the table image. The
** binding check loads the operand; the scalar is still read every time.
** No raw pointer from this cache crosses an admission change. */
static int getborrowedtabup (LuaLoopFrame *frame, TValue *dst, unsigned index,
                             const TValue *key, LuaCapturedField *cache) {
  lua_State *L = frame->thread;
  UpVal *cell = luaF_capturecell(frame->closure, index);
  uint64_t binding = __atomic_load_n(&cell->sequence, __ATOMIC_ACQUIRE);
  TString *name = tsvalue(key);
  TValue value, operand;
  if (cache->cell == cell && cache->binding == binding &&
      luaH_samelayout(cache->table, cache->field.layout) &&
      luaH_readhashvalue(G(L), cache->field.nodes, cache->field.node, &value,
                         cache->field.layout) &&
      !iscollectable(&value) && !isempty(&value) &&
      luaH_samelayout(cache->table, cache->field.layout)) {
    setobj(L, dst, &value);
    return 1;
  }
  if (luaF_localupval(L, cell))
    return getfield(L, dst, luaF_privateslot(L, cell), key);
  LuaNamedBorrow field = {0};
  lu_byte tag;
  if (!luaF_tryloadshared(cell, &operand) || !ttistable(&operand) ||
      !luaH_trygetloophash(L, hvalue(&operand), name, &value, &tag, &field) ||
      luaV_needsindex(tag))
    return 0;
  if (field.node != NULL && !(binding & LUA_CELL_WRITING) &&
      __atomic_load_n(&cell->sequence, __ATOMIC_ACQUIRE) == binding)
    *cache = (LuaCapturedField){cell, binding, hvalue(&operand), field};
  setobj(L, dst, &value);
  return 1;
}

/* A write may request a nursery poll. Charge the instruction first and
** restore the budget on a side exit only if the barrier left it alone. */
static int setfield (lua_State *L, const TValue *receiver, const TValue *key,
                     TValue *value, int record, LuaHashBorrow *borrow) {
  unsigned budget = L->poll_remaining--;
  if (ttistable(receiver)) {
    Table *table = hvalue(receiver);
    if ((record >= 0 && luaH_trysetrecord(L, table, tsvalue(key),
                                         cast_uint(record), value)) ||
        (__atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == cast(uintptr_t, L)
          ? luaH_trysetfield(L, table, key, value, 0) :
          luaH_tryloopset(L, table, key, value, borrow)))
      return 1;
  }
  if (L->poll_remaining == budget - 1) L->poll_remaining = budget;
  return 0;
}

static int setindex (lua_State *L, const TValue *receiver, const TValue *key,
                     TValue *value, LuaHashBorrow *hash, LuaArrayBorrow *array) {
  unsigned budget = L->poll_remaining--;
  if (ttistable(receiver)) {
    Table *table = hvalue(receiver);
    if (ttisinteger(key) && ivalue(key) > 0 && luaH_arrayintfits(value)) {
      Value *cell = borrowedarraycell(table, ivalue(key), array);
      if (cell != NULL && luaH_sharedwriteallowed(L, table) &&
          luaH_casarrayinteger(cell, ivalue(value)))
        return 1;
    }
    if (luaH_tryloopset(L, table, key, value, hash)) return 1;
  }
  if (L->poll_remaining == budget - 1) L->poll_remaining = budget;
  return 0;
}

static void endarraybatch (lua_State *L, LoopBorrows *borrows) {
  if (borrows->array_table != NULL) {
    luaH_releasewriter(L, borrows->array_table, borrows->array_writer);
    borrows->array_table = NULL;
  }
}

static void endintegerbatch (lua_State *L, LoopBorrows *borrows) {
  if (borrows->integer_part != NULL) {
    luaH_releasepart(L, borrows->integer_write.table, borrows->integer_part);
    borrows->integer_part = NULL;
  }
}

static void endindexbatch (lua_State *L, LoopBorrows *borrows) {
  endarraybatch(L, borrows);
  endintegerbatch(L, borrows);
}

/* The first write is optimistic. With multiple execution slots, reserve the
** partition only for a local run. Scattered writes use individual atomic
** cells so tasks writing different pages need not claim the same partition. */
l_sinline int setborrowedinteger (lua_State *L, Table *table, lua_Integer key,
                                  const TValue *value, LoopBorrows *borrows,
                                  const LuaArrayBorrow *site) {
  LuaIntegerBorrow *borrow = &borrows->integer_write;
  uint64_t replacement = luaH_intword(key, value);
  uint64_t *slot;
  if (replacement == 0) return 0;
  slot = luaH_intborrowcell(borrow, table, key);
  int reuse = slot != NULL;
  if (!reuse) {
    uint64_t miss = UINT64_C(1) << (site - borrows->arrays);
    if (borrows->integer_misses & miss) return 0;
    endindexbatch(L, borrows);
    slot = luaH_borrowintegers(table, key, borrow);
    if (slot == NULL) {
      borrows->integer_misses |= miss;
      return 0;
    }
    borrows->integer_tried = 0;
  }
  uint64_t word = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if ((word & (LUA_IHASH_KIND | LUA_IHASH_SEAL)) != LUA_IHASH_VALUE ||
      cast(uint32_t, word) != cast(uint32_t, key)) {
    borrows->integer_misses |= UINT64_C(1) << (site - borrows->arrays);
    borrow->extent = 0;
    return 0;
  }
  uintptr_t delta = reuse ?
    cast(uintptr_t, slot) - borrows->previous_integer_slot : 0;
  borrows->previous_integer_slot = cast(uintptr_t, slot);
  if (borrows->integer_part == NULL) {
    if (!luaH_samelayout(table, borrow->layout) || !luaH_sharedwriteallowed(L, table))
      return 0;
    if (reuse && !borrows->integer_tried) {
      LuaExecution *execution = luaX_execution(L);
      int parallel = execution != NULL && execution->scheduler != NULL &&
        execution->scheduler->config.slots > 1;
      borrows->integer_tried = 1;
      if (!parallel || delta <= sizeof(*slot) ||
          delta == -cast(uintptr_t, sizeof(*slot))) {
        endarraybatch(L, borrows);
        borrows->integer_part = luaH_claimintegers(L, borrow);
        if (borrows->integer_part != NULL) {
          /* A structural writer may have completed before our claim. */
          word = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
          if ((word & (LUA_IHASH_KIND | LUA_IHASH_SEAL)) != LUA_IHASH_VALUE ||
              cast(uint32_t, word) != cast(uint32_t, key)) return 0;
        }
      }
    }
  }
  if (borrows->integer_part != NULL)
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
  else if (!__atomic_compare_exchange_n(slot, &word, replacement, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return 0;
  --L->poll_remaining;
  return 1;
}

/* A packed slot has no separate tag or collector edge. Layout owners drain
** admitted writers before moving cells or changing the metatable. Once
** admitted with no metatable, concurrent scalar stores can publish directly. */
static int setbatchindex (lua_State *L, const TValue *receiver, const TValue *key,
                          TValue *value, LoopBorrows *borrows, LuaArrayBorrow *array) {
  if (ttistable(receiver) && ttisinteger(key) && luaH_sparseshift(ivalue(key)) != 0 &&
      setborrowedinteger(L, hvalue(receiver), ivalue(key), value, borrows, array))
    return 1;
  if (ttistable(receiver) && ttisinteger(key) && ivalue(key) > 0 &&
      luaH_arrayintfits(value)) {
    Table *table = hvalue(receiver);
    Value *cell = borrowedarraycell(table, ivalue(key), array);
    if (cell != NULL && luaH_sharedwriteallowed(L, table)) {
      if (borrows->array_table != table) {
        endindexbatch(L, borrows);
        if (__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL) {
          LuaTableWriter *writer = luaH_claimwriter(L, table, borrows, array->layout);
          if (writer != NULL) {
            lua_assert(__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) == NULL);
            borrows->array_writer = writer;
            borrows->array_table = table;
          }
        }
      }
      if (borrows->array_table == table) {
        __atomic_store_n(&cell->i, ivalue(value), __ATOMIC_RELEASE);
        --L->poll_remaining;
        return 1;
      }
    }
  }
  endindexbatch(L, borrows);
  return setindex(L, receiver, key, value, &borrows->hash, array);
}


static void argument (Emitter *e, unsigned reg, unsigned index) {
  /* lea reg, [r13 + payload] */
  emit(e, 0x49 | ((reg >> 3) << 2), 0x8d, 0x85 + 8 * (reg & 7));
  word(e, slot(index));
}

/* Emit a call to a helper that neither uses nor changes the poll budget. */
static void call (Emitter *e, uintptr_t target, int guarded) {
  immediate(e, 0, target);
  emit(e, 0xff, 0xd0);  /* call rax */
  if (guarded) {
    emit(e, 0x85, 0xc0);  /* test eax, eax */
    exitif(e, EQUAL);
  }
}

/* An interpreter helper can charge work, request a poll, or unwind. Both
** the helper and any side exit must see the current counter. */
static __attribute__((noinline, cold, section(".text.luthr_codegen")))
void budgetcall (Emitter *e, uintptr_t target, int guarded) {
  savebudget(e);
  call(e, target, 0);
  loadbudget(e);
  if (guarded) {
    emit(e, 0x85, 0xc0);  /* test eax, eax */
    exitif(e, EQUAL);
  }
}

static void loadbase (Emitter *e) {
  emit(e, 0x4d, 0x8b, 0xac, 0x24);  /* mov r13, [r12 + base] */
  word(e, offsetof(LuaLoopFrame, base));
}

static void indexarg (Emitter *e, unsigned reg, unsigned value) {
  emit(e, 0xb8 + reg);  /* mov 32-bit argument register, imm32 */
  word(e, value);
}

/* rax holds the cell. x86 loads provide the acquire ordering of
** luaF_tryloadshared. Only commit rdx/r8b after validating both words. */
static void loadwidecapture (Emitter *e, int integer) {
  emit(e, 0x48, 0x8b, 0x88);  /* mov rcx, [rax + sequence] */
  word(e, offsetof(UpVal, sequence));
  emit(e, 0xf6, 0xc1, LUA_CELL_WRITING);
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x8b, 0x90);  /* mov rdx, [rax + payload] */
  word(e, offsetof(UpVal, value) + offsetof(TValue, value_));
  if (integer) {
    emit(e, 0x80, 0xb8);
    word(e, offsetof(UpVal, value) + offsetof(TValue, tt_));
    emit(e, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
  }
  else {
    emit(e, 0x44, 0x0f, 0xb6, 0x80);  /* movzx r8d, byte [rax + tag] */
    word(e, offsetof(UpVal, value) + offsetof(TValue, tt_));
  }
  emit(e, 0x48, 0x83, 0xb8);  /* cmp qword [rax + integer], 0 */
  word(e, offsetof(UpVal, integer));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x39, 0x88);  /* cmp [rax + sequence], rcx */
  word(e, offsetof(UpVal, sequence));
  exitif(e, NOT_EQUAL);
}

/* The activation owns private slots and retains the live binding under its
** bounded claim. A shared read that races a wide store resumes at GETUPVAL. */
static void loadcapture (Emitter *e, int integer) {
  unsigned char *local, *wide, *open, *privatevalue, *integer_done, *wide_done;
  emit(e, 0x4c, 0x39, 0xb0);  /* cmp [rax + sharing], r14 */
  word(e, offsetof(UpVal, sharing));
  local = branch(e, EQUAL);
  emit(e, 0x48, 0x8b, 0x90);  /* mov rdx, [rax + packed integer] */
  word(e, offsetof(UpVal, integer));
  emit(e, 0x48, 0x85, 0xd2);  /* test rdx, rdx */
  wide = branch(e, EQUAL);
  emit(e, 0x48, 0x0f, 0xba, 0xfa, 63);  /* btc rdx, 63 */
  if (!integer) emit(e, 0x41, 0xb0, LUA_VNUMINT);  /* mov r8b, integer tag */
  integer_done = branch(e, 0);
  linkbranch(e, wide, e->next);
  loadwidecapture(e, integer);
  wide_done = branch(e, 0);
  linkbranch(e, local, e->next);
  emit(e, 0x48, 0x83, 0xb8);  /* cmp qword [rax + owner], 0 */
  word(e, offsetof(UpVal, owner));
  emit(e, 0);
  open = branch(e, NOT_EQUAL);
  emit(e, 0x48, 0x8d, 0x80);  /* lea rax, [rax + value] */
  word(e, offsetof(UpVal, value));
  privatevalue = branch(e, 0);
  linkbranch(e, open, e->next);
  emit(e, 0x48, 0x8b, 0x80);  /* mov rax, [rax + level] */
  word(e, offsetof(UpVal, level));
  emit(e, 0x49, 0x03, 0x86);  /* add rax, [r14 + stack] */
  word(e, offsetof(lua_State, stack.p));
  linkbranch(e, privatevalue, e->next);
  emit(e, 0x48, 0x8b, 0x10);  /* mov rdx, [rax + payload] */
  _Static_assert(offsetof(TValue, value_) == 0, "payload at slot start");
  if (integer) {
    emit(e, 0x80, 0x78, offsetof(TValue, tt_), LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
  }
  else emit(e, 0x44, 0x0f, 0xb6, 0x40, offsetof(TValue, tt_));
  linkbranch(e, integer_done, e->next);
  linkbranch(e, wide_done, e->next);
}

static void readstackcapture (Emitter *e, unsigned index, int integer) {
  emit(e, 0x49, 0x8b, 0x84, 0x24);  /* mov rax, [r12 + upval] */
  word(e, offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  loadcapture(e, integer);
}

static void storecapture (Emitter *e, unsigned a) {
  emit(e, 0x49, 0x89, 0x95);  /* mov [r13 + slot], rdx */
  word(e, slot(a));
  emit(e, 0x45, 0x88, 0x85);  /* mov [r13 + tag], r8b */
  word(e, tagoffset(a));
}

static __attribute__((noinline, cold, section(".text.luthr_codegen")))
void readupval (Emitter *e, unsigned a, unsigned b) {
  unsigned guards = e->nexits;
  unsigned char *done;
  emit(e, 0x49, 0x83, 0xbc, 0x24);  /* cmp qword [frame + detached], 0 */
  word(e, offsetof(LuaLoopFrame, detached));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x84, 0x24);  /* mov rax, [frame + closure] */
  word(e, offsetof(LuaLoopFrame, closure));
  emit(e, 0x48, 0x8b, 0x80);        /* mov rax, [rax + upval] */
  word(e, offsetof(LClosure, upvals) + b * sizeof(UpVal *));
  loadcapture(e, 0);
  storecapture(e, a);
  done = branch(e, 0);
  while (e->nexits > guards) linkbranch(e, e->exits[--e->nexits], e->next);
  emit(e, 0x4c, 0x89, 0xe7);        /* rdi = frame */
  argument(e, 6, a);
  indexarg(e, 2, b);
  if (e->iteration_budget) call(e, cast(uintptr_t, tryloopupval), 1);
  else budgetcall(e, cast(uintptr_t, getupval), 1);
  linkbranch(e, done, e->next);
}

static unsigned arrayborrowoffset (unsigned site) {
  return offsetof(LoopBorrows, arrays) + site * sizeof(LuaArrayBorrow);
}

static unsigned captureborrowoffset (const Emitter *e, unsigned site) {
  unsigned arrays = e->table_writes ? arrayborrowoffset(e->array_borrows) :
    e->integer_reads ? arrayborrowoffset(0) : 0;
  return arrays + site * sizeof(LuaCapturedField);
}

static void arrayborrowarg (Emitter *e, unsigned site) {
  emit(e, 0x4c, 0x8d, 0x8c, 0x24);  /* r9 = array borrow at rsp + offset */
  word(e, arrayborrowoffset(site));
}

/* Fast hits use the same layout, collector, and sentinel checks as the C
** accessor. x86-64 loads provide acquire ordering, and the locked compare
** cannot overwrite a cell a concurrent layout change has sealed or frozen. */
static __attribute__((noinline, cold, section(".text.luthr_codegen")))
unsigned char *borrowedindex (Emitter *e, unsigned site, unsigned table,
                                     unsigned key, unsigned value, int write,
                                     const TValue *constant) {
  unsigned borrow = e->scan ? offsetof(LuaScanCache, dense) : arrayborrowoffset(site);
  _Static_assert(offsetof(LuaScanArray, layout) == offsetof(LuaArrayBorrow, layout) &&
                 offsetof(LuaScanArray, first) == offsetof(LuaArrayBorrow, first),
                 "shared borrow offsets");
  unsigned char *misses[11], **miss = misses, *admitted = NULL, *linear, *done;
  _Static_assert(sizeof(Value) == 8, "packed cells are addressed by qword");
  _Static_assert(LUA_ARRAY_LANES == 8, "the packed prefix swaps two three-bit fields");
  _Static_assert(LUA_TABLE_WRITER_GROUP_MASK < INT32_MAX,
                 "the layout mask sign extends from an immediate");
  _Static_assert(LUA_PART_FROZEN + 1 == LUA_ARRAY_SEALED,
                 "the packed write rejects two adjacent sentinels");
  if (constant != NULL && !luaH_arrayintfits(constant)) return NULL;

  /* An ordinary hash site never fills the borrow. Test identity first to
  ** reach the C handler before doing any of the array checks. */
  emit(e, 0x49, 0x8b, 0xb5);  /* mov rsi, [r13 + table] */
  word(e, slot(table));
  emit(e, 0x48, 0x3b, 0xb4, 0x24);  /* cmp rsi, [rsp + borrow.table] */
  word(e, borrow + offsetof(LuaArrayBorrow, table));
  *miss++ = branch(e, NOT_EQUAL);
  comparetag(e, table, ctb(LUA_VTABLE));
  *miss++ = branch(e, NOT_EQUAL);
  comparetag(e, key, LUA_VNUMINT);
  *miss++ = branch(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x95);  /* mov rdx, [r13 + key] */
  word(e, slot(key));
  if (e->scan) {
    emit(e, 0x48, 0xff, 0xca);  /* dec rdx */
    emit(e, 0x8b, 0x8c, 0x24);
    word(e, borrow + offsetof(LuaScanArray, size));
    emit(e, 0x83, 0xe1, 0x100 - LUA_ARRAY_STRIPE);  /* complete stripes only */
  }
  else {
    emit(e, 0x8b, 0x8c, 0x24);  /* mov ecx, [rsp + borrow.index] */
    word(e, borrow + offsetof(LuaArrayBorrow, index));
    emit(e, 0x48, 0x29, 0xca);  /* sub rdx, rcx */
    emit(e, 0x0f, 0xb7, 0x8c, 0x24);  /* movzx ecx, word [rsp + borrow.size] */
    word(e, borrow + offsetof(LuaArrayBorrow, size));
  }
  emit(e, 0x48, 0x39, 0xca);  /* cmp rdx, rcx */
  *miss++ = branch(e, ABOVE_EQUAL);
  emit(e, 0x48, 0x8b, 0x8e);  /* mov rcx, [rsi + sequence] */
  word(e, offsetof(Table, sequence));
  emit(e, 0x48, 0x33, 0x8c, 0x24);  /* xor rcx, [rsp + borrow.layout] */
  word(e, borrow + offsetof(LuaArrayBorrow, layout));
  emit(e, 0x48, 0xf7, 0xc1);  /* test rcx, sign-extended layout mask */
  word(e, ~cast_uint(LUA_TABLE_WRITER_GROUP_MASK));
  *miss++ = branch(e, NOT_EQUAL);
  if (e->array_batch) {
    /* An admitted writer keeps the strong layout in place. A stop can
    ** finish only after this bounded burst leaves admission. */
    emit(e, 0x4c, 0x8b, 0x94, 0x24);  /* mov r10, [rsp + array_table] */
    word(e, offsetof(LoopBorrows, array_table));
    emit(e, 0x4c, 0x39, 0xd6);  /* cmp rsi, r10 */
    admitted = branch(e, EQUAL);
  }
  emit(e, 0x49, 0x8b, 0x8e);  /* mov rcx, [r14 + global] */
  word(e, offsetof(lua_State, l_G));
  emit(e, 0x48, 0xf7, 0x81);  /* test qword [rcx + world.control], imm32 */
  word(e, offsetof(global_State, world) + offsetof(LuaWorld, control));
  word(e, LUA_MARK_ACTIVE | (write ? LUA_WORLD_STOPPED : 0));
  *miss++ = branch(e, NOT_EQUAL);
  if (write) {
    emit(e, 0xf6, 0x86);  /* test byte [rsi + table.flags], imm8 */
    word(e, offsetof(Table, flags));
    emit(e, LUA_TABLE_STRING_INDEX | LUA_TABLE_STRING_RANGES);
    *miss++ = branch(e, NOT_EQUAL);
  }
  if (admitted != NULL) linkbranch(e, admitted, e->next);

  if (e->scan) {
    /* Exchange the low two groups of three bits, keeping the stripe number. */
    emit(e, 0x89, 0xd1,         /* mov ecx, edx */
            0xc1, 0xe9, 3,      /* shr ecx, 3 */
            0x31, 0xd1,         /* xor ecx, edx */
            0x83, 0xe1, 7,      /* and ecx, 7 */
            0x6b, 0xc9, 9,      /* imul ecx, ecx, 9 */
            0x31, 0xca);        /* xor edx, ecx */
  }
  else {
    emit(e, 0x80, 0xbc, 0x24);  /* cmp byte [rsp + borrow.transposed], 0 */
    word(e, borrow + offsetof(LuaArrayBorrow, transposed));
    emit(e, 0);
    linear = branch(e, EQUAL);
    emit(e, 0x89, 0xd1,         /* mov ecx, edx */
            0x83, 0xe2, 7,      /* and edx, 7 */
            0xc1, 0xe2, 3,      /* shl edx, 3 */
            0xc1, 0xe9, 3,      /* shr ecx, 3 */
            0x09, 0xca);        /* or edx, ecx */
    linkbranch(e, linear, e->next);
  }
  emit(e, 0x48, 0x8b, 0xbc, 0x24);  /* mov rdi, [rsp + borrow.first] */
  word(e, borrow + offsetof(LuaArrayBorrow, first));
  emit(e, 0x48, 0xf7, 0xda);  /* neg rdx */
  immediate(e, 8, l_castS2U(LUA_ARRAY_SEALED));
  if (write) {
    unsigned char *stored = NULL;
    if (constant == NULL) {
      comparetag(e, value, LUA_VNUMINT);
      *miss++ = branch(e, NOT_EQUAL);
      emit(e, 0x49, 0x8b, 0x8d);  /* mov rcx, [r13 + value] */
      word(e, slot(value));
      emit(e, 0x4c, 0x39, 0xc1);  /* cmp rcx, r8 */
      *miss++ = branch(e, LESS_EQUAL);
    }
    else immediate(e, 1, l_castS2U(ivalue(constant)));
    if (e->array_batch) {
      unsigned char *unclaimed;
      emit(e, 0x4c, 0x39, 0xd6);  /* cmp rsi, r10 */
      unclaimed = branch(e, NOT_EQUAL);
      emit(e, 0x48, 0x89, 0x0c, 0xd7);  /* mov [rdi + rdx*8], rcx */
      stored = branch(e, 0);
      linkbranch(e, unclaimed, e->next);
    }
    emit(e, 0x48, 0x8b, 0x04, 0xd7);  /* mov rax, [rdi + rdx*8] */
    emit(e, 0x49, 0xff, 0xc8);  /* dec r8, to LUA_PART_FROZEN */
    emit(e, 0x49, 0x89, 0xc1);  /* mov r9, rax */
    emit(e, 0x4d, 0x29, 0xc1);  /* sub r9, r8 */
    emit(e, 0x49, 0x83, 0xf9, 1);  /* cmp r9, 1, excluding frozen and sealed */
    *miss++ = branch(e, BE);
    emit(e, 0xf0, 0x48, 0x0f, 0xb1, 0x0c, 0xd7);  /* lock cmpxchg [rdi + rdx*8], rcx */
    *miss++ = branch(e, NOT_EQUAL);
    if (stored != NULL) linkbranch(e, stored, e->next);
    charge(e);
  }
  else {
    emit(e, 0x48, 0x8b, 0x04, 0xd7);  /* mov rax, [rdi + rdx*8] */
    emit(e, 0x4c, 0x39, 0xc0);  /* cmp rax, r8 */
    *miss++ = branch(e, LESS_EQUAL);
    storevalue(e, value);
    storetag(e, value, LUA_VNUMINT);
  }
  done = branch(e, 0);
  for (unsigned char **patch = misses; patch < miss; ++patch)
    linkbranch(e, *patch, e->next);
  return done;
}

/* A native site has its own hint, so the constant key is implicit.
** Validate the layout after sampling the live cell. Packed integers
** carry a tag in the word, even if the table layout is unchanged. */
static unsigned char *scanrecord (Emitter *e, unsigned site,
                                  unsigned receiver, unsigned dst) {
  unsigned offset = offsetof(LuaScanCache, fields) + site * sizeof(LuaRecordBorrow);
  unsigned char *misses[4], *plain, *done;
  _Static_assert(sizeof(Value) == 8, "eight-byte record payloads");
  _Static_assert(LUA_RECORD_FROZEN == UINT64_MAX && LUA_VNUMINT != 255,
                 "packed integer test must reject frozen cells");
  comparetag(e, receiver, ctb(LUA_VTABLE));
  exitif(e, NOT_EQUAL);
  emit(e, 0x4d, 0x8b, 0x95);  /* r10 = receiver */
  word(e, slot(receiver));
  emit(e, 0x4c, 0x8d, 0x84, 0x24);  /* r8 = hint */
  word(e, offset);
  emit(e, 0x4d, 0x3b, 0x10);  /* cmp r10, [r8] */
  misses[0] = branch(e, NOT_EQUAL);
  emit(e, 0x41, 0x8b, 0x48, offsetof(LuaRecordBorrow, index));
  emit(e, 0x49, 0x8b, 0x84, 0xca);  /* rax = inline payload */
  word(e, sizeof(Table));
  emit(e, 0x49, 0x8b, 0x92);
  word(e, offsetof(Table, sequence));
  emit(e, 0x49, 0x33, 0x50, offsetof(LuaRecordBorrow, layout));
  emit(e, 0x48, 0xf7, 0xc2);
  word(e, ~cast_uint(LUA_TABLE_WRITER_GROUP_MASK));
  misses[1] = branch(e, NOT_EQUAL);
  emit(e, 0x41, 0x0f, 0xb6, 0x48, offsetof(LuaRecordBorrow, kind));
  emit(e, 0x80, 0xf9, LUA_RECORD_FLOAT);
  misses[2] = branch(e, EQUAL);
  emit(e, 0x80, 0xf9, LUA_RECORD_PACKED);
  plain = branch(e, NOT_EQUAL);
  emit(e, 0x3c, LUA_VNUMINT);  /* cmp al, integer */
  misses[3] = branch(e, NOT_EQUAL);
  /* Undo the 56-bit bias and sign-extend, as in luaH_unpackrecord. */
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63, 0x48, 0xc1, 0xf8, 8);  /* btc; sar */
  emit(e, 0xb1, LUA_VNUMINT);
  linkbranch(e, plain, e->next);
  storevalue(e, dst);
  emit(e, 0x41, 0x88, 0x8d);  /* mov [r13 + tag], cl */
  word(e, tagoffset(dst));
  done = branch(e, 0);
  for (unsigned i = 0; i < 4; i++) linkbranch(e, misses[i], e->next);
  return done;
}

static void readtable (Emitter *e, const Proto *p, OpCode op,
                       unsigned a, unsigned b, unsigned c, unsigned site) {
  unsigned char *done = op == OP_GETTABLE && (e->table_writes || e->scan)
    ? borrowedindex(e, site, b, c, a, 0, NULL) : NULL;
  if (op == OP_GETFIELD && site < LUA_SCAN_FIELDS)
    done = scanrecord(e, site, b, a);
  switch (op) {
    case OP_GETUPVAL:
      readupval(e, a, b);
      break;
    case OP_GETTABUP:
      emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
      argument(e, 6, a);          /* rsi = destination */
      indexarg(e, 2, b);          /* edx = upvalue number */
      immediate(e, 1, cast(uintptr_t, &p->k[c]));  /* rcx = key */
      if (e->capture_borrows != 0) {
        emit(e, 0x4c, 0x8d, 0x84, 0x24);  /* lea r8, [rsp + captured field] */
        word(e, captureborrowoffset(e, site));
        call(e, cast(uintptr_t, getborrowedtabup), 1);
      }
      else call(e, cast(uintptr_t, gettabup), 1);
      break;
    default:
      emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
      argument(e, 6, a);          /* rsi = destination */
      argument(e, 2, b);          /* rdx = receiver */
      if (op == OP_GETFIELD) {
        immediate(e, 1, cast(uintptr_t, &p->k[c]));
        if (site < LUA_SCAN_FIELDS) call(e, cast(uintptr_t, scanfield), 1);
        else call(e, cast(uintptr_t, getfield), 1);
      }
      else if (op == OP_GETI) {
        indexarg(e, 1, c);
        call(e, cast(uintptr_t, getinteger), 1);
      }
      else {
        argument(e, 1, c);
        if (e->table_writes || e->integer_reads) {
          emit(e, 0x49, 0x89, 0xe0);  /* r8 = borrowed table storage at rsp */
          if (e->table_writes) arrayborrowarg(e, site);
          else emit(e, 0x45, 0x31, 0xc9);  /* xor r9d, r9d */
          call(e, cast(uintptr_t, getloopindex), 1);
        }
        else if (e->scan) {
          emit(e, 0x4c, 0x8d, 0x84, 0x24);
          word(e, offsetof(LuaScanCache, dense));
          call(e, cast(uintptr_t, scanindex), 1);
        }
        else call(e, cast(uintptr_t, gettable), 1);
      }
  }
  if (done != NULL) linkbranch(e, done, e->next);
}

/* A call that can drop admission invalidates the native stack's borrows. */
static void forgettableborrows (Emitter *e) {
  _Static_assert(offsetof(LuaHashBorrow, table) == 0 &&
                   offsetof(LuaArrayBorrow, table) == 0,
                 "the first borrow word is its validity guard");
  if (e->table_writes || e->integer_reads) {
    unsigned i;
    emit(e, 0x31, 0xc0);  /* xor eax, eax */
    emit(e, 0x48, 0x89, 0x04, 0x24);  /* mov [rsp], rax */
    emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_read.table], rax */
    word(e, offsetof(LoopBorrows, integer_read) + offsetof(LuaIntegerBorrow, table));
    for (i = 0; e->table_writes && i < e->array_borrows; ++i) {
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + offset], rax */
      word(e, arrayborrowoffset(i));
    }
  }
}

static void readfield (Emitter *e, const Proto *p, unsigned pc,
                       unsigned a, unsigned b, unsigned c) {
  unsigned char *ordinary, *done;
  comparetag(e, b, ctb(LUA_VUSERDATA));
  ordinary = branch(e, NOT_EQUAL);
  forgettableborrows(e);
  emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
  argument(e, 6, b);          /* rsi = receiver */
  immediate(e, 2, cast(uintptr_t, &p->k[c]));
  indexarg(e, 1, pc);         /* ecx = original instruction offset */
#if !defined(HARDSTACKTESTS)
  immediate(e, 8, luaW_packargument(&p->k[c]));
#else
  emit(e, 0x45, 0x31, 0xc0);  /* xor r8d, r8d */
#endif
  budgetcall(e, cast(uintptr_t, luaD_loopfieldmethod), 1);
  loadbase(e);
  opcodepc(e, pc + 1);
  exitif(e, NEGATIVE);         /* the completed call set a trap */
  done = branch(e, 0);
  linkbranch(e, ordinary, e->next);
  emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
  argument(e, 6, a);          /* rsi = destination */
  argument(e, 2, b);          /* rdx = receiver */
  immediate(e, 1, cast(uintptr_t, &p->k[c]));
  budgetcall(e, cast(uintptr_t, getfieldormethod), 1);
  charge(e);
  linkbranch(e, done, e->next);
}

static unsigned char *readownedrowfield (Emitter *e, const Proto *p,
    unsigned a, unsigned b, unsigned c, Instruction field) {
  emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
  argument(e, 6, a);          /* rsi = row */
  argument(e, 2, b);          /* rdx = array */
  argument(e, 1, c);          /* rcx = array index */
  immediate(e, 8, cast(uintptr_t, tsvalue(&p->k[GETARG_C(field)])));
  argument(e, 9, GETARG_A(field));
  budgetcall(e, cast(uintptr_t, getownedrowfield), 0);
  emit(e, 0x85, 0xc0);  /* test eax, eax */
  return branch(e, NOT_EQUAL);
}

static void writefield (Emitter *e, const Proto *p, int pc,
                        unsigned a, unsigned b, unsigned c) {
  emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
  argument(e, 6, a);           /* rsi = receiver */
  immediate(e, 2, cast(uintptr_t, &p->k[b]));
  if (TESTARG_k(p->code[pc])) immediate(e, 1, cast(uintptr_t, &p->k[c]));
  else argument(e, 1, c);
  emit(e, 0x41, 0xb8);  /* r8d = optional constructor field */
  word(e, cast_uint(luaV_recordfield(p, pc)));
  emit(e, 0x49, 0x89, 0xe1);  /* r9 = borrowed hash record at rsp */
  budgetcall(e, cast(uintptr_t, setfield), 1);
}

static __attribute__((noinline, cold, section(".text.luthr_codegen")))
unsigned char *equalitybranch (Emitter *e, const Proto *p, Instruction ins) {
  unsigned a = GETARG_A(ins), b = GETARG_B(ins);
  OpCode op = GET_OPCODE(ins);
  unsigned char *unequal_tags, *integers, *short_strings, *other_type;
  unsigned char *other_string, *identical, *compared;
  if (op == OP_EQK && ttisnil(&p->k[b])) {
    charge(e);
    comparetag(e, a, LUA_VNIL);
    return branch(e, GETARG_k(ins) ? EQUAL : NOT_EQUAL);
  }
  if (op == OP_EQ) {
    emit(e, 0x41, 0x0f, 0xb6, 0x85);  /* movzx eax, byte [r13 + tag a] */
    word(e, tagoffset(a));
    emit(e, 0x41, 0x38, 0x85);  /* cmp [r13 + tag b], al */
    word(e, tagoffset(b));
    unequal_tags = branch(e, NOT_EQUAL);
    emit(e, 0x3c, LUA_VNUMINT);  /* cmp al, integer */
    integers = branch(e, EQUAL);
    emit(e, 0x3c, ctb(LUA_VSHRSTR));
    short_strings = branch(e, EQUAL);
    emit(e, 0x3c, ctb(LUA_VLNGSTR));
    other_type = branch(e, NOT_EQUAL);
    /* Only identical long strings are decided by pointer equality. */
    loadvalue(e, a);
    emit(e, 0x49, 0x3b, 0x85);  /* cmp rax, [r13 + payload b] */
    word(e, slot(b));
    other_string = branch(e, NOT_EQUAL);
    indexarg(e, 0, 1);  /* eax = true */
    identical = branch(e, 0);
    linkbranch(e, integers, e->next);
    linkbranch(e, short_strings, e->next);
    loadvalue(e, a);
    emit(e, 0x49, 0x3b, 0x85);
    word(e, slot(b));
    emit(e, 0x0f, 0x94, 0xc0);  /* sete al */
    emit(e, 0x0f, 0xb6, 0xc0);  /* movzx eax, al */
    compared = branch(e, 0);
    linkbranch(e, unequal_tags, e->next);
    linkbranch(e, other_type, e->next);
    linkbranch(e, other_string, e->next);
  }
  argument(e, 7, a);
  if (op == OP_EQ) argument(e, 6, b);
  else immediate(e, 6, cast(uintptr_t, &p->k[b]));
  call(e, cast(uintptr_t, comparevalues), 0);
  emit(e, 0x85, 0xc0);  /* test eax, eax */
  exitif(e, NEGATIVE);
  if (op == OP_EQ) {
    linkbranch(e, identical, e->next);
    linkbranch(e, compared, e->next);
  }
  charge(e);
  emit(e, 0x85, 0xc0);
  return branch(e, GETARG_k(ins) ? NOT_EQUAL : EQUAL);
}


static void checkintegerloop (Emitter *e, unsigned control) {
  for (unsigned i = 0; i < 3; i++) {
    comparetag(e, control + i, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
  }
}

static void loadcontrol (Emitter *e, unsigned control) {
  emit(e, 0x4d, 0x8b, 0x9d);  /* mov r11, [r13 + count] */
  word(e, slot(control));
  emit(e, 0x4d, 0x8b, 0x95);  /* mov r10, [r13 + index] */
  word(e, slot(control + 2));
}

static void backedge (Emitter *e, unsigned control, unsigned words,
                      unsigned char *loop, int keepcontrol) {
  unsigned char *more, *again;
  if (!keepcontrol) {
    checkintegerloop(e, control);
    loadcontrol(e, control);
  }
  charge(e);
  emit(e, 0x4d, 0x85, 0xdb);  /* test r11, r11 */
  more = branch(e, NOT_EQUAL);
  opcodepc(e, words);
  exitif(e, 0);
  linkbranch(e, more, e->next);
  /* Publish both slots on every iteration, including before hook and
  ** budget exits. Reentry always starts from the current Lua stack. */
  emit(e, 0x49, 0xff, 0xcb);  /* dec r11 */
  emit(e, 0x4d, 0x89, 0x9d);  /* mov [r13 + count], r11 */
  word(e, slot(control));
  emit(e, 0x4d, 0x03, 0x95);  /* add r10, [r13 + step] */
  word(e, slot(control + 1));
  emit(e, 0x4d, 0x89, 0x95);  /* mov [r13 + index], r10 */
  word(e, slot(control + 2));
  again = branch(e, 0);
  linkbranch(e, again, loop);
}

static void preserveregisters (Emitter *e) {
  emit(e, 0xf3, 0x0f, 0x1e, 0xfa);  /* endbr64 */
  emit(e, 0x53, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57);
}

static unsigned framebytes (const Emitter *e) {
  if (e->scan) return sizeof(LuaScanCache);
  return captureborrowoffset(e, e->capture_borrows);
}

static void entryframe (Emitter *e) {
  preserveregisters(e);
  _Static_assert(offsetof(LoopBorrows, hash) == 0 &&
                   offsetof(LoopBorrows, arrays) % 16 == 0 &&
                   sizeof(LuaArrayBorrow) % 16 == 0 &&
                   sizeof(LuaCapturedField) % 16 == 0,
                 "the borrow record must keep call alignment");
  if (framebytes(e)) {
    emit(e, 0x48, 0x81, 0xec);  /* sub rsp, size */
    word(e, framebytes(e));
    if (e->scan) {
      _Static_assert(offsetof(LuaScanCache, fields) == 0 &&
                     offsetof(LuaRecordBorrow, table) == 0 &&
                     offsetof(LuaScanArray, table) == 0 &&
                     sizeof(LuaScanCache) % 16 == 0, "aligned scan hints");
      emit(e, 0x31, 0xc0);
      for (unsigned i = 0; i < LUA_SCAN_FIELDS; i++) {
        emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + hint.table], rax */
        word(e, i * sizeof(LuaRecordBorrow));
      }
      emit(e, 0x48, 0x89, 0x84, 0x24);
      word(e, offsetof(LuaScanCache, dense));
    }
    forgettableborrows(e);
    for (unsigned i = 0; i < e->capture_borrows; i++) {
      _Static_assert(offsetof(LuaCapturedField, cell) == 0,
                    "the first capture word is its validity guard");
      emit(e, 0x48, 0xc7, 0x84, 0x24);  /* mov qword [rsp + captured cell], 0 */
      word(e, captureborrowoffset(e, i));
      word(e, 0);
    }
    if (e->array_batch) {
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + array_table], rax (zero) */
      word(e, offsetof(LoopBorrows, array_table));
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_write.table], rax */
      word(e, offsetof(LoopBorrows, integer_write) + offsetof(LuaIntegerBorrow, table));
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_part], rax */
      word(e, offsetof(LoopBorrows, integer_part));
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_misses], rax */
      word(e, offsetof(LoopBorrows, integer_misses));
    }
  }
  emit(e, 0x49, 0x89, 0xfc);        /* r12 = frame */
  emit(e, 0x4d, 0x8b, 0xb4, 0x24);  /* mov r14, [r12 + thread] */
  word(e, offsetof(LuaLoopFrame, thread));
  loadbase(e);
  loadbudget(e);
}

static __attribute__((noinline, cold, section(".text.luthr_codegen")))
void leaveframe (Emitter *e) {
  savebudget(e);
  if (e->array_batch) {
    unsigned char *unclaimed;
    emit(e, 0x48, 0x8b, 0x84, 0x24);  /* mov rax, [rsp + array_table] */
    word(e, offsetof(LoopBorrows, array_table));
    emit(e, 0x48, 0x0b, 0x84, 0x24);  /* or rax, [rsp + integer_part] */
    word(e, offsetof(LoopBorrows, integer_part));
    unclaimed = branch(e, EQUAL);
    emit(e, 0x4c, 0x89, 0xf7, 0x48, 0x89, 0xe6);  /* rdi = thread; rsi = rsp */
    call(e, cast(uintptr_t, endindexbatch), 0);
    linkbranch(e, unclaimed, e->next);
  }
  emit(e, 0x89, 0xd8);  /* eax = exit PC offset */
  if (framebytes(e)) {
    emit(e, 0x48, 0x81, 0xc4);  /* add rsp, size */
    word(e, framebytes(e));
  }
  emit(e, 0x41, 0x5f, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c, 0x5b, 0xc3);
}

static void moveorload (Emitter *e, const Proto *p, Instruction ins) {
  unsigned a = GETARG_A(ins);
  switch (GET_OPCODE(ins)) {
    case OP_MOVE: case OP_TESTSET: {
      unsigned b = GETARG_B(ins);
      loadvalue(e, b);
      emit(e, 0x41, 0x0f, 0xb6, 0x95);  /* movzx edx, byte [tag] */
      word(e, tagoffset(b));
      storevalue(e, a);
      emit(e, 0x41, 0x88, 0x95);        /* mov byte [tag], dl */
      word(e, tagoffset(a));
      break;
    }
    case OP_LOADI:
      immediate(e, 0, l_castS2U(GETARG_sBx(ins)));
      storevalue(e, a);
      storetag(e, a, LUA_VNUMINT);
      break;
    case OP_LOADTRUE: case OP_LOADFALSE:
      storetag(e, a, GET_OPCODE(ins) == OP_LOADTRUE ? LUA_VTRUE : LUA_VFALSE);
      break;
    case OP_LOADF: {
      double value = cast_num(GETARG_sBx(ins));
      uint64_t bits;
      memcpy(&bits, &value, sizeof(bits));
      immediate(e, 0, bits);
      storevalue(e, a);
      storetag(e, a, LUA_VNUMFLT);
      break;
    }
    default: {
      const TValue *value = &p->k[GETARG_Bx(ins)];
      lua_assert(GET_OPCODE(ins) == OP_LOADK);
      /* The active frame's prototype retains its immutable constants. */
      immediate(e, 0, ttisnil(value) ? 0 : val_(value).bits);
      storevalue(e, a);
      storetag(e, a, rawtt(value));
      break;
    }
  }
}


/* These operations use only stack operands and constants. Their emitted
** code preserves r10/r11 and exits before calling a metamethod. */
static int localoperation (OpCode op) {
  return op == OP_MOVE || op == OP_LOADK || op == OP_LOADI ||
         op == OP_LOADF || op == OP_LOADTRUE || op == OP_LOADFALSE ||
         (op >= OP_ADDI && op <= OP_MMBINK);
}

#if !defined(HARDSTACKTESTS)
static uintptr_t literalargument (const Proto *p, Instruction ins) {
  TValue value;
  switch (GET_OPCODE(ins)) {
    case OP_LOADK: return luaW_packargument(&p->k[GETARG_Bx(ins)]);
    case OP_LOADI: setivalue(&value, GETARG_sBx(ins)); break;
    case OP_LOADF: setfltvalue(&value, cast_num(GETARG_sBx(ins))); break;
    case OP_LOADTRUE: setbtvalue(&value); break;
    case OP_LOADFALSE: setbfvalue(&value); break;
    default: return 0;
  }
  return luaW_packargument(&value);
}

/* A publisher runs with the ordinary stack ticket after installing the
** C frame. Literal words come from its live prototype. An incoming jump
** cuts off the knowledge before its target, including any skipped loads. */
static __attribute__((noinline, cold)) uintptr_t argumentpublisher (
    Emitter *e, const Proto *p,
    const Instruction *body, unsigned pc, unsigned base, unsigned count) {
  uintptr_t literals[MAXARG_A + 1] = {0};
  unsigned first = pc, i, dynamic = 0, known = 0;
  unsigned limit = count < LUA_NATIVE_ARGUMENTS ? count : LUA_NATIVE_ARGUMENTS;
  unsigned char *skip, *entry;
  if (limit < 3) return 0;
  while (first != 0 && localoperation(GET_OPCODE(body[first - 1]))) --first;
  if (pc - first < 3) return 0;
  for (i = 0; i < first; ++i) {
    if (GET_OPCODE(body[i]) == OP_JMP) {
      unsigned target = cast_uint(cast_int(i) + 1 + GETARG_sJ(body[i]));
      if (target > first && target <= pc) first = target;
    }
  }
  for (i = first; i < pc; ++i) {
    Instruction setup = body[i];
    OpCode op = GET_OPCODE(setup);
    /* Compiled arithmetic only writes its destination. Its metamethod
    ** instruction is reached after a side exit, which skips publication. */
    if (testMMMode(op)) continue;
    literals[GETARG_A(setup)] = op == OP_MOVE
      ? literals[GETARG_B(setup)] : literalargument(p, setup);
  }
  for (i = 0; i < limit; ++i) {
    if (literals[base + i] == 0) dynamic |= 1u << i;
    else ++known;
  }
  if (known < 3) return 0;
  skip = branch(e, 0);
  entry = e->next;
  emit(e, 0xf3, 0x0f, 0x1e, 0xfa);  /* endbr64 */
  for (i = 0; i < limit; ++i) {
    if ((dynamic >> i) & 1u) continue;
    immediate(e, 0, literals[base + i]);
    emit(e, 0x48, 0x89, 0x87);  /* release store to [rdi + argument offset] */
    word(e, offsetof(LuaStackGate, arguments) + i * sizeof(uintptr_t));
  }
  if (dynamic != 0) {
    indexarg(e, 2, dynamic);  /* edx = remaining argument positions */
    immediate(e, 0, cast(uintptr_t, luaW_publishdynamicarguments));
    emit(e, 0xff, 0xe0);  /* tail call with the original gate and argument base */
  }
  else emit(e, 0xc3);
  linkbranch(e, skip, e->next);
  return cast(uintptr_t, entry);
}
#endif


/* These opcodes can run with a writer admitted and space for a whole
** iteration reserved. Lookups are nonparking. A slow store has a budget
** checkpoint of its own because the write barrier can request a poll. */
static int boundedloopop (OpCode op) {
  switch (op) {
    case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
    case OP_LOADTRUE: case OP_LOADFALSE: case OP_LFALSESKIP:
    case OP_GETUPVAL: case OP_GETTABUP: case OP_SELF:
    case OP_GETI: case OP_GETTABLE: case OP_SETTABLE:
    case OP_EQ: case OP_EQK: case OP_TEST: case OP_TESTSET: case OP_JMP:
    case OP_UNM: case OP_ADDI: case OP_ADD: case OP_SUB: case OP_MUL:
    case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_MODK: case OP_IDIVK:
    case OP_MMBIN: case OP_MMBINI: case OP_MMBINK:  /* interpreter side exits */
      return 1;
    default: return 0;
  }
}

/* A loop-entry constructor can initialize its complete shape in one step
** when its field operands already exist. The validated loop has forward
** branches, and the constructor prefix contains only straight-line stores. */
static const LuaRecordSite * recordprefix (const Proto *p, int start,
                                           unsigned last, unsigned *fields) {
  const LuaRecordSite *record = luaF_recordsite(p, start);
  const Instruction *body = p->code + start;
  unsigned i, count;
  int reg;
  if (record == NULL || record->keys == 0 || record->projection != 0)
    return NULL;
  count = luaH_recordcount(record->keys);
  if (count + 2 > last) return NULL;
  reg = GETARG_A(body[0]);
  for (i = 0; i < count; ++i) {
    Instruction ins = body[i + 2];
    if (GET_OPCODE(ins) != OP_SETFIELD || GETARG_A(ins) != reg ||
        (!TESTARG_k(ins) && GETARG_C(ins) >= reg) ||
        luaV_recordfield(p, start + cast_int(i + 2)) != cast_int(i))
      return NULL;
  }
  *fields = count;
  return record;
}

#include "ljit_trace_x86_64.h"

/* Numeric scan operands are guarded before touching the destination.
** A float, a user-defined operator or an exceptional divisor returns
** to the original instruction with both operands still live. */
static void readintegerop (Emitter *e, const Proto *p, OpCode op,
                           unsigned a, unsigned b, unsigned c) {
  int constant = op == OP_BANDK || op == OP_BORK || op == OP_BXORK;
  comparetag(e, b, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  if (constant) {
    if (!ttisinteger(&p->k[c])) { exitif(e, 0); return; }
    immediate(e, 1, l_castS2U(ivalue(&p->k[c])));
  }
  else {
    comparetag(e, c, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
    emit(e, 0x49, 0x8b, 0x8d);  /* mov rcx, [r13 + payload] */
    word(e, slot(c));
  }
  loadvalue(e, b);
  if (op == OP_IDIV) tracediv(e);
  else {
    unsigned operation = (op == OP_BAND || op == OP_BANDK) ? 0x21 :
                         (op == OP_BOR || op == OP_BORK) ? 0x09 : 0x31;
    emit(e, 0x48, operation, 0xc8);  /* and/or/xor rax, rcx */
  }
  storevalue(e, a);
  storetag(e, a, LUA_VNUMINT);
}

__attribute__((cold, section(".text.luthr_codegen")))
int luaJ_emit (const Proto *p, const LuaLoopSite *site,
               unsigned char *code, size_t capacity) {
  Emitter e = { .next = code, .end = code + capacity };
  const Instruction *body = p->code + site->pc;
  unsigned pc, last = site->words - 1, control = GETARG_A(body[last]);
  unsigned char *loop;
  unsigned char *positions[LUA_LOOP_MAX_WORDS] = {NULL};
  NativeJump jumps[LUA_LOOP_MAX_WORDS];
  unsigned njumps = 0, array_site = 0, capture_site = 0, field_site = 0;
  int array_writes = 0, can_park = 0, keepcontrol = 1;
  _Static_assert(sizeof(lua_Integer) == 8 && sizeof(lua_Number) == 8,
                 "x86 loop primitives implement the 64-bit Lua number model");
  _Static_assert(LUA_LOOP_MAX_WORDS <= 64, "the failed claims fit the site mask");
  if (site->flags == LUA_LOOP_WHILE) return emittrace(&e, p, site);
  for (pc = 0; pc < last; pc++) {
    OpCode op = GET_OPCODE(body[pc]);
    if (op == OP_SETFIELD || op == OP_SETTABLE) e.table_writes = 1;
    if (op == OP_GETTABLE || op == OP_SETTABLE) ++e.array_borrows;
    if (op == OP_GETTABLE) e.integer_reads = 1;
    if (op == OP_GETTABUP) ++e.capture_borrows;
    array_writes |= op == OP_SETTABLE;
    can_park |= !boundedloopop(op);
    keepcontrol &= localoperation(op);
  }
  e.scan = site->flags == LUA_LOOP_READ;
  e.iteration_budget = !can_park || e.scan;
  if (can_park || e.scan) e.integer_reads = 0;
  if (can_park || e.scan) e.capture_borrows = 0;
  e.array_batch = array_writes && !can_park;
  entryframe(&e);
  opcodepc(&e, 0);
  checkintegerloop(&e, control);
  if (e.scan) {
    /* Starting a trace requires quiescence. The scan cannot park or
    ** call user code between this test and its next poll. */
    emit(&e, 0x49, 0x8b, 0x8e);
    word(&e, offsetof(lua_State, l_G));
    emit(&e, 0x48, 0xf7, 0x81);
    word(&e, offsetof(global_State, world) + offsetof(LuaWorld, control));
    word(&e, LUA_MARK_ACTIVE);
    exitif(&e, NOT_EQUAL);
  }
  /* Loop validation excludes writes to all three control slots. Only
  ** carry their values across a body that cannot call out or park. */
  if (keepcontrol) loadcontrol(&e, control);
  loop = e.next;
  opcodepc(&e, 0);
  checkhooks(&e);
  if (e.iteration_budget) checkbudget(&e, site->words);
  for (pc = 0; pc <= last; pc++) {
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    /* Some instructions use the same bit positions in a different format. */
    unsigned b = getarg(ins, POS_B, SIZE_B), c = getarg(ins, POS_C, SIZE_C);
    positions[pc] = e.next;
    beginstep(&e, pc);
    switch (op) {
      case OP_FORLOOP:
        backedge(&e, control, site->words, loop, keepcontrol);
        continue;
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
      case OP_LOADTRUE: case OP_LOADFALSE:
        moveorload(&e, p, ins);
        break;
      case OP_LFALSESKIP:
        storetag(&e, a, LUA_VFALSE);
        charge(&e);
        jumps[njumps++] = (NativeJump){branch(&e, 0), pc + 2};
        continue;
      case OP_UNM:
        negate(&e, a, b);
        break;
      case OP_GETFIELD:
        if (e.scan) {
          readtable(&e, p, op, a, b, c, field_site++);
          break;
        }
        readfield(&e, p, pc, a, b, c);
        continue;
      case OP_SELF:
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        argument(&e, 6, a);          /* rsi = callee slot */
        argument(&e, 2, b);          /* rdx = receiver slot */
        immediate(&e, 1, cast(uintptr_t, &p->k[c]));
        call(&e, cast(uintptr_t, getself), 1);
        break;
      case OP_LT: case OP_LE: case OP_EQ: case OP_EQK: {
        if (e.scan && op != OP_EQK) {
          unsigned condition = tracecondition(op);
          comparetag(&e, a, LUA_VNUMINT);
          exitif(&e, NOT_EQUAL);
          comparetag(&e, b, LUA_VNUMINT);
          exitif(&e, NOT_EQUAL);
          charge(&e);
          loadvalue(&e, a);
          emit(&e, 0x49, 0x3b, 0x85);  /* cmp rax, [r13 + payload b] */
          word(&e, slot(b));
          ++pc;
          jumps[njumps++] = (NativeJump){
            branch(&e, GETARG_k(ins) ? condition : condition ^ 1),
            cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc]))};
          continue;
        }
        unsigned char *patch = equalitybranch(&e, p, ins);
        ++pc;  /* the comparison's following JMP */
        jumps[njumps++] = (NativeJump){patch,
          cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc]))};
        continue;
      }
      case OP_TEST: case OP_TESTSET: {
        unsigned source = op == OP_TESTSET ? b : a;
        int truthy = GETARG_k(ins);
        unsigned char *nil, *skip;
        comparetag(&e, source, LUA_VNIL);
        nil = branch(&e, EQUAL);
        comparetag(&e, source, LUA_VFALSE);
        skip = branch(&e, truthy ? EQUAL : NOT_EQUAL);
        if (!truthy) linkbranch(&e, nil, e.next);
        if (op == OP_TESTSET) moveorload(&e, p, ins);
        charge(&e);
        ++pc;  /* the conditional's following JMP */
        jumps[njumps++] = (NativeJump){branch(&e, 0),
          cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc]))};
        if (truthy) linkbranch(&e, nil, e.next);
        linkbranch(&e, skip, e.next);
        charge(&e);
        continue;
      }
      case OP_JMP:
        charge(&e);
        jumps[njumps++] = (NativeJump){branch(&e, 0),
          cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins))};
        continue;
#if !defined(HARDSTACKTESTS)
      case OP_CALL: {
        uintptr_t publish;
        if (e.scan) {
          exitif(&e, 0);
          continue;
        }
        if (!(site->flags & LUA_LOOP_BOUNDED)) {
          lua_assert(b == 2 && c == 1);
          emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
          argument(&e, 6, a);
          call(&e, cast(uintptr_t, tryloopassert), 1);
          charge(&e);
          continue;
        }
        publish = b > 1 ? argumentpublisher(&e, p, body, pc, a + 1, b - 1) : 0;
        forgettableborrows(&e);
        emit(&e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
        argument(&e, 6, a);
        indexarg(&e, 2, pc);
        if (publish != 0) immediate(&e, 1, publish);
        else emit(&e, 0x31, 0xc9);  /* rcx = optional argument publisher */
        budgetcall(&e, cast(uintptr_t, b != 0 && c == 1 ? luaD_tryloopcall
                                                       : luaD_tryloopresults), 1);
        loadbase(&e);
        opcodepc(&e, pc + 1);
        exitif(&e, NEGATIVE);
        continue;
      }
#endif
      case OP_GETTABLE: {
        Instruction field = body[pc + 1];
        unsigned char *done = NULL;
        if (!e.scan &&
            GET_OPCODE(field) == OP_GETFIELD && GETARG_B(field) == a)
          done = readownedrowfield(&e, p, a, b, c, field);
        readtable(&e, p, op, a, b, c, array_site++);
        if (done == NULL) break;
        charge(&e);
        positions[++pc] = e.next;  /* independent entry for a forward jump */
        beginstep(&e, pc);
        readfield(&e, p, pc, GETARG_A(field), a, GETARG_C(field));
        linkbranch(&e, done, e.next);
        continue;
      }
      case OP_GETTABUP:
        readtable(&e, p, op, a, b, c, capture_site++);
        break;
      case OP_GETUPVAL: case OP_GETI:
        readtable(&e, p, op, a, b, c, 0);
        break;
      case OP_SETFIELD:
        writefield(&e, p, site->pc + cast_int(pc), a, b, c);
        continue;  /* charge is part of the call */
      case OP_SETTABLE: {
        const TValue *constant = TESTARG_k(ins) ? &p->k[c] : NULL;
        unsigned char *done = borrowedindex(&e, array_site, a, b, c, 1, constant);
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        argument(&e, 6, a);
        argument(&e, 2, b);
        if (constant != NULL) immediate(&e, 1, cast(uintptr_t, constant));
        else argument(&e, 1, c);
        emit(&e, 0x49, 0x89, 0xe0);  /* r8 = borrowed hash record at rsp */
        arrayborrowarg(&e, array_site++);
        budgetcall(&e, e.array_batch ? cast(uintptr_t, setbatchindex) :
                                      cast(uintptr_t, setindex), 1);
        if (e.iteration_budget) {
          opcodepc(&e, pc + 1);
          checkbudget(&e, last - pc);
        }
        if (done != NULL) linkbranch(&e, done, e.next);
        continue;  /* either store path charges the instruction */
      }
      case OP_NEWTABLE: {
        unsigned fields;
        const LuaRecordSite *record = pc == 0
          ? recordprefix(p, site->pc, last, &fields) : NULL;
        if (record != NULL) {
          emit(&e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
          immediate(&e, 6, cast(uintptr_t, record));
          indexarg(&e, 2, fields);
          budgetcall(&e, cast(uintptr_t, luaV_trylooprecord), 0);
          emit(&e, 0x85, 0xc0);  /* test eax, eax */
          jumps[njumps++] = (NativeJump){branch(&e, NOT_EQUAL), 2 + fields};
          checkbudget(&e, 1);  /* the nursery can request a poll on a miss */
        }
        forgettableborrows(&e);
        charge(&e);
        opcodepc(&e, pc + 2);
        emit(&e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
        indexarg(&e, 6, pc);
        budgetcall(&e, cast(uintptr_t, luaV_loopnewtable), 1);
        loadbase(&e);
        pc++;  /* the helper consumes EXTRAARG */
        continue;
      }
      case OP_BAND: case OP_BOR: case OP_BXOR: case OP_IDIV:
      case OP_BANDK: case OP_BORK: case OP_BXORK:
        readintegerop(&e, p, op, a, b, c);
        pc++;
        break;
      case OP_IDIVK: case OP_MODK:
        divide(&e, op, a, b, l_castS2U(ivalue(&p->k[c])));
        pc++;  /* successful numeric operation skips the metamethod */
        break;
      case OP_ADDI:
        arith(&e, op, a, b, 0, l_castS2U(GETARG_sC(ins)), 1, 0);
        pc++;
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK:
        arith(&e, op, a, b, 0, val_(&p->k[c]).bits, 1, ttisfloat(&p->k[c]));
        pc++;
        break;
      case OP_ADD: case OP_SUB: case OP_MUL:
        arith(&e, op, a, b, c, 0, 0, 0);
        pc++;
        break;
      default:
        return 0;
    }
    charge(&e);
  }
  for (pc = 0; pc < njumps; pc++) {
    lua_assert(jumps[pc].target <= last && positions[jumps[pc].target] != NULL);
    linkbranch(&e, jumps[pc].patch, positions[jumps[pc].target]);
  }
  for (pc = 0; pc < e.nexits; pc++)
    linkbranch(&e, e.exits[pc], e.next);
  leaveframe(&e);
  return !e.failed;
}

/* The claim retains cells until the body exits. Resolve the closure's
** live binding at each access because another task can join an upvalue. */
static void sharedcapture (Emitter *e, unsigned index) {
  emit(e, 0x49, 0x8b, 0x94, 0x24);  /* mov rdx, [r12 + upval] */
  word(e, offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  emit(e, 0x48, 0x83, 0xba);  /* cmp qword [rdx + sharing], shared */
  word(e, offsetof(UpVal, sharing));
  emit(e, LUA_OBJECT_SHARED);
  exitif(e, NOT_EQUAL);
}

static void loadstringlength (Emitter *e, unsigned source) {
  unsigned char *is_short;
  emit(e, 0x41, 0x0f, 0xb6, 0x95);  /* movzx edx, byte [r13 + tag] */
  word(e, tagoffset(source));
  emit(e, 0x83, 0xe2, novariant(0xff));  /* and edx, basic type mask */
  emit(e, 0x80, 0xfa, LUA_TSTRING);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x95);  /* mov rdx, [r13 + source] */
  word(e, slot(source));
  emit(e, 0x4c, 0x0f, 0xbe, 0x82);  /* movsx r8, byte [rdx + shrlen] */
  word(e, offsetof(TString, shrlen));
  emit(e, 0x4d, 0x85, 0xc0);  /* test r8, r8 */
  is_short = branch(e, NONNEGATIVE);
  emit(e, 0x4c, 0x8b, 0x82);  /* mov r8, [rdx + lnglen] */
  word(e, offsetof(TString, u.lnglen));
  linkbranch(e, is_short, e->next);
}

static void storelength (Emitter *e, unsigned dst) {
  emit(e, 0x4d, 0x89, 0x85);  /* mov [r13 + payload], r8 */
  word(e, slot(dst));
  storetag(e, dst, LUA_VNUMINT);
}

/* Carry the packed integer through the addition. Its sign-bit encoding
** preserves modular addition. All guards precede the first write, so a
** miss falls through to the original compiled instructions. */
static void captureadd (Emitter *e, const Proto *p, unsigned pc,
                         NativeJump *jumps, unsigned *njumps) {
  const Instruction *code = p->code + pc;
  unsigned slot_index = GETARG_A(code[0]), index = GETARG_B(code[0]);
  unsigned words = captureaddwords(p, pc, 0), guards = e->nexits;
  int length = words == 5;
  if (words == 0) return;
  if (length) loadstringlength(e, GETARG_B(code[1]));
  sharedcapture(e, index);
  emit(e, 0x48, 0x8b, 0x82);  /* mov rax, [rdx + packed integer] */
  word(e, offsetof(UpVal, integer));
  emit(e, 0x48, 0x85, 0xc0);
  exitif(e, EQUAL);
  if (length) emit(e, 0x4c, 0x01, 0xc0);  /* add rax, r8 */
  else {
    emit(e, 0x48, 0x05);  /* add rax, sign-extended imm32 */
    word(e, cast_uint(GETARG_sC(code[1])));
  }
  exitif(e, EQUAL);  /* the minimum integer uses the general slot */
  sharedcapture(e, index);
  emit(e, 0x48, 0x89, 0x82);  /* release store to [rdx + packed integer] */
  word(e, offsetof(UpVal, integer));
  if (length) storelength(e, GETARG_A(code[1]));
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63);  /* decode to the ordinary stack slot */
  storevalue(e, slot_index);
  storetag(e, slot_index, LUA_VNUMINT);
  emit(e, 0x41, 0x83, 0xef, words - 1);  /* opcode count excludes metamethod */
  jumps[(*njumps)++] = (NativeJump){branch(e, 0), pc + words};
  while (e->nexits > guards) linkbranch(e, e->exits[--e->nexits], e->next);
}

/* The call reserves a whole straight-line body's poll budget. Charge actual
** instructions in r15d and publish it when the still-live frame returns.
** A detached body cannot publish collectable values outside its frame.
** luaD_trycompiledstack relies on this when discarding a fresh argument. */
__attribute__((cold)) int luaJ_emitcall (const Proto *p, unsigned char *code,
                                         size_t capacity) {
  Emitter e = { .next = code, .end = code + capacity };
  const unsigned char *labels[LUA_NATIVE_CALL_WORDS] = {NULL};
  NativeJump jumps[3 * LUA_NATIVE_CALL_WORDS];
  unsigned pc, njumps = 0;
  preserveregisters(&e);
  emit(&e, 0x49, 0x89, 0xfe);  /* r14 = thread */
  emit(&e, 0x49, 0x89, 0xf5);  /* r13 = base */
  emit(&e, 0x49, 0x89, 0xd4);  /* r12 = closure */
  loadbudget(&e);
  for (pc = 0; pc < cast_uint(p->sizecode); pc++) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    unsigned b = getarg(ins, POS_B, SIZE_B), c = getarg(ins, POS_C, SIZE_C);
    labels[pc] = e.next;
    opcodepc(&e, pc);
    switch (op) {
      case OP_RETURN0: case OP_RETURN1:
        exitif(&e, 0);  /* call completion uses the ordinary Lua result range */
        continue;
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
        moveorload(&e, p, ins);
        break;
      case OP_LOADNIL:
        for (; b != 0; b--) storetag(&e, a + b, LUA_VNIL);
        storetag(&e, a, LUA_VNIL);
        break;
      case OP_LOADFALSE: case OP_LOADTRUE:
        storetag(&e, a, op == OP_LOADFALSE ? LUA_VFALSE : LUA_VTRUE);
        break;
      case OP_LFALSESKIP:
        checkhooks(&e);
        storetag(&e, a, LUA_VFALSE);
        charge(&e);
        jumps[njumps++] = (NativeJump){branch(&e, 0), pc + 2};
        continue;
      case OP_GETUPVAL:
        captureadd(&e, p, pc, jumps, &njumps);
        readstackcapture(&e, b, 0);
        storecapture(&e, a);
        break;
      case OP_SETUPVAL: case OP_GETTABUP:
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        emit(&e, 0x4c, 0x89, 0xe6);  /* rsi = closure */
        argument(&e, 2, a);          /* rdx = register */
        indexarg(&e, 1, op == OP_GETTABUP ? ins : b);
        call(&e, op == OP_GETTABUP ? cast(uintptr_t, readcapturedfield) :
                                    cast(uintptr_t, writecapture), 1);
        break;
      case OP_CALL:
        /* One checked argument, no results. Any function or error that
        ** needs an activation resumes at the call with its live operands. */
        checkhooks(&e);
        comparetag(&e, a, LUA_VBCF);
        exitif(&e, NOT_EQUAL);
        emit(&e, 0x49, 0x83, 0xbd);  /* cmp qword [r13 + payload], imm8 */
        word(&e, slot(a));
        emit(&e, LUA_LEAF_ASSERT);
        exitif(&e, NOT_EQUAL);
        comparetag(&e, a + 1, LUA_VNIL);
        exitif(&e, EQUAL);
        comparetag(&e, a + 1, LUA_VFALSE);
        exitif(&e, EQUAL);
        break;
      case OP_GETFIELD:
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        argument(&e, 6, a);          /* rsi = destination */
        argument(&e, 2, b);          /* rdx = receiver */
        immediate(&e, 1, cast(uintptr_t, &p->k[c]));
        call(&e, cast(uintptr_t, getfield), 1);
        break;
      case OP_LEN:
        loadstringlength(&e, b);
        storelength(&e, a);
        break;
      case OP_ADD:
        arith(&e, op, a, b, c, 0, 0, 0);
        pc++;
        break;
      case OP_ADDI:
        arith(&e, op, a, b, 0, l_castS2U(GETARG_sC(ins)), 1, 0);
        pc++;
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK: {
        const TValue *value = &p->k[c];
        arith(&e, op, a, b, 0, val_(value).bits, 1, ttisfloat(value));
        pc++;
        break;
      }
      case OP_JMP: {
        unsigned target = cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins));
        checkhooks(&e);
        charge(&e);
        jumps[njumps++] = (NativeJump){branch(&e, 0), target};
        continue;
      }
      case OP_EQ: case OP_EQK: {
        unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
        checkhooks(&e);
        jumps[njumps++] = (NativeJump){equalitybranch(&e, p, ins), target};
        pc++;
        continue;
      }
      case OP_TEST: {
        unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
        checkhooks(&e);
        unsigned falsy = GETARG_k(ins) ? pc + 2 : target;
        charge(&e);
        comparetag(&e, a, LUA_VNIL);
        jumps[njumps++] = (NativeJump){branch(&e, EQUAL), falsy};
        comparetag(&e, a, LUA_VFALSE);
        jumps[njumps++] = (NativeJump){branch(&e, EQUAL), falsy};
        if (GETARG_k(ins)) jumps[njumps++] = (NativeJump){branch(&e, 0), target};
        pc++;
        continue;
      }
      default: return 0;
    }
    charge(&e);
  }
  for (pc = 0; pc < njumps; pc++)
    linkbranch(&e, jumps[pc].patch, labels[jumps[pc].target]);
  for (pc = 0; pc < e.nexits; pc++)
    linkbranch(&e, e.exits[pc], e.next);
  leaveframe(&e);
  return !e.failed;
}
