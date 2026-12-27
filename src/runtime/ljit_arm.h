/* Shared AArch64 and A32 lowering. See lua.h. */
#include "ljit_table.h"

static int nativecallready (const LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  return frame->call->u.l.captures == 0 && L->policy == NULL &&
         !luaTK_hasstops(L) && !luaC_tracing(L);
}

static void readcall (Emitter *e, uintptr_t target) {
  call(e, target);
  compare(e, 0, 0);
  branch(e, EQ, EXIT_LABEL);
}

/* Match checkedassert against the live stack slots. The builtin
** index is unsigned and the stack uses canonical nil. */
static void guardassert (Emitter *e, unsigned a) {
  _Static_assert(LUA_VNIL == 0 && LUA_VFALSE == 1, "falsy Lua tags");
  guardtag(e, a, LUA_VBCF);
  loadvalue(e, 0, a);
  compare(e, 0, LUA_LEAF_ASSERT);
  branch(e, NE, EXIT_LABEL);
  loadtag(e, a + 1);
  compare(e, TAGREG, LUA_VFALSE);
  branch(e, LS, EXIT_LABEL);
}

#include "ljit_arm_batch.h"

/* In ARM traces the live stack slots themselves are the exit map.
** The verifier tracks up to eight distinct destinations, as on x86. */
static const lu_byte traceregs[] = {1, 2, 3, 4, 5, 6, 7, 8};
static unsigned tracecondition (OpCode op) {
  return op == OP_LT || op == OP_LE || op == OP_EQ || op == OP_EQI ||
         op == OP_LTI || op == OP_LEI || op == OP_GTI || op == OP_GEI;
}
#include "ljit_trace.h"

/* Keep the accumulator in x10 on A64 or r0:r1 on A32. */
static void integerarithmetic (Emitter *e, const Proto *p,
                               const Instruction *first, unsigned count,
                               int checked) {
  unsigned b = GETARG_B(*first);
  if (!checked) guardtag(e, b, LUA_VNUMINT);
#if defined(__aarch64__)
  loadvalue(e, 10, b);
#else
  loadvalue(e, 0, b);
#endif
  for (unsigned i = 0; i < count; ++i) {
    Instruction ins = first[2 * i];
    integerstep(e, p, ins, GET_OPCODE(ins), checked, NULL);
  }
  integerresult(e, GETARG_A(*first));
}

/* The initial guards select the numeric path for the entire chain.
** Constant operands leave d0 live between floating-point steps. */
static void arithmetic (Emitter *e, const Proto *p, const Instruction *first,
                        unsigned count) {
  unsigned a = GETARG_A(*first), b = GETARG_B(*first), c = GETARG_C(*first);
  OpCode op = GET_OPCODE(*first);
  int registers = op == OP_ADD || op == OP_SUB || op == OP_MUL;
  unsigned done = 0;
  if (registers || op == OP_ADDI || ttisinteger(&p->k[c])) {
    unsigned left, right = 0;
    loadtag(e, b);
    compare(e, TAGREG, LUA_VNUMINT);
    left = jump(e, NE);
    if (registers) {
      loadtag(e, c);
      compare(e, TAGREG, LUA_VNUMINT);
      right = jump(e, NE);
    }
    integerarithmetic(e, p, first, count, 1);
    done = jump(e, ALWAYS);
    if (!linkbranch(e, left, e->count) ||
        (registers && !linkbranch(e, right, e->count))) return;
  }
  floatoperand(e, 0, b);
  for (unsigned i = 0; i < count; ++i) {
    Instruction ins = first[2 * i];
    OpCode step = GET_OPCODE(ins);
    if (i == 0 && registers) floatoperand(e, 1, c);
    else {
      const TValue *k = step == OP_ADDI ? NULL : p->k + GETARG_C(ins);
      TValue value;
      lua_Number n = !k ? cast_num(GETARG_sC(ins)) :
                     ttisinteger(k) ? cast_num(ivalue(k)) : fltvalue(k);
      setfltvalue(&value, n);
      floatconstant(e, val_(&value).bits);
    }
    floatstep(e, step);
  }
  floatresult(e, a);
  if (done) (void)linkbranch(e, done, e->count);
}

