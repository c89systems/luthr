#define LUA_CORE

#include "lprefix.h"

#include <string.h>

#include "lgc.h"
#include "lmem.h"
#include "lopcodes.h"
#include "lstring.h"
#include "ltable.h"
#include "lvm.h"
#include "serial_read.h"
#include "serial_stack.h"

enum {
  CB_ARGUMENT = SERIAL_REGISTERS,
  CB_CAPTURE = 2 * SERIAL_REGISTERS,
  CB_CONSTANT = 3 * SERIAL_REGISTERS,
  CB_NIL = 4 * SERIAL_REGISTERS,
  CB_CALLABLE_TEMP = 5 * SERIAL_REGISTERS,
  CB_INVALID = 255,
  CB_MAX_WRITES = 4,
  CB_BYTE_LIMIT = SERIAL_CALLBACK_KIB * 1024
};

typedef enum CallbackOp {
  CB_MOVE, CB_INT, CB_TRUE, CB_FALSE, CB_FALSE_SKIP, CB_NOT,
  CB_FIELD, CB_CAPTURE_FIELD, CB_CAPTURE_READ, CB_CAPTURE_WRITE,
  CB_ADDI, CB_ADD, CB_SUB, CB_MUL, CB_MOD, CB_UNM, CB_LEN,
  CB_GOTO, CB_EQUAL, CB_RAW_EQUAL, CB_EQI, CB_TEST, CB_ASSERT, CB_RETURN
} CallbackOp;

typedef struct CallbackStep {
  lu_byte op;
  lu_byte a;
  lu_byte b;
  lu_byte c;
  int operand;
} CallbackStep;

struct SerialCallback {
  unsigned count;
  CallbackStep steps[];
};

#if SERIAL_CALLBACK_KIB > 0

typedef struct CallbackCompiler {
  CallbackStep steps[SERIAL_INSTRUCTIONS];
  lu_byte inputs[SERIAL_INSTRUCTIONS][SERIAL_REGISTERS];
  lu_byte offsets[SERIAL_INSTRUCTIONS];
  unsigned reachable;
  unsigned companions;
  unsigned count;
  unsigned writes;
} CallbackCompiler;

static int emitcallback(CallbackCompiler *build, CallbackStep step) {
  if (build->count == SERIAL_INSTRUCTIONS)
    return 0;
  build->steps[build->count++] = step;
  return 1;
}

/* Distinct incoming values stay unbound until the Lua bytecode assigns
 * the register again. A supported use must have a known operand. */
static void callbackedge(CallbackCompiler *build, int pc, const lu_byte *regs) {
  unsigned bit = 1u << pc;
  if (build->reachable & bit) {
    for (unsigned i = 0; i < SERIAL_REGISTERS; ++i)
      if (build->inputs[pc][i] != regs[i])
        build->inputs[pc][i] = CB_INVALID;
  }
  else {
    memcpy(build->inputs[pc], regs, SERIAL_REGISTERS);
    build->reachable |= bit;
  }
}

static int callbackjump(const Proto *p, int pc) {
  if (pc >= p->sizecode || GET_OPCODE(p->code[pc]) != OP_JMP)
    return -1;
  int next = pc + 1 + GETARG_sJ(p->code[pc]);
  return next > pc && next < p->sizecode ? next : -1;
}

l_sinline int callbacktemp(lu_byte ref) {
  return ref < CB_ARGUMENT || ref >= CB_CALLABLE_TEMP;
}

l_sinline int builtinfield(const TValue *key) {
  TString *name = tsvalue(key);
  return tsslen(name) == sizeof("assert") - 1 &&
         memcmp(getstr(name), "assert", sizeof("assert") - 1) == 0;
}

static int callbackarith(const Proto *p, Instruction ins, int pc,
                         const lu_byte *regs, CallbackStep *step) {
  OpCode op = GET_OPCODE(ins);
  unsigned b = GETARG_B(ins), c = GETARG_C(ins);
  if (b >= p->maxstacksize || regs[b] == CB_INVALID || pc + 1 >= p->sizecode)
    return 0;
  step->b = regs[b];
  OpCode companion = GET_OPCODE(p->code[pc + 1]);
  if (op == OP_ADDI) {
    if (companion != OP_MMBINI)
      return 0;
    step->op = CB_ADDI;
    step->operand = GETARG_sC(ins);
    return 1;
  }
  if (op >= OP_ADDK && op <= OP_MODK) {
    if (companion != OP_MMBINK || c >= SERIAL_REGISTERS ||
        c >= cast_uint(p->sizek) || !ttisinteger(p->k + c))
      return 0;
    step->c = cast_byte(CB_CONSTANT + c);
    op = cast(OpCode, OP_ADD + op - OP_ADDK);
  }
  else {
    if (companion != OP_MMBIN || c >= p->maxstacksize || regs[c] == CB_INVALID)
      return 0;
    step->c = regs[c];
  }
  if (op < OP_ADD || op > OP_MOD)
    return 0;
  step->op = cast_byte(CB_ADD + op - OP_ADD);
  return 1;
}

