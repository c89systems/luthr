/* Loop eligibility, publication and executable storage. See lua.h for license. */
#define LUA_CORE
#if defined(__aarch64__) && defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "lprefix.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#if defined(__aarch64__) && defined(__linux__)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>

#include "ljit.h"
#include "laccess.h"
#include "lfunc.h"
#include "lgc.h"
#include "lmem.h"
#include "lopcodes.h"
#include "ltable.h"

#if (defined(__x86_64__) && defined(__linux__)) || LUA_ARM_JIT
#define NATIVE_CODE 1
#else
#define NATIVE_CODE 0
#endif

enum {
  JIT_MIN_WORDS = 3,
  JIT_HOT = 64,
  JIT_MAX_PARENTS = 8,
#if defined(__arm__) && defined(__linux__)
  JIT_CODE_LIMIT = LUA_ARMHF_JIT_BYTES
#else
  JIT_CODE_LIMIT = 2 * 1024 * 1024
#endif
};


/* Keep recursive entry together and out of the hot interpreter
** and scheduler text, like the x86-64 emitter's analysis routines. */
#if defined(__x86_64__) && defined(__linux__)
#define RECORD_ENTRY __attribute__((noinline, section(".luthr_records")))
#else
#define RECORD_ENTRY __attribute__((noinline))
#endif

_Static_assert(LUA_RECURSIVE_FIELD_HINTS == 0 || LUA_RECURSIVE_FIELD_HINTS == 1,
               "recursive field hints must be 0 or 1");

#if LUA_RECURSIVE_FIELD_HINTS
/* Learn once per body, without retaining any object or bouncing a cache
** line between tasks using different layouts. Each byte describes one
** short-string constant. The winner's predictions are never trusted. */
static RECORD_ENTRY unsigned learnfields (const Proto *p, LuaRecordShape keys) {
  unsigned fields = 0, expected = 0;
  int k;
  _Static_assert(LUA_RECURSIVE_HINTS <= sizeof(fields), "one byte per hint");
  for (k = 0; k < LUA_RECURSIVE_HINTS && k < p->sizek; ++k) {
    if (ttisshrstring(p->k + k)) {
      unsigned index = luaH_recordindex(keys, tsvalue(p->k + k));
      if (index < luaH_recordcount(keys))
        fields |= (index + 1) << (8 * k);
    }
  }
  if (fields)
    __atomic_compare_exchange_n(&p->loops->fields, &expected, fields, 0,
                                __ATOMIC_RELAXED, __ATOMIC_RELAXED);
  return fields;
}

/* A leading parameter read can validate several constant names with one
** ownership check. Generated reads still guard each actual receiver. */
static void seedfields (lua_State *L, LuaRecursiveFrame *frame,
                        const Proto *p, StkId base) {
  int reg = GETARG_B(p->code[0]);
  Table *table;
  LuaRecordShape keys;
  unsigned fields, count, k;
  if (reg >= p->numparams || !ttistable(s2v(base + reg))) return;
  table = hvalue(s2v(base + reg));
  if (!luaA_localtable(L, table)) return;
  keys = luaH_recordshape(table->node);
  if (!keys) return;
  fields = __atomic_load_n(&p->loops->fields, __ATOMIC_RELAXED);
  if (!fields) fields = learnfields(p, keys);
  count = luaH_recordcount(keys);
  for (k = 0; fields; fields >>= 8, k++) {
    unsigned index = (fields & 255u) - 1;
    if (index < count && luaH_recordname(keys, index) == tsvalue(p->k + k)) {
      frame->layout[k] = table->node;
      frame->index[k] = cast_byte(index);
    }
  }
}
#endif

/* A side exit can leave ordinary Lua callers waiting for this same
** closure. Reuse their return sites when a subsequent call goes native.
** Bound the walk even if the first guard keeps failing in deep recursion.
** Only ordinary one-result children can be rebuilt by luaD_initframe. */
static CallInfo *recursiveparents (CallInfo *child, const LClosure *closure) {
  const Instruction *code = closure->p->code;
  for (unsigned depth = 0; depth < JIT_MAX_PARENTS; ++depth) {
    CallInfo *parent = child->previous;
    const Instruction *next;
    if (child->callstatus != 2 || child->u.l.captures ||
        !isLuacode(parent) || parent->u.l.captures ||
        !ttisLclosure(s2v(parent->func.p)) ||
        clLvalue(s2v(parent->func.p)) != closure) break;
    next = parent->u.l.savedpc;
    if (next == code || parent->u.l.rootpc != next - 1 ||
        GET_OPCODE(next[-1]) != OP_CALL ||
        parent->func.p + 1 + GETARG_A(next[-1]) != child->func.p) break;
    /* The child's own savedpc has already been consumed. */
    child->u.continuation = cast_uint(next - code);
    child = parent;
  }
  return child;
}

/* Only an exit into a descendant needs an interpreter frame chain. Each
** reserved child carries the continuation in its parent. Recover the CALL
** operand before initializing that child, including on a poll exit. */
RECORD_ENTRY
unsigned luaJ_runrecursive (uintptr_t code, lua_State *L, StkId base,
                            LClosure *closure) {
  const Proto *p = closure->p;
  LuaRecursiveFrame frame = { .closure = closure, .cursor = L->ci, .thread = L };
  if (p->sizerecords == 1 && p->records->keys && L->task_owner)
    luaC_begintablebatch(L, &frame.batch, p->records->keys);
#if LUA_RECURSIVE_FIELD_HINTS
  if (GET_OPCODE(p->code[0]) == OP_GETFIELD)
    seedfields(L, &frame, p, base);
#endif
  /* Constructors cannot assume records from before a poll are fresh. */
  if (!p->sizerecords)
    L->ci = recursiveparents(L->ci, closure);
  unsigned resume = cast(LuaRecursiveCode, code)(L, base, &frame);
  CallInfo *ci = L->ci;
  if (frame.batch.page) luaC_endtablebatch(L, &frame.batch);
  base = ci->func.p + 1;
  while (ci != frame.cursor) {
    const Instruction *next = p->code + ci->next->u.continuation;
    StkId func = base + GETARG_A(next[-1]);
    ci->u.l.savedpc = next;
    ci->u.l.rootpc = next - 1;
    base = func + 1;
    ci = luaD_initframe(L, ci->next, func, 2, base + p->maxstacksize);
    luaD_initluaframe(ci, p->code);
  }
  return resume;
}
#undef RECORD_ENTRY


static int validconstant (const Proto *p, int index, int key) {
  return index < p->sizek && (!key || ttisshrstring(&p->k[index]));
}