static void conditional (Emitter *e, const Proto *p, const Instruction *body,
                         unsigned pc) {
  Instruction ins = body[pc];
  OpCode op = GET_OPCODE(ins);
  unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
  unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(body[pc + 1]));
  checkhooks(e);
  if (op == OP_TEST || op == OP_TESTSET) {
    _Static_assert(LUA_VNIL == 0 && LUA_VFALSE == 1, "falsy Lua tags");
    loadtag(e, op == OP_TESTSET ? b : a);
    compare(e, TAGREG, LUA_VFALSE);
    charge(e);  /* both architectures preserve the comparison flags */
    if (op == OP_TESTSET) {
      branch(e, GETARG_k(ins) ? LS : HI, pc + 2);
      moveorload(e, p, ins, OP_MOVE);
      branch(e, ALWAYS, target);
    }
    else branch(e, GETARG_k(ins) ? HI : LS, target);
  }
  else {
    if (op == OP_EQ) compareequal(e, a, b);
    else {
      addoffset(e, 0, BASE, slot(a));
      immediate(e, 1, cast(uintptr_t, p->k + b));
      call(e, cast(uintptr_t, comparevalues));
      compare(e, 0, 0);
      branch(e, MI, EXIT_LABEL);
    }
    compare(e, 0, GETARG_k(ins));
    charge(e);
    branch(e, EQ, target);
  }
}

static int stringlength (TValue *dst, const TValue *value) {
  if (!ttisstring(value)) return 0;
  setivalue(dst, cast(lua_Integer, tsslen(tsvalue(value))));
  return 1;
}

static void integerbranch (Emitter *e, const Instruction *body, unsigned pc) {
  Instruction ins = body[pc];
  OpCode op = GET_OPCODE(ins);
  unsigned a = GETARG_A(ins), condition;
  guardtag(e, a, LUA_VNUMINT);
  if (op != OP_LT && op != OP_LE)
    condition = immediatecompare(e, a, GETARG_sB(ins), op);
  else {
    guardtag(e, GETARG_B(ins), LUA_VNUMINT);
    condition = readcompare(e, a, GETARG_B(ins), op);
  }
  charge(e);
  branch(e, GETARG_k(ins) ? condition : condition ^ 1,
         cast_uint(cast_int(pc) + 2 + GETARG_sJ(body[pc + 1])));
}

/* Lower the common nonparking operations. A failed operation exits
** before its charge. Branches charge themselves and consume their JMP. */
static int basic (Emitter *e, const Proto *p, const Instruction *body,
                  unsigned *at) {
  unsigned pc = *at;
  Instruction ins = body[pc];
  OpCode op = GET_OPCODE(ins);
  unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
  switch (op) {
    case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
      moveorload(e, p, ins, op);
      break;
    case OP_LOADFALSE: case OP_LOADTRUE:
      tag(e, a, op == OP_LOADFALSE ? LUA_VFALSE : LUA_VTRUE);
      break;
    case OP_LFALSESKIP:
      checkhooks(e);
      tag(e, a, LUA_VFALSE);
      charge(e);
      branch(e, ALWAYS, pc + 2);
      return 1;
    case OP_GETUPVAL:
      captureload(e, a, b);
      break;
    case OP_GETTABUP:
      capture(e, cast(uintptr_t, readcapturedfield), a, ins);
      break;
    case OP_UNM:
      negate(e, a, b);
      break;
    case OP_ADD: case OP_ADDI: case OP_SUB: case OP_MUL:
    case OP_ADDK: case OP_SUBK: case OP_MULK:
      arithmetic(e, p, body + pc, 1);
      ++*at;
      break;
    case OP_BAND: case OP_BOR: case OP_BXOR: case OP_IDIV:
    case OP_BANDK: case OP_BORK: case OP_BXORK: case OP_SHRI:
    case OP_IDIVK: case OP_MODK:
      integerarithmetic(e, p, body + pc, 1, 0);
      ++*at;
      break;
    case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI:
    case OP_EQI: case OP_LT: case OP_LE:
      integerbranch(e, body, pc);
      ++*at;
      return 1;
    case OP_EQ: case OP_EQK: case OP_TEST: case OP_TESTSET:
      conditional(e, p, body, pc);
      ++*at;
      return 1;
    case OP_JMP:
      checkhooks(e);
      charge(e);
      branch(e, ALWAYS, cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins)));
      return 1;
    default: return 0;
  }
  charge(e);
  return 1;
}

#include "ljit_arm_read.h"

#define JIT_ANALYSIS __attribute__((cold))
#include "ljit_recursive.h"
#undef JIT_ANALYSIS
#include "ljit_arm_record.h"

/* Call and return share the same admission checks. Keep the return
** operand in x3/r3. On success x0/r0 holds the reserved frame cursor. */
static void checkself (Emitter *e, unsigned ticks) {
  compare(e, BUDGET, ticks);
  branch(e, LS, EXIT_LABEL);
  checkhooks(e);
  testtracing(e, 0);
  branch(e, NE, EXIT_LABEL);
  immediate(e, 1, offsetof(global_State, task_stops));
#if defined(__aarch64__)
  emit(e, 0x8b010001);  /* add x1,x0,x1 */
  emit(e, 0x88dffc21);  /* ldar w1,[x1] */
  memory(e, 0xf9400000, 0, CLOSURE, offsetof(LuaRecursiveFrame, cursor), 8);
#else
  emit(e, 0xe7901001);  /* ldr r1,[r0,r1] */
  emit(e, 0xf57ff05b);  /* dmb ish */
  memory(e, 0xe5900000, 0, CLOSURE, offsetof(LuaRecursiveFrame, cursor));
#endif
  compare(e, 1, 0);
  branch(e, NE, EXIT_LABEL);
}

