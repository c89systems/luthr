/* Guarded integer traces for conditional loops on x86-64. See lua.h. */

/* Follow a single path from a comparison to its backward JMP. Each
** destination lives in one machine register for the entire trace. The
** order of first definition gives a compact stack map for every exit. */
static const lu_byte traceregs[] = {6, 7, 8, 9, 10, 11, 3, 5};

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

#include "ljit_trace.h"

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
    if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK || op == OP_IDIVK ||
        op == OP_BANDK || op == OP_BORK || op == OP_BXORK)
      immediate(e, 1, l_castS2U(ivalue(p->k + c)));
    else traceload(e, t, 1, c);
    switch (op) {
      case OP_ADD: case OP_ADDK: emit(e, 0x48, 0x01, 0xc8); break;
      case OP_SUB: case OP_SUBK: emit(e, 0x48, 0x29, 0xc8); break;
      case OP_MUL: case OP_MULK: emit(e, 0x48, 0x0f, 0xaf, 0xc1); break;
      case OP_BAND: case OP_BANDK: emit(e, 0x48, 0x21, 0xc8); break;
      case OP_BOR: case OP_BORK: emit(e, 0x48, 0x09, 0xc8); break;
      case OP_BXOR: case OP_BXORK: emit(e, 0x48, 0x31, 0xc8); break;
      default: tracediv(e); break;
    }
  }
  emit(e, 0x48 | (dst >> 3), 0x89, 0xc0 | (dst & 7));  /* mov dst, rax */
}

static void guardinputs (Emitter *e, const Proto *p, const IntegerTrace *t) {
  for (unsigned i = 0; i < p->maxstacksize; i++) {
    if (!t->input[i]) continue;
    comparetag(e, i, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
    if (t->reg[i]) {
      unsigned reg = t->reg[i];
      emit(e, 0x49 | ((reg >> 3) << 2), 0x8b, 0x85 | ((reg & 7) << 3));
      word(e, slot(i));
    }
  }
}

static void tracespill (Emitter *e, const IntegerTrace *t, unsigned a) {
  unsigned reg = t->reg[a];
  emit(e, 0x49 | ((reg >> 3) << 2), 0x89, 0x85 | ((reg & 7) << 3));
  word(e, slot(a));
  if (!t->input[a]) storetag(e, a, LUA_VNUMINT);
}

static CODEGEN unsigned readblock (Emitter *e, const Proto *p,
                                   const Instruction *body, unsigned pc,
                                   NativeJump *done) {
  IntegerTrace t = {0};
  unsigned guards = e->nexits;
  if (planblock(p, body + pc, &t) < 2) return 0;
  guardinputs(e, p, &t);
  for (unsigned i = 0; i < t.count; ++i)
    tracestep(e, &t, p, body[pc + 2 * i], i);
  for (unsigned i = 0; i < t.slots; ++i) tracespill(e, &t, t.dest[i]);
  emit(e, 0x41, 0x83, 0xef, t.count);  /* sub r15d, completed steps */
  *done = pendingjump(e, branch(e, 0), pc + 2 * t.count);
  /* Redirect just this block's guards to the scalar entry. */
  linkexits(e, guards);
  return t.count;
}

typedef struct TraceExit {
  uint16_t guards, slots, resume, cost;
  uint16_t patch, full;  /* zero means no jump to the full spill */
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
  guardinputs(e, p, &t);
  loop = e->next;
  checkbudget(e, t.count + 1);
  checkhooks(e);
  exits[n++] = (TraceExit){.guards = e->nexits};
  guards = e->nexits;
  for (unsigned i = 0; i < t.count; i++) {
    Instruction ins = p->code[site->pc + t.pc[i]];
    tracestep(e, &t, p, ins, i);
    if (e->nexits != guards) {
      unsigned resume = t.resume[i] ? t.resume[i] : t.pc[i];
      guards = e->nexits;
      exits[n++] = (TraceExit){guards, slots, resume, i + (t.resume[i] != 0), 0, 0};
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
    while (guards < x->guards) linkbranch(e, e->code + e->exits[guards++], e->next);
    emit(e, 0xb8);
    word(e, x->resume);
    if (x->slots < t.slots) {
      emit(e, 0x45, 0x3b, 0xbe);  /* cmp r15d, [thread + poll_remaining] */
      word(e, offsetof(lua_State, poll_remaining));
    }
    emit(e, 0x41, 0x8d, 0x57, cast_byte(-x->cost));  /* lea edx,[r15-cost] */
    x->patch = codeoffset(e, branch(e, x->slots == t.slots ? 0 : EQUAL));
    if (x->slots < t.slots) x->full = codeoffset(e, branch(e, 0));
  }
  for (unsigned i = t.slots; i > 0; i--) {
    spill[i] = e->next;
    tracespill(e, &t, t.dest[i - 1]);
  }
  spill[0] = e->next;
  for (unsigned i = 0; i < n; i++) {
    TraceExit *x = &exits[i];
    linkbranch(e, e->code + x->patch, spill[x->slots]);
    if (x->full) linkbranch(e, e->code + x->full, spill[t.slots]);
  }
  emit(e, 0x5d, 0x89, 0xc3, 0x41, 0x89, 0xd7);  /* pop rbp; ebx=pc; r15d=budget */
  leaveframe(e);
  return !e->failed;
}