/* Each field is an integer constant or an affine expression of the numeric
** loop index. Keep every original instruction available on a side exit. */
int luaJ_recordfill (const Proto *p, const Instruction *body, unsigned words,
                       LuaRecordFill *plan) {
  const LuaRecordSite *site = luaF_recordsite(p, cast_int(body - p->code));
  const Instruction *at = body + 2, *store = body + words - 2;
  Instruction create = *body, loop = store[1];
  int control = GETARG_A(loop), row = GETARG_A(create), index = control + 2;
  unsigned i, count, cost = words - 1;
  if (site == NULL || site->keys == 0 || GET_OPCODE(*store) != OP_SETTABLE ||
      TESTARG_k(*store) || GETARG_A(*store) >= control ||
      GETARG_B(*store) != index || GETARG_C(*store) != row || row <= index)
    return 0;
  count = luaH_recordcount(site->keys);
  for (i = 0; i < count; i++) {
    lua_Unsigned multiplier = 1, addend = 0;
    int reg = NO_REG, source = index;
    Instruction ins;
    OpCode op;
    if (at >= store) return 0;
    ins = *at++;
    op = GET_OPCODE(ins);
    if (op != OP_SETFIELD) {
      if ((op != OP_ADDI && op != OP_ADDK && op != OP_SUBK && op != OP_MULK) ||
          store - at < 2 || GETARG_B(ins) != index ||
          GET_OPCODE(*at) != (op == OP_ADDI ? OP_MMBINI : OP_MMBINK))
        return 0;
      source = reg = GETARG_A(ins);
      if (source <= index || source == row || source >= p->maxstacksize)
        return 0;
      if (op == OP_ADDI) addend = l_castS2U(GETARG_sC(ins));
      else {
        int constant = GETARG_C(ins);
        lua_Unsigned n;
        if (!validconstant(p, constant, 0) || !ttisinteger(&p->k[constant]))
          return 0;
        n = l_castS2U(ivalue(&p->k[constant]));
        if (op == OP_MULK) multiplier = n;
        else addend = op == OP_SUBK ? 0 - n : n;
      }
      --cost;  /* the original integer arithmetic skips its metamethod */
      ++at;
      ins = *at++;
    }
    if (GET_OPCODE(ins) != OP_SETFIELD || GETARG_A(ins) != row ||
        !validconstant(p, GETARG_B(ins), 1) ||
        tsvalue(&p->k[GETARG_B(ins)]) != luaH_recordname(site->keys, i))
      return 0;
    if (TESTARG_k(ins)) {
      int constant = GETARG_C(ins);
      if (reg != NO_REG || !validconstant(p, constant, 0) ||
          !ttisinteger(&p->k[constant])) return 0;
      multiplier = 0;
      addend = l_castS2U(ivalue(&p->k[constant]));
    }
    else if (GETARG_C(ins) != source) return 0;
    if (plan != NULL) {
      plan->fields[i].multiplier = multiplier;
      plan->fields[i].addend = addend;
      plan->fields[i].reg = cast_byte(reg);
    }
  }
  if (at != store) return 0;
  if (plan != NULL) plan->keys = site->keys;
  return cost;
}

/* Search only for a likely callee. Branches or multi-result writes
** can change the register, so the emitter still checks the live value. */
static Instruction lastwrite (const Proto *p, int start, int pc, unsigned reg) {
  while (--pc >= start) {
    Instruction load = p->code[pc];
    OpCode op = GET_OPCODE(load);
    if (op >= NUM_OPCODES) break;
    if (cast_uint(GETARG_A(load)) == reg && testAMode(op)) return load;
  }
  return 0;
}

static int assertsource (const Proto *p, Instruction load) {
  TString *name;
  unsigned k;
  if (GET_OPCODE(load) != OP_GETTABUP) return 0;
  k = GETARG_C(load);
  if (!validconstant(p, k, 1)) return 0;
  name = tsvalue(&p->k[k]);
  return name->shrlen == 6 && memcmp(getshrstr(name), "assert", 6) == 0;
}

/* Compile method calls and a consuming assertion together. An unrelated
** call in the body can otherwise force a side exit on every iteration. */
static int methodcalls (const Proto *p, int start, int end) {
  int pc, methods = 0;
  for (pc = start; pc < end; pc++) {
    Instruction i = p->code[pc], source;
    if (GET_OPCODE(i) != OP_CALL) continue;
    source = lastwrite(p, start, pc, GETARG_A(i));
    if (GET_OPCODE(source) == OP_SELF && GETARG_B(i) >= 2) methods++;
    else if (GETARG_C(i) != 1 || (GETARG_B(i) != 0 && GETARG_B(i) != 2) ||
             !assertsource(p, source)) return 0;
  }
  return methods != 0;
}

#if LUA_PORTABLE_NATIVE_LOOPS || LUA_AARCH64_NATIVE_LOOPS
/* Preserve the VM's specialized calls and leave arithmetic with
** floating-point constants to the VM. */
static int nativecallloopvalid (const Proto *p, int start, int end) {
  int pc;
  for (pc = start; pc < end; pc++) {
    Instruction ins = p->code[pc];
    switch (GET_OPCODE(ins)) {
      case OP_MOVE: case OP_LOADI: case OP_LOADK: case OP_LOADF:
      case OP_LOADTRUE: case OP_LOADFALSE:
      case OP_GETUPVAL: case OP_GETTABUP: case OP_GETFIELD:
      case OP_CLOSURE: case OP_SELF:
        break;
      case OP_CALL:
        if (p->dispatch[pc].opcode != OP_CALL)
          return 0;
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK:
        if (!ttisinteger(p->k + GETARG_C(ins))) return 0;
        pc++;
        break;
      case OP_ADD: case OP_ADDI: case OP_SUB: case OP_MUL:
        pc++;  /* verifier checked the arithmetic fallback */
        break;
      default: return 0;
    }
  }
  return 1;
}
#endif

/* Only facts needed to select a plan survive the bytecode walk. The
** per-instruction branch map belongs exclusively to verification. */
typedef struct LoopBody {
  int resultcall, receiver;
  unsigned calls, assertions;
  int fields, computes, stackonly, storage, extended, readonly;
  int constructs, shifts, targets;
} LoopBody;


/* The fallback word belongs to its arithmetic operation. It is never a
** valid branch target, even on a backend that emits the pair as one op. */
static int looparithmetic (const Proto *p, Instruction ins, OpCode fallback,
                           LoopBody *body) {
  OpCode op = GET_OPCODE(ins);
  if (!checkopm(ins, iABC) || GETARG_B(ins) >= p->maxstacksize) return 0;
  switch (op) {
    case OP_SHRI:
      body->shifts = 1;
      /* FALLTHROUGH */
    case OP_ADDI:
      if (fallback != OP_MMBINI) return 0;
      break;
    case OP_IDIV: case OP_BAND: case OP_BOR: case OP_BXOR:
      body->extended = 1;
      /* FALLTHROUGH */
    case OP_ADD: case OP_SUB: case OP_MUL:
      if (fallback != OP_MMBIN || GETARG_C(ins) >= p->maxstacksize) return 0;
      break;
    case OP_BANDK: case OP_BORK: case OP_BXORK:
      body->extended = 1;
      /* FALLTHROUGH */
    case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_IDIVK: case OP_MODK: {
      int c = GETARG_C(ins);
      const TValue *value;
      if (fallback != OP_MMBINK || !validconstant(p, c, 0)) return 0;
      value = &p->k[c];
      if (!ttisnumber(value)) return 0;
      if ((op == OP_IDIVK || op == OP_MODK) &&
          (!ttisinteger(value) || ivalue(value) <= 0))
        return 0;
      break;
    }
    default: return 0;
  }
  body->computes = 1;
  return 1;
}