/* Lower a closed, forward-only region before it can ever be entered.
 * Before the first capture write, references to a capture are immutable
 * during evaluation. Later reads take a snapshot of the staged view. */
static int callbackbuild(const Proto *p, CallbackCompiler *build) {
  if (isvararg(p) || p->maxstacksize > SERIAL_REGISTERS ||
      p->numparams > p->maxstacksize || p->sizeupvalues == 0 ||
      p->sizeupvalues > SERIAL_REGISTERS || p->sizecode < 2 ||
      p->sizecode > SERIAL_INSTRUCTIONS)
    return 0;
  memset(build->inputs[0], CB_INVALID, SERIAL_REGISTERS);
  for (unsigned i = 0; i < p->numparams; ++i)
    build->inputs[0][i] = cast_byte(CB_ARGUMENT + i);
  build->reachable = 1;
  build->companions = build->count = build->writes = 0;
  for (int pc = 0; pc < p->sizecode; ++pc) {
    unsigned bit = 1u << pc;
    if (!(build->reachable & bit))
      continue;
    if (build->companions & bit)
      return 0;
    build->offsets[pc] = cast_byte(build->count);
    lu_byte *regs = build->inputs[pc];
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    int next = pc + 1;
    int emitted = 1;
    CallbackStep step = {0, cast_byte(a), 0, 0, 0};
    if (op == OP_RETURN0 || op == OP_JMP) {
      if (op == OP_RETURN0) {
        step.op = CB_RETURN;
        if (!emitcallback(build, step))
          return 0;
        continue;
      }
      next = callbackjump(p, pc);
      if (next < 0)
        return 0;
      step.op = CB_GOTO;
      step.operand = next;
    }
    else if (a >= p->maxstacksize)
      return 0;
    else switch (op) {
    case OP_GETUPVAL:
      if (b >= cast_uint(p->sizeupvalues))
        return 0;
      if (build->writes == 0) {
        regs[a] = cast_byte(CB_CAPTURE + b);
        emitted = 0;
      }
      else {
        regs[a] = cast_byte(CB_CALLABLE_TEMP + a);
        step.op = CB_CAPTURE_READ;
        step.b = cast_byte(b);
      }
      break;
    case OP_SETUPVAL:
      if (b >= cast_uint(p->sizeupvalues) || regs[a] == CB_INVALID ||
          ++build->writes > CB_MAX_WRITES)
        return 0;
      step.op = CB_CAPTURE_WRITE;
      step.a = cast_byte(b);
      step.b = regs[a];
      break;
    case OP_MOVE:
      if (b >= p->maxstacksize || regs[b] == CB_INVALID)
        return 0;
      if (!callbacktemp(regs[b])) {
        regs[a] = regs[b];
        emitted = 0;
      }
      else {
        step.op = CB_MOVE;
        step.b = regs[b];
        regs[a] = cast_byte((regs[b] >= CB_CALLABLE_TEMP ? CB_CALLABLE_TEMP : 0) + a);
      }
      break;
    case OP_LOADK:
      if (GETARG_Bx(ins) >= p->sizek || GETARG_Bx(ins) >= SERIAL_REGISTERS)
        return 0;
      regs[a] = cast_byte(CB_CONSTANT + GETARG_Bx(ins));
      emitted = 0;
      break;
    case OP_LOADNIL:
      if (a + b >= p->maxstacksize)
        return 0;
      for (unsigned i = a; i <= a + b; ++i)
        regs[i] = CB_NIL;
      emitted = 0;
      break;
    case OP_LOADI:
      step.op = CB_INT;
      step.operand = GETARG_sBx(ins);
      regs[a] = cast_byte(a);
      break;
    case OP_LOADTRUE:
    case OP_LOADFALSE:
    case OP_LFALSESKIP:
      step.op = op == OP_LOADTRUE ? CB_TRUE :
                op == OP_LOADFALSE ? CB_FALSE : CB_FALSE_SKIP;
      if (op == OP_LFALSESKIP)
        step.operand = ++next;
      regs[a] = cast_byte(a);
      break;
    case OP_GETTABUP:
    case OP_GETFIELD:
      if (c >= cast_uint(p->sizek) || !ttisshrstring(p->k + c))
        return 0;
      if (op == OP_GETTABUP) {
        if (b >= cast_uint(p->sizeupvalues))
          return 0;
        step.op = CB_CAPTURE_FIELD;
        step.b = cast_byte(b);
      }
      else {
        if (b >= p->maxstacksize || regs[b] == CB_INVALID)
          return 0;
        step.op = CB_FIELD;
        step.b = regs[b];
      }
      step.c = cast_byte(c);
      regs[a] = cast_byte((builtinfield(p->k + c) ? CB_CALLABLE_TEMP : 0) + a);
      break;
    case OP_UNM:
    case OP_LEN:
    case OP_NOT:
      if (b >= p->maxstacksize || regs[b] == CB_INVALID)
        return 0;
      step.op = op == OP_UNM ? CB_UNM : op == OP_LEN ? CB_LEN : CB_NOT;
      step.b = regs[b];
      regs[a] = cast_byte(a);
      break;
    case OP_EQ:
    case OP_EQK:
    case OP_EQI:
    case OP_TEST: {
      int taken = callbackjump(p, next);
      if (taken < 0 || regs[a] == CB_INVALID)
        return 0;
      step.a = regs[a];
      step.c = cast_byte(GETARG_k(ins));
      if (op == OP_EQ) {
        if (b >= p->maxstacksize || regs[b] == CB_INVALID)
          return 0;
        step.op = CB_EQUAL;
        step.b = regs[b];
      }
      else if (op == OP_EQK) {
        if (b >= cast_uint(p->sizek) || b >= SERIAL_REGISTERS)
          return 0;
        step.op = CB_RAW_EQUAL;
        step.b = cast_byte(CB_CONSTANT + b);
      }
      else if (op == OP_EQI) {
        /* Signed immediate fits in the instruction's original byte. */
        step.op = CB_EQI;
        step.b = cast_byte(b);
      }
      else
        step.op = CB_TEST;
      step.operand = taken;
      build->companions |= 1u << next;
      callbackedge(build, taken, regs);
      ++next;
      break;
    }
    case OP_CALL:
      /* A successful assert returns its arguments. The ordinary call
       * runs if this is another function or if the assertion fails. */
      if (b < 2 || c == 0 || a + b > p->maxstacksize ||
          a + c - 1 > p->maxstacksize)
        return 0;
      for (unsigned i = 0; i < b; ++i)
        if (regs[a + i] == CB_INVALID)
          return 0;
      /* Do not install speculative calls for unrelated field loads.
       * Arguments and captures can still hold a live alias of assert. */
      if (regs[a] < CB_CALLABLE_TEMP &&
          (regs[a] < CB_ARGUMENT || regs[a] >= CB_CONSTANT))
        return 0;
      step.op = CB_ASSERT;
      step.a = regs[a];
      step.b = regs[a + 1];
      if (!emitcallback(build, step))
        return 0;
      for (unsigned i = 0; i + 1 < c; ++i) {
        lu_byte value = i + 1 < b ? regs[a + i + 1] : CB_NIL;
        regs[a + i] = value;
        if (callbacktemp(value)) {
          CallbackStep copy = {CB_MOVE, cast_byte(a + i), value, 0, 0};
          if (!emitcallback(build, copy))
            return 0;
          regs[a + i] = cast_byte((value >= CB_CALLABLE_TEMP ? CB_CALLABLE_TEMP : 0)
                                   + copy.a);
        }
      }
      for (unsigned i = a + c - 1; i < p->maxstacksize; ++i)
        regs[i] = CB_INVALID;
      emitted = 0;
      break;
    case OP_RETURN:
    case OP_RETURN1:
      if (op == OP_RETURN && (c != 0 || TESTARG_k(ins) || b < 1 || b > 2))
        return 0;
      step.op = CB_RETURN;
      step.b = op == OP_RETURN1 || b == 2;
      if (step.b != 0) {
        if (regs[a] == CB_INVALID)
          return 0;
        step.a = regs[a];
      }
      if (!emitcallback(build, step))
        return 0;
      continue;
    default:
      if (!callbackarith(p, ins, pc, regs, &step))
        return 0;
      regs[a] = cast_byte(a);
      build->companions |= 1u << next;
      ++next;
      break;
    }
    if (next >= p->sizecode || (emitted && !emitcallback(build, step)))
      return 0;
    callbackedge(build, next, regs);
  }
  if (build->writes == 0)
    return 0;
  for (unsigned i = 0; i < build->count; ++i) {
    CallbackStep *step = build->steps + i;
    if (step->op == CB_FALSE_SKIP ||
        (step->op >= CB_GOTO && step->op <= CB_TEST))
      step->operand = build->offsets[step->operand];
  }
  return 1;
}

