/* Guarded integer traces for conditional loops on x86-64. See lua.h. */

/* Follow a single path from a comparison to its backward JMP. Each
** destination lives in one machine register for the entire trace. The
** order of first definition gives a compact stack map for every exit. */
static const lu_byte traceregs[] = {6, 7, 8, 9, 10, 11, 3, 5};

typedef struct IntegerTrace {
  lu_byte reg[256], input[256], dest[sizeof(traceregs)];
  lu_byte pc[LUA_LOOP_MAX_WORDS], resume[LUA_LOOP_MAX_WORDS];
  unsigned count, slots;
} IntegerTrace;

static void traceinput (IntegerTrace *t, unsigned slot) {
  if (!t->reg[slot]) t->input[slot] = 1;
}

static unsigned tracecondition (OpCode op) {
  switch (op) {
    case OP_LT: case OP_LTI: return 0x8c;
    case OP_LE: case OP_LEI: return LESS_EQUAL;
    case OP_GTI: return 0x8f;
    case OP_GEI: return 0x8d;
    case OP_EQ: case OP_EQI: return EQUAL;
    default: return 0;
  }
}

static int plantrace (const Proto *p, int start, int end, IntegerTrace *t) {
  int pc = start;
  if (!tracecondition(GET_OPCODE(p->code[start]))) return 0;
  while (pc < end) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    unsigned c = getarg(ins, POS_C, SIZE_C);
    unsigned step = t->count++;
    t->pc[step] = cast_byte(pc - start);
    if (a >= p->maxstacksize) return 0;
    if (tracecondition(op)) {
      int delta;
      traceinput(t, a);
      if (op == OP_LT || op == OP_LE || op == OP_EQ) {
        if (b >= p->maxstacksize) return 0;
        traceinput(t, b);
      }
      if (++pc >= end || GET_OPCODE(p->code[pc]) != OP_JMP) return 0;
      delta = GETARG_sJ(p->code[pc]);
      pc++;
      if (delta == end + 1 - pc)
        t->resume[step] = cast_byte(end + 1 - start);
      else {
        /* A forward branch over a break. Leave the untaken path, including
        ** any required close, to the interpreter. No nested back edges. */
        if (delta <= 0 || delta > end - pc) return 0;
        for (int j = pc; j < pc + delta; j++) {
          Instruction skipped = p->code[j];
          if (GET_OPCODE(skipped) != OP_CLOSE &&
              (GET_OPCODE(skipped) != OP_JMP || GETARG_sJ(skipped) < 0))
            return 0;
        }
        t->resume[step] = cast_byte(pc - start);
        pc += delta;
      }
      continue;
    }
    switch (op) {
      case OP_LOADI: break;
      case OP_GETUPVAL:
        if (b >= cast_uint(p->sizeupvalues)) return 0;
        break;
      case OP_MOVE: case OP_UNM:
        if (b >= p->maxstacksize) return 0;
        traceinput(t, b);
        break;
      case OP_ADD: case OP_SUB: case OP_MUL: case OP_IDIV:
      case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_IDIVK:
      case OP_ADDI: {
        OpCode mm = op == OP_ADDI ? OP_MMBINI :
          (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_IDIV)
          ? OP_MMBIN : OP_MMBINK;
        if (b >= p->maxstacksize || ++pc >= end || GET_OPCODE(p->code[pc]) != mm)
          return 0;
        traceinput(t, b);
        if (mm == OP_MMBIN) {
          if (c >= p->maxstacksize) return 0;
          traceinput(t, c);
        }
        if (mm == OP_MMBINK && (c >= cast_uint(p->sizek) || !ttisinteger(p->k + c)))
          return 0;
        break;
      }
      default: return 0;
    }
    if (!t->reg[a]) {
      if (t->slots == sizeof(traceregs)) return 0;
      t->reg[a] = traceregs[t->slots];
      t->dest[t->slots++] = cast_byte(a);
    }
    pc++;
  }
  return t->slots != 0;
}

int luaJ_integertrace (const Proto *p, int start, int end) {
  IntegerTrace t = {0};
  for (int pc = start; pc <= end; pc++) {
    unsigned dispatch = p->dispatch[pc].opcode;
    if (dispatch >= NUM_OPCODES && dispatch <= LUA_DISPATCH_BEFORE_PAIRS)
      return 0;  /* operand may alias an open upvalue */
  }
  return plantrace(p, start, end, &t);
}

