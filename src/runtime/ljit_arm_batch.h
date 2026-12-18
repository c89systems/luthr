/* Register allocation for straight-line, nonparking numeric loops.
** Each version guards its inputs once. After the first write there are
** no calls or exits until the reserved prefix is complete. See lua.h. */
enum { BATCH_OPS = 8, BATCH_REGS = 6, BATCH_INDEX = 6, BATCH_CONST = 7 };

typedef struct BatchOp {
  OpCode op;
  unsigned dst, left, right;
  uint64_t bits, fpbits;
} BatchOp;

typedef struct Batch {
  unsigned slots[BATCH_REGS], used, inputs, outputs, control, count;
  unsigned index, integer, floating;
  unsigned cell, receiver, key, field, store;
  BatchOp ops[BATCH_OPS];
} Batch;

/* A cell may be read repeatedly and also assigned. Its receiver and
** key have to be invariant for the whole body. */
static unsigned batchreg (Batch *b, unsigned slot, int write) {
  unsigned i;
  if (slot == b->control + 2 && !write) {
    b->index = 1;
    return BATCH_INDEX;
  }
  for (i = 0; i < b->used; ++i)
    if (b->slots[i] == slot) break;
  if (i == BATCH_REGS || slot == b->control || slot == b->control + 1) {
    b->integer = b->floating = 0;
    return 0;
  }
  if (i == b->used) b->slots[b->used++] = slot;
  if (write) b->outputs |= 1u << i;
  else if (!(b->outputs & (1u << i))) b->inputs |= 1u << i;
  return i;
}

static int planbatch (Batch *b, const Proto *p, const Instruction *body,
                      unsigned words) {
  if (GET_OPCODE(body[words - 1]) != OP_FORLOOP) return 0;
  b->control = GETARG_A(body[words - 1]);
  b->integer = b->floating = 1;
  for (unsigned pc = 0; pc + 1 < words; ++pc) {
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), src = getarg(ins, POS_B, SIZE_B);
    unsigned c = getarg(ins, POS_C, SIZE_C);
    if (b->count == BATCH_OPS) return 0;
    BatchOp *step = b->ops + b->count++;
    switch (op) {
      case OP_GETFIELD: case OP_GETTABLE: case OP_SETFIELD: case OP_SETTABLE: {
        int store = op == OP_SETFIELD || op == OP_SETTABLE;
        unsigned field = op == OP_GETFIELD || op == OP_SETFIELD;
        unsigned receiver = store ? a : src, key = store ? src : c;
        if ((store && TESTARG_k(ins)) || receiver >= b->control ||
            (!field && key >= b->control)) return 0;
        if (b->cell && (b->receiver != receiver || b->field != field ||
                        b->key != key)) return 0;
        b->store |= store;
        b->receiver = receiver;
        b->field = field;
        b->key = key;
        b->cell = pc + 1;
        b->floating = 0;
        step->op = store ? OP_SETTABLE : OP_GETTABLE;
        if (store) step->left = batchreg(b, c, 0);
        else step->dst = batchreg(b, a, 1);
        break;
      }
      case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADDI:
      case OP_ADDK: case OP_SUBK: case OP_MULK: {
        step->op = op == OP_SUB || op == OP_SUBK ? OP_SUB :
                   op == OP_MUL || op == OP_MULK ? OP_MUL : OP_ADD;
        step->left = batchreg(b, src, 0);
        if (op == OP_ADD || op == OP_SUB || op == OP_MUL) {
          step->right = batchreg(b, c, 0);
          if (step->left == BATCH_INDEX && step->right == BATCH_INDEX)
            b->floating = 0;
        }
        else {
          step->right = BATCH_CONST;
          if (op != OP_ADDI && ttisfloat(p->k + c)) {
            b->integer = 0;
            step->fpbits = val_(p->k + c).bits;
          }
          else {
            step->bits = l_castS2U(op == OP_ADDI ? GETARG_sC(ins) : ivalue(p->k + c));
            TValue converted;
            setfltvalue(&converted, cast_num(l_castU2S(step->bits)));
            step->fpbits = val_(&converted).bits;
            if (step->left == BATCH_INDEX) b->floating = 0;
          }
        }
        step->dst = batchreg(b, a, 1);
        pc++;  /* verifier checked the metamethod instruction */
        break;
      }
      default: return 0;
    }
  }
  if (b->cell) {
    for (unsigned i = 0; i < b->used; ++i)
      if ((b->outputs & (1u << i)) &&
          (b->slots[i] == b->receiver || (!b->field && b->slots[i] == b->key)))
        return 0;
  }
  return b->integer || b->floating;
}

