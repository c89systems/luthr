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
  const Proto *p = closure->p;
  unsigned pc = 0, budget = L->poll_remaining;
  for (;;) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    TValue *ra;
    unsigned next = pc + 1;
    if (op == OP_RETURN0 || op == OP_RETURN1) break;
    if (op == OP_JMP) {
      if (gethookmask(L)) break;
      pc = cast_uint(cast_int(next) + GETARG_sJ(ins));
      --budget;
      continue;
    }
    ra = s2v(base + a);
    switch (op) {
      case OP_MOVE:
        setobj(L, ra, s2v(base + b));
        break;
      case OP_LOADI:
        setivalue(ra, GETARG_sBx(ins));
        break;
      case OP_LOADF:
        setfltvalue(ra, cast_num(GETARG_sBx(ins)));
        break;
      case OP_LOADK:
        setobj(L, ra, &p->k[GETARG_Bx(ins)]);
        break;
      case OP_LOADNIL:
        do { setnilvalue(s2v(base + a + b)); } while (b-- != 0);
        break;
      case OP_LOADTRUE:
        setbtvalue(ra);
        break;
      case OP_LFALSESKIP:
        if (gethookmask(L)) goto exit;
        next++;
        /* FALLTHROUGH */
      case OP_LOADFALSE:
        setbfvalue(ra);
        break;
      case OP_GETUPVAL:
        if (!readcapture(L, closure, ra, b)) goto exit;
        break;
      case OP_SETUPVAL:
        if (!writecapture(L, closure, ra, b)) goto exit;
        break;
      case OP_GETTABUP:
        if (!readcapturedfield(L, closure, ra, ins)) goto exit;
        break;
      case OP_CALL:
        if (gethookmask(L) || !checktag(ra, LUA_VBCF) ||
            bcfindex(ra) != LUA_LEAF_ASSERT || l_isfalse(s2v(base + a + 1)))
          goto exit;
        break;
      case OP_LEN: {
        const TValue *value = s2v(base + b);
        if (!ttisstring(value)) goto exit;
        setivalue(ra, cast(lua_Integer, tsslen(tsvalue(value))));
        break;
      }
      case OP_ADD: case OP_ADDI: {
        const TValue *left = s2v(base + b);
        lua_Integer right;
        if (!ttisinteger(left)) goto exit;
        if (op == OP_ADDI) right = GETARG_sC(ins);
        else {
          const TValue *value = s2v(base + GETARG_C(ins));
          if (!ttisinteger(value)) goto exit;
          right = ivalue(value);
        }
        setivalue(ra, intop(+, ivalue(left), right));
        next++;
        break;
      }
      case OP_EQ: case OP_EQK: case OP_TEST: {
        int condition;
        if (gethookmask(L)) goto exit;
        if (op == OP_EQ) condition = comparevalues(ra, s2v(base + b));
        else if (op == OP_EQK) condition = ttisnil(ra);  /* only nil is eligible */
        else condition = !l_isfalse(ra);
        if (condition < 0) goto exit;
        if (condition == GETARG_k(ins))
          next = cast_uint(cast_int(next) + GETARG_sJ(p->code[next]));
        next++;
        break;
      }
      default:
        lua_assert(0);
        goto exit;
    }
    pc = next;
    --budget;
  }
 exit:
  L->poll_remaining = budget;
  return pc;
}