/* rax, rcx and rdx are scratch. All stack inputs were guarded on entry. */
static void traceload (Emitter *e, const IntegerTrace *t, unsigned dst,
                       unsigned src) {
  unsigned reg = t->reg[src];
  if (reg) {
    if (reg != dst)
      emit(e, 0x48 | ((dst >> 3) << 2) | (reg >> 3), 0x8b,
           0xc0 | ((dst & 7) << 3) | (reg & 7));
  }
  else {
    emit(e, 0x49 | ((dst >> 3) << 2), 0x8b, 0x85 | ((dst & 7) << 3));
    word(e, slot(src));
  }
}

/* Lua floor division. An arithmetic shift rounds negative dividends down.
** Zero and -1 return to Lua before idiv can trap on MININTEGER / -1. */
static void tracediv (Emitter *e) {
  unsigned char *general, *negative, *done, *exact, *positive;
  emit(e, 0x48, 0x8d, 0x51, 0x01);  /* lea rdx, [rcx + 1] */
  emit(e, 0x48, 0x83, 0xfa, 1);
  exitif(e, BE);
  emit(e, 0x48, 0x8d, 0x51, 0xff);  /* lea rdx, [rcx - 1] */
  emit(e, 0x48, 0x85, 0xca);         /* test rdx, rcx */
  general = branch(e, NOT_EQUAL);
  emit(e, 0x48, 0x85, 0xc9);
  negative = branch(e, NEGATIVE);  /* MININTEGER */
  emit(e, 0x48, 0x0f, 0xbc, 0xc9, 0x48, 0xd3, 0xf8);  /* bsf; sar rax, cl */
  done = branch(e, 0);
  linkbranch(e, general, e->next);
  linkbranch(e, negative, e->next);
  emit(e, 0x48, 0x99, 0x48, 0xf7, 0xf9);  /* cqo; idiv rcx */
  emit(e, 0x48, 0x85, 0xd2);
  exact = branch(e, EQUAL);
  emit(e, 0x48, 0x31, 0xca);  /* xor rdx, rcx */
  positive = branch(e, NONNEGATIVE);
  emit(e, 0x48, 0xff, 0xc8);
  linkbranch(e, exact, e->next);
  linkbranch(e, positive, e->next);
  linkbranch(e, done, e->next);
}

static void tracestep (Emitter *e, const IntegerTrace *t, const Proto *p,
                       Instruction ins, unsigned step) {
  OpCode op = GET_OPCODE(ins);
  unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
  unsigned c = getarg(ins, POS_C, SIZE_C), dst = t->reg[a];
  unsigned condition = tracecondition(op);
  if (condition) {
    traceload(e, t, 0, a);
    if (op == OP_LT || op == OP_LE || op == OP_EQ) {
      traceload(e, t, 1, b);
      emit(e, 0x48, 0x39, 0xc8);
    }
    else {
      /* Lua's biased byte includes +128. x86 sign-extends imm8. */
      emit(e, 0x48, 0x3d);  /* cmp rax, imm32 */
      word(e, cast_uint(GETARG_sB(ins)));
    }
    if (!GETARG_k(ins)) condition ^= 1;
    if (t->resume[step] == t->pc[step] + 2) condition ^= 1;
    exitif(e, condition);
    return;
  }
  switch (op) {
    case OP_LOADI: immediate(e, dst, l_castS2U(GETARG_sBx(ins))); return;
    case OP_MOVE: traceload(e, t, dst, b); return;
    case OP_GETUPVAL:
      readstackcapture(e, b, 1);
      emit(e, 0x48 | (dst >> 3), 0x89, 0xd0 | (dst & 7));  /* mov dst, rdx */
      return;
    default: break;
  }
  traceload(e, t, 0, b);
  if (op == OP_UNM) emit(e, 0x48, 0xf7, 0xd8);
  else if (op == OP_ADDI) {
    emit(e, 0x48, 0x05);  /* add rax, imm32 */
    word(e, cast_uint(GETARG_sC(ins)));
  }
  else {
    if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK || op == OP_IDIVK)
      immediate(e, 1, l_castS2U(ivalue(p->k + c)));
    else traceload(e, t, 1, c);
    switch (op) {
      case OP_ADD: case OP_ADDK: emit(e, 0x48, 0x01, 0xc8); break;
      case OP_SUB: case OP_SUBK: emit(e, 0x48, 0x29, 0xc8); break;
      case OP_MUL: case OP_MULK: emit(e, 0x48, 0x0f, 0xaf, 0xc1); break;
      default: tracediv(e); break;
    }
  }
  emit(e, 0x48 | (dst >> 3), 0x89, 0xc0 | (dst & 7));  /* mov dst, rax */
}