/* A side exit before the commit leaves the original CALL untouched. */
static void pushself (Emitter *e, const Proto *p, unsigned a, unsigned pc,
                      unsigned ticks) {
  checkself(e, ticks);
  guardtag(e, a, ctb(LUA_VLCL));
#if defined(__aarch64__)
  loadvalue(e, 1, a);
  memory(e, 0xf9400000, 2, CLOSURE, offsetof(LuaRecursiveFrame, closure), 8);
  comparex(e, 1, 2);
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xf9400000, 1, THREAD, offsetof(lua_State, stack_last.p), 8);
  emit(e, 0xcb140021);  /* sub x1,x1,x20 */
  immediate(e, 2, childbytes(p, a));
  comparex(e, 1, 2);
  branch(e, LS, EXIT_LABEL);
  memory(e, 0xf9400000, 0, 0, offsetof(CallInfo, next), 8);
  comparex(e, 0, 31);
  branch(e, EQ, EXIT_LABEL);
  immediate(e, 1, pc + 1);
  memory(e, 0xb9000000, 1, 0, offsetof(CallInfo, u.continuation), 4);
  memory(e, 0xf9000000, 0, CLOSURE, offsetof(LuaRecursiveFrame, cursor), 8);
#else
  memory(e, 0xe5900000, 1, BASE, slot(a));
  memory(e, 0xe5900000, 2, CLOSURE, offsetof(LuaRecursiveFrame, closure));
  emit(e, 0xe1510002);  /* cmp r1,r2 */
  branch(e, NE, EXIT_LABEL);
  memory(e, 0xe5900000, 1, THREAD, offsetof(lua_State, stack_last.p));
  emit(e, 0xe0411005);  /* sub r1,r1,r5 */
  immediate(e, 2, childbytes(p, a));
  emit(e, 0xe1510002);  /* cmp r1,r2 */
  branch(e, LS, EXIT_LABEL);
  memory(e, 0xe5900000, 0, 0, offsetof(CallInfo, next));
  compare(e, 0, 0);
  branch(e, EQ, EXIT_LABEL);
  immediate(e, 1, pc + 1);
  memory(e, 0xe5800000, 1, 0, offsetof(CallInfo, u.continuation));
  memory(e, 0xe5800000, 0, CLOSURE, offsetof(LuaRecursiveFrame, cursor));
#endif
  addoffset(e, 0, BASE, slot(a + 1));
  move(e, BASE, 0);
  charge(e);
  branch(e, ALWAYS, 0);
}

/* The root returns through the interpreter. A child copies only its
** value and tag to base[-1] and dispatches its saved bytecode offset. */
static void popself (Emitter *e, unsigned ticks, unsigned calls) {
  checkself(e, ticks);
#if defined(__aarch64__)
  _Static_assert(sizeof(StackValue) == 16 && offsetof(TValue, tt_) == 8,
                 "return slot offsets");
  memory(e, 0xf9400000, 1, THREAD, offsetof(lua_State, ci), 8);
  comparex(e, 0, 1);
  branch(e, EQ, EXIT_LABEL);
  memory(e, 0xf9400000, 1, 3, 0, 8);
  memory(e, 0x39400000, 2, 3, offsetof(TValue, tt_), 1);
  emit(e, 0xf81f0281);  /* stur x1,[x20,#-16] */
  emit(e, 0x381f8282);  /* sturb w2,[x20,#-8] */
  memory(e, 0xf9400000, 1, 0, offsetof(CallInfo, previous), 8);
  memory(e, 0xf9000000, 1, CLOSURE, offsetof(LuaRecursiveFrame, cursor), 8);
  if (calls > 1)
    memory(e, 0xb9400000, 0, 0, offsetof(CallInfo, u.continuation), 4);
#else
  memory(e, 0xe5900000, 1, THREAD, offsetof(lua_State, ci));
  emit(e, 0xe1500001);  /* cmp r0,r1 */
  branch(e, EQ, EXIT_LABEL);
  memory(e, 0xe5900000, 1, 3, 0);
  memory(e, 0xe5900000, 2, 3, 4);
  memory(e, 0xe5d00000, 12, 3, offsetof(TValue, tt_));
  memory(e, 0xe5000000, 1, BASE, sizeof(StackValue));
  memory(e, 0xe5000000, 2, BASE, sizeof(StackValue) - 4);
  memory(e, 0xe5400000, 12, BASE, sizeof(StackValue) - offsetof(TValue, tt_));
  memory(e, 0xe5900000, 1, 0, offsetof(CallInfo, previous));
  memory(e, 0xe5800000, 1, CLOSURE, offsetof(LuaRecursiveFrame, cursor));
  if (calls > 1)
    memory(e, 0xe5900000, 0, 0, offsetof(CallInfo, u.continuation));
#endif
  charge(e);
}

