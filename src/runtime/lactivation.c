/* Bounded local coroutine activations. See Copyright Notice in lua.h. */
#define lactivation_c
#define LUA_CORE

#include "lprefix.h"
#include "lua.h"

#include "lbuiltin.h"
#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "ljit.h"
#include "lopcodes.h"
#include "ltask.h"

#if defined(__linux__) && defined(__x86_64__)
#define ACTIVATION_ENTRY __attribute__((noinline, section(".luthr_activation")))
#else
#define ACTIVATION_ENTRY
#endif

#if !defined(HARDSTACKTESTS) && !defined(luai_userstatethread) && \
    !defined(luai_userstatefree) && !defined(luai_userstateresume) && \
    !defined(luai_userstateyield)
enum { ACTIVATION_REGISTERS = 32 };

typedef struct Activation {
  TValue *values;
  uint32_t live;
  unsigned ticks;
} Activation;

l_sinline int livevalue (const Proto *p, const Activation *run, unsigned reg) {
  return reg < p->maxstacksize && (run->live & (UINT32_C(1) << reg)) != 0;
}

l_sinline int liverange (const Proto *p, const Activation *run,
                          unsigned reg, unsigned count) {
  if (reg + count > p->maxstacksize) return 0;
  for (unsigned i = 0; i < count; ++i)
    if (!livevalue(p, run, reg + i)) return 0;
  return 1;
}

/* The probe reads live registers and scalar captures. It never writes the
** actual stack or calls Lua. An unsupported effect leaves dispatch intact. */
static ACTIVATION_ENTRY const Instruction *readactivation (
    lua_State *L, LClosure *closure, const Instruction *pc,
    Activation *run, unsigned firstwrite) {
  const Proto *p = closure->p;
  const Instruction *limit = p->code + p->sizecode;
  while (pc < limit && ++run->ticks <= LUA_NATIVE_CALL_WORDS) {
    const Instruction *at = pc++;
    Instruction ins = *at;
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    unsigned b = cast_uint(getarg(ins, POS_B, SIZE_B));
    TValue *values = run->values;
    if (op == OP_RETURN0) return at;
    if (op != OP_JMP && a >= p->maxstacksize) return NULL;
    if (op == OP_CALL || op == OP_TAILCALL) {
      if (b == 0 || a + b > p->maxstacksize || !livevalue(p, run, a) ||
          (op == OP_TAILCALL && (TESTARG_k(ins) || GETARG_C(ins)))) return NULL;
      return at;
    }
    if (op == OP_RETURN1) return livevalue(p, run, a) ? at : NULL;
    if (op == OP_RETURN) {
      if (b == 0 || TESTARG_k(ins) || GETARG_C(ins)) return NULL;
      return liverange(p, run, a, b - 1) ? at : NULL;
    }
    if (op == OP_JMP || op == OP_EQI || op == OP_TEST) {
      int jump = 1;
      int distance;
      if (op != OP_JMP) {
        int condition;
        if (!livevalue(p, run, a) || pc == limit || GET_OPCODE(*pc) != OP_JMP)
          return NULL;
        if (op == OP_TEST) condition = !l_isfalse(values + a);
        else if (ttisinteger(values + a)) condition = ivalue(values + a) == GETARG_sB(ins);
        else condition = ttisfloat(values + a) &&
          luai_numeq(fltvalue(values + a), cast_num(GETARG_sB(ins)));
        jump = condition == GETARG_k(ins);
        ins = *pc++;
      }
      distance = jump ? GETARG_sJ(ins) : 0;
      if (distance < 0 || distance >= limit - pc) return NULL;
      pc += distance;
      continue;
    }
    if (a < firstwrite) return NULL;
    switch (op) {
      case OP_MOVE:
        if (!livevalue(p, run, b)) return NULL;
        values[a] = values[b];
        break;
      case OP_LOADK:
        if (GETARG_Bx(ins) >= p->sizek) return NULL;
        values[a] = p->k[GETARG_Bx(ins)];
        break;
      case OP_LOADI: setivalue(values + a, GETARG_sBx(ins)); break;
      case OP_LOADF: setfltvalue(values + a, cast_num(GETARG_sBx(ins))); break;
      case OP_LOADFALSE: setbfvalue(values + a); break;
      case OP_LOADTRUE: setbtvalue(values + a); break;
      case OP_LOADNIL:
        if (a + b >= p->maxstacksize) return NULL;
        for (unsigned reg = a; reg <= a + b; ++reg) {
          setnilvalue(values + reg);
          run->live |= UINT32_C(1) << reg;
        }
        break;
      case OP_GETUPVAL: {
        UpVal *uv;
        if (b >= closure->nupvalues) return NULL;
        uv = luaF_capturecell(closure, b);
        if (luaF_localupval(L, uv)) values[a] = *luaF_privateslot(L, uv);
        else if (!luaF_tryloadshared(uv, values + a)) return NULL;
        if (iscollectable(values + a)) return NULL;
        break;
      }
      case OP_ADDI:
      case OP_ADDK: case OP_SUBK: case OP_MULK:
      case OP_ADD: case OP_SUB: case OP_MUL: {
        const TValue *right;
        TValue immediate;
        unsigned c = GETARG_C(ins);
        int operation;
        if (!livevalue(p, run, b) || pc == limit) return NULL;
        if (op == OP_ADDI) {
          setivalue(&immediate, GETARG_sC(ins));
          right = &immediate;
          operation = LUA_OPADD;
        }
        else if (op <= OP_MULK) {
          if (c >= cast_uint(p->sizek)) return NULL;
          right = p->k + c;
          operation = LUA_OPADD + (op - OP_ADDK);
        }
        else {
          if (!livevalue(p, run, c)) return NULL;
          right = values + c;
          operation = LUA_OPADD + (op - OP_ADD);
        }
        if (!luaO_rawarith(L, operation, values + b, right, values + a)) return NULL;
        ++pc;  /* the arithmetic did not need its metamethod instruction */
        break;
      }
      default: return NULL;
    }
    run->live |= UINT32_C(1) << a;
  }
  return NULL;
}