#if !defined(HARDSTACKTESTS)
static int loopcall (const Proto *p, int start, int end, int pc, int skipto,
                     LoopBody *body) {
  Instruction ins = p->code[pc];
  int a = GETARG_A(ins), control = GETARG_A(p->code[end]);
  /* A guarded assertion cannot park. Other calls must be on a
  ** skippable edge and return to the interpreter before invocation. */
  if (a <= control + 2 || a + GETARG_B(ins) > p->maxstacksize ||
      a + GETARG_C(ins) > p->maxstacksize + 1 ||
      GETARG_C(ins) > LUA_MINSTACK + 1)
    return 0;
  if (GETARG_B(ins) == 0) {
    Instruction producer;
    if (pc == start) return 0;
    producer = p->code[pc - 1];
    if (GET_OPCODE(producer) != OP_CALL || GETARG_C(producer) != 0 ||
        GETARG_A(producer) <= a) return 0;
  }
  if (GETARG_C(ins) == 0 &&
      (pc + 1 == end || GET_OPCODE(p->code[pc + 1]) != OP_CALL ||
       GETARG_B(p->code[pc + 1]) != 0)) return 0;
  body->calls++;
  if (GETARG_B(ins) == 2 && GETARG_C(ins) == 1) {
    Instruction load = lastwrite(p, start, pc, a);
    if (assertsource(p, load)) body->assertions++;
    else if (body->readonly && pc >= skipto) {
      /* Follow one local alias into the code preceding FORPREP.
      ** Keep this prediction specific to read-only scans. */
      int from = start > LUA_READ_MAX_WORDS ? start - LUA_READ_MAX_WORDS : 0;
      body->readonly = load && GET_OPCODE(load) == OP_MOVE &&
                       GETARG_B(load) < control &&
                       assertsource(p, lastwrite(p, from, start, GETARG_B(load)));
    }
  }
  else if (pc >= skipto) body->readonly = 0;
  if (GETARG_C(ins) != 1) body->resultcall = pc;
  return 1;
}
#endif


static int validloopbody (const Proto *p, int start, int end, LoopBody *body) {
  int pc, skipto = -1, control = GETARG_A(p->code[end]);
  enum { ENTRY = 1, TARGET = 2 };
  /* A jump cannot enter a paired word or bypass a variable-arity
  ** argument producer. Keep this check independent of machine word size. */
  lu_byte flow[LUA_READ_MAX_WORDS] = {0};
  for (pc = start; pc < end; pc++) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    int a = GETARG_A(ins);
    unsigned dispatch = p->dispatch[pc].opcode;
    flow[pc - start] |= ENTRY;
    if (op >= NUM_OPCODES || (op != OP_JMP && a >= p->maxstacksize) ||
        (dispatch >= NUM_OPCODES && dispatch <= LUA_DISPATCH_BEFORE_PAIRS) ||
        (testAMode(op) && a >= control && a <= control + 2))
      return 0;
    switch (op) {
      case OP_LOADI: case OP_LOADF: case OP_LOADTRUE: case OP_LOADFALSE:
        break;
      case OP_LFALSESKIP:
        if (pc + 2 > end) return 0;
        flow[pc + 2 - start] |= TARGET;
        break;
      case OP_LOADK:
        if (!validconstant(p, GETARG_Bx(ins), 0)) return 0;
        break;
      case OP_CLOSURE: {
        int child = GETARG_Bx(ins);
        body->readonly = 0;
        if (child >= p->sizep || p->p[child]->sizeupvalues != 0) return 0;
        break;
      }
      case OP_MOVE: case OP_UNM:
        if (GETARG_B(ins) >= p->maxstacksize) return 0;
        body->computes |= op == OP_UNM;
        break;
      case OP_GETUPVAL: case OP_GETTABUP:
        body->storage |= op == OP_GETTABUP;
        if (GETARG_B(ins) >= p->sizeupvalues ||
            (op == OP_GETTABUP && !validconstant(p, GETARG_C(ins), 1)))
          return 0;
        break;
      case OP_GETFIELD: case OP_GETI: case OP_GETTABLE:
        body->fields |= op == OP_GETFIELD;
        body->storage = 1;
        body->stackonly &= op == OP_GETFIELD;
        if (GETARG_B(ins) >= p->maxstacksize ||
            (op == OP_GETFIELD && !validconstant(p, GETARG_C(ins), 1)) ||
            (op == OP_GETTABLE && GETARG_C(ins) >= p->maxstacksize))
          return 0;
        break;
      case OP_SELF: {
        int object = GETARG_B(ins);
        /* Guard a receiver already present at loop entry. Receivers built
        ** inside the body should keep their paired interpreter dispatch. */
        if (dispatch != OP_SELF || a <= control + 2 || a + 1 >= p->maxstacksize ||
            object >= control || (body->receiver >= 0 && body->receiver != object) ||
            !validconstant(p, GETARG_C(ins), 1))
          return 0;
        body->receiver = object;
        body->fields = body->storage = 1;
        break;
      }
      case OP_CALL:
#if defined(HARDSTACKTESTS)
        return 0;
#else
        if (!loopcall(p, start, end, pc, skipto, body)) return 0;
        if (GETARG_B(ins) == 0) flow[pc - start] &= TARGET;
        break;
#endif
      case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI:
        body->extended = 1;
        /* FALLTHROUGH */
      case OP_LT: case OP_LE: case OP_EQ: case OP_EQI: case OP_EQK:
      case OP_TEST: case OP_TESTSET: case OP_JMP: {
        int target;
        body->extended |= op == OP_LT || op == OP_LE || op == OP_EQI;
        if (op != OP_JMP) {
          if (((op == OP_EQ || op == OP_TESTSET || op == OP_LT || op == OP_LE) &&
               GETARG_B(ins) >= p->maxstacksize) ||
              (op == OP_EQK && !validconstant(p, GETARG_B(ins), 0)) ||
              ++pc >= end || GET_OPCODE(p->code[pc]) != OP_JMP) return 0;
          flow[pc + 1 - start] |= TARGET;
          ins = p->code[pc];
        }
        target = pc + 1 + GETARG_sJ(ins);
        if (target <= pc || target > end) return 0;
        if (target > skipto) skipto = target;
        flow[target - start] |= TARGET;
        break;
      }
      case OP_SETFIELD:
      case OP_SETTABLE:
        body->readonly = 0;
        body->stackonly = 0;
        if ((op == OP_SETFIELD ? !validconstant(p, GETARG_B(ins), 1)
                               : GETARG_B(ins) >= p->maxstacksize) ||
            (TESTARG_k(ins) ? !validconstant(p, GETARG_C(ins), 0)
                           : GETARG_C(ins) >= p->maxstacksize))
          return 0;
        break;
      case OP_NEWTABLE:
        body->constructs = 1;
        body->readonly = 0;
        body->stackonly = 0;
        if (dispatch != OP_NEWTABLE ||
            pc + 1 >= end || GET_OPCODE(p->code[pc + 1]) != OP_EXTRAARG)
          return 0;
        pc++;
        break;
#if LUA_PORTABLE_INTEGER_LOOPS && defined(__arm__)
      case OP_SETLIST:
        body->readonly = 0;
        body->stackonly = 0;
        if (a <= control + 2 || GETARG_vB(ins) == 0 ||
            a + GETARG_vB(ins) >= p->maxstacksize || GETARG_vC(ins) != 0 ||
            TESTARG_k(ins)) return 0;
        break;
#endif
      default:
        if (pc + 1 >= end ||
            !looparithmetic(p, ins, GET_OPCODE(p->code[pc + 1]), body))
          return 0;
        pc++;
    }
  }
  flow[end - start] |= ENTRY;
  for (pc = 0; pc <= end - start; pc++) {
    if (flow[pc] == TARGET) return 0;
    body->targets |= flow[pc] & TARGET;
  }
  return 1;
}