__attribute__((cold)) int luaJ_emitcall (const Proto *p, unsigned char *code,
                                         size_t capacity) {
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  const int recursive = p->loops && p->loops->flags == LUA_CALL_RECURSIVE;
  SelfCalls calls = {0};
  unsigned pc;
  if (p->sizecode > LUA_NATIVE_CALL_WORDS) return 0;
  callbackframe(&e);
  budget(&e, 0);
  if (recursive) selfbudgets(p, &calls);
  for (pc = 0; pc < cast_uint(p->sizecode); pc++) {
    Instruction ins = p->code[pc];
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    e.labels[pc] = e.count;
    if (recursive && pc == 0) {
      unsigned reg;
      for (reg = p->numparams; reg < p->maxstacksize; ++reg)
        tag(&e, reg, LUA_VNIL);
    }
    immediate(&e, EXIT_PC, pc);
    switch (GET_OPCODE(ins)) {
      case OP_RETURN1:
        if (recursive) {
          addoffset(&e, 3, BASE, slot(a));
          branch(&e, ALWAYS, LUA_NATIVE_CALL_WORDS);
          continue;
        }
        /* FALLTHROUGH */
      case OP_RETURN0:
        branch(&e, ALWAYS, EXIT_LABEL);
        continue;
      case OP_LOADNIL:
        for (; b != 0; b--) tag(&e, a + b, LUA_VNIL);
        tag(&e, a, LUA_VNIL);
        break;
      case OP_GETUPVAL:
        if (recursive) selfcapture(&e, a, b);
        else {
#if defined(__aarch64__)
          captureadd(&e, p, pc);
#endif
          captureload(&e, a, b);
        }
        break;
      case OP_SETUPVAL:
        capture(&e, cast(uintptr_t, writecapture), a, b);
        break;
      case OP_GETFIELD: {
        unsigned k = GETARG_C(ins);
        if (recursive && k < LUA_RECURSIVE_HINTS) {
          recordread(&e, a, b, k, registerfacts(p, cast_int(pc), b).table);
          break;
        }
        move(&e, 0, THREAD);
        addoffset(&e, 1, BASE, slot(a));
        addoffset(&e, 2, BASE, slot(b));
        immediate(&e, 3, cast(uintptr_t, p->k + k));
        readcall(&e, cast(uintptr_t, getfield));
        break;
      }
      case OP_NEWTABLE: case OP_SETFIELD: {
        unsigned done = 0;
        if (GET_OPCODE(ins) == OP_NEWTABLE) {
          done = recordallocation(&e, a, luaF_recordsite(p, cast_int(pc))->keys);
          budget(&e, 1);
          addoffset(&e, 1, BASE, slot(a));
          move(&e, 0, THREAD);
          addoffset(&e, 3, CLOSURE, offsetof(LuaRecursiveFrame, batch));
          call(&e, cast(uintptr_t, luaH_tryemptyrecord));
          pc++;  /* EXTRAARG */
        }
        else {
          unsigned c = GETARG_C(ins);
          RecordStore store = recordstore(p, cast_int(pc));
          if (store.field != NO_REG)
            done = recordinit(&e, a, c, &store);
          budget(&e, 1);
          addoffset(&e, 1, BASE, slot(a));
          move(&e, 0, CLOSURE);  /* recursive frame */
          immediate(&e, 2, store.operand);
          if (TESTARG_k(ins)) immediate(&e, 3, cast(uintptr_t, p->k + c));
          else addoffset(&e, 3, BASE, slot(c));
          call(&e, store.helper);
        }
        budget(&e, 0);
        compare(&e, 0, 0);
        branch(&e, EQ, EXIT_LABEL);
        immediate(&e, EXIT_PC, pc + 1);  /* committed before a nursery poll */
        compare(&e, BUDGET, 1);
        branch(&e, LS, EXIT_LABEL);
        if (done && !linkbranch(&e, done, e.count)) return 0;
        break;
      }
      case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI: {
        unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
        unsigned condition;
        checkhooks(&e);
        guardtag(&e, a, LUA_VNUMINT);
        condition = immediatecompare(&e, a, GETARG_sB(ins), GET_OPCODE(ins));
        charge(&e);
        branch(&e, condition ^ !GETARG_k(ins), target);
        pc++;
        continue;
      }
      case OP_CALL:
        if (recursive) {
          calls.pc[calls.count++] = cast_byte(pc);
          pushself(&e, p, a, pc, calls.entry);
          continue;
        }
        checkhooks(&e);
        guardassert(&e, a);
        break;
      case OP_ADD: case OP_SUB: case OP_MUL:
      case OP_ADDI: case OP_ADDK: case OP_SUBK: case OP_MULK: {
        unsigned count = arithcount(p, pc);
        arithmetic(&e, p, p->code + pc, count);
        chargesteps(&e, count);
        pc += 2 * count - 1;
        continue;
      }
      case OP_LEN:
        addoffset(&e, 0, BASE, slot(a));
        addoffset(&e, 1, BASE, slot(b));
        readcall(&e, cast(uintptr_t, stringlength));
        break;
      default:
        if (!basic(&e, p, p->code, &pc)) return 0;
        continue;
    }
    charge(&e);
  }
  if (recursive) {
    unsigned i;
    e.labels[LUA_NATIVE_CALL_WORDS] = e.count;
    popself(&e, calls.resume, calls.count);
    for (i = 0; i < calls.count; i++) {
      unsigned next = 0;
      pc = calls.pc[i];
      if (i + 1 < calls.count) {
        compare(&e, 0, pc + 1);
        next = jump(&e, NE);
      }
      immediate(&e, 1, slot(GETARG_A(p->code[pc]) + 1));
#if defined(__aarch64__)
      emit(&e, 0xcb010294);  /* sub x20,x20,x1 */
#else
      emit(&e, 0xe0455001);  /* sub r5,r5,r1 */
#endif
      branch(&e, ALWAYS, pc + 1);
      if (next && !linkbranch(&e, next, e.count)) return 0;
    }
  }
  e.labels[EXIT_LABEL] = e.count;
  budget(&e, 1);
  move(&e, 0, EXIT_PC);
  callbackexit(&e);
  return finishbranches(&e);
}