SerialCallback *serialcallbackprepare(lua_State *L, const Proto *p) {
  SerialGlobal *g = cast(SerialGlobal *, G(L));
  if (g->callback_bytes >= CB_BYTE_LIMIT)
    return NULL;
  CallbackCompiler build;
  if (!callbackbuild(p, &build))
    return NULL;
  size_t size = sizeof(SerialCallback) + build.count * sizeof(CallbackStep);
  if (size > CB_BYTE_LIMIT - g->callback_bytes)
    return NULL;
  SerialCallback *plan = luaM_realloc_(L, NULL, 0, size);
  if (plan != NULL) {
    g->callback_bytes += cast_uint(size);
    plan->count = build.count;
    memcpy(plan->steps, build.steps, build.count * sizeof(CallbackStep));
  }
  return plan;
}

#else

SerialCallback *serialcallbackprepare(lua_State *L, const Proto *p) {
  (void)L;
  (void)p;
  return NULL;
}

#endif

size_t serialcallbacksize(const SerialCallback *plan) {
  return sizeof(SerialCallback) + plan->count * sizeof(CallbackStep);
}

void serialcallbackfree(lua_State *L, SerialCallback *plan) {
  size_t size = serialcallbacksize(plan);
  cast(SerialGlobal *, G(L))->callback_bytes -= cast_uint(size);
  luaM_freemem(L, plan, size);
}

