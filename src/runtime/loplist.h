/* Lua bytecode definitions. See Copyright Notice in lua.h.
** Included with different definitions of LUA_OPCODE for the enum, mode
** flags, compiler listing and VM dispatch. Order determines the serialized
** opcode numbers. See ORDER OP and the operand notes in lopcodes.h.
**
**         Name        MM  OT  IT  T   A  Mode     Operands and effect
*/
LUA_OPCODE(MOVE,       0,  0,  0,  0,  1, iABC)  /* A B       R[A] := R[B] */
LUA_OPCODE(LOADI,      0,  0,  0,  0,  1, iAsBx) /* A sBx     R[A] := sBx */
LUA_OPCODE(LOADF,      0,  0,  0,  0,  1, iAsBx) /* A sBx     R[A] := (lua_Number)sBx */
LUA_OPCODE(LOADK,      0,  0,  0,  0,  1, iABx)  /* A Bx      R[A] := K[Bx] */
LUA_OPCODE(LOADKX,     0,  0,  0,  0,  1, iABx)  /* A         R[A] := K[extra arg] */
LUA_OPCODE(LOADFALSE,  0,  0,  0,  0,  1, iABC)  /* A         R[A] := false */
LUA_OPCODE(LFALSESKIP, 0,  0,  0,  0,  1, iABC)  /* A         R[A] := false; pc++ */
LUA_OPCODE(LOADTRUE,   0,  0,  0,  0,  1, iABC)  /* A         R[A] := true */
LUA_OPCODE(LOADNIL,    0,  0,  0,  0,  1, iABC)  /* A B       R[A], R[A+1], ..., R[A+B] := nil */
LUA_OPCODE(GETUPVAL,   0,  0,  0,  0,  1, iABC)  /* A B       R[A] := UpValue[B] */
LUA_OPCODE(SETUPVAL,   0,  0,  0,  0,  0, iABC)  /* A B       UpValue[B] := R[A] */
LUA_OPCODE(GETTABUP,   0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := UpValue[B][K[C]:shortstring] */
LUA_OPCODE(GETTABLE,   0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B][R[C]] */
LUA_OPCODE(GETI,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B][C] */
LUA_OPCODE(GETFIELD,   0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B][K[C]:shortstring] */
LUA_OPCODE(SETTABUP,   0,  0,  0,  0,  0, iABC)  /* A B C     UpValue[A][K[B]:shortstring] := RK(C) */
LUA_OPCODE(SETTABLE,   0,  0,  0,  0,  0, iABC)  /* A B C     R[A][R[B]] := RK(C) */
LUA_OPCODE(SETI,       0,  0,  0,  0,  0, iABC)  /* A B C     R[A][B] := RK(C) */
LUA_OPCODE(SETFIELD,   0,  0,  0,  0,  0, iABC)  /* A B C     R[A][K[B]:shortstring] := RK(C) */
LUA_OPCODE(NEWTABLE,   0,  0,  0,  0,  1, ivABC) /* A vB vC k R[A] := {} */
LUA_OPCODE(SELF,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A+1] := R[B]; R[A] := R[B][K[C]:shortstring] */
LUA_OPCODE(ADDI,       0,  0,  0,  0,  1, iABC)  /* A B sC    R[A] := R[B] + sC */
LUA_OPCODE(ADDK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] + K[C]:number */
LUA_OPCODE(SUBK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] - K[C]:number */
LUA_OPCODE(MULK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] * K[C]:number */
LUA_OPCODE(MODK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] % K[C]:number */
LUA_OPCODE(POWK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] ^ K[C]:number */
LUA_OPCODE(DIVK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] / K[C]:number */
LUA_OPCODE(IDIVK,      0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] // K[C]:number */
LUA_OPCODE(BANDK,      0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] & K[C]:integer */
LUA_OPCODE(BORK,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] | K[C]:integer */
LUA_OPCODE(BXORK,      0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] ~ K[C]:integer */
LUA_OPCODE(SHLI,       0,  0,  0,  0,  1, iABC)  /* A B sC    R[A] := sC << R[B] */
LUA_OPCODE(SHRI,       0,  0,  0,  0,  1, iABC)  /* A B sC    R[A] := R[B] >> sC */
LUA_OPCODE(ADD,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] + R[C] */
LUA_OPCODE(SUB,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] - R[C] */
LUA_OPCODE(MUL,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] * R[C] */
LUA_OPCODE(MOD,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] % R[C] */
LUA_OPCODE(POW,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] ^ R[C] */
LUA_OPCODE(DIV,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] / R[C] */
LUA_OPCODE(IDIV,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] // R[C] */
LUA_OPCODE(BAND,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] & R[C] */
LUA_OPCODE(BOR,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] | R[C] */
LUA_OPCODE(BXOR,       0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] ~ R[C] */
LUA_OPCODE(SHL,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] << R[C] */
LUA_OPCODE(SHR,        0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B] >> R[C] */
LUA_OPCODE(MMBIN,      1,  0,  0,  0,  0, iABC)  /* A B C     call C metamethod over R[A] and R[B] */
LUA_OPCODE(MMBINI,     1,  0,  0,  0,  0, iABC)  /* A sB C k  call C metamethod over R[A] and sB */
LUA_OPCODE(MMBINK,     1,  0,  0,  0,  0, iABC)  /* A B C k   call C metamethod over R[A] and K[B] */
LUA_OPCODE(UNM,        0,  0,  0,  0,  1, iABC)  /* A B       R[A] := -R[B] */
LUA_OPCODE(BNOT,       0,  0,  0,  0,  1, iABC)  /* A B       R[A] := ~R[B] */
LUA_OPCODE(NOT,        0,  0,  0,  0,  1, iABC)  /* A B       R[A] := not R[B] */
LUA_OPCODE(LEN,        0,  0,  0,  0,  1, iABC)  /* A B       R[A] := #R[B] (length operator) */
LUA_OPCODE(CONCAT,     0,  0,  0,  0,  1, iABC)  /* A B       R[A] := R[A].. ... ..R[A + B - 1] */
LUA_OPCODE(CLOSE,      0,  0,  0,  0,  0, iABC)  /* A         close all upvalues >= R[A] */
LUA_OPCODE(TBC,        0,  0,  0,  0,  0, iABC)  /* A         mark variable A "to be closed" */
LUA_OPCODE(JMP,        0,  0,  0,  0,  0, isJ)   /* sJ        pc += sJ */
LUA_OPCODE(EQ,         0,  0,  0,  1,  0, iABC)  /* A B k     if ((R[A] == R[B]) ~= k) then pc++ */
LUA_OPCODE(LT,         0,  0,  0,  1,  0, iABC)  /* A B k     if ((R[A] < R[B]) ~= k) then pc++ */
LUA_OPCODE(LE,         0,  0,  0,  1,  0, iABC)  /* A B k     if ((R[A] <= R[B]) ~= k) then pc++ */
LUA_OPCODE(EQK,        0,  0,  0,  1,  0, iABC)  /* A B k     if ((R[A] == K[B]) ~= k) then pc++ */
LUA_OPCODE(EQI,        0,  0,  0,  1,  0, iABC)  /* A sB k    if ((R[A] == sB) ~= k) then pc++ */
LUA_OPCODE(LTI,        0,  0,  0,  1,  0, iABC)  /* A sB k    if ((R[A] < sB) ~= k) then pc++ */
LUA_OPCODE(LEI,        0,  0,  0,  1,  0, iABC)  /* A sB k    if ((R[A] <= sB) ~= k) then pc++ */
LUA_OPCODE(GTI,        0,  0,  0,  1,  0, iABC)  /* A sB k    if ((R[A] > sB) ~= k) then pc++ */
LUA_OPCODE(GEI,        0,  0,  0,  1,  0, iABC)  /* A sB k    if ((R[A] >= sB) ~= k) then pc++ */
LUA_OPCODE(TEST,       0,  0,  0,  1,  0, iABC)  /* A k       if (not R[A] == k) then pc++ */
LUA_OPCODE(TESTSET,    0,  0,  0,  1,  1, iABC)  /* A B k     if (not R[B] == k) then pc++ else R[A] := R[B] */
LUA_OPCODE(CALL,       0,  1,  1,  0,  1, iABC)  /* A B C     R[A], ... ,R[A+C-2] := R[A](R[A+1], ... ,R[A+B-1]) */
LUA_OPCODE(TAILCALL,   0,  1,  1,  0,  1, iABC)  /* A B C k   return R[A](R[A+1], ... ,R[A+B-1]) */
LUA_OPCODE(RETURN,     0,  0,  1,  0,  0, iABC)  /* A B C k   return R[A], ... ,R[A+B-2] */
LUA_OPCODE(RETURN0,    0,  0,  0,  0,  0, iABC)  /*           return */
LUA_OPCODE(RETURN1,    0,  0,  0,  0,  0, iABC)  /* A         return R[A] */
LUA_OPCODE(FORLOOP,    0,  0,  0,  0,  1, iABx)  /* A Bx      Update counters and subtract Bx from pc if continuing */
LUA_OPCODE(FORPREP,    0,  0,  0,  0,  1, iABx)  /* A Bx      Prepare counters and skip Bx+1 instructions if empty */
LUA_OPCODE(TFORPREP,   0,  0,  0,  0,  0, iABx)  /* A Bx      Swap control and close slots, mark R[A+2] to close, pc += Bx */
LUA_OPCODE(TFORCALL,   0,  0,  0,  0,  0, iABC)  /* A C       R[A+3], ..., R[A+2+C] := R[A](R[A+1], R[A+3]) */
LUA_OPCODE(TFORLOOP,   0,  0,  0,  0,  1, iABx)  /* A Bx      If R[A+3] ~= nil then pc -= Bx */
LUA_OPCODE(SETLIST,    0,  0,  1,  0,  0, ivABC) /* A vB vC k R[A][vC+i] := R[A+i], 1 <= i <= vB */
LUA_OPCODE(CLOSURE,    0,  0,  0,  0,  1, iABx)  /* A Bx      R[A] := closure(KPROTO[Bx]) */
LUA_OPCODE(VARARG,     0,  1,  0,  0,  1, iABC)  /* A B C k   R[A], ..., R[A+C-2] = varargs */
LUA_OPCODE(GETVARG,    0,  0,  0,  0,  1, iABC)  /* A B C     R[A] := R[B][R[C]], R[B] is the vararg parameter */
LUA_OPCODE(ERRNNIL,    0,  0,  0,  0,  0, iABx)  /* A Bx      raise error if R[A] ~= nil (K[Bx - 1] is global name) */
LUA_OPCODE(VARARGPREP, 0,  0,  0,  0,  0, iABC)  /*           (adjust varargs) */
LUA_OPCODE(EXTRAARG,   0,  0,  0,  0,  0, iAx)   /* Ax        extra (larger) argument for previous opcode */