/* Reject unsupported forwarding shapes before committing a dispatch. */
static int loopdispatch (const Proto *p, int start, const LoopBody *body) {
  unsigned first = p->dispatch[start].opcode;
  /* A forwarding loop only benefits from entering compiled code when its
  ** callee is native. Guard the leading move before entering the loop and
  ** preserve the ordinary paired dispatch when it holds a Lua function. */
  if (first == LUA_PAIR_OP_MOVE_OP_CALL) {
    /* With no arguments the leading move is paired with CALL itself. */
    if (body->calls != 1 || body->targets || body->fields || body->computes ||
        GETARG_A(p->code[start]) != GETARG_A(p->code[start + 1]) ||
        GETARG_B(p->code[start + 1]) != 1) return -1;
    return LUA_NATIVE_RESULT_LOOP;
  }
  if (body->resultcall >= 0 && body->calls == 1 && !body->fields && !body->computes) {
    int callee = GETARG_A(p->code[body->resultcall]);
    if (body->targets != 0 || first != LUA_PAIR_OP_MOVE_OP_MOVE ||
        GETARG_A(p->code[start]) != callee) return -1;
    for (int pc = start + 1; pc < body->resultcall; pc++)
      if (GETARG_A(p->code[pc]) == callee) return -1;
    return LUA_NATIVE_RESULT_LOOP;
  }
  return LUA_NATIVE_LOOP;
}


static int loopflags (const Proto *p, int start, int end, const LoopBody *body) {
  int span = end - start + 1, control = GETARG_A(p->code[end]);
  unsigned first = p->dispatch[start].opcode;
  unsigned general = 0;
  if ((body->fields || body->calls) && body->stackonly)
    general = LUA_LOOP_BOUNDED | (body->storage ? 0 : LUA_LOOP_STACK_ONLY);
  if (body->receiver >= 0)
    general |= LUA_LOOP_METHOD |
               (cast_uint(body->receiver) << LUA_LOOP_METHOD_SHIFT);
  if (span == 4 && first == OP_NEWTABLE) {
    Instruction create = p->code[start], store = p->code[start + 2];
    if (GETARG_A(create) > control + 2 && GETARG_vB(create) == 0 &&
        GETARG_vC(create) == 0 && !TESTARG_k(create) &&
        GET_OPCODE(store) == OP_SETTABLE && !TESTARG_k(store) &&
        GETARG_A(store) < control && GETARG_B(store) == control + 2 &&
        GETARG_C(store) == GETARG_A(create))
      return general | LUA_LOOP_FILL_TABLES;
  }
  else if (first == OP_NEWTABLE && luaJ_recordfill(p, p->code + start, span, NULL))
    return general | LUA_LOOP_FILL_RECORDS;
  int capture = body->calls == 1 && body->targets == 0 && body->receiver < 0 &&
                GET_OPCODE(p->code[start]) == OP_MOVE &&
                luaJ_captureloopvalid(p, p->code + start, span);
#if LUA_PORTABLE_INTEGER_LOOPS
  unsigned plan = capture ? LUA_LOOP_CAPTURE
                          : luaJ_numericloopflags(p, p->code + start, span);
#if defined(__arm__) && !defined(HARDMEMTESTS)
  if (plan == 0 && first == OP_NEWTABLE &&
      luaJ_literalloopvalid(p, p->code + start, span))
    plan = LUA_LOOP_LITERAL;
#endif
#if LUA_PORTABLE_FIELD_LOOPS
  if (plan == 0 && body->fields && luaJ_fieldloopvalid(p->code + start, span))
    plan = LUA_LOOP_FIELDS;
#endif
#if LUA_PORTABLE_NATIVE_LOOPS || LUA_AARCH64_NATIVE_LOOPS
  if ((plan == 0 || plan == LUA_LOOP_CAPTURE) && body->calls != 0 &&
      body->targets == 0 && body->stackonly &&
      nativecallloopvalid(p, start, end))
    plan |= LUA_LOOP_BOUNDED | LUA_LOOP_NATIVE_CALLS |
      (body->storage ? 0 : LUA_LOOP_STACK_ONLY);
#endif
  if (plan == 0 && !LUA_ARM_JIT) return -1;
  /* Method receivers occupy the high byte used by portable plan flags. */
  if (plan == 0 || (general & LUA_LOOP_METHOD)) return general;
  if (plan == LUA_LOOP_FIELDS) plan |= general & LUA_LOOP_BOUNDED;
  return plan;
#else
  return capture ? general | LUA_LOOP_CAPTURE : general;
#endif
}