typedef struct PendingCapture {
  UpVal *capture;
  TValue value;
} PendingCapture;

l_sinline const TValue *callbackarg(unsigned ref, const LClosure *closure,
                                    StkId args, int nargs, const TValue *regs,
                                    const TValue *nil) {
  if (ref < CB_ARGUMENT)
    return regs + ref;
  if (ref < CB_CAPTURE)
    return cast_int(ref - CB_ARGUMENT) < nargs
               ? s2v(args + (ref - CB_ARGUMENT))
               : nil;
  if (ref < CB_CONSTANT)
    return closure->upvals[ref - CB_CAPTURE]->v.p;
  if (ref < CB_NIL)
    return closure->p->k + (ref - CB_CONSTANT);
  return ref == CB_NIL ? nil : regs + (ref - CB_CALLABLE_TEMP);
}

l_sinline const TValue *capturevalue(const UpVal *capture,
                                     const PendingCapture *pending,
                                     unsigned count) {
  while (count != 0) {
    const PendingCapture *write = pending + --count;
    if (write->capture == capture)
      return &write->value;
  }
  return capture->v.p;
}

l_sinline int callbackequal(const TValue *a, const TValue *b) {
  if (ttisinteger(a) && ttisinteger(b))
    return ivalue(a) == ivalue(b);
  if (ttisstring(a) && ttisstring(b) && tsvalue(a) == tsvalue(b))
    return 1;
  if (ttisshrstring(a) && ttisshrstring(b))
    return 0;
  return luaV_rawequalobj(a, b);
}