/* Commit the two regions together if the handle is consumed immediately and
** cannot escape. A call to an ordinary function materializes the coroutine. */
static ACTIVATION_ENTRY const Instruction *tryactivation (
    lua_State *L, CallInfo *ci, StkId create, const Instruction *pc) {
  StkId base = ci->func.p + 1;
  unsigned slot = cast_uint(create - base), nargs, wanted, first, count;
  LClosure *caller = ci_func(ci), *closure;
  const Proto *p = caller->p, *body;
  const Instruction *resume, *finish;
  NativeStackContext *context;
  TValue registers[ACTIVATION_REGISTERS];
  Activation run = {registers, 0, 0};
  if (slot == 0 || slot >= p->maxstacksize || p->maxstacksize > ACTIVATION_REGISTERS ||
      !ttisLclosure(s2v(create + 1)) || !checktag(s2v(create - 1), LUA_VMCF) ||
      fvalue(s2v(create - 1)) != luaB_coresume || gethookmask(L) ||
      L->state_poll || L->policy || luaTK_hasstops(L) || luaW_ownsheap(L) ||
      getCcalls(L) >= LUAI_MAXCCALLS - 2 || L->poll_remaining <= LUA_NATIVE_CALL_WORDS)
    return NULL;
  closure = clLvalue(s2v(create + 1));
  body = closure->p;
  if (isvararg(body) || body->maxstacksize > ACTIVATION_REGISTERS ||
      body->numparams > body->maxstacksize) return NULL;
  context = luaX_boundcontext(L);
  if (luaX_contextpolicy(context) != NULL ||
      (context->execution != NULL && context->execution->native_restore != NULL) ||
      luaD_nativeposition() <= luaD_nativelimit(context) + 4096) return NULL;
  for (unsigned i = 0; i < slot; ++i) registers[i] = *s2v(base + i);
  run.live = (UINT32_C(1) << slot) - 1;
  resume = readactivation(L, caller, pc, &run, slot + 1);
  if (resume == NULL || GET_OPCODE(*resume) != OP_CALL ||
      cast_uint(GETARG_A(*resume)) != slot - 1 ||
      GETARG_B(*resume) < 2 || GETARG_C(*resume) < 3) return NULL;
  nargs = GETARG_B(*resume) - 2;
  wanted = GETARG_C(*resume) - 2;
  if (!liverange(p, &run, slot + 1, nargs) || slot + wanted > p->maxstacksize)
    return NULL;
  for (unsigned i = 0; i < body->numparams; ++i) {
    if (i < nargs) registers[i] = registers[slot + 1 + i];
    else setnilvalue(registers + i);
  }
  run.live = cast(uint32_t, (UINT64_C(1) << body->numparams) - 1);
  finish = readactivation(L, closure, body->code, &run, 0);
  if (finish == NULL) return NULL;
  first = GETARG_A(*finish);
  if (GET_OPCODE(*finish) == OP_RETURN0) count = 0;
  else if (GET_OPCODE(*finish) == OP_RETURN1) count = 1;
  else if (GET_OPCODE(*finish) == OP_RETURN) count = GETARG_B(*finish) - 1;
  else {
    if (!checktag(registers + first, LUA_VBCF) ||
        bcfindex(registers + first) != LUA_LEAF_YIELD) return NULL;
    first++;
    count = GETARG_B(*finish) - 1;
  }
  if (count != 0 && !liverange(body, &run, first, count)) return NULL;
  for (unsigned i = 0; i < count; ++i)
    if (iscollectable(registers + first + i)) return NULL;
  if (L->poll_remaining <= run.ticks + 1 || gethookmask(L) || luaTK_hasstops(L))
    return NULL;
  setbtvalue(s2v(create - 1));
  for (unsigned i = 0; i < wanted; ++i) {
    if (i < count) { setobj2s(L, create + i, registers + first + i); }
    else setnilvalue2s(create + i);
  }
  L->top.p = create + wanted;
  L->poll_remaining -= run.ticks + 1;
  return resume + 1;
}
#endif

#if !defined(HARDSTACKTESTS)
luaAT_entry(ACTIVATION_ENTRY, int, luaD_tryloopactivation,
            (LuaLoopFrame *frame, StkId func, unsigned offset),
            (frame, func, offset)) {
#if !defined(luai_userstatethread) && !defined(luai_userstatefree) && \
    !defined(luai_userstateresume) && !defined(luai_userstateyield)
  const Instruction *at = frame->entry + offset;
  CallInfo *caller = frame->call;
  lua_assert(GET_OPCODE(*at) == OP_CALL && GETARG_B(*at) == 2 && GETARG_C(*at) == 2);
  if (checktag(s2v(func), LUA_VMCF) && fvalue(s2v(func)) == luaB_cocreate &&
      frame->detached == NULL && !caller->u.l.trap && caller->u.l.captures == 0) {
    const Instruction *next = tryactivation(frame->thread, caller, func, at + 1);
    if (next != NULL) {
      frame->entry = next;
      caller->u.l.rootpc = NULL;
      caller->u.l.savedpc = next;
      return -1;
    }
  }
#endif
  if (frame->access == LUA_LOOP_REGISTERS)
    return luaD_tryloopvalue(frame, func, offset);
  return luaD_tryloopresults(frame, func, offset);
}
#endif