static int emittrace (Emitter *e, const Proto *p, const LuaLoopSite *site) {
  IntegerTrace t = {0};
  const Instruction *body = p->code + site->pc;
  if (!plantrace(p, site->pc, site->pc + cast_int(site->words) - 1, &t))
    return 0;
  e->labels[0] = e->count;
  immediate(e, EXIT_PC, 0);
  checkhooks(e);
  compare(e, BUDGET, t.count + 1);
  branch(e, LS, EXIT_LABEL);
  for (unsigned i = 0; i < t.count; ++i) {
    unsigned pc = t.pc[i];
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    immediate(e, EXIT_PC, pc);
    if (t.resume[i]) {
      unsigned condition;
      guardtag(e, a, LUA_VNUMINT);
      if (op == OP_LT || op == OP_LE || op == OP_EQ) {
        guardtag(e, b, LUA_VNUMINT);
        condition = readcompare(e, a, b, op);
      }
      else condition = immediatecompare(e, a, GETARG_sB(ins), op);
      if (!GETARG_k(ins)) condition ^= 1;
      if (t.resume[i] == pc + 2) condition ^= 1;
      immediate(e, EXIT_PC, t.resume[i]);
      charge(e);
      branch(e, condition, EXIT_LABEL);
      continue;
    }
    switch (op) {
      case OP_LOADI: case OP_MOVE: moveorload(e, p, ins, op); break;
      case OP_GETUPVAL: captureload(e, a, b); break;
      case OP_UNM: negate(e, a, b); break;
      default: integerarithmetic(e, p, body + pc, 1, 0); break;
    }
    charge(e);
  }
  charge(e);  /* backward JMP */
  branch(e, ALWAYS, 0);
  return 1;
}

static int readinteger (lua_State *L, TValue *dst, const TValue *table,
                        unsigned index) {
  TValue key;
  setivalue(&key, index);
  return gettable(L, dst, table, &key);
}

/* Both a C index method and a managed read-only body can consume budget.
** A negative result means the call completed but dispatch must resume. */
static int loopfield (LuaLoopFrame *frame, unsigned pc) {
  Instruction ins = frame->entry[pc];
  const TValue *object = s2v(frame->base + GETARG_B(ins));
  const TValue *key = frame->closure->p->k + GETARG_C(ins);
  if (ttisfulluserdata(object))
    return luaD_loopfieldmethod(frame, object, key, pc, luaW_packargument(key));
  if (!getfieldormethod(frame, s2v(frame->base + GETARG_A(ins)), object, key))
    return 0;
  --frame->thread->poll_remaining;
  return 1;
}

/* Only uninterruptible bodies keep table hints or a writer between
** accesses. All exits from them release any writer before returning. */
typedef struct BorrowPlan {
  unsigned arrays, captures, bytes;
  int stores;
} BorrowPlan;

