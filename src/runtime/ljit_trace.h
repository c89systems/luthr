/* Shared register planning for integer traces and read loops.
** Backends supply the comparison predicates and destination map. See lua.h. */
typedef struct IntegerTrace {
  lu_byte reg[256], input[256], dest[sizeof(traceregs)];
  lu_byte pc[LUA_LOOP_MAX_WORDS], resume[LUA_LOOP_MAX_WORDS];
  unsigned count, slots;
} IntegerTrace;

static void traceinput (IntegerTrace *t, unsigned slot) {
  if (!t->reg[slot]) t->input[slot] = 1;
}

static void tracedest (IntegerTrace *t, unsigned slot) {
  if (!t->reg[slot]) {
    lua_assert(t->slots < sizeof(traceregs));
    t->reg[slot] = traceregs[t->slots];
    t->dest[t->slots++] = cast_byte(slot);
  }
}

/* Arithmetic opcodes occupy two words each including their fallback. */
static int blockcandidate (OpCode op, unsigned pc, unsigned end, unsigned words) {
  return op >= OP_ADDI && op <= OP_BXOR && pc >= end && pc + 4 < words;
}

/* The read loop verifier checks operands and each following metamethod.
** Only operations that cannot exit after the integer guards are eligible.
** The first four registers are scratch on every backend. Leave all scalar
** entries reachable for noninteger inputs and jumps into the block. */
static unsigned planblock (const Proto *p, const Instruction *first,
                           IntegerTrace *t) {
  for (;;) {
    Instruction ins = first[2 * t->count];
    unsigned a = GETARG_A(ins);
    if (!t->reg[a] && t->slots == 4) break;
    switch (GET_OPCODE(ins)) {
      case OP_ADD: case OP_SUB: case OP_MUL:
      case OP_BAND: case OP_BOR: case OP_BXOR:
        traceinput(t, GETARG_C(ins));
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK:
      case OP_BANDK: case OP_BORK: case OP_BXORK:
        if (!ttisinteger(p->k + GETARG_C(ins))) return t->count;
        break;
      case OP_ADDI: break;
      default: return t->count;
    }
    traceinput(t, GETARG_B(ins));
    tracedest(t, a);
    t->count++;
  }
  return t->count;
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
    if (!t->reg[a] && t->slots == sizeof(traceregs)) return 0;
    tracedest(t, a);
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