/* A straight-line body keeps its real Lua registers and exits at the next
** original instruction on a failed guard. A loop can run in a frame that
** has captures when none of its instructions access the captured slots. */
static int loopentry (const Proto *p, int end, unsigned *flags,
                       unsigned *dispatch) {
  Instruction branch = p->code[end];
  int span, start, control, opcode;
  unsigned first;
#if NATIVE_CODE
  if (GET_OPCODE(branch) == OP_JMP && end + 1 < p->sizecode) {
    span = -GETARG_sJ(branch);
    if (span < JIT_MIN_WORDS || span > LUA_LOOP_MAX_WORDS || span > end + 1)
      return -1;
    start = end + 1 - span;
    if (!luaJ_integertrace(p, start, end)) return -1;
    if (flags != NULL) *flags = LUA_LOOP_WHILE;
    if (dispatch != NULL) *dispatch = LUA_NATIVE_LOOP;
    return start;
  }
#endif
  if (GET_OPCODE(branch) != OP_FORLOOP || end + 1 >= p->sizecode) return -1;
  span = GETARG_Bx(branch);
  if (span < 2 || span > LUA_READ_MAX_WORDS || span > end + 1)
    return -1;
  start = end + 1 - span;
  control = GETARG_A(branch);
  if (control + 2 >= p->maxstacksize ||
      p->dispatch[end].opcode != OP_FORLOOP)
    return -1;
  first = p->dispatch[start].opcode;
  if (span < JIT_MIN_WORDS) {
    Instruction store = p->code[start];
    if (first != OP_SETTABLE || GET_OPCODE(store) != OP_SETTABLE ||
        TESTARG_k(store) || GETARG_A(store) >= control ||
        GETARG_B(store) != control + 2 || GETARG_C(store) != control + 2)
      return -1;
    if (flags != NULL) *flags = LUA_LOOP_FILL_INTS;
    if (dispatch != NULL) *dispatch = LUA_NATIVE_LOOP;
    return start;
  }
  /* These fused dispatch entries still have independently compilable
  ** bytecode for both operations. */
  if (first != cast_uint(GET_OPCODE(p->code[start])) &&
      first != LUA_PAIR_OP_MOVE_OP_MOVE && first != LUA_PAIR_OP_MOVE_OP_CALL &&
      first != LUA_PAIR_OP_GETUPVAL_OP_MOVE &&
      first != LUA_PAIR_OP_GETUPVAL_OP_GETTABLE &&
      first != LUA_PAIR_OP_GETUPVAL_OP_SETTABLE &&
      first != LUA_RELOAD_FIELD && first != LUA_RELOAD_KEY)
    return -1;
  LoopBody body = { .resultcall = -1, .receiver = -1, .stackonly = 1,
                    .readonly = 1 };
  if (!validloopbody(p, start, end, &body)) return -1;
  if (body.extended || body.shifts) {
    unsigned kind;
    /* Constructors need the ordinary parking loop. A read scan cannot
    ** allocate or resume after a store, and has no immediate shifts. */
    if (body.readonly && !body.shifts && body.storage && body.receiver < 0)
      kind = LUA_LOOP_READ;
    else if (NATIVE_CODE && body.constructs && !body.calls && body.receiver < 0 &&
             span <= LUA_LOOP_MAX_WORDS)
      kind = 0;
    else return -1;
    if (flags != NULL) *flags = kind;
    if (dispatch != NULL) *dispatch = LUA_NATIVE_LOOP;
    return start;
  }
  if (span > LUA_LOOP_MAX_WORDS ||
      (body.calls != body.assertions && !body.stackonly)) return -1;
  if (body.receiver >= 0 && !methodcalls(p, start, end)) return -1;
  opcode = loopdispatch(p, start, &body);
  if (opcode < 0) return -1;
  if (LUA_PORTABLE_INTEGER_LOOPS || flags != NULL) {
    int plan = loopflags(p, start, end, &body);
    if (plan < 0) return -1;
    if (flags != NULL) *flags = cast_uint(plan);
  }
  if (dispatch != NULL) *dispatch = cast_uint(opcode);
  return start;
}

/* This body never parks in a helper. Every forward target names a real
** instruction boundary, so a failed guard can leave a live Lua frame at
** that instruction even after earlier assignments took effect. */
static __attribute__((cold, noinline)) int callentry (const Proto *p, unsigned *flags) {
  uint32_t entries = 0, targets = 0;
  int pc, last = p->sizecode - 1, writes = 0;
  int recursive = 0, requiresframe = 0, captured = -1, callbackonly = 0;
  if (last < 4 || last >= LUA_NATIVE_CALL_WORDS ||
      (p->flag & (PF_VAHID | PF_VATAB)) ||
      GET_OPCODE(p->code[last]) != OP_RETURN0) return 0;
  for (pc = 0; pc <= last; pc++) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    int a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    int c = getarg(ins, POS_C, SIZE_C);
    entries |= UINT32_C(1) << pc;
    if (op != OP_JMP && op != OP_RETURN0 && a >= p->maxstacksize) return 0;
    switch (op) {
      case OP_RETURN0: case OP_RETURN1: case OP_LOADI: case OP_LOADF:
      case OP_LOADTRUE: case OP_LOADFALSE:
        break;
      case OP_LOADNIL:
        if (a + b >= p->maxstacksize) return 0;
        break;
      case OP_LFALSESKIP:
        if (pc + 2 > last) return 0;
        targets |= UINT32_C(1) << (pc + 2);
        break;
      case OP_MOVE: case OP_LEN:
        if (b >= p->maxstacksize) return 0;
        break;
      case OP_LOADK:
        if (!validconstant(p, GETARG_Bx(ins), 0)) return 0;
        break;
      case OP_GETUPVAL: case OP_SETUPVAL:
        if (b >= p->sizeupvalues) return 0;
        if (op == OP_GETUPVAL) captured = a;
        writes += op == OP_SETUPVAL;
        break;
      case OP_GETTABUP:
        if (b >= p->sizeupvalues || !validconstant(p, c, 1)) return 0;
        callbackonly = 1;
        *flags |= LUA_CALL_READS_STORAGE;
        break;
      case OP_GETFIELD:
        if (b >= p->maxstacksize || !validconstant(p, c, 1)) return 0;
        *flags |= LUA_CALL_REPLAYABLE | LUA_CALL_READS_STORAGE;
        break;
      case OP_CALL:
        /* A captured target is a candidate only. Check closure identity
        ** at every call, even when two closures have the same prototype. */
        if (a == captured && b == p->numparams + 1 && c == 2 &&
            a + b <= p->maxstacksize) recursive = 1;
        else if (b == 2 && c == 1 && a + 1 < p->maxstacksize) callbackonly = 1;
        else return 0;
        captured = -1;
        break;
      case OP_NEWTABLE: {
        const LuaRecordSite *site = luaF_recordsite(p, pc);
        if (!site || !site->keys || site->projection || site->operand != NO_REG ||
            pc + 1 >= last || GET_OPCODE(p->code[pc + 1]) != OP_EXTRAARG)
          return 0;
        requiresframe = 1;
        pc++;
        break;
      }
      case OP_SETFIELD:
        if (p->dispatch[pc].opcode < LUA_SETRECORD_0 ||
            p->dispatch[pc].opcode > LUA_SETRECORD_3 ||
            !validconstant(p, b, 1) ||
            (TESTARG_k(ins) ? !validconstant(p, c, 0) : c >= p->maxstacksize))
          return 0;
        requiresframe = 1;
        break;
      case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADDI: {
        OpCode fallback = op == OP_ADDI ? OP_MMBINI : OP_MMBIN;
        if (b >= p->maxstacksize || (op != OP_ADDI && c >= p->maxstacksize) ||
            pc + 1 >= last || GET_OPCODE(p->code[pc + 1]) != fallback)
          return 0;
        pc++;
        break;
      }
      case OP_ADDK: case OP_SUBK: case OP_MULK:
        if (b >= p->maxstacksize || !validconstant(p, c, 0) ||
            !ttisnumber(&p->k[c]) || pc + 1 >= last ||
            GET_OPCODE(p->code[pc + 1]) != OP_MMBINK)
          return 0;
        *flags |= LUA_CALL_REPLAYABLE;
        pc++;
        break;
      case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI:
        requiresframe = 1;
        /* FALLTHROUGH */
      case OP_EQ: case OP_EQK: case OP_TEST: case OP_JMP: {
        int target;
        if (op != OP_JMP) {
          if (op == OP_EQ && b >= p->maxstacksize) return 0;
          if (op == OP_EQK) {
            if (!validconstant(p, b, 0)) return 0;
            if (!ttisnil(&p->k[b])) *flags |= LUA_CALL_REPLAYABLE;
          }
          if (++pc >= last || GET_OPCODE(p->code[pc]) != OP_JMP) return 0;
          ins = p->code[pc];
        }
        target = pc + 1 + GETARG_sJ(ins);
        if (target <= pc || target > last) return 0;
        targets |= UINT32_C(1) << target;
        break;
      }
      default: return 0;
    }
  }
  if (recursive) {
#if NATIVE_CODE && !defined(HARDSTACKTESTS) && !defined(HARDMEMTESTS)
    if (callbackonly || writes) return 0;
    *flags = LUA_CALL_RECURSIVE;
#else
    UNUSED(callbackonly);
    return 0;
#endif
  }
  else if (requiresframe) return 0;
  else if (*flags & LUA_CALL_REPLAYABLE) {
    if (writes != 0) return 0;
  }
  else if (writes == 0) return 0;
  return (targets & ~entries) == 0;
}