static BorrowPlan borrowplan (const Instruction *body, unsigned words) {
  BorrowPlan plan = {0};
  for (unsigned pc = 0; pc + 1 < words; ++pc) {
    OpCode op = GET_OPCODE(body[pc]);
    if (!boundedloopop(op)) return (BorrowPlan){0};
    plan.arrays += op == OP_GETTABLE || op == OP_SETTABLE;
    plan.captures += op == OP_GETTABUP;
    plan.stores |= op == OP_SETTABLE;
  }
  /* Array hints check the index on every read. A captured field hint
  ** relies on the key at its instruction, so it needs a dedicated slot. */
  if (plan.arrays > 8) plan.arrays = 8;
  if (plan.captures > 8) plan.captures = 8;
  if (plan.arrays || plan.captures)
    plan.bytes = (sizeof(LoopBorrows) + plan.arrays * sizeof(LuaArrayBorrow) +
                  plan.captures * sizeof(LuaCapturedField) + 15) & ~15u;
  return plan;
}

static int readarray (LuaLoopFrame *frame, unsigned pc, LoopBorrows *borrows,
                      unsigned site) {
  Instruction ins = frame->entry[pc];
  StkId base = frame->base;
  return getloopindex(frame->thread, s2v(base + GETARG_A(ins)),
                      s2v(base + GETARG_B(ins)), s2v(base + GETARG_C(ins)),
                      borrows, borrows->arrays + site);
}

static int readrow (LuaLoopFrame *frame, unsigned pc) {
  Instruction ins = frame->entry[pc], field = frame->entry[pc + 1];
  StkId base = frame->base;
  return getownedrowfield(frame->thread, s2v(base + GETARG_A(ins)),
           s2v(base + GETARG_B(ins)), s2v(base + GETARG_C(ins)),
           tsvalue(frame->closure->p->k + GETARG_C(field)),
           s2v(base + GETARG_A(field)));
}

static int readloopbinding (LuaLoopFrame *frame, unsigned pc) {
  Instruction ins = frame->entry[pc];
  return readloopfield(frame, s2v(frame->base + GETARG_A(ins)), GETARG_B(ins),
                       frame->closure->p->k + GETARG_C(ins));
}

static int readbinding (LuaLoopFrame *frame, unsigned pc, LuaCapturedField *cache) {
  Instruction ins = frame->entry[pc];
  return getborrowedtabup(frame, s2v(frame->base + GETARG_A(ins)), GETARG_B(ins),
                          frame->closure->p->k + GETARG_C(ins), cache);
}

static int storetable (LuaLoopFrame *frame, unsigned pc, LoopBorrows *borrows,
                       unsigned site) {
  Instruction ins = frame->entry[pc];
  StkId base = frame->base;
  const Proto *p = frame->closure->p;
  const TValue *receiver = s2v(base + GETARG_A(ins));
  TValue *value = TESTARG_k(ins) ? p->k + GETARG_C(ins) : s2v(base + GETARG_C(ins));
  LuaHashBorrow hash = {0};
  LuaArrayBorrow array = {0};
  if (GET_OPCODE(ins) == OP_SETFIELD)
    return setfield(frame->thread, receiver, p->k + GETARG_B(ins), value,
                    cast_int(site), borrows ? &borrows->hash : &hash);
  if (borrows)
    return setbatchindex(frame->thread, receiver, s2v(base + GETARG_B(ins)),
                         value, borrows, borrows->arrays + site);
  return setindex(frame->thread, receiver, s2v(base + GETARG_B(ins)),
                  value, &hash, &array);
}

static uintptr_t argumentpublisher (Emitter *e, const Proto *p,
    const Instruction *body, unsigned pc, unsigned base, unsigned count) {
  uint64_t literals[LUA_NATIVE_ARGUMENTS];
  unsigned skip, mask;
  uintptr_t entry;
  if (!planarguments(p, literals, &mask, body, pc, base, count)) return 0;
  skip = jump(e, ALWAYS);
  entry = cast(uintptr_t, e->code + e->count * sizeof(uint32_t));
  publisher(e, literals, mask, count < LUA_NATIVE_ARGUMENTS ? count : LUA_NATIVE_ARGUMENTS);
  if (!linkbranch(e, skip, e->count)) return 0;
  return entry;
}

static void resumeafter (Emitter *e, unsigned next, unsigned words) {
  budget(e, 0);
  compare(e, 0, 0);
  branch(e, EQ, EXIT_LABEL);
  immediate(e, EXIT_PC, next);
  branch(e, MI, EXIT_LABEL);
  compare(e, BUDGET, words - next);
  branch(e, LS, EXIT_LABEL);
  checkhooks(e);
  reloadframe(e);
}