int serialcallbackrun(lua_State *L, LClosure *closure, StkId func, int nargs,
                      int wanted) {
  if (L->hookmask != 0 || L->tbclist.p >= func ||
      getCcalls(L) >= LUAI_MAXCCALLS - 1 ||
      (wanted != LUA_MULTRET && cast_uint(wanted) > SERIAL_REGISTERS))
    return 0;
  const SerialCallback *plan = cast(const SerialProto *, closure->p)->callback;
  TValue regs[SERIAL_REGISTERS], nil;
  setnilvalue(&nil);
  PendingCapture pending[CB_MAX_WRITES];
  unsigned writes = 0;
  StkId args = func + 1;
#define ARG(ref) callbackarg(ref, closure, args, nargs, regs, &nil)
  const CallbackStep *step = plan->steps;
  for (;;) {
    unsigned a = step->a, b = step->b, c = step->c;
    switch (step->op) {
    case CB_MOVE:
      regs[a] = *ARG(b);
      break;
    case CB_INT:
      setivalue(regs + a, step->operand);
      break;
    case CB_TRUE:
      setbtvalue(regs + a);
      break;
    case CB_FALSE:
      setbfvalue(regs + a);
      break;
    case CB_FALSE_SKIP:
      setbfvalue(regs + a);
      step = plan->steps + step->operand;
      continue;
    case CB_NOT:
      if (l_isfalse(ARG(b))) setbtvalue(regs + a);
      else setbfvalue(regs + a);
      break;
    case CB_FIELD:
    case CB_CAPTURE_FIELD: {
      const TValue *receiver = step->op == CB_FIELD ? ARG(b)
          : capturevalue(closure->upvals[b], pending, writes);
      if (!ttistable(receiver))
        return 0;
      Table *table = hvalue(receiver);
      lu_byte tag = luaH_getshortstr(table, tsvalue(closure->p->k + c), regs + a);
      if (tagisempty(tag)) {
        if (table->metatable != NULL)
          return 0;
        setnilvalue(regs + a);
      }
      break;
    }
    case CB_CAPTURE_READ:
      regs[a] = *capturevalue(closure->upvals[b], pending, writes);
      break;
    case CB_CAPTURE_WRITE:
      pending[writes++] = (PendingCapture){closure->upvals[a], *ARG(b)};
      break;
    case CB_GOTO:
      step = plan->steps + step->operand;
      continue;
    case CB_EQUAL:
    case CB_RAW_EQUAL: {
      const TValue *left = ARG(a), *right = ARG(b);
      if (ttisfloat(left) || ttisfloat(right))
        return 0;
      /* Ordinary equality on different tables or userdata may call __eq. */
      if (step->op == CB_EQUAL &&
          ((ttistable(left) && ttistable(right) && hvalue(left) != hvalue(right)) ||
           (ttisfulluserdata(left) && ttisfulluserdata(right) &&
            uvalue(left) != uvalue(right))))
        return 0;
      if (callbackequal(left, right) == c) {
        step = plan->steps + step->operand;
        continue;
      }
      break;
    }
    case CB_EQI: {
      const TValue *value = ARG(a);
      int number = cast_int(b) - OFFSET_sC;
      if (ttisfloat(value))
        return 0;
      int equal = ttisinteger(value) && ivalue(value) == number;
      if (equal == c) {
        step = plan->steps + step->operand;
        continue;
      }
      break;
    }
    case CB_TEST:
      if ((!l_isfalse(ARG(a))) == c) {
        step = plan->steps + step->operand;
        continue;
      }
      break;
    case CB_ASSERT: {
      const TValue *callable = ARG(a);
      if (!ttislcf(callable) || fvalue(callable) != luaB_assert || l_isfalse(ARG(b)))
        return 0;
      break;
    }
    case CB_LEN: {
      const TValue *value = ARG(b);
      if (!ttisstring(value))
        return 0;
      setivalue(regs + a, cast(lua_Integer, tsslen(tsvalue(value))));
      break;
    }
    case CB_RETURN: {
      int count = cast_int(b);
      if (wanted == LUA_MULTRET)
        wanted = count;
      if (L->hookmask != 0 || L->stack_last.p - func < wanted)
        return 0;
      TValue result;
      if (count != 0 && wanted > 0)
        result = *ARG(a);
      for (unsigned i = 0; i < writes; ++i) {
        UpVal *capture = pending[i].capture;
        const TValue *value = &pending[i].value;
        setobj(L, capture->v.p, value);
        luaC_barrier(L, capture, value);
      }
      int i = 0;
      if (count != 0 && wanted > 0) {
        setobj2s(L, func, &result);
        ++i;
      }
      for (; i < wanted; ++i)
        setnilvalue2s(func + i);
      L->top.p = func + wanted;
      return 1;
    }
    default: {
      const TValue *left = ARG(b);
      if (!ttisinteger(left))
        return 0;
      lua_Integer x = ivalue(left), y, result;
      if (step->op == CB_ADDI)
        y = step->operand;
      else if (step->op == CB_UNM)
        y = 0;
      else {
        const TValue *right = ARG(c);
        if (!ttisinteger(right))
          return 0;
        y = ivalue(right);
      }
      switch (step->op) {
      case CB_ADDI:
      case CB_ADD:
        result = intop(+, x, y);
        break;
      case CB_SUB:
        result = intop(-, x, y);
        break;
      case CB_MUL:
        result = intop(*, x, y);
        break;
      case CB_UNM:
        result = intop(-, 0, x);
        break;
      case CB_MOD:
        if (y == 0)
          return 0;
        result = y == -1 ? 0 : x % y;
        if (result != 0 && (result ^ y) < 0)
          result += y;
        break;
      default:
        lua_assert(0);
        return 0;
      }
      setivalue(regs + a, result);
      break;
    }
    }
    ++step;
  }
#undef ARG
}