#if LUA_PORTABLE_CALLBACKS
static void initpath (uint32_t *seen, uint32_t *must, uint32_t *may, int pc,
                      uint32_t defined, uint32_t written) {
  uint32_t bit = UINT32_C(1) << pc;
  if (*seen & bit) {
    must[pc] &= defined;
    may[pc] |= written;
  }
  else {
    *seen |= bit;
    must[pc] = defined;
    may[pc] = written;
  }
}

/* A bounded call's forward branches permit one pass over its registers.
** Preclear operands read before assignment and slots that may be written
** on only one path. All other nils can wait for an interpreter side exit. */
static unsigned callslotmasks (const Proto *p, uint32_t *masks) {
  uint32_t *must = masks + 1;
  uint32_t may[LUA_NATIVE_CALL_WORDS];
  uint32_t seen = 1, entry = 0;
  int pc;
  if (p->maxstacksize > 32 || p->numparams > p->maxstacksize) return 0;
  must[0] = may[0] = luaJ_registermask(p->numparams);
  for (pc = 0; pc < p->sizecode; pc++) {
    Instruction ins = p->code[pc];
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    uint32_t dst, read = 0, write = 0;
    int next = pc + 1, other = -1;
    if (!(seen & (UINT32_C(1) << pc))) continue;
    dst = a < 32 ? UINT32_C(1) << a : 0;
    switch (GET_OPCODE(ins)) {
      case OP_RETURN1: read = dst; next = -1; break;
      case OP_RETURN0: next = -1; break;
      case OP_LOADI: case OP_LOADF: case OP_LOADK:
      case OP_LOADTRUE: case OP_LOADFALSE: case OP_GETUPVAL: case OP_GETTABUP:
        write = dst; break;
      case OP_LOADNIL:
        write = luaJ_registermask(b + 1) << a; break;
      case OP_LFALSESKIP:
        write = dst; next++; break;
      case OP_MOVE: case OP_LEN: case OP_GETFIELD:
        read = UINT32_C(1) << b; write = dst; break;
      case OP_SETUPVAL: read = dst; break;
      case OP_CALL: read = dst | (dst << 1); break;
      case OP_ADD: case OP_SUB: case OP_MUL:
        read = UINT32_C(1) << GETARG_C(ins);
        /* FALLTHROUGH */
      case OP_ADDI: case OP_ADDK: case OP_SUBK: case OP_MULK:
        read |= UINT32_C(1) << b;
        write = dst;
        next++;
        break;
      case OP_JMP: next += GETARG_sJ(ins); break;
      case OP_EQ: case OP_EQK: case OP_TEST:
        read = dst;
        if (GET_OPCODE(ins) == OP_EQ) read |= UINT32_C(1) << b;
        next++;
        other = next + GETARG_sJ(p->code[pc + 1]);
        break;
      default: return 0;
    }
    entry |= (read | may[pc]) & ~must[pc];
    if (next >= 0) initpath(&seen, must, may, next, must[pc] | write, may[pc] | write);
    if (other >= 0) initpath(&seen, must, may, other, must[pc] | write, may[pc] | write);
  }
  if ((entry | must[0]) == luaJ_registermask(p->maxstacksize)) return 0;
  masks[0] = entry;
  return cast_uint(p->sizecode) + 1;
}
#endif


#if LUA_PORTABLE_INTEGER_LOOPS
static uintptr_t portablecallback (const Proto *p, LuaLoopSite *site) {
  if (site->flags == LUA_CALL_RECURSIVE) return LUA_LOOP_UNAVAILABLE;
  site->captureadds = luaJ_portableincrements(p);
#if LUA_ARM_VARIANTS
  if (__atomic_load_n(&luaAT_v8, __ATOMIC_RELAXED))
    return cast(uintptr_t, luaJ_portablecall_ordered);
#endif
  return cast(uintptr_t, luaJ_portablecall);
}