typedef struct TraceExit {
  unsigned guards, slots, resume, cost;
  unsigned char *patch, *full;
} TraceExit;

static int emittrace (Emitter *e, const Proto *p, const LuaLoopSite *site) {
  IntegerTrace t = {0};
  TraceExit exits[LUA_LOOP_MAX_WORDS + 2];
  unsigned char *spill[sizeof(traceregs) + 1], *loop, *again;
  unsigned n = 0, guards = 0, slots = 0;
  if (!plantrace(p, site->pc, site->pc + cast_int(site->words) - 1, &t))
    return 0;
  entryframe(e);
  emit(e, 0x55);  /* rbp is available until the common return */
  emit(e, 0x4d, 0x8b, 0xa4, 0x24);  /* r12 = closure */
  word(e, offsetof(LuaLoopFrame, closure));
  for (unsigned i = 0; i < p->maxstacksize; i++) {
    if (!t.input[i]) continue;
    comparetag(e, i, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
    if (t.reg[i]) {
      unsigned reg = t.reg[i];
      emit(e, 0x49 | ((reg >> 3) << 2), 0x8b, 0x85 | ((reg & 7) << 3));
      word(e, slot(i));
    }
  }
  loop = e->next;
  checkbudget(e, t.count + 1);
  checkhooks(e);
  exits[n++] = (TraceExit){e->nexits, 0, 0, 0, NULL, NULL};
  guards = e->nexits;
  for (unsigned i = 0; i < t.count; i++) {
    Instruction ins = p->code[site->pc + t.pc[i]];
    tracestep(e, &t, p, ins, i);
    if (e->nexits != guards) {
      unsigned resume = t.resume[i] ? t.resume[i] : t.pc[i];
      guards = e->nexits;
      exits[n++] = (TraceExit){guards, slots, resume, i + (t.resume[i] != 0), NULL, NULL};
    }
    if (!t.resume[i] && slots < t.slots && t.dest[slots] == GETARG_A(ins))
      slots++;
  }
  emit(e, 0x41, 0x83, 0xef, t.count + 1);  /* charge the path and its JMP */
  again = branch(e, 0);
  linkbranch(e, again, loop);

  /* Before the first back edge only a prefix of destinations is defined.
  ** Afterwards every register holds a current Lua value, even on an early
  ** break. The original poll budget stays in memory until the common exit. */
  guards = 0;
  for (unsigned i = 0; i < n; i++) {
    TraceExit *x = &exits[i];
    while (guards < x->guards) linkbranch(e, e->exits[guards++], e->next);
    emit(e, 0xb8);
    word(e, x->resume);
    if (x->slots < t.slots) {
      emit(e, 0x45, 0x3b, 0xbe);  /* cmp r15d, [thread + poll_remaining] */
      word(e, offsetof(lua_State, poll_remaining));
    }
    emit(e, 0x41, 0x8d, 0x57, cast_byte(-x->cost));  /* lea edx,[r15-cost] */
    x->patch = branch(e, x->slots == t.slots ? 0 : EQUAL);
    if (x->slots < t.slots) x->full = branch(e, 0);
  }
  for (unsigned i = t.slots; i > 0; i--) {
    unsigned a = t.dest[i - 1], reg = t.reg[a];
    spill[i] = e->next;
    emit(e, 0x49 | ((reg >> 3) << 2), 0x89, 0x85 | ((reg & 7) << 3));
    word(e, slot(a));
    if (!t.input[a]) storetag(e, a, LUA_VNUMINT);
  }
  spill[0] = e->next;
  for (unsigned i = 0; i < n; i++) {
    TraceExit *x = &exits[i];
    linkbranch(e, x->patch, spill[x->slots]);
    if (x->full) linkbranch(e, x->full, spill[t.slots]);
  }
  emit(e, 0x5d, 0x89, 0xc3, 0x41, 0x89, 0xd7);  /* pop rbp; ebx=pc; r15d=budget */
  leaveframe(e);
  return !e->failed;
}
