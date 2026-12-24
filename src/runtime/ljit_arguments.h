/* Known arguments of a bounded call. See lua.h. */
static int localoperation (OpCode op) {
  return op == OP_MOVE || op == OP_LOADK || op == OP_LOADI ||
         op == OP_LOADF || op == OP_LOADTRUE || op == OP_LOADFALSE ||
         (op >= OP_ADDI && op <= OP_MMBINK);
}

#if !defined(HARDSTACKTESTS)
/* Packed values always have a nonzero high tag. Zero requests full
** dynamic packing. This marker requests just the live stack tag. */
enum { ARGUMENT_LIVE_TAG = 1 };

static uint64_t literalargument (const Proto *p, Instruction ins) {
  TValue value;
  switch (GET_OPCODE(ins)) {
    case OP_LOADK: return luaW_packargument(&p->k[GETARG_Bx(ins)]);
    case OP_LOADI: setivalue(&value, GETARG_sBx(ins)); break;
    case OP_LOADF: setfltvalue(&value, cast_num(GETARG_sBx(ins))); break;
    case OP_LOADTRUE: setbtvalue(&value); break;
    case OP_LOADFALSE: setbfvalue(&value); break;
    case OP_LFALSESKIP: return ARGUMENT_LIVE_TAG;
    default: return 0;
  }
  return luaW_packargument(&value);
}

/* A publisher runs with the ordinary stack ticket after installing the
** C frame. Only loads after the last incoming branch can supply literals. */
static __attribute__((noinline)) int planarguments (
    const Proto *p, uint64_t *values, unsigned *mask,
    const Instruction *body, unsigned pc, unsigned base, unsigned count) {
  /* Track the defining instruction plus one, propagating it through
  ** moves. Only pack values that reach an observed argument slot. */
  lu_byte sources[MAXARG_A + 1] = {0};
  unsigned first = pc, i, dynamic = 0, known = 0;
  unsigned limit = count < LUA_NATIVE_ARGUMENTS ? count : LUA_NATIVE_ARGUMENTS;
  if (limit < 3 || pc > UCHAR_MAX || base > MAXARG_A + 1u - limit) return 0;
  while (first != 0 && localoperation(GET_OPCODE(body[first - 1]))) --first;
  if (pc - first < 3) return 0;
  for (i = 0; i < first; ++i) {
    if (GET_OPCODE(body[i]) == OP_JMP) {
      unsigned target = cast_uint(cast_int(i) + 1 + GETARG_sJ(body[i]));
      if (target > first && target <= pc) first = target;
    }
  }
  /* LFALSESKIP ends the backward scan and can skip the first load.
  ** If both paths write the same boolean slot, its tag is the whole value. */
  if (first > 0 && first < pc && GET_OPCODE(body[first - 1]) == OP_LFALSESKIP) {
    int reg = GETARG_A(body[first - 1]);
    if (GET_OPCODE(body[first]) == OP_LOADTRUE && GETARG_A(body[first]) == reg)
      sources[reg] = cast_byte(first);  /* LFALSESKIP at first - 1 */
    ++first;
  }
  for (i = first; i < pc; ++i) {
    Instruction setup = body[i];
    OpCode op = GET_OPCODE(setup);
    /* Compiled arithmetic only writes its destination. Its metamethod
    ** instruction is reached after a side exit, which skips publication. */
    if (testMMMode(op)) continue;
    sources[GETARG_A(setup)] = op == OP_MOVE
      ? sources[GETARG_B(setup)] : cast_byte(i + 1);
  }
  for (i = 0; i < limit; ++i) {
    unsigned source = sources[base + i];
    values[i] = source ? literalargument(p, body[source - 1]) : 0;
    if (values[i] == 0) dynamic |= 1u << i;
    else ++known;
  }
  if (known < 3) return 0;
  *mask = dynamic;
  return 1;
}
#endif