static Value *batchcell (LuaLoopFrame *frame, unsigned pc) {
  Instruction ins = frame->entry[pc];
  OpCode op = GET_OPCODE(ins);
  int store = op == OP_SETFIELD || op == OP_SETTABLE;
  unsigned key = store ? GETARG_B(ins) : GETARG_C(ins);
  StkId base = frame->base;
  const TValue *object = s2v(base + (store ? GETARG_A(ins) : GETARG_B(ins)));
  if (!ttistable(object)) return NULL;
  Table *table = hvalue(object);
  if (op == OP_GETFIELD || op == OP_SETFIELD)
    return luaH_localintegerfield(frame->thread, table,
                                   tsvalue(frame->closure->p->k + key));
  if (!luaA_localtable(frame->thread, table) ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) ||
      !ttisinteger(s2v(base + key))) return NULL;
  unsigned index = luaH_indexin(ivalue(s2v(base + key)), table->asize);
  if (!index || *getArrTag(table, index - 1) != LUA_VNUMINT) return NULL;
  return getArrVal(table, index - 1);
}

static unsigned batchcount (LuaLoopFrame *frame, unsigned control,
                            unsigned cost, unsigned narrow) {
  StkId loop = frame->base + control;
  unsigned budget = frame->thread->poll_remaining;
  if (budget <= 1) return 0;
  unsigned count = (budget - 1) / cost;
  if (!ttisinteger(s2v(loop)) || !ttisinteger(s2v(loop + 1)) ||
      !ttisinteger(s2v(loop + 2)) || gethookmask(frame->thread)) return 0;
  lua_Unsigned remaining = l_castS2U(ivalue(s2v(loop)));
  if (count > 128) count = 128;
  if (remaining < count) count = cast_uint(remaining) + 1;
  if (count < 4) return 0;
  if (narrow) {
    lua_Integer first = ivalue(s2v(loop + 2)), step = ivalue(s2v(loop + 1));
    if (first < INT32_MIN || first > INT32_MAX ||
        step < INT32_MIN || step > INT32_MAX) return 0;
    lua_Integer last = first + step * (count - 1);
    if (last < INT32_MIN || last > INT32_MAX) return 0;
  }
  return count;
}

/* Charge the completed prefix against the poll budget. A finished
** FORLOOP leaves the last index in its slot. */
static unsigned batchcommit (LuaLoopFrame *frame, unsigned n, unsigned control,
                             unsigned cost) {
  StkId loop = frame->base + control;
  lua_Unsigned remaining = l_castS2U(ivalue(s2v(loop)));
  lua_Unsigned step = l_castS2U(ivalue(s2v(loop + 1)));
  lua_Unsigned first = l_castS2U(ivalue(s2v(loop + 2)));
  unsigned advances = n - (remaining < n);
  frame->thread->poll_remaining -= n * cost;
  chgivalue(s2v(loop), l_castU2S(remaining - advances));
  chgivalue(s2v(loop + 2), l_castU2S(first + step * advances));
  return remaining < n;
}