/* The portable plans use the same validated site. Bind a numeric plan
** only after code generation has declined the site. */
static uintptr_t portableloop (lua_State *L, Proto *p, LuaLoopSite *site) {
  unsigned flags = site->flags;
  UNUSED(L); UNUSED(p);
  if (flags == LUA_LOOP_READ) return cast(uintptr_t, luaJ_readloop);
  if (flags & LUA_LOOP_METHOD) {
#if LUA_PORTABLE_NATIVE_LOOPS
    if (nativecallloopvalid(p, site->pc, site->pc + cast_int(site->words) - 1))
      return cast(uintptr_t, luaJ_nativecallloop);
#endif
    return LUA_LOOP_UNAVAILABLE;
  }
  if (flags != 0 && (flags & ~LUA_LOOP_NUMERIC) == 0) {
#if LUA_PORTABLE_FLOAT_PLAN
    if (!luaJ_bindnumeric(L, p, site)) return LUA_LOOP_UNAVAILABLE;
#endif
    return cast(uintptr_t, luaJ_numericloop);
  }
  if (flags & LUA_LOOP_FIELDS) return cast(uintptr_t, luaJ_fieldloop);
#if defined(__arm__)
  if (flags == LUA_LOOP_LITERAL) return cast(uintptr_t, luaJ_literalloop);
#endif
#if LUA_PORTABLE_NATIVE_LOOPS
  if (flags & LUA_LOOP_NATIVE_CALLS) return cast(uintptr_t, luaJ_nativecallloop);
#endif
  return LUA_LOOP_UNAVAILABLE;
}
#endif

static void lowercall (lua_State *L, Proto *p, unsigned flags) {
  LuaLoopSite *site;
  if (luaJ_iscaptureadd(p)) flags |= LUA_CALL_CAPTURE_ADD;
#if LUA_PORTABLE_CALLBACKS
  uint32_t masks[LUA_NATIVE_CALL_WORDS + 1] = {0};
  unsigned init_masks = flags == LUA_CALL_RECURSIVE ? 0 : callslotmasks(p, masks);
  size_t bytes = sizeof(*site) + init_masks * sizeof(*masks);
#if LUA_PRIVATE_CALL_TRACE
  LuaCallTrace trace = {0};
  if (!(flags & (LUA_CALL_RECURSIVE | LUA_CALL_REPLAYABLE)) &&
      luaJ_lowercalltrace(p, &trace)) {
    flags |= LUA_CALL_PRIVATE_TRACE;
    bytes += sizeof(trace);
  }
#endif
  site = luaM_tryalloc(L, bytes);
#else
  site = luaM_tryalloc(L, sizeof(*site));
#endif
  if (site == NULL) return;
  *site = (LuaLoopSite){ .words = cast_uint(p->sizecode), .flags = flags };
#if LUA_PORTABLE_CALLBACKS
  site->init_masks = cast(unsigned short, init_masks);
  if (init_masks != 0) memcpy(site + 1, masks, init_masks * sizeof(*masks));
#if LUA_PRIVATE_CALL_TRACE
  if (flags & LUA_CALL_PRIVATE_TRACE)
    memcpy(cast(void *, luaJ_calltraceplan(site)), &trace, sizeof(trace));
#endif
#endif
#if !NATIVE_CODE
  site->entry = portablecallback(p, site);
#endif
  if (flags == LUA_CALL_RECURSIVE) {
    p->loops = site;
    p->sizeloops = 1;
  }
  else p->nativecall = site;
  if (NATIVE_CODE || (flags & (LUA_CALL_RECURSIVE | LUA_CALL_REPLAYABLE)))
    p->dispatch[0].opcode = LUA_NATIVE_BODY;
}


void luaJ_lower (lua_State *L, Proto *p) {
  int pc, count = 0;
  unsigned callflags = 0;
  LuaLoopSite *sites;
  /* An affine scalar plan already handles integer reentry in one step. */
  if (p->scalar_scale != 0) return;
  if (p->sizep == 0 && callentry(p, &callflags)) {
    lowercall(L, p, callflags);
    return;
  }
  for (pc = 0; pc < p->sizecode; pc++)
    count += loopentry(p, pc, NULL, NULL) >= 0;
  if (count == 0 || luaM_testsize(count, sizeof(*sites))) return;
  sites = luaM_tryalloc(L, cast_sizet(count) * sizeof(*sites));
  if (sites == NULL) return;
  count = 0;
  for (pc = 0; pc < p->sizecode; pc++) {
    unsigned flags, dispatch;
    int start = loopentry(p, pc, &flags, &dispatch);
    if (start < 0) continue;
    sites[count++] = (LuaLoopSite){
      .pc = start, .words = cast_uint(pc - start + 1),
      .entry = NATIVE_CODE ? LUA_LOOP_COLD : LUA_LOOP_UNAVAILABLE,
      .flags = cast(unsigned short, flags),
      .fallback = p->dispatch[start].opcode
    };
#if LUA_PORTABLE_INTEGER_LOOPS
    if (!LUA_ARM_JIT || flags == LUA_LOOP_LITERAL)
      sites[count - 1].entry = portableloop(L, p, &sites[count - 1]);
#endif
    p->dispatch[start].opcode = dispatch;
  }
  p->loops = sites;
  p->sizeloops = count;
}


LuaLoopSite *luaJ_loopat (const Proto *p, int pc) {
  int low = 0, high = p->sizeloops;
  /* Eligible intervals contain no interior back edge, so their entry and
  ** end orders are the same. */
  while (low < high) {
    int middle = low + (high - low) / 2;
    if (p->loops[middle].pc < pc) low = middle + 1;
    else high = middle;
  }
  lua_assert(low < p->sizeloops && p->loops[low].pc == pc);
  return &p->loops[low];
}


#if NATIVE_CODE
#if defined(__aarch64__) && defined(__linux__)
static pthread_once_t sync_core_once = PTHREAD_ONCE_INIT;
static int sync_core_supported;

static void registercoresync (void) {
  sync_core_supported = syscall(SYS_membarrier,
    MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0) == 0;
}

/* Finish instruction synchronization before the release publication of
** the entry. A kernel or sandbox that declines it keeps the per-call ISB. */
static int synccompiledcode (void) {
  if (pthread_once(&sync_core_once, registercoresync) != 0 ||
      !sync_core_supported) return 0;
  return syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE,
                 0, 0) == 0;
}
#endif

