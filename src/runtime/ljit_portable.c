/* Bounded callback execution using ordinary executable text. See lua.h. */
#define LUA_CORE
#include "lprefix.h"

#include "lbuiltin.h"
#include "ldebug.h"
#include "ljit.h"
#include "ljitcall.h"

/* The preceding lowering validates register bounds and forward targets.
** Return the first unexecuted instruction, including the final return.
** Guards precede each write so the VM can resume after earlier effects. */
unsigned luaJ_portablecall (lua_State *L, StkId base, LClosure *closure) {
  static const void *const handlers[NUM_OPCODES] = {
    [OP_MOVE] = &&move, [OP_LOADI] = &&loadi, [OP_LOADF] = &&loadf,
    [OP_LOADK] = &&loadk, [OP_LOADNIL] = &&loadnil,
    [OP_LOADTRUE] = &&loadtrue, [OP_LOADFALSE] = &&loadfalse,
    [OP_LFALSESKIP] = &&lfalseskip, [OP_GETUPVAL] = &&getupval,
    [OP_SETUPVAL] = &&setupval, [OP_GETTABUP] = &&gettabup,
    [OP_CALL] = &&call, [OP_LEN] = &&len, [OP_ADD] = &&add,
    [OP_ADDI] = &&addi, [OP_EQ] = &&equal, [OP_EQK] = &&equalnil,
    [OP_TEST] = &&test, [OP_JMP] = &&jump,
    [OP_RETURN0] = &&exit, [OP_RETURN1] = &&exit
  };
  const Proto *p = closure->p;
  const Instruction *pc = p->code;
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
 getupval:
  if (!readcapture(L, closure, RA, GETARG_B(ins))) goto exit;
  ADVANCE(1);
 setupval:
  if (!writecapture(L, closure, RA, GETARG_B(ins))) goto exit;
  ADVANCE(1);
 gettabup:
  if (!readcapturedfield(L, closure, RA, ins)) goto exit;
  ADVANCE(1);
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
 equal:
  if (gethookmask(L)) goto exit;
  condition = comparevalues(RA, RB);
  if (condition < 0) goto exit;
  goto conditional;
 equalnil:
  if (gethookmask(L)) goto exit;
  condition = ttisnil(RA);  /* only nil is eligible */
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
  return cast_uint(pc - p->code);
#undef RA
#undef RB
#undef DISPATCH
#undef ADVANCE
}
