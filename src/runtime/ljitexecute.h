/* Portable callback instantiation. See lua.h. */
/* The preceding lowering validates register bounds and forward targets.
** Return the first unexecuted instruction, including the final return.
** Guards precede each write so the VM can resume after earlier effects. */
LUA_PORTABLE_TARGET unsigned LUA_PORTABLE_CALL (lua_State *L, StkId base, LClosure *closure) {
  static const void *const handlers[LUA_CALL_OPS] = {
    [OP_MOVE] = &&move, [OP_LOADI] = &&loadi, [OP_LOADF] = &&loadf,
    [OP_LOADK] = &&loadk, [OP_LOADNIL] = &&loadnil,
    [OP_LOADTRUE] = &&loadtrue, [OP_LOADFALSE] = &&loadfalse,
    [OP_LFALSESKIP] = &&lfalseskip, [OP_GETUPVAL] = &&getupval,
    [OP_SETUPVAL] = &&setupval, [OP_GETTABUP] = &&gettabup, [OP_GETFIELD] = &&getfield,
    [OP_CALL] = &&call, [OP_LEN] = &&len, [OP_ADD] = &&add,
    [OP_ADDI] = &&addi, [OP_ADDK] = &&addk, [OP_SUBK] = &&subk, [OP_MULK] = &&mulk,
    [OP_EQ] = &&equal, [OP_EQK] = &&equalconstant,
    [OP_TEST] = &&test, [OP_JMP] = &&jump,
    [OP_RETURN0] = &&exit, [OP_RETURN1] = &&exit,
#if LUA_PORTABLE_CALLBACK_PLAN
    [LUA_CALL_LOAD_COMPARE] = &&loadcompare,
    [LUA_CALL_PAIR_COMPARE] = &&paircompare,
    [LUA_CALL_INCREMENT] = &&increment,
    [LUA_CALL_ASSERT_TRUE] = &&asserttrue,
#endif
  };
  const Proto *p = closure->p;
  const LuaLoopSite *site = p->nativecall != NULL ? p->nativecall : p->loops;
#if LUA_PORTABLE_CALLBACK_PLAN
  const Instruction *program = luaJ_callplan(p, site);
#define PROGRAM program
#else
  const uint32_t increments = site->captureadds;
#define PROGRAM p->code
#endif
  const Instruction *pc = PROGRAM;
  unsigned budget = L->poll_remaining;
  Instruction ins;
  TValue *ra;
  int condition;

#define DISPATCH()  { ins = *pc; goto *handlers[GET_OPCODE(ins)]; }
#define ADVANCE(words)  { pc += (words); --budget; DISPATCH(); }
#define RA  s2v(base + GETARG_A(ins))
#define RB  s2v(base + GETARG_B(ins))
  DISPATCH();
 move:
  setobj(L, RA, RB);
  ADVANCE(1);
 loadi:
  setivalue(RA, GETARG_sBx(ins));
  ADVANCE(1);
 loadf:
  setfltvalue(RA, cast_num(GETARG_sBx(ins)));
  ADVANCE(1);
 loadk:
  setobj(L, RA, &p->k[GETARG_Bx(ins)]);
  ADVANCE(1);
 loadnil: {
  StkId first = base + GETARG_A(ins);
  unsigned n = GETARG_B(ins);
  do { setnilvalue(s2v(first + n)); } while (n-- != 0);
  ADVANCE(1);
 }
 loadtrue:
  setbtvalue(RA);
  ADVANCE(1);
 lfalseskip:
  if (gethookmask(L)) goto exit;
  setbfvalue(RA);
  ADVANCE(2);
 loadfalse:
  setbfvalue(RA);
  ADVANCE(1);
#if LUA_PORTABLE_CALLBACK_PLAN
 paircompare:
  if (!readcapture(L, closure, RA, getarg(ins, POS_B, SIZE_B))) goto exit;
  ins = *++pc;
  --budget;
  goto loadcompare;
 loadcompare:
  if (!readcapture(L, closure, RA, getarg(ins, POS_B, SIZE_B))) goto exit;
  ins = *++pc;
  --budget;
  goto equal;
 increment: {
  unsigned words = addcapture(L, base, closure, p->code + (pc - program), 1);
  if (words != 0) {
    pc += words;
    budget -= words - 1;
    DISPATCH();
  }
  SET_OPCODE(ins, OP_GETUPVAL);
 }
#endif
 getupval: {
#if !LUA_PORTABLE_CALLBACK_PLAN
  unsigned index = cast_uint(pc - p->code);
  if (increments & (UINT32_C(1) << index)) {
    unsigned words = addcapture(L, base, closure, pc, 1);
    if (words != 0) {
      pc += words;
      budget -= words - 1;
      DISPATCH();
    }
  }
#endif
  if (!readcapture(L, closure, RA, GETARG_B(ins))) goto exit;
  ADVANCE(1);
 }
 setupval:
  if (!writecapture(L, closure, RA, GETARG_B(ins))) goto exit;
  ADVANCE(1);
 gettabup:
  if (!readcapturedfield(L, closure, RA, ins)) goto exit;
  ADVANCE(1);
 getfield:
  if (!getfield(L, RA, RB, &p->k[GETARG_C(ins)])) goto exit;
  ADVANCE(1);
#if LUA_PORTABLE_CALLBACK_PLAN
 asserttrue:
  setbtvalue(RA);
  ins = *++pc;
  --budget;
  ra = RA;
  if (gethookmask(L) || !checktag(ra, LUA_VBCF) ||
      bcfindex(ra) != LUA_LEAF_ASSERT)
    goto exit;
  ADVANCE(1);
#endif
 call:
  ra = RA;
  if (gethookmask(L) || !checktag(ra, LUA_VBCF) ||
      bcfindex(ra) != LUA_LEAF_ASSERT || l_isfalse(s2v(base + GETARG_A(ins) + 1)))
    goto exit;
  ADVANCE(1);
 len: {
  const TValue *value = RB;
  if (!ttisstring(value)) goto exit;
  setivalue(RA, cast(lua_Integer, tsslen(tsvalue(value))));
  ADVANCE(1);
 }
 add: {
  const TValue *left = RB, *right = s2v(base + GETARG_C(ins));
  if (!ttisinteger(left) || !ttisinteger(right)) goto exit;
  setivalue(RA, intop(+, ivalue(left), ivalue(right)));
  ADVANCE(2);
 }
 addi: {
  const TValue *left = RB;
  if (!ttisinteger(left)) goto exit;
  setivalue(RA, intop(+, ivalue(left), GETARG_sC(ins)));
  ADVANCE(2);
 }
#define ARITHMETIC_K(label, intarith, numarith) \
 label: { \
  const TValue *left = RB, *right = &p->k[GETARG_C(ins)]; \
  lua_Number a, b; \
  if (ttisinteger(left) && ttisinteger(right)) { \
    setivalue(RA, intop(intarith, ivalue(left), ivalue(right))); \
  } \
  else if (tonumberns(left, a) && tonumberns(right, b)) { \
    setfltvalue(RA, numarith(L, a, b)); \
  } \
  else goto exit; \
  ADVANCE(2); \
 }
 ARITHMETIC_K(addk, +, luai_numadd)
 ARITHMETIC_K(subk, -, luai_numsub)
 ARITHMETIC_K(mulk, *, luai_nummul)
#undef ARITHMETIC_K
 equal:
  if (gethookmask(L)) goto exit;
  condition = comparevalues(RA, RB);
  if (condition < 0) goto exit;
  goto conditional;
 equalconstant:
  if (gethookmask(L)) goto exit;
  condition = comparevalues(RA, &p->k[GETARG_B(ins)]);
  if (condition < 0) goto exit;
  goto conditional;
 test:
  if (gethookmask(L)) goto exit;
  condition = !l_isfalse(RA);
 conditional:
  if (condition == GETARG_k(ins)) ADVANCE(2 + GETARG_sJ(pc[1]));
  ADVANCE(2);
 jump:
  if (gethookmask(L)) goto exit;
  ADVANCE(1 + GETARG_sJ(ins));
 exit:
  L->poll_remaining = budget;
  return cast_uint(pc - (PROGRAM));
#undef PROGRAM
#undef RA
#undef RB
#undef DISPATCH
#undef ADVANCE
}