/* Check the live top before reading an open argument. Entry and resume
** already check captures and hooks. Recheck admission after the producer,
** then commit the top and budget together or take the regular call. */
static void openassert (Emitter *e, unsigned a, unsigned next) {
  unsigned guards = e->nbranches;
  addoffset(e, 1, BASE, slot(a));
  addoffset(e, 1, 1, slot(2));
#if defined(__aarch64__)
  memory(e, 0xf9400000, 0, THREAD, offsetof(lua_State, top.p), 8);
  comparex(e, 0, 1);
#else
  memory(e, 0xe5900000, 0, THREAD, offsetof(lua_State, top.p));
  emit(e, 0xe1500001);  /* cmp r0,r1 */
#endif
  branch(e, NE, EXIT_LABEL);
  guardassert(e, a);
  framearg(e);
  readcall(e, cast(uintptr_t, nativecallready));
  addoffset(e, 0, BASE, slot(a));
#if defined(__aarch64__)
  memory(e, 0xf9000000, 0, THREAD, offsetof(lua_State, top.p), 8);
#else
  memory(e, 0xe5800000, 0, THREAD, offsetof(lua_State, top.p));
#endif
  charge(e);
  while (e->nbranches > guards) {
    unsigned at = e->branches[--e->nbranches].position;
    if (!linkbranch(e, at, e->count + 1)) e->failed = 1;
  }
  branch(e, ALWAYS, next);
}

static int emitfor (Emitter *e, const Proto *p, const LuaLoopSite *site,
                    BorrowPlan plan) {
  unsigned array = 0, binding = 0;
  const Instruction *body = p->code + site->pc;
  for (unsigned pc = 0; pc < site->words; pc++) {
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    unsigned c = getarg(ins, POS_C, SIZE_C);
    e->labels[pc] = e->count;
    immediate(e, EXIT_PC, pc);
    if (pc == 0) {
      checkhooks(e);
      compare(e, BUDGET, site->words);
      branch(e, LS, EXIT_LABEL);
    }
    switch (op) {
      case OP_FORLOOP:
        loopedge(e, a, site->words);
        continue;
      case OP_GETFIELD:
        checkhooks(e);
        budget(e, 1);
        framearg(e);
        immediate(e, 1, pc);
        call(e, cast(uintptr_t, loopfield));
        resumeafter(e, pc + 1, site->words);
        continue;
      case OP_GETTABUP: {
        unsigned offset = sizeof(LoopBorrows) + plan.arrays * sizeof(LuaArrayBorrow)
                          + binding * sizeof(LuaCapturedField);
        unsigned done = binding < plan.captures && binding < LUA_SCAN_CAPTURES
          ? scancapture(e, offset, b, a) : 0;
        framearg(e);
        immediate(e, 1, pc);
        if (binding++ < plan.captures) {
          scratch(e, 2, offset);
          readcall(e, cast(uintptr_t, readbinding));
          if (done && !linkbranch(e, done, e->count)) e->failed = 1;
        }
        else readcall(e, cast(uintptr_t, readloopbinding));
        break;
      }
      case OP_GETTABLE:
        if (plan.arrays) {
          framearg(e);
          immediate(e, 1, pc);
          scratch(e, 2, 0);
          immediate(e, 3, array++ % plan.arrays);
          readcall(e, cast(uintptr_t, readarray));
          break;
        }
        if (GET_OPCODE(body[pc + 1]) == OP_GETFIELD &&
            cast_uint(GETARG_B(body[pc + 1])) == a) {
          budget(e, 1);
          framearg(e);
          immediate(e, 1, pc);
          call(e, cast(uintptr_t, readrow));
          budget(e, 0);
          compare(e, 0, 0);
          branch(e, NE, pc + 2);
        }
        /* FALLTHROUGH */
      case OP_SELF: case OP_GETI:
        move(e, 0, THREAD);
        addoffset(e, 1, BASE, slot(a));
        addoffset(e, 2, BASE, slot(b));
        if (op == OP_GETI) immediate(e, 3, c);
        else if (op == OP_SELF) immediate(e, 3, cast(uintptr_t, p->k + c));
        else addoffset(e, 3, BASE, slot(c));
        readcall(e, op == OP_GETI ? cast(uintptr_t, readinteger) :
                    op == OP_SELF ? cast(uintptr_t, getself) :
                                    cast(uintptr_t, gettable));
        break;
      case OP_SETTABLE: case OP_SETFIELD:
        budget(e, 1);
        framearg(e);
        immediate(e, 1, pc);
        if (plan.bytes) scratch(e, 2, 0);
        else immediate(e, 2, 0);
        if (op == OP_SETFIELD)
          immediate(e, 3, cast_uint(luaV_recordfield(p, site->pc + cast_int(pc))));
        else immediate(e, 3, plan.arrays ? array++ % plan.arrays : 0);
        call(e, cast(uintptr_t, storetable));
        budget(e, 0);
        compare(e, 0, 0);
        branch(e, EQ, EXIT_LABEL);
        immediate(e, EXIT_PC, pc + 1);
        compare(e, BUDGET, site->words - pc - 1);
        branch(e, LS, EXIT_LABEL);
        continue;
      case OP_NEWTABLE:
        {
          unsigned fields;
          const LuaRecordSite *record = looprecord(p, site->pc + cast_int(pc),
                                                    site->words - pc - 1, &fields);
          if (record != NULL) {
            budget(e, 1);
            framearg(e);
            immediate(e, 1, cast(uintptr_t, record));
            immediate(e, 2, fields);
            call(e, cast(uintptr_t, luaV_trylooprecord));
            budget(e, 0);
            compare(e, 0, 0);
            unsigned miss = jump(e, EQ);
            unsigned next = pc + fields + 2;
            immediate(e, EXIT_PC, next);
            compare(e, BUDGET, site->words - next);
            branch(e, LS, EXIT_LABEL);
            branch(e, ALWAYS, next);
            if (!linkbranch(e, miss, e->count)) return 0;
            compare(e, BUDGET, site->words - pc);
            branch(e, LS, EXIT_LABEL);
          }
        }
        charge(e);
        budget(e, 1);
        framearg(e);
        immediate(e, 1, pc);
        immediate(e, EXIT_PC, pc + 2);
        call(e, cast(uintptr_t, luaV_loopnewtable));
        resumeafter(e, pc + 2, site->words);
        pc++;
        continue;
      case OP_CLOSURE:
        move(e, 0, THREAD);
        immediate(e, 1, cast(uintptr_t, p->p[GETARG_Bx(ins)]));
        addoffset(e, 2, BASE, slot(a));
        readcall(e, cast(uintptr_t, luaV_loopclosure));
        break;
      case OP_CALL:
        checkhooks(e);
        if (!(site->flags & LUA_LOOP_BOUNDED)) {
          if (b != 2 || c != 1) return 0;
          guardassert(e, a);
          break;
        }
        if (b == 0 && c == 1) openassert(e, a, pc + 1);
        budget(e, 1);
        framearg(e);
        addoffset(e, 1, BASE, slot(a));
        immediate(e, 2, pc);
        immediate(e, 3, b > 3 ? argumentpublisher(e, p, body, pc, a + 1, b - 1) : 0);
        call(e, luaJ_calltarget(site->flags, b, c));
        resumeafter(e, pc + 1, site->words);
        continue;
      default:
        if (!basic(e, p, body, &pc)) return 0;
        continue;
    }
    charge(e);
  }
  return 1;
}