#if defined(__aarch64__)
/* x0-x5 or d0-d5 hold the live registers. x6 is the index, x8 its step.
** The closure register can hold the private cell after the last guard. */
static void batchbody (Emitter *e, const Batch *b, int fp) {
  if (b->index) {
    loadvalue(e, 6, b->control + 2);
    loadvalue(e, 8, b->control + 1);
  }
  for (unsigned i = 0; i < b->used; ++i)
    if (b->inputs & (1u << i))
      memory(e, fp ? 0xfd400000 : 0xf9400000, i, BASE, slot(b->slots[i]), 8);
  if (b->cell) memory(e, 0xf9400000, 11, CLOSURE, 0, 8);
  unsigned start = e->count;
  if (b->index && fp) emit(e, 0x9e6200c6);  /* scvtf d6,x6 */
  for (unsigned i = 0; i < b->count; ++i) {
    const BatchOp *op = b->ops + i;
    if (op->op == OP_GETTABLE)
      move(e, op->dst, 11);
    else if (op->op == OP_SETTABLE)
      move(e, 11, op->left);
    else {
      uint32_t instruction;
      if (op->right == BATCH_CONST) {
        immediate(e, 7, fp ? op->fpbits : op->bits);
        if (fp) emit(e, 0x9e6700e7);  /* fmov d7,x7 */
      }
      if (fp) instruction = op->op == OP_ADD ? 0x1e602800 :
                            op->op == OP_SUB ? 0x1e603800 : 0x1e600800;
      else instruction = op->op == OP_ADD ? 0x8b000000 :
                         op->op == OP_SUB ? 0xcb000000 : 0x9b007c00;
      emit(e, instruction | (op->right << 16) | (op->left << 5) | op->dst);
    }
  }
  if (b->index) emit(e, 0x8b0800c6);  /* add x6,x6,x8 */
  emit(e, 0x710006d6);  /* subs w22,w22,#1 */
  if (!linkbranch(e, jump(e, NE), start)) return;
  if (b->store) memory(e, 0xf9000000, 11, CLOSURE, 0, 8);
  for (unsigned i = 0; i < b->used; ++i) {
    if (!(b->outputs & (1u << i))) continue;
    memory(e, fp ? 0xfd000000 : 0xf9000000, i, BASE, slot(b->slots[i]), 8);
    tag(e, b->slots[i], fp ? LUA_VNUMFLT : LUA_VNUMINT);
  }
}
#else
/* Use the caller-saved VFP registers as 64-bit slots, including raw
** integer bits. r10:r11 hold the index. No helper runs inside the batch. */
static void batchbody (Emitter *e, const Batch *b, int fp) {
  if (b->index) loadvalue(e, 10, b->control + 2);
  for (unsigned i = 0; i < b->used; ++i) {
    if (!(b->inputs & (1u << i))) continue;
    loadvalue(e, 0, b->slots[i]);
    emit(e, 0xec410b10 | i);  /* vmov dN,r0,r1 */
  }
  if (b->cell) {
    emit(e, 0xe1b60f9f);  /* ldrexd r0,r1,[r6] */
    emit(e, 0xf57ff01f);  /* clrex */
    emit(e, 0xec410b17);  /* vmov d7,r0,r1 */
  }
  unsigned start = e->count;
  if (b->index) {
    emit(e, 0xec4bab16);  /* vmov d6,r10,r11 */
    if (fp) emit(e, 0xeeb86bc6);  /* vcvt.f64.s32 d6,s12 */
  }
  for (unsigned i = 0; i < b->count; ++i) {
    const BatchOp *op = b->ops + i;
    if (op->op == OP_GETTABLE)
      emit(e, 0xeeb00b47 | (op->dst << 12));  /* vmov.f64 dN,d7 */
    else if (op->op == OP_SETTABLE)
      emit(e, 0xeeb07b40 | op->left);  /* vmov.f64 d7,dN */
    else if (fp) {
      if (op->right == BATCH_CONST) {
        pair(e, 0, op->fpbits);
        emit(e, 0xec410b17);  /* vmov d7,r0,r1 */
      }
      unsigned instruction = op->op == OP_ADD ? 0xee300b00 :
                             op->op == OP_SUB ? 0xee300b40 : 0xee200b00;
      emit(e, instruction | (op->left << 16) | (op->dst << 12) | op->right);
    }
    else {
      emit(e, 0xec510b10 | op->left);  /* vmov r0,r1,dN */
      if (op->right == BATCH_CONST) pair(e, 2, op->bits);
      else emit(e, 0xec532b10 | op->right);  /* vmov r2,r3,dN */
      if (op->op == OP_ADD) addpair(e);
      else if (op->op == OP_SUB) {
        emit(e, 0xe0500002);
        emit(e, 0xe0c11003);
      }
      else {
        emit(e, 0xe08ec290);  /* umull ip,lr,r0,r2 */
        emit(e, 0xe02ee390);  /* mla lr,r0,r3,lr */
        emit(e, 0xe021e291);  /* mla r1,r1,r2,lr */
        move(e, 0, 12);
      }
      emit(e, 0xec410b10 | op->dst);
    }
  }
  if (b->index) {
    loadvalue(e, 2, b->control + 1);
    emit(e, 0xe09aa002);  /* adds r10,r10,r2 */
    emit(e, 0xe0abb003);  /* adc r11,r11,r3 */
  }
  emit(e, 0xe2577001);  /* subs r7,r7,#1 */
  if (!linkbranch(e, jump(e, NE), start)) return;
  if (b->store) {
    emit(e, 0xec510b17);  /* vmov r0,r1,d7 */
    emit(e, 0xe1b62f9f);  /* ldrexd r2,r3,[r6] */
    emit(e, 0xe1a6cf90);  /* strexd ip,r0,r1,[r6] */
    compare(e, 12, 0);
    emit(e, 0x1afffffb);  /* bne retry */
  }
  for (unsigned i = 0; i < b->used; ++i) {
    if (!(b->outputs & (1u << i))) continue;
    emit(e, 0xec510b10 | i);
    storevalue(e, b->slots[i]);
    tag(e, b->slots[i], fp ? LUA_VNUMFLT : LUA_VNUMINT);
  }
}
#endif

