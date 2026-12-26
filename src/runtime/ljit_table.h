/* Guarded lookups shared by the machine code emitters. See lua.h. */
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
#if defined(__arm__)
  _Alignas(8) LuaArrayBorrow arrays[];
#else
  _Alignas(16) LuaArrayBorrow arrays[];
#endif
} LoopBorrows;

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

#if defined(__x86_64__) && defined(__linux__)
/* Group the record reader with the other native record helpers so its
** size does not move unrelated compiled call paths. */
__attribute__((section(".luthr_records")))
#endif
/* The method can change between iterations. Resolve it each time against
** the live table. A compiled read-only body has no observable writes, so
** a side exit can retry the entire lookup through the interpreter. */
static int __attribute__((noinline)) lookupfield (
    LuaLoopFrame *frame, TValue *dst, const TValue *receiver, const TValue *key) {
  lua_State *L = frame->thread;
  TValue result = {0}, method;
  lu_byte tag;
  LClosure *closure;
  const Proto *p;
  LuaLoopSite *site;
  StkId base, slot;
  uintptr_t address, owner;
  unsigned budget, resume;
  Instruction ret;
  Table *table, *mt;
  if (frame->access == LUA_LOOP_GUARDED && !luaD_loopstorage(frame)) return 0;
  table = hvalue(receiver);
  owner = __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE);
  if (luaC_tracing(L)) return getfield(L, dst, receiver, key);
  /* The loop retains storage through the slot read and layout check.
  ** A miss must leave dst intact, even when it aliases the receiver. */
  if (owner == LUA_OBJECT_SHARED) {
    uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
    Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
    LuaRecordShape keys = luaH_recordshape(nodes);
    if (keys != 0 && !(layout & 1)) {
      unsigned index = luaH_recordindex(keys, tsvalue(key));
      uintptr_t image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
      if (index < luaH_recordcount(keys) &&
          luaH_readrecord(G(L), table, image, index, &result, layout) &&
          !isempty(&result) && luaH_samelayout(table, layout)) {
        setobj(L, dst, &result);
        return 1;
      }
    }
  }
  /* No safepoint separates a private field miss from the metatable read. */
  if (owner != cast(uintptr_t, L)) return getfield(L, dst, receiver, key);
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
  site = p->nativecall;
  if (site == NULL || !luaJ_replayable(site)) return 0;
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
  resume = luaJ_runcall(address, site, L, base, closure);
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

#if defined(__x86_64__) && defined(__linux__)
__attribute__((section(".luthr_records")))
#endif
static int getfieldormethod (LuaLoopFrame *frame, TValue *dst,
                             const TValue *receiver, const TValue *key) {
  if (!ttistable(receiver)) return 0;
  if (readinlinehash(frame->thread, hvalue(receiver), tsvalue(key), dst)) return 1;
  return lookupfield(frame, dst, receiver, key);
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
  /* The private heap retains the entire row graph and registers its
  ** outgoing roots. A shared trace only needs the ordinary read barrier
  ** once the array is outside that heap. */
  if (l_unlikely(luaC_tracing(L)) && !luaC_tasktable(array))
    luaH_privatevalue(L, array, &retained, ctb(LUA_VTABLE));
  setobj(L, row, &retained);
  luaH_recordlocalvalue(luaH_inlinerecordvalues(record) + field, tag, result);
  L->poll_remaining -= 2;
  return 1;
}

static int getborrowedtabup (LuaLoopFrame *frame, TValue *dst, unsigned index,
                             const TValue *key, LuaCapturedField *cache) {
  return readboundfield(frame->thread, frame->closure, dst, index, key, cache);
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

/* Initialize a constructor at any loop offset when all operands precede
** the destination and the stores are consecutive. Branches into those
** stores still use their individually guarded instructions. */
static const LuaRecordSite *looprecord (const Proto *p, int start,
                                       unsigned remaining, unsigned *fields) {
  const LuaRecordSite *record = luaF_recordsite(p, start);
  const Instruction *body = p->code + start;
  unsigned i, count;
  int reg;
  if (record == NULL || record->keys == 0 || record->projection != 0)
    return NULL;
  count = luaH_recordcount(record->keys);
  if (count + 2 > remaining) return NULL;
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