#if defined(__APPLE__)
/* Apple JIT storage belongs to a bounded executable arena. It is
** distinct from the allocator-backed portable numeric plans. */
static uintptr_t compile (lua_State *L, const Proto *p, LuaLoopSite *site) {
  UNUSED(L);
  return luaJ_publishcode(p, site);
}
#else
static int reservebytes (global_State *g, size_t bytes) {
  size_t capacity = __atomic_load_n(&g->native_loop_bytes, __ATOMIC_RELAXED);
  do {
    if (bytes > JIT_CODE_LIMIT - capacity) return 0;
  } while (!__atomic_compare_exchange_n(&g->native_loop_bytes, &capacity,
             capacity + bytes, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
  return 1;
}

/* Keep one-time emission out of the hot site lookup. Only whole pages
** within the allocator's payload become executable. */
static __attribute__((cold)) uintptr_t compile (lua_State *L, const Proto *p,
                                                 LuaLoopSite *site) {
  long systempage;
  size_t page, codesize, limit, bytes, estimate = 256;
  unsigned i;
  unsigned char *allocation, *code;
  uintptr_t address;
  int retry;
  if (JIT_CODE_LIMIT == 0) return LUA_LOOP_UNAVAILABLE;
  systempage = sysconf(_SC_PAGESIZE);
  if (systempage <= 0 || systempage > JIT_CODE_LIMIT) return LUA_LOOP_UNAVAILABLE;
  page = cast_sizet(systempage);
  if (site->flags == LUA_CALL_RECURSIVE)
    estimate += 8u * p->maxstacksize;  /* entry nil tags */
  /* Indexed accesses can include guards, an inlined access, and a miss call. */
  int start = site->flags == LUA_CALL_RECURSIVE ? 0 : site->pc;
  for (i = 0; i < site->words; i++) {
    OpCode op = GET_OPCODE(p->code[start + i]);
    if (site->flags == LUA_CALL_RECURSIVE) {
      if (op == OP_NEWTABLE) {
        estimate += 352;  /* task page guards, slot initialization and miss */
        continue;
      }
      if (op == OP_GETUPVAL) {
        estimate += 288;  /* private and versioned shared cell reads */
        continue;
      }
      if (op == OP_GETFIELD || op == OP_SETFIELD || op == OP_CALL) {
        estimate += 224;  /* private records or guarded call and resume */
        continue;
      }
    }
    switch (op) {
      case OP_GETTABLE: case OP_SETTABLE: estimate += 256; break;
      case OP_GETTABUP:
        estimate += site->flags == LUA_LOOP_READ ? 320 : 112;
        break;
      case OP_GETFIELD:
        estimate += site->flags == LUA_LOOP_READ ? 320 : 176;
        break;
      case OP_GETUPVAL: estimate += 176; break;
      case OP_CALL: {
        Instruction ins = p->code[start + i];
        if (GETARG_B(ins) == 0 && GETARG_C(ins) == 1)
          estimate += 256;  /* guarded assertion and ordinary call */
        else estimate += LUA_ARM_JIT ? 192 : 112;
        break;
      }
      default: estimate += 112; break;
    }
  }
  limit = ((estimate + page - 1) / page) * page;
  /* The estimate includes alternatives that the emitter can fold away.
  ** Try one page at the first size boundary. Only a failed emission can
  ** retry, never a denied protection change or a failed allocation. */
  codesize = limit == 2 * page ? page : limit;
 allocate:
  retry = 0;
  bytes = codesize;
  if (G(L)->allocator.function != luaAL_builtin) bytes += page - 1;
  if (!reservebytes(G(L), bytes)) return LUA_LOOP_UNAVAILABLE;
  allocation = luaM_trycode(L, bytes, page);
  if (allocation != NULL) {
    address = cast(uintptr_t, allocation);
    code = allocation + (page - address % page) % page;
    if (luaJ_emitcode(p, site, code, codesize)) {
      __builtin___clear_cache(cast_charp(code), cast_charp(code + codesize));
      if (mprotect(code, codesize, PROT_READ | PROT_EXEC) == 0) {
#if defined(__aarch64__) && defined(__linux__)
        /* Loop entries keep the fallback opcode in this field. */
        if (site == p->nativecall || site->flags == LUA_CALL_RECURSIVE)
          site->synced = cast(unsigned short, synccompiledcode());
#endif
        site->allocation = allocation;
        site->allocsize = bytes;
        site->codesize = codesize;
        return cast(uintptr_t, code);
      }
    }
    else retry = codesize < limit;
    luaM_freecode(L, allocation, bytes, NULL);
  }
  __atomic_fetch_sub(&G(L)->native_loop_bytes, bytes, __ATOMIC_RELAXED);
  if (retry) {
    codesize = limit;
    goto allocate;
  }
  return LUA_LOOP_UNAVAILABLE;
}
#endif

uintptr_t luaJ_prepare (lua_State *L, Proto *p, LuaLoopSite *site) {
  uintptr_t code = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
  if (code == LUA_LOOP_COLD) {
    unsigned hits = __atomic_load_n(&site->hits, __ATOMIC_RELAXED);
    if (hits < JIT_HOT) {
      __atomic_store_n(&site->hits, hits + 1, __ATOMIC_RELAXED);
      return 0;
    }
    if (__atomic_compare_exchange_n(&site->entry, &code, LUA_LOOP_BUILDING, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      int saved = errno;
      code = compile(L, p, site);
      if (code > LUA_LOOP_UNAVAILABLE)
        __atomic_fetch_add(&p->loopbytes, site->allocsize, __ATOMIC_RELAXED);
#if LUA_ARM_JIT
      else if (site == p->nativecall || site->flags == LUA_CALL_RECURSIVE)
        code = portablecallback(p, site);
      else code = portableloop(L, p, site);
#endif
      errno = saved;
      __atomic_store_n(&site->entry, code, __ATOMIC_RELEASE);
    }
  }
  return code > LUA_LOOP_UNAVAILABLE ? code : 0;
}
#else
uintptr_t luaJ_prepare (lua_State *L, Proto *p, LuaLoopSite *site) {
  uintptr_t body = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
  UNUSED(L); UNUSED(p);
  return body > LUA_LOOP_UNAVAILABLE ? body : 0;
}
#endif


static void freenative (lua_State *L, LuaLoopSite *sites, size_t count, size_t bytes,
                        int retire) {
  size_t i;
  for (i = 0; i < count; i++) {
    LuaLoopSite *site = &sites[i];
    uintptr_t code = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
    lua_assert(code != LUA_LOOP_BUILDING);  /* a compiling frame keeps its Proto live */
    if (code <= LUA_LOOP_UNAVAILABLE || site->allocation == NULL) continue;
#if defined(__APPLE__) && LUA_ARM_JIT
    if (site->codesize != 0) {
      if (!retire) luaJ_releasecode(site->allocation);
      continue;
    }
#endif
#if LUA_PORTABLE_FLOAT_PLAN
    if (retire) luaM_retire_(L, site->allocation, site->allocsize);
    else luaM_free_(L, site->allocation, site->allocsize);
#else
    /* Charge retirement once through the site array's allocation header.
    ** Its own physical allocation size stays unchanged on release. */
    if (retire) bytes += site->allocsize;
    else {
      if (mprotect(cast(void *, code), site->codesize, PROT_READ | PROT_WRITE) != 0)
        abort();  /* return writable storage to the allocator */
      __atomic_fetch_sub(&G(L)->native_loop_bytes, site->allocsize, __ATOMIC_RELAXED);
      luaM_freecode(L, site->allocation, site->allocsize, sites);
    }
#endif
  }
  if (retire) luaM_retire_(L, sites, bytes);
  else luaM_free_(L, sites, bytes);
}

void luaJ_freeloops (lua_State *L, Proto *p, int retire) {
  freenative(L, p->loops, cast_sizet(p->sizeloops), luaJ_loopsitebytes(p), retire);
  if (p->nativecall != NULL)
    freenative(L, p->nativecall, 1, luaJ_callsitebytes(p->nativecall), retire);
}