static __attribute__((noinline)) int emitloop (const Proto *p,
    const LuaLoopSite *site, unsigned char *code, size_t capacity) {
  _Static_assert(sizeof(((CallInfo *)0)->u.l.captures) == 8,
                 "capture mask loads a doubleword");
  if (site->words > LUA_LOOP_MAX_WORDS) return 0;
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  BorrowPlan plan = borrowplan(p->code + site->pc, site->words);
  loopframe(&e, plan.bytes);
  if (plan.bytes) {
    scratch(&e, 0, 0);
    immediate(&e, 1, 0);
    immediate(&e, 2, plan.bytes);
    call(&e, cast(uintptr_t, memset));
    framearg(&e);
  }
  immediate(&e, EXIT_PC, 0);
  readcall(&e, cast(uintptr_t, nativecallready));
  if (site->flags == LUA_LOOP_WHILE) {
    if (!emittrace(&e, p, site)) return 0;
  }
  else {
    Batch b = {0};
    if (planbatch(&b, p, p->code + site->pc, site->words)) {
      if (b.integer) batchversion(&e, &b, site->words, 0);
      if (b.floating) batchversion(&e, &b, site->words, 1);
    }
    if (!emitfor(&e, p, site, plan)) return 0;
  }
  e.labels[EXIT_LABEL] = e.count;
  if (plan.stores) {
    move(&e, 0, THREAD);
    scratch(&e, 1, 0);
    call(&e, cast(uintptr_t, endindexbatch));
  }
  returnloop(&e, plan.bytes);
  return finishbranches(&e);
}

/* Choose the emitter before reserving either set of branch tables. */
__attribute__((cold)) int luaJ_emit (const Proto *p, const LuaLoopSite *site,
                                     unsigned char *code, size_t capacity) {
  if (site->flags == LUA_LOOP_READ) return emitread(p, site, code, capacity);
  return emitloop(p, site, code, capacity);
}