/* Any failed guard falls through to the next version, ending at the
** general native loop. The slow path sees the untouched Lua frame. */
static void batchversion (Emitter *e, const Batch *b, unsigned words, int fp) {
  unsigned misses[BATCH_REGS + 2], n = 0;
  for (unsigned i = 0; i < b->used; ++i) {
    if (!(b->inputs & (1u << i))) continue;
    loadtag(e, b->slots[i]);
    compare(e, TAGREG, fp ? LUA_VNUMFLT : LUA_VNUMINT);
    misses[n++] = jump(e, NE);
  }
  framearg(e);
  immediate(e, 1, b->control);
  immediate(e, 2, b->count + 1);
#if defined(__arm__)
  immediate(e, 3, fp && b->index);
#else
  immediate(e, 3, 0);
#endif
  call(e, cast(uintptr_t, batchcount));
  compare(e, 0, 0);
  misses[n++] = jump(e, EQ);
  move(e, EXIT_PC, 0);  /* number of iterations */
  if (b->cell) {
    framearg(e);
    immediate(e, 1, b->cell - 1);
    call(e, cast(uintptr_t, batchcell));
#if defined(__aarch64__)
    comparex(e, 0, 31);
#else
    compare(e, 0, 0);
#endif
    misses[n++] = jump(e, EQ);
    move(e, CLOSURE, 0);
  }
  move(e, BUDGET, EXIT_PC);
  batchbody(e, b, fp);
  framearg(e);
  move(e, 1, EXIT_PC);
  immediate(e, 2, b->control);
  immediate(e, 3, b->count + 1);
  call(e, cast(uintptr_t, batchcommit));
  budget(e, 0);
  compare(e, 0, 0);
  immediate(e, EXIT_PC, 0);
  branch(e, EQ, EXIT_LABEL);
  immediate(e, EXIT_PC, words);
  branch(e, ALWAYS, EXIT_LABEL);
  while (n > 0)
    if (!linkbranch(e, misses[--n], e->count)) return;
}
