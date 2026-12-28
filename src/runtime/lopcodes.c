/*
** $Id: lopcodes.c $
** Opcodes for Lua virtual machine
** See Copyright Notice in lua.h
*/

#define lopcodes_c
#define LUA_CORE

#include "lprefix.h"


#include "lopcodes.h"


LUAI_DDEF const lu_byte luaP_opmodes[NUM_OPCODES] = {
#define LUA_OPCODE(name,mm,ot,it,t,a,m)  \
  [OP_##name] = ((mm) << 7) | ((ot) << 6) | ((it) << 5) | ((t) << 4) | ((a) << 3) | (m),
#include "loplist.h"
#undef LUA_OPCODE
};


#define testITMode(m)	(luaP_opmodes[m] & (1 << 5))


/*
** Check whether instruction uses top. That happens for OP_VARARGPREP
** and for instructions that use multiple values set by the previous
** instruction.
*/
int luaP_isIT (Instruction i) {
  OpCode op = GET_OPCODE(i);
  switch (op) {
    case OP_SETLIST:
      return GETARG_vB(i) == 0;
    case OP_VARARGPREP:
      return 1;
    default:
      return testITMode(GET_OPCODE(i)) && GETARG_B(i) == 0;
  }
}


/* Lowering has no dynamic top. A call may publish results above its
** arguments, and the fused generic-for instructions share a dispatch
** family. A suspended frame instead needs only the live operands and
** results of the instruction in flight. */
static int usesregister (const Instruction *pc, int reg, int lowering,
                         int hasprevious) {
  Instruction i = *pc;
  OpCode op = GET_OPCODE(i);
  int a = GETARG_A(i);
  int b = getarg(i, POS_B, SIZE_B);
  int c = getarg(i, POS_C, SIZE_C);
  switch (op) {
    case OP_RETURN0: case OP_JMP: case OP_EXTRAARG:
      return 0;
    case OP_CALL: case OP_TAILCALL:
      return reg >= a && (lowering || b == 0 || reg < a + b);
    case OP_RETURN:
      return reg >= a && (lowering || b == 0 || reg < a + b - 1);
    case OP_CLOSE:
      return reg >= a;
    case OP_TFORPREP:
      return lowering ? reg >= a : reg == a + 2 || reg == a + 3;
    case OP_TFORCALL:
      return reg >= a && (lowering || reg < a + 3 + (c > 3 ? c : 3));
    case OP_TFORLOOP:
      return lowering ? reg >= a : reg == a + 3;
    case OP_CONCAT:
      return reg >= a && reg < a + b;
    case OP_LOADNIL:
      return reg >= a && reg <= a + b;
    case OP_SELF:
      return reg == a || reg == a + 1 || reg == b;
    case OP_FORLOOP: case OP_FORPREP:
      return reg >= a && reg < a + 3;
    case OP_VARARGPREP:
      return 1;
    case OP_SETLIST: {
      int n = GETARG_vB(i);
      return reg >= a && (n == 0 || reg <= a + n);
    }
    case OP_VARARG:
      return (TESTARG_k(i) && reg == b) ||
        (reg >= a && (c == 0 || reg < a + c - 1));
    case OP_MMBIN: case OP_MMBINI: case OP_MMBINK:
      return reg == a || (op == OP_MMBIN && reg == b) ||
        (hasprevious && reg == GETARG_A(pc[-1]));
    case OP_SETTABUP:
      return !TESTARG_k(i) && reg == c;
    case OP_SETTABLE:
      return reg == a || reg == b || (!TESTARG_k(i) && reg == c);
    case OP_SETI: case OP_SETFIELD:
      return reg == a || (!TESTARG_k(i) && reg == c);
    case OP_SETUPVAL: case OP_TBC: case OP_EQK: case OP_EQI:
    case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI: case OP_TEST:
    case OP_RETURN1: case OP_ERRNNIL:
      return reg == a;
    case OP_EQ: case OP_LT: case OP_LE: case OP_TESTSET:
      return reg == a || reg == b;
    default:
      if (testAMode(op) && reg == a) return 1;
      if (op == OP_MOVE || op == OP_GETI || op == OP_GETFIELD ||
          (OP_ADDI <= op && op <= OP_SHRI) ||
          (OP_UNM <= op && op <= OP_LEN))
        return reg == b;
      if (op == OP_GETTABLE || op == OP_GETVARG ||
          (OP_ADD <= op && op <= OP_SHR))
        return reg == b || reg == c;
      return 0;
  }
}

int luaP_usesregister (const Proto *p, int pc, int reg) {
  return usesregister(p->code + pc, reg, 1, pc > 0);
}

int luaP_shadowroot (const Instruction *pc, int reg) {
  return usesregister(pc, reg, 0, 1);
}
