/* Bounded callback execution using ordinary executable text. See lua.h. */
#define ljit_portable_c
#define LUA_CORE
#include "lprefix.h"

#include "lbuiltin.h"
#include "ldebug.h"
#include "lgate.h"
#include "ljit.h"
#include "ljitcall.h"
#include "lmem.h"
#include "ltask.h"

__attribute__((noinline)) int luaJ_scanmiss (lua_State *L, TValue *dst,
                                            const TValue *receiver,
                                            const TValue *key) {
  TValue method;
  /* A stable empty hash proves absence while sampling __index. Follow
  ** one table link without parking or overwriting either input on a miss. */
  if (ttistable(receiver) &&
      __atomic_load_n(&hvalue(receiver)->node, __ATOMIC_ACQUIRE) == &luaH_dummynode &&
      !luaC_tracing(L) && luaH_readproxyindex(L, hvalue(receiver), &method) &&
      ttistable(&method))
    receiver = &method;
  return getfield(L, dst, receiver, key);
}

/* Keep binding resolution and the full lookup off the cache-hit path. */
int luaJ_refreshfield (lua_State *L, UpVal *cell, TValue *dst,
                       const TValue *key, LuaCapturedField *cache) {
  TValue value, operand;
  LuaNamedBorrow field = {0};
  uint64_t binding;
  lu_byte tag;
  if (luaF_localupval(L, cell))
    return getfield(L, dst, luaF_privateslot(L, cell), key);
  binding = __atomic_load_n(&cell->sequence, __ATOMIC_ACQUIRE);
  if (!luaF_tryloadshared(cell, &operand) || !ttistable(&operand) ||
      !luaH_trygetloophash(L, hvalue(&operand), tsvalue(key), &value, &tag, &field) ||
      luaV_needsindex(tag))
    return 0;
  if (field.nodes != NULL && !(binding & LUA_CELL_WRITING) &&
      __atomic_load_n(&cell->sequence, __ATOMIC_ACQUIRE) == binding) {
    /* A split field can move between compact and full-width values.
    ** Retain both addresses and sample the live tag on every read. */
    if (field.layout & LUA_TABLE_SPLIT_VALUES)
      field.compact = field.nodes->u.hashflags & LUA_HASH_CELLS
        ? luaH_hashcell(field.nodes, field.node) : NULL;
    *cache = (LuaCapturedField){cell, binding, hvalue(&operand), field};
  }
  setobj(L, dst, &value);
  return 1;
}

/* Both reads run under one iteration reservation. Publish the key before
** reading the second receiver, which can alias that register. Return the
** number of completed instructions so a guard never replays the first.
** Each receiver gets its own layout check without competing for the
** loop's single dense array hint. */
int luaJ_scanpair (lua_State *L, TValue *key, const TValue *source,
                   const TValue *index, TValue *dst, const TValue *receiver) {
  if (!scanindex(L, key, source, index, NULL)) return 0;
  return 1 + scanindex(L, dst, receiver, key, NULL);
}

#if LUA_PORTABLE_NATIVE_LOOPS || LUA_AARCH64_NATIVE_LOOPS
/* The bounded loop retains lookup storage across these two reads. The
** original SELF handles callable __index values, misses and other receivers. */
luaAT_entry(__attribute__((noinline)), int, luaJ_readloopmethod,
            (lua_State *L, StkId dst, const TValue *receiver, const TValue *key),
            (L, dst, receiver, key)) {
  TValue index, method;
  if (!ttisfulluserdata(receiver)) return 0;
  if (!luaH_readselfmethod(L, uvalue(receiver), tsvalue(key), &method) &&
      (!luaA_readobjectfield(L, receiver, G(L)->tmname[TM_INDEX], &index) ||
       !getfield(L, &method, &index, key) || !ttislcf(&method))) return 0;
  setobj2s(L, dst + 1, receiver);
  setobj2s(L, dst, &method);
  return 1;
}
#endif

#if !defined(HARDSTACKTESTS)
/* Use the same boundary at lowering and execution. The initial opcode
** range covers register moves, constant loads and capture reads. Check
** individual encodings once in sequenceword before linking the suffix. */
l_sinline int sequenceop (OpCode op) {
  return op <= OP_GETUPVAL || op == OP_CALL;
}

l_sinline int sequenceword (const Proto *p, Instruction ins) {
  int a = GETARG_A(ins);
  if (a >= p->maxstacksize) return 0;
  switch (GET_OPCODE(ins)) {
    case OP_MOVE: return GETARG_B(ins) < p->maxstacksize;
    case OP_GETUPVAL: return GETARG_B(ins) < p->sizeupvalues;
    case OP_LOADK: return GETARG_Bx(ins) < p->sizek;
    case OP_LOADI: case OP_LOADF: case OP_LOADTRUE: case OP_LOADFALSE:
      return 1;
    case OP_CALL:
      return GETARG_B(ins) && a + GETARG_B(ins) <= p->maxstacksize &&
             GETARG_C(ins) && GETARG_C(ins) <= LUA_MINSTACK + 1 &&
             a + GETARG_C(ins) <= p->maxstacksize + 1;
    default: return 0;
  }
}

/* A method call on a field result can cross two opaque C boundaries.
** Check both short keys and all stack ranges before linking the first
** instruction. SELF and CALL remain independent VM entry points. */
#if defined(__linux__) && defined(__x86_64__)
__attribute__((noinline, cold, section(".luthr_analysis")))
#endif
static int fieldsequence (Proto *p, int pc) {
  Instruction load, self, call;
  int valid;
  if (pc >= p->sizecode - 3) return 0;
  load = p->code[pc];
  self = p->code[pc + 1];
  call = p->code[pc + 2];
  valid = GET_OPCODE(self) == OP_SELF && GET_OPCODE(call) == OP_CALL &&
         GETARG_B(load) < p->maxstacksize && GETARG_A(load) < p->maxstacksize &&
         GETARG_A(load) == GETARG_B(self) && GETARG_A(self) + 1 < p->maxstacksize &&
         GETARG_A(self) == GETARG_A(call) && GETARG_B(call) == 2 &&
         GETARG_C(call) <= LUA_MINSTACK + 1 &&
         GETARG_A(call) + GETARG_C(call) <= p->maxstacksize + 1 &&
         GETARG_C(load) < p->sizek && ttisshrstring(p->k + GETARG_C(load)) &&
         GETARG_C(self) < p->sizek && ttisshrstring(p->k + GETARG_C(self));
  /* At coroutine entry only a bounded prefix of verified capture loads
  ** may precede the field. Vararg frames need their normal prologue. */
  if (valid && pc < LUA_SCALAR_CODE_LIMIT && !isvararg(p)) {
    int i = 0;
    while (i < pc && GET_OPCODE(p->code[i]) == OP_GETUPVAL &&
           sequenceword(p, p->code[i])) ++i;
    if (i == pc) p->field_entry = cast_byte(pc + 1);
  }
  return valid;
}

/* Validate the entire suffix once. It must end at a VM instruction and
** cannot cross an open call, an oversized frame or an invalid operand.
** Short sequences stay in the VM unless a field may invoke __index
** immediately before a method call. */
void luaJ_lowersequences (Proto *p) {
  enum { MIN_SEQUENCE_CALLS = 4 };
  int valid = 0, later = 0;
  for (int pc = p->sizecode - 1; pc >= 0; --pc) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    if (!sequenceop(op)) {
      if (op == OP_GETFIELD && p->dispatch[pc].opcode == OP_GETFIELD &&
          fieldsequence(p, pc))
        p->dispatch[pc].opcode = LUA_NATIVE_FIELD;
      valid = 1;
      later = 0;
    }
    else if (!sequenceword(p, ins)) valid = 0;
    else if (valid && op == OP_CALL) {
      if (later >= MIN_SEQUENCE_CALLS - 1 && p->dispatch[pc].opcode == OP_CALL) {
        p->dispatch[pc].opcode = LUA_NATIVE_SEQUENCE;
        /* A paired MOVE would jump straight to the ordinary CALL. */
        if (pc && p->dispatch[pc - 1].opcode == LUA_PAIR_OP_MOVE_OP_CALL)
          p->dispatch[pc - 1].opcode = OP_MOVE;
      }
      ++later;
    }
  }
}

/* Lua registers are the live image at every side exit. The shared native
** call machinery publishes each C frame and reclaims the short ticket
** after it returns. A C call can move the stack, so never retain a slot
** address across it. */
l_sinline __attribute__((always_inline)) unsigned nativecallloop (
    LuaLoopFrame *frame, int counted, int sequence) {
  lua_State *L = frame->thread;
  LClosure *closure = frame->closure;
  Proto *p = closure->p;
  unsigned offset = counted && !sequence ? 1 : 0;
  if (frame->call->u.l.captures != 0 || L->policy != NULL ||
      luaTK_hasstops(L) || luaC_tracing(L)) return offset;
  while (L->poll_remaining > 1) {
    Instruction ins = frame->entry[offset];
    OpCode op = GET_OPCODE(ins);
    StkId base = frame->base, dst;
    unsigned words = 1;
    if (sequence && !sequenceop(op)) return offset;
    /* A jump has no A register. Leave control flow and due hooks to
    ** the ordinary VM without charging the instruction twice. */
    if (counted && (op == OP_JMP || gethookmask(L) != LUA_MASKCOUNT ||
                    ((!sequence || offset) && luaG_hookremaining(L) <= 1)))
      return offset;
    dst = base + GETARG_A(ins);
    /* Forwarding arguments mostly moves registers. Keep that operation
    ** out of the indirect dispatch for the rest of the body. */
    if (op == OP_MOVE) {
      setobjs2s(L, dst, base + GETARG_B(ins));
    }
    else switch (op) {
      case OP_LOADI:
        setivalue(s2v(dst), GETARG_sBx(ins));
        break;
      case OP_LOADF:
        setfltvalue(s2v(dst), cast_num(GETARG_sBx(ins)));
        break;
      case OP_LOADTRUE:
        setbtvalue(s2v(dst));
        break;
      case OP_LOADFALSE:
        setbfvalue(s2v(dst));
        break;
      case OP_LOADK:
        setobj2s(L, dst, p->k + GETARG_Bx(ins));
        break;
      case OP_GETUPVAL:
        if (!readcapture(L, closure, s2v(dst), GETARG_B(ins))) return offset;
        break;
#if LUA_PORTABLE_NATIVE_LOOPS
      case OP_GETTABUP:
        if (!readloopfield(frame, s2v(dst), GETARG_B(ins), p->k + GETARG_C(ins)))
          return offset;
        break;
      case OP_GETFIELD: {
        const TValue *receiver = s2v(base + GETARG_B(ins));
        const TValue *key = p->k + GETARG_C(ins);
        if (ttistable(receiver) &&
            readinlinehash(L, hvalue(receiver), tsvalue(key), s2v(dst))) break;
        if (frame->access == LUA_LOOP_GUARDED && !luaD_loopstorage(frame)) return offset;
        if (!getfield(L, s2v(dst), receiver, key)) return offset;
        break;
      }
      case OP_SELF:
        if (!luaJ_readloopmethod(L, dst, s2v(base + GETARG_B(ins)),
                                p->k + GETARG_C(ins))) return offset;
        break;
      case OP_CLOSURE:
        if (counted) return offset;
        if (!luaV_loopclosure(L, p->p[GETARG_Bx(ins)], dst)) return offset;
        break;
#endif
      case OP_CALL: {
        int completed;
        if (sequence && !checktag(s2v(dst), LUA_VLCF)) return offset;
        if (counted) completed = luaD_countedcall(frame, dst, offset);
        else {
          if (gethookmask(L)) return offset;
          if (GETARG_B(ins) != 0 && GETARG_C(ins) == 1)
            completed = luaD_tryloopcall(frame, dst, offset, NULL);
          else completed = luaD_tryloopresults(frame, dst, offset, NULL);
        }
        if (completed == 0) return offset;
        ++offset;  /* the helper charged the call */
        if (completed < 0 || (!counted && gethookmask(L)) ||
            frame->call->u.l.captures != 0)
          return offset;
        continue;
      }
      case OP_ADD: case OP_ADDI: case OP_SUB: case OP_MUL:
      case OP_ADDK: case OP_SUBK: case OP_MULK: {
        const TValue *left = s2v(base + GETARG_B(ins));
        lua_Integer a, b;
        if (!ttisinteger(left)) return offset;
        a = ivalue(left);
        if (op == OP_ADDI) b = GETARG_sC(ins);
        else {
          const TValue *right = op == OP_ADDK || op == OP_SUBK || op == OP_MULK
            ? p->k + GETARG_C(ins) : s2v(base + GETARG_C(ins));
          if (!ttisinteger(right)) return offset;
          b = ivalue(right);
        }
        setivalue(s2v(dst), (op == OP_MUL || op == OP_MULK) ? intop(*, a, b) :
          (op == OP_SUB || op == OP_SUBK) ? intop(-, a, b) : intop(+, a, b));
        words = 2;  /* skip the metamethod instruction */
        break;
      }
      case OP_FORLOOP: {
        lua_Unsigned count;
        if ((!counted && gethookmask(L)) || !ttisinteger(s2v(dst)) ||
            !ttisinteger(s2v(dst + 1)) || !ttisinteger(s2v(dst + 2))) return offset;
        count = l_castS2U(ivalue(s2v(dst)));
        if (counted) --L->hookcount;
        --L->poll_remaining;
        if (count == 0) return offset + 1;
        chgivalue(s2v(dst), l_castU2S(count - 1));
        chgivalue(s2v(dst + 2), intop(+, ivalue(s2v(dst + 2)), ivalue(s2v(dst + 1))));
        offset = 0;
        continue;
      }
      default: lua_assert(counted || sequence); return offset;
    }
    if (counted) --L->hookcount;
    --L->poll_remaining;
    offset += words;
  }
  return offset;
}

luaAT_entry(, unsigned, luaJ_runsequence,
            (lua_State *L, CallInfo *ci, const Instruction *entry, int mask),
            (L, ci, entry, mask)) {
  LuaLoopFrame frame = { .thread = L, .call = ci, .base = ci->func.p + 1,
                         .closure = ci_func(ci), .entry = entry,
                         .bounded = 1, .access = LUA_LOOP_REGISTERS };
  unsigned resume;
  ++L->poll_remaining;  /* the first CALL will charge its own poll */
  resume = nativecallloop(&frame, mask != 0, 1);
  if (resume == 0) --L->poll_remaining;  /* dispatch the original CALL */
  if (frame.detached != NULL) luaD_finishloopstack(&frame, resume);
  return resume;
}

/* The VM charged the first MOVE to the hook and refunded its poll
** on entry. Execute that word before checking the next hook boundary. */
luaAT_entry(, unsigned, luaJ_countloop, (LuaLoopFrame *frame), (frame)) {
  lua_State *L = frame->thread;
  Instruction i = *frame->entry;
  --L->poll_remaining;
  setobjs2s(L, frame->base + GETARG_A(i), frame->base + GETARG_B(i));
  return nativecallloop(frame, 1, 0);
}

#if LUA_PORTABLE_NATIVE_LOOPS
luaAT_entry(, unsigned, luaJ_nativecallloop, (LuaLoopFrame *frame), (frame)) {
  return nativecallloop(frame, 0, 0);
}
#endif
#endif

#if LUA_PORTABLE_INTEGER_LOOPS
/* Run a verified, forward-only read body with a single poll reservation per
** iteration. All results go directly to the real Lua registers. A failed
** guard leaves the current instruction uncharged, so a change of receiver,
** metamethod, numeric type or branch into a call resumes at that instruction. */
unsigned luaJ_readloop (LuaLoopFrame *frame) {
  static const void *const handlers[NUM_OPCODES] = {
    [OP_MOVE] = &&move, [OP_LOADI] = &&loadi, [OP_LOADK] = &&loadk,
    [OP_LOADTRUE] = &&loadtrue, [OP_LOADFALSE] = &&loadfalse,
    [OP_LFALSESKIP] = &&falseskip, [OP_CALL] = &&assertion,
    [OP_GETUPVAL] = &&capture, [OP_GETTABUP] = &&tabup, [OP_GETFIELD] = &&field,
    [OP_GETTABLE] = &&indexed, [OP_GETI] = &&indexed,
    [OP_ADD] = &&add, [OP_SUB] = &&sub, [OP_MUL] = &&mul,
    [OP_ADDI] = &&addi, [OP_ADDK] = &&addk, [OP_SUBK] = &&subk,
    [OP_MULK] = &&mulk, [OP_BAND] = &&band, [OP_BANDK] = &&bandk,
    [OP_BOR] = &&bor, [OP_BORK] = &&bork, [OP_BXOR] = &&bxor,
    [OP_BXORK] = &&bxork, [OP_IDIV] = &&idiv, [OP_IDIVK] = &&idivk,
    [OP_MODK] = &&modk, [OP_EQI] = &&eqi, [OP_TEST] = &&test,
    [OP_LTI] = &&lti, [OP_LEI] = &&lei, [OP_GTI] = &&gti, [OP_GEI] = &&gei,
    [OP_LT] = &&lt, [OP_LE] = &&le, [OP_EQ] = &&eq,
    [OP_JMP] = &&jump, [OP_FORLOOP] = &&backedge
  };
  lua_State *L = frame->thread;
  LClosure *closure = frame->closure;
  const Proto *p = closure->p;
  StkId base = frame->base;
  const Instruction *pc = frame->entry;
  unsigned words = luaJ_loopat(p, cast_int(pc - p->code))->words;
  StkId loop = base + GETARG_A(pc[words - 1]);
  unsigned remaining = L->poll_remaining;
  LuaScanCache hints = {0};
  LuaScanKeys keys = {0};
  const TValue *divisor;
  int condition;
  Instruction ins;
  if (frame->call->u.l.captures || L->policy || luaTK_hasstops(L) ||
      !ttisinteger(s2v(loop)) || !ttisinteger(s2v(loop + 2))) return 0;
#if LUA_PORTABLE_FLOAT_PLAN
  if (l_unlikely(luaD_nativeposition() <= luaD_nativelimit(luaX_context(L))))
    return 0;
#endif

#define READ_DISPATCH() { const void *handler; ins = *pc; \
    handler = handlers[GET_OPCODE(ins)]; if (!handler) goto leave; goto *handler; }
#define NEXT(n) { --remaining; pc += (n); READ_DISPATCH(); }
#define RA s2v(base + GETARG_A(ins))
#define RB s2v(base + GETARG_B(ins))
#define RC s2v(base + GETARG_C(ins))
#define KC (p->k + GETARG_C(ins))
 again:
  if (remaining <= words || gethookmask(L) || luaC_tracing(L)) goto leave;
  READ_DISPATCH();
 move:
  setobj(L, RA, RB);
  NEXT(1);
 loadi:
  setivalue(RA, GETARG_sBx(ins));
  NEXT(1);
 loadk:
  setobj(L, RA, p->k + GETARG_Bx(ins));
  NEXT(1);
 loadtrue:
  setbtvalue(RA);
  NEXT(1);
 loadfalse:
  setbfvalue(RA);
  NEXT(1);
 falseskip:
  setbfvalue(RA);
  NEXT(2);
 assertion:
  if (GETARG_B(ins) != 2 || GETARG_C(ins) != 1 || gethookmask(L) ||
      !checkedassert(base + GETARG_A(ins))) goto leave;
  NEXT(1);
 capture:
  if (!readcapture(L, closure, RA, GETARG_B(ins))) goto leave;
  NEXT(1);
 tabup: {
  unsigned site = captureslot(&keys, ins);
  if (site < LUA_SCAN_CAPTURES) {
    if (!scanbinding(L, closure, RA, ins, &hints.captures[site])) goto leave;
  }
  else if (!readcapturedfield(L, closure, RA, ins)) goto leave;
  NEXT(1);
 }
 field: {
  unsigned site = scanslot(keys.fields, LUA_SCAN_FIELDS, GETARG_C(ins));
  if (site < LUA_SCAN_FIELDS) {
    if (!scanfield(L, RA, RB, KC, &hints.fields[site])) goto leave;
  }
  else if (!getfield(L, RA, RB, KC)) goto leave;
  NEXT(1);
 }
 indexed: {
  if (GET_OPCODE(ins) == OP_GETI) {
    TValue key;
    setivalue(&key, GETARG_C(ins));
    if (!scanindex(L, RA, RB, &key, &hints.dense)) goto leave;
  }
  else if (dependentindex(ins, pc[1])) {
    unsigned completed = luaJ_scanpair(L, RA, RB, RC, s2v(base + GETARG_A(pc[1])),
                                       s2v(base + GETARG_B(pc[1])));
    remaining -= completed;
    pc += completed;
    if (completed != 2) goto leave;
    READ_DISPATCH();
  }
  else if (!scanindex(L, RA, RB, RC, &hints.dense)) goto leave;
  NEXT(1);
 }
 addi:
  if (!ttisinteger(RB)) goto leave;
  setivalue(RA, intop(+, ivalue(RB), GETARG_sC(ins)));
  NEXT(2);
#define INTEGER(label,op,right) \
 label: \
  if (!ttisinteger(RB) || !ttisinteger(right)) goto leave; \
  setivalue(RA, intop(op, ivalue(RB), ivalue(right))); \
  NEXT(2)
  INTEGER(add,+,RC);
  INTEGER(addk,+,KC);
  INTEGER(sub,-,RC);
  INTEGER(subk,-,KC);
  INTEGER(mul,*,RC);
  INTEGER(mulk,*,KC);
  INTEGER(band,&,RC);
  INTEGER(bandk,&,KC);
  INTEGER(bor,|,RC);
  INTEGER(bork,|,KC);
  INTEGER(bxor,^,RC);
  INTEGER(bxork,^,KC);
#undef INTEGER
 modk:
  if (!ttisinteger(RB)) goto leave;
  setivalue(RA, luaV_mod(L, ivalue(RB), ivalue(KC)));
  NEXT(2);
 idivk:
  divisor = KC;
  goto divide;
 idiv:
  divisor = RC;
 divide:
  if (!ttisinteger(RB) || !ttisinteger(divisor) || ivalue(divisor) == 0)
    goto leave;
  setivalue(RA, luaV_idiv(L, ivalue(RB), ivalue(divisor)));
  NEXT(2);
#define COMPARE(label,op) \
 label: \
  if (!ttisinteger(RA) || !ttisinteger(RB)) goto leave; \
  condition = ivalue(RA) op ivalue(RB); \
  goto conditional
  COMPARE(lt,<);
  COMPARE(le,<=);
#undef COMPARE
 eq:
  condition = comparevalues(RA, RB);
  if (condition < 0) goto leave;
  goto conditional;
#define IMMEDIATE(label,op) label: \
  if (!ttisinteger(RA)) goto leave; \
  condition = ivalue(RA) op GETARG_sB(ins); \
  goto conditional
  IMMEDIATE(eqi,==);
  IMMEDIATE(lti,<);
  IMMEDIATE(lei,<=);
  IMMEDIATE(gti,>);
  IMMEDIATE(gei,>=);
#undef IMMEDIATE
 test:
  condition = !l_isfalse(RA);
 conditional:
  if (condition == GETARG_k(ins)) NEXT(2 + GETARG_sJ(pc[1]));
  NEXT(2);
 jump:
  NEXT(1 + GETARG_sJ(ins));
 backedge:
  --remaining;
  if (ivalue(s2v(loop)) == 0) {
    ++pc;
    goto leave;
  }
  chgivalue(s2v(loop), intop(-, ivalue(s2v(loop)), 1));
  chgivalue(s2v(loop + 2), intop(+, ivalue(s2v(loop + 2)), ivalue(s2v(loop + 1))));
  pc = frame->entry;
  goto again;
 leave:
  L->poll_remaining = remaining;
  return cast_uint(pc - frame->entry);
#undef RA
#undef RB
#undef RC
#undef KC
#undef NEXT
#undef READ_DISPATCH
}
#endif

enum { PORTABLE_REGISTERS = 32, PORTABLE_LOOP_OPS = 8, PORTABLE_LOOP_BATCH = 128 };
_Static_assert(PORTABLE_LOOP_OPS <= LUA_MINSTACK,
               "bounded yields must fit the wrapper's reserved space");

typedef struct NumericLoopOp {
  OpCode code;
  unsigned dst, left, right;
  TValue constant;
} NumericLoopOp;

typedef struct NumericLoop {
  uint32_t live, writes;
  unsigned uses_index;
  unsigned count;
  NumericLoopOp ops[PORTABLE_LOOP_OPS];
} NumericLoop;

#if LUA_PORTABLE_FLOAT_PLAN
/* A recurrence must be a final update of one accumulator. Its intermediate
** value cannot be observed by any of the independent operations. */
static int floatloopindependent (const NumericLoop *plan) {
  uint32_t carried = plan->live & plan->writes;
  const NumericLoopOp *last;
  unsigned i;
  if (carried == 0) return 1;
  last = &plan->ops[plan->count - 1];
  if (carried != (UINT32_C(1) << last->dst) || last->left != last->dst ||
      last->right == last->dst ||
      (last->code != OP_ADD && last->code != OP_SUB && last->code != OP_MUL))
    return 0;
  for (i = 0; i + 1 < plan->count; i++) {
    const NumericLoopOp *op = &plan->ops[i];
    if (op->dst == last->dst || op->right == last->dst ||
        (op->code != OP_LOADI && op->left == last->dst))
      return 0;
  }
  return 1;
}
#endif

/* Once the live inputs have the expected tags, every write has that tag.
** The integer induction variable is read-only. In a floating-point body it
** can take part in arithmetic with a float, but can't be copied or used in
** integer-only arithmetic, which would need an integer output slot. */
static unsigned loopplan (const Proto *p, const Instruction *body,
                           const Instruction *end, unsigned index,
                           uint32_t hidden, NumericLoop *plan, int counted) {
  uint32_t indexbit;
  unsigned flags = LUA_PORTABLE_FLOAT_LOOPS ? LUA_LOOP_NUMERIC : LUA_LOOP_INTEGERS;
  if (p->maxstacksize > PORTABLE_REGISTERS) return 0;
  indexbit = UINT32_C(1) << index;
  plan->count = plan->live = plan->writes = plan->uses_index = 0;
  while (body < end && plan->count < PORTABLE_LOOP_OPS) {
    Instruction ins = *body++;
    OpCode code = GET_OPCODE(ins);
    unsigned dst = GETARG_A(ins), left = getarg(ins, POS_B, SIZE_B);
    unsigned right = PORTABLE_REGISTERS;
    uint32_t uses = 0;
    TValue constant;
    setivalue(&constant, 0);
    switch (code) {
      case OP_LOADI:
        setivalue(&constant, GETARG_sBx(ins));
        flags &= LUA_LOOP_INTEGERS;
        break;
      case OP_LOADF:
        setfltvalue(&constant, cast_num(GETARG_sBx(ins)));
        flags &= LUA_LOOP_FLOATS;
        code = OP_LOADI;
        break;
      case OP_LOADK: {
        const TValue *value = p->k + GETARG_Bx(ins);
        if (!ttisnumber(value)) return 0;
        constant = *value;
        flags &= ttisinteger(value) ? LUA_LOOP_INTEGERS : LUA_LOOP_FLOATS;
        code = OP_LOADI;
        break;
      }
      case OP_MOVE:
        uses = UINT32_C(1) << left;
        if (left == index) flags &= LUA_LOOP_INTEGERS;
        break;
      case OP_ADDI:
        setivalue(&constant, GETARG_sC(ins));
        uses = UINT32_C(1) << left;
        if (left == index) flags &= LUA_LOOP_INTEGERS;
        code = OP_ADD;
        body++;  /* skip the metamethod instruction */
        break;
      case OP_MODK: case OP_IDIVK:
        /* Counted for loops have passed the loop verifier, including
        ** its positive integer divisor check. No error or fallback can
        ** occur with uncommitted registers. */
        if (!counted) return 0;
        constant = p->k[GETARG_C(ins)];
        lua_assert(ttisinteger(&constant) && ivalue(&constant) > 0);
        uses = UINT32_C(1) << left;
        flags &= LUA_LOOP_INTEGERS;
        body++;
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK: {
        const TValue *value = p->k + GETARG_C(ins);
        constant = *value;
        if (ttisfloat(value)) flags &= LUA_LOOP_FLOATS;
        else if (left == index) flags &= LUA_LOOP_INTEGERS;
        uses = UINT32_C(1) << left;
        code = code == OP_ADDK ? OP_ADD : code == OP_SUBK ? OP_SUB : OP_MUL;
        body++;
        break;
      }
      case OP_ADD: case OP_SUB: case OP_MUL:
        right = GETARG_C(ins);
        uses = (UINT32_C(1) << left) | (UINT32_C(1) << right);
        if (left == index && right == index) flags &= LUA_LOOP_INTEGERS;
        body++;
        break;
      default: return 0;
    }
    if (flags == 0 || ((uses | (UINT32_C(1) << dst)) & hidden)) return 0;
    plan->live |= uses & ~plan->writes & ~indexbit;
    plan->uses_index |= (uses & indexbit) != 0;
    plan->writes |= UINT32_C(1) << dst;
    plan->ops[plan->count++] = (NumericLoopOp){code, dst, left, right, constant};
  }
  return body == end && plan->count != 0 ? flags : 0;
}

#if LUA_PORTABLE_NUMERIC_LOOPS
static unsigned numericloopplan (const Proto *p, const Instruction *body,
                                 unsigned words, NumericLoop *plan) {
  const Instruction *end = body + words - 1;
  unsigned control = GETARG_A(*end), flags;
  if (control + 2 >= PORTABLE_REGISTERS) return 0;
  flags = loopplan(p, body, end, control + 2, UINT32_C(3) << control, plan, 0);
#if LUA_PORTABLE_FLOAT_PLAN
  /* Only tile proven float bodies with independent lanes. Integer batches
  ** execute in order and validate all live inputs before writing registers. */
  if (flags != LUA_LOOP_FLOATS || !floatloopindependent(plan))
    flags &= LUA_LOOP_INTEGERS;
#endif
  return flags;
}

unsigned luaJ_numericloopflags (const Proto *p, const Instruction *body,
                                 unsigned words) {
  NumericLoop plan;
  return numericloopplan(p, body, words, &plan);
}
#endif

#if defined(__arm__)
l_sinline __attribute__((always_inline))
#else
static
#endif
unsigned runintegerbatch (
    const NumericLoop *plan, StkId base, unsigned count, unsigned induction,
    lua_Unsigned index, lua_Unsigned step, lua_State *counted) {
  lua_Unsigned registers[PORTABLE_REGISTERS];
  unsigned i, j;
  uint32_t slots;
  for (slots = plan->live; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    const TValue *value = s2v(base + reg);
    if (!ttisinteger(value)) return 0;
    registers[reg] = l_castS2U(ivalue(value));
  }
  /* The unboxed registers are stack-local. Commit every written slot before
  ** the next poll can inspect roots, run a hook, or move the stack. */
  for (i = 0; i < count; i++, index += step) {
    if (counted && (gethookmask(counted) != LUA_MASKCOUNT ||
        __atomic_load_n(&counted->hook_reset, __ATOMIC_ACQUIRE))) break;
    registers[induction] = index;
    for (j = 0; j < plan->count; j++) {
      const NumericLoopOp *op = &plan->ops[j];
      lua_Unsigned right = op->right == PORTABLE_REGISTERS
                         ? l_castS2U(ivalue(&op->constant)) : registers[op->right];
      lua_Unsigned value;
      switch (op->code) {
        case OP_LOADI: value = right; break;
        case OP_MOVE: value = registers[op->left]; break;
        case OP_ADD: value = registers[op->left] + right; break;
        case OP_SUB: value = registers[op->left] - right; break;
        case OP_MODK:
          value = l_castS2U(luaV_mod(counted, l_castU2S(registers[op->left]),
                                     l_castU2S(right)));
          break;
        case OP_IDIVK:
          value = l_castS2U(luaV_idiv(counted, l_castU2S(registers[op->left]),
                                      l_castU2S(right)));
          break;
        default: value = registers[op->left] * right; break;
      }
      registers[op->dst] = value;
    }
  }
  if (i == 0) return 0;
  for (slots = plan->writes; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    setivalue(s2v(base + reg), l_castU2S(registers[reg]));
  }
  return i;
}

#if !defined(HARDSTACKTESTS)
/* The first fetch has spent one tick from each budget. Commit only
** whole iterations, leaving the next poll or count event to the VM. */
const Instruction *luaJ_countnumeric (lua_State *L, const Proto *p,
    StkId base, const Instruction *body, unsigned words) {
  const Instruction *edge = body + words - 1;
  unsigned control = GETARG_A(*edge);
  StkId loop = base + control;
  NumericLoop plan;
  lua_Unsigned remaining, index, step;
  unsigned cost, count, budget = L->poll_remaining;
  if (p->maxstacksize > PORTABLE_REGISTERS || L->policy || luaTK_hasstops(L) ||
      !ttisinteger(s2v(loop)) || !ttisinteger(s2v(loop + 1)) ||
      !ttisinteger(s2v(loop + 2)) ||
      !(loopplan(p, body, edge, control + 2, UINT32_C(3) << control,
                 &plan, 1) & LUA_LOOP_INTEGERS)) return NULL;
  if (L->hookcount < budget) budget = L->hookcount;
  cost = plan.count + 1;  /* FORLOOP counts, skipped metamethods do not */
  count = budget / cost;
  if (count > PORTABLE_LOOP_BATCH) count = PORTABLE_LOOP_BATCH;
  remaining = l_castS2U(ivalue(s2v(loop)));
  if (remaining < count) count = cast_uint(remaining) + 1;
  if (count < 4) return NULL;
  index = l_castS2U(ivalue(s2v(loop + 2)));
  step = l_castS2U(ivalue(s2v(loop + 1)));
  count = runintegerbatch(&plan, base, count, control + 2, index, step, L);
  if (!count) return NULL;
  L->poll_remaining -= count * cost - 1;
  L->hookcount -= count * cost - 1;
  if (remaining < count) {
    chgivalue(s2v(loop), 0);
    chgivalue(s2v(loop + 2), l_castU2S(index + step * (count - 1)));
    return edge + 1;
  }
  chgivalue(s2v(loop), l_castU2S(remaining - count));
  chgivalue(s2v(loop + 2), l_castU2S(index + step * count));
  return body;
}
#endif

#if LUA_PORTABLE_NUMERIC_LOOPS
#if LUA_PORTABLE_FLOAT_LOOPS
#if LUA_PORTABLE_FLOAT_PLAN
enum { FLOAT_TILE = 16 };

typedef struct FloatOperand {
  const lua_Number *data;
  unsigned stride;
} FloatOperand;

typedef struct FloatOperation {
  OpCode code;
  FloatOperand left, right;
} FloatOperation;

static void floatcolumn (lua_Number *restrict out, const FloatOperation *op,
                           unsigned lanes) {
  const lua_Number *a = op->left.data, *b = op->right.data;
  unsigned as = op->left.stride, bs = op->right.stride;
  unsigned i;
  switch (op->code) {
    case OP_LOADI: case OP_MOVE:
      for (i = 0; i < lanes; i++) out[i] = a[i * as];
      break;
    case OP_ADD:
      for (i = 0; i < lanes; i++) out[i] = luai_numadd(NULL, a[i * as], b[i * bs]);
      break;
    case OP_SUB:
      for (i = 0; i < lanes; i++) out[i] = luai_numsub(NULL, a[i * as], b[i * bs]);
      break;
    default:
      for (i = 0; i < lanes; i++) out[i] = luai_nummul(NULL, a[i * as], b[i * bs]);
      break;
  }
}

static lua_Number floatreduce (lua_Number value, const FloatOperation *op,
                                unsigned lanes) {
  const lua_Number *data = op->right.data;
  unsigned stride = op->right.stride, i;
  switch (op->code) {
    case OP_ADD:
      for (i = 0; i < lanes; i++) value = luai_numadd(NULL, value, data[i * stride]);
      break;
    case OP_SUB:
      for (i = 0; i < lanes; i++) value = luai_numsub(NULL, value, data[i * stride]);
      break;
    default:
      for (i = 0; i < lanes; i++) value = luai_nummul(NULL, value, data[i * stride]);
      break;
  }
  return value;
}

/* Each destination has a separate column. Independent instructions can run
** across the tile, and a final reduction consumes its lanes in Lua order. */
static void floattiles (const NumericLoop *plan, lua_Number *registers,
    const lua_Number *constants, unsigned count, unsigned induction,
    lua_Unsigned index, lua_Unsigned step) {
  lua_Number columns[PORTABLE_LOOP_OPS + 1][FLOAT_TILE];
  FloatOperand operands[PORTABLE_REGISTERS];
  FloatOperation operations[PORTABLE_LOOP_OPS];
  unsigned carried = (plan->live & plan->writes) != 0;
  unsigned independent = plan->count - carried;
  unsigned i, extent;
  uint32_t slots;
  for (i = 0; i < PORTABLE_REGISTERS; i++)
    operands[i] = (FloatOperand){&registers[i], 0};
  operands[induction] = (FloatOperand){columns[PORTABLE_LOOP_OPS], 1};
  for (i = 0; i < plan->count; i++) {
    const NumericLoopOp *op = &plan->ops[i];
    FloatOperand right = op->right == PORTABLE_REGISTERS
      ? (FloatOperand){&constants[i], 0} : operands[op->right];
    operations[i] = (FloatOperation){
      op->code, op->code == OP_LOADI ? right : operands[op->left], right
    };
    if (i < independent) operands[op->dst] = (FloatOperand){columns[i], 1};
  }
  do {
    extent = count < FLOAT_TILE ? count : FLOAT_TILE;
    if (plan->uses_index) {
      for (i = 0; i < extent; i++, index += step)
        columns[PORTABLE_LOOP_OPS][i] = cast_num(l_castU2S(index));
    }
    for (i = 0; i < independent; i++) floatcolumn(columns[i], &operations[i], extent);
    if (carried) {
      unsigned reg = plan->ops[independent].dst;
      registers[reg] = floatreduce(registers[reg], &operations[independent], extent);
    }
    count -= extent;
  } while (count != 0);
  for (slots = plan->writes; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    registers[reg] = operands[reg].data[(extent - 1) * operands[reg].stride];
  }
}
#endif

static int runfloatbatch (const NumericLoop *plan, StkId base, unsigned count,
                          unsigned induction, lua_Unsigned index,
                          lua_Unsigned step) {
  lua_Number registers[PORTABLE_REGISTERS], constants[PORTABLE_LOOP_OPS];
#if defined(__arm__)
  /* ARM's VFP converts a signed word directly. A monotonic integer loop
  ** stays in that range when both endpoints do. */
  lua_Integer first = l_castU2S(index), last = l_castU2S(index + step * (count - 1));
  int narrow = first >= INT32_MIN && first <= INT32_MAX &&
               last >= INT32_MIN && last <= INT32_MAX;
#endif
  unsigned j;
#if !LUA_PORTABLE_FLOAT_PLAN
  unsigned i;
#endif
  uint32_t slots;
  for (slots = plan->live; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    const TValue *value = s2v(base + reg);
    if (!ttisfloat(value)) return 0;
    registers[reg] = fltvalue(value);
  }
  for (j = 0; j < plan->count; j++) {
    const TValue *value = &plan->ops[j].constant;
    constants[j] = ttisfloat(value) ? fltvalue(value) : cast_num(ivalue(value));
  }
#if LUA_PORTABLE_FLOAT_PLAN
  floattiles(plan, registers, constants, count, induction, index, step);
#else
  for (i = 0; i < count; i++, index += step) {
    if (plan->uses_index) {
#if defined(__arm__)
      registers[induction] = narrow ? cast_num(cast(int32_t, l_castU2S(index)))
                                    : cast_num(l_castU2S(index));
#else
      registers[induction] = cast_num(l_castU2S(index));
#endif
    }
    for (j = 0; j < plan->count; j++) {
      const NumericLoopOp *op = &plan->ops[j];
      lua_Number right = op->right == PORTABLE_REGISTERS
                       ? constants[j] : registers[op->right];
      lua_Number value;
      switch (op->code) {
        case OP_LOADI: value = right; break;
        case OP_MOVE: value = registers[op->left]; break;
        case OP_ADD: value = luai_numadd(NULL, registers[op->left], right); break;
        case OP_SUB: value = luai_numsub(NULL, registers[op->left], right); break;
        default: value = luai_nummul(NULL, registers[op->left], right); break;
      }
      registers[op->dst] = value;
    }
  }
#endif
  for (slots = plan->writes; slots != 0; slots &= slots - 1) {
    unsigned reg = __builtin_ctz(slots);
    setfltvalue(s2v(base + reg), registers[reg]);
  }
  return 1;
}
#endif

unsigned luaJ_numericloop (LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  const Proto *p = frame->closure->p;
  const LuaLoopSite *site = luaJ_loopat(p, cast_int(frame->entry - p->code));
  unsigned control = GETARG_A(frame->entry[site->words - 1]);
  StkId base = frame->base, loop = base + control;
  lua_Unsigned remaining, step, index;
  unsigned count, flags;
#if LUA_PORTABLE_FLOAT_PLAN
  const NumericLoop *plan = site->allocation;
#else
  NumericLoop localplan;
  const NumericLoop *plan = &localplan;
#endif
  if (frame->call->u.l.captures != 0 || L->policy != NULL ||
      luaTK_hasstops(L) || !ttisinteger(s2v(loop)) ||
      !ttisinteger(s2v(loop + 2))) return 0;
#if LUA_PORTABLE_FLOAT_PLAN
  if (l_unlikely(luaD_nativeposition() <= luaD_nativelimit(luaX_context(L))))
    return 0;
  flags = site->flags;
#else
  flags = numericloopplan(p, frame->entry, site->words, &localplan);
  if (flags == 0) return 0;
#endif
  remaining = l_castS2U(ivalue(s2v(loop)));
  step = l_castS2U(ivalue(s2v(loop + 1)));
  index = l_castS2U(ivalue(s2v(loop + 2)));
  count = (L->poll_remaining - 1) / (plan->count + 1);
  if (count > PORTABLE_LOOP_BATCH) count = PORTABLE_LOOP_BATCH;
  if (remaining < count) count = cast_uint(remaining) + 1;
  if (count < 4) return 0;
  if (!(flags & LUA_LOOP_INTEGERS) ||
      !runintegerbatch(plan, base, count, control + 2, index, step, NULL)) {
#if LUA_PORTABLE_FLOAT_LOOPS
    if (!(flags & LUA_LOOP_FLOATS) ||
        !runfloatbatch(plan, base, count, control + 2, index, step)) return 0;
#else
    return 0;
#endif
  }
  index += step * count;
  L->poll_remaining -= count * (plan->count + 1);
  if (remaining < count) {
    chgivalue(s2v(loop), 0);
    chgivalue(s2v(loop + 2), l_castU2S(index - step));
    return site->words;
  }
  chgivalue(s2v(loop), l_castU2S(remaining - count));
  chgivalue(s2v(loop + 2), l_castU2S(index));
  return 0;
}

#if LUA_PORTABLE_FLOAT_PLAN
/* Build once before publication of a portable fallback entry. */
int luaJ_bindnumeric (lua_State *L, Proto *p, LuaLoopSite *site) {
  NumericLoop plan = {0};
  NumericLoop *allocation;
  if (numericloopplan(p, p->code + site->pc, site->words, &plan) != site->flags)
    return 0;
  allocation = luaM_tryalloc(L, sizeof(plan));
  if (allocation == NULL) return 0;
  *allocation = plan;
  site->allocation = allocation;
  site->allocsize = sizeof(plan);
  __atomic_fetch_add(&p->loopbytes, sizeof(plan), __ATOMIC_RELAXED);
  return 1;
}
#endif
#endif

#if defined(__arm__)
/* A literal without aliases can forward an array element from its source
** register. A write to that register invalidates subsequent forwarding. */
static unsigned literalplan (const Proto *p, const Instruction *body,
                              unsigned words, NumericLoop *plan) {
  Instruction scalar[LUA_LOOP_MAX_WORDS], *out = scalar;
  const Instruction *end = body + words - 1, *at = body + 2;
  unsigned control = GETARG_A(*end), row = GETARG_A(*body);
  unsigned length = 0, reads = 0, cost = 2;  /* NEWTABLE and FORLOOP */
  uint32_t written = 0, elements = 0;
  if (p->maxstacksize > PORTABLE_REGISTERS || row <= control + 2) return 0;
  while (at < end) {
    Instruction ins = *at++;
    unsigned dst = GETARG_A(ins);
    Instruction fallback = 0;
    ++cost;
    switch (GET_OPCODE(ins)) {
      case OP_SETFIELD:
        if (dst != row || length != 0 || !TESTARG_k(ins)) return 0;
        continue;
      case OP_SETLIST:
        if (dst != row || length != 0) return 0;
        length = GETARG_vB(ins);
        elements = luaJ_registermask(length) << (row + 1);
        if ((elements & written) != elements) return 0;
        continue;
      case OP_GETI: {
        unsigned key = GETARG_C(ins), source = row + key;
        if (GETARG_B(ins) != row || key == 0 || key > length ||
            !(elements & (UINT32_C(1) << source))) return 0;
        ins = CREATE_ABCk(OP_MOVE, dst, source, 0, 0);
        ++reads;
        break;
      }
      case OP_MOVE: case OP_LOADI: case OP_LOADK:
        break;
      case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADDI:
      case OP_ADDK: case OP_SUBK: case OP_MULK:
        fallback = *at++;  /* the loop verifier checked the side exit */
        break;
      default:
        return 0;
    }
    *out++ = ins;
    if (fallback != 0) *out++ = fallback;
    written |= UINT32_C(1) << dst;
    elements &= ~(UINT32_C(1) << dst);
  }
  if (reads == 0 || !(loopplan(p, scalar, out, control + 2,
                     (UINT32_C(3) << control) | (UINT32_C(1) << row),
                     plan, 0) & LUA_LOOP_INTEGERS)) return 0;
  return cost;
}

int luaJ_literalloopvalid (const Proto *p, const Instruction *body,
                           unsigned words) {
  NumericLoop plan;
  return literalplan(p, body, words, &plan) != 0;
}

unsigned luaJ_literalloop (LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  const Proto *p = frame->closure->p;
  const LuaLoopSite *site = luaJ_loopat(p, cast_int(frame->entry - p->code));
  unsigned control = GETARG_A(frame->entry[site->words - 1]);
  StkId base = frame->base, loop = base + control;
  lua_Unsigned remaining, step, index;
  unsigned cost, count;
  NumericLoop plan;
  if (frame->call->u.l.captures != 0 || L->policy != NULL || luaTK_hasstops(L) ||
      !ttisinteger(s2v(loop)) || !ttisinteger(s2v(loop + 2))) return 0;
  cost = literalplan(p, frame->entry, site->words, &plan);
  lua_assert(cost != 0);
  if (cost == 0 || L->poll_remaining <= cost) return 0;
  /* The following ordinary iteration constructs the actual live table
  ** before control leaves the loop or a hook can observe the literal. */
  count = (L->poll_remaining - 1) / cost - 1;
  if (count > PORTABLE_LOOP_BATCH) count = PORTABLE_LOOP_BATCH;
  remaining = l_castS2U(ivalue(s2v(loop)));
  if (remaining < count) count = cast_uint(remaining);
  if (count < 4) return 0;
  step = l_castS2U(ivalue(s2v(loop + 1)));
  index = l_castS2U(ivalue(s2v(loop + 2)));
  if (!runintegerbatch(&plan, base, count, control + 2, index, step, NULL)) return 0;
  L->poll_remaining -= count * cost;
  chgivalue(s2v(loop), l_castU2S(remaining - count));
  chgivalue(s2v(loop + 2), l_castU2S(index + step * count));
  return 0;
}
#endif

/* The loop reads its callee from outside the body. The argument builder
** may use the numeric registers, but cannot overwrite the callee source
** or read the function's scratch slot. */
static int captureloopplan (const Proto *p, const Instruction *body,
                            unsigned words, NumericLoop *plan) {
  const Instruction *edge = body + words - 1, *call = edge - 1;
  unsigned control = GETARG_A(*edge), function = GETARG_A(*call);
  unsigned source = GETARG_B(*body);
  uint32_t hidden;
  if (words < 3 || p->maxstacksize > PORTABLE_REGISTERS ||
      GET_OPCODE(*call) != OP_CALL || GETARG_C(*call) != 1 ||
      GETARG_B(*call) == 0 || function <= control + 2 ||
      cast_uint(GETARG_A(*body)) != function || source >= control) return 0;
  hidden = (UINT32_C(3) << control) | (UINT32_C(1) << function) |
           (UINT32_C(1) << source);
  if (body + 1 == call) {
    plan->count = plan->live = plan->writes = plan->uses_index = 0;
    return 1;
  }
  return (loopplan(p, body + 1, call, control + 2, hidden, plan, 0) &
          LUA_LOOP_INTEGERS) != 0 && plan->count < PORTABLE_LOOP_OPS;
}

int luaJ_captureloopvalid (const Proto *p, const Instruction *body,
                           unsigned words) {
  NumericLoop plan;
  return captureloopplan(p, body, words, &plan);
}

/* Inline a verified integer closure against a single private, open
** capture. No operation in the batch can publish or rebind either object.
** Subsequent polls and the ordinary call see the committed register. */
int luaJ_trycaptureloop (lua_State *L, const Proto *p, StkId base,
                          const Instruction *body, unsigned words) {
  const Proto *callee;
  const Instruction *call;
  unsigned control = GETARG_A(body[words - 1]), function = GETARG_A(*body);
  StkId loop = base + control, slot;
  const TValue *source = s2v(base + GETARG_B(*body));
  LClosure *closure;
  UpVal *cell;
  Instruction add;
  lua_Unsigned remaining, step, index;
  unsigned reg, right, cost, count;
  uint32_t bit;
  NumericLoop plan;
  NumericLoopOp *op;
  if (L->policy != NULL || luaTK_hasstops(L) || luaC_tracing(L) ||
      !ttisinteger(s2v(loop)) || !ttisinteger(s2v(loop + 1)) ||
      !ttisinteger(s2v(loop + 2)) || !ttisLclosure(source)) return 0;
  closure = clLvalue(source);
  callee = closure->p;
  if (callee->nativecall == NULL ||
      !(callee->nativecall->flags & LUA_CALL_CAPTURE_ADD) ||
      !luaA_local(L, obj2gco(closure))) return 0;
  call = body + words - 2;
  if (GETARG_B(*call) <= callee->numparams) return 0;
  cell = luaF_capturecell(closure, GETARG_B(callee->code[0]));
  if (!luaF_localupval(L, cell) || !upisopen(cell) || cell->owner != L)
    return 0;
  slot = uplevel(cell);
  if (slot < base || slot >= loop || slot == base + GETARG_B(*body) ||
      (L->openupval != NULL && uplevel(L->openupval) >= base + function))
    return 0;
  reg = cast_uint(slot - base);
  bit = UINT32_C(1) << reg;
  if (!captureloopplan(p, body, words, &plan) ||
      ((plan.live | plan.writes) & bit)) return 0;
  cost = plan.count + 7;  /* call, four leaf ops, callee move, back edge */
  /* Leave a final iteration to materialize the ordinary scratch state.
  ** Its first move was already charged. The next fetch must still have
  ** a positive counter to decrement, even at an exact batch boundary. */
  remaining = l_castS2U(ivalue(s2v(loop)));
  count = (L->poll_remaining - 1) / cost;
  if (count > PORTABLE_LOOP_BATCH) count = PORTABLE_LOOP_BATCH;
  if (remaining < count) count = cast_uint(remaining);
  if (count < 4) return 0;
  op = &plan.ops[plan.count++];
  add = callee->code[1];
  right = PORTABLE_REGISTERS;
  if (GET_OPCODE(add) == OP_ADD) {
    int target = GETARG_A(callee->code[0]);
    int input = GETARG_B(add) == target ? GETARG_C(add) : GETARG_B(add);
    right = input == target ? reg : function + 1 + input;
    plan.live |= (UINT32_C(1) << right) & ~plan.writes;
  }
  *op = (NumericLoopOp){ .code = OP_ADD, .dst = reg, .left = reg, .right = right };
  setivalue(&op->constant, GETARG_sC(add));
  plan.live |= bit;
  plan.writes |= bit;
  step = l_castS2U(ivalue(s2v(loop + 1)));
  index = l_castS2U(ivalue(s2v(loop + 2)));
  if (!runintegerbatch(&plan, base, count, control + 2, index, step, NULL)) return 0;
  setobjs2s(L, base + function, base + GETARG_B(*body));
  L->top.p = base + function;
  L->poll_remaining -= count * cost;
  chgivalue(s2v(loop), l_castU2S(remaining - count));
  chgivalue(s2v(loop + 2), l_castU2S(index + step * count));
  return 1;
}

/* Run a bounded read-only slice up to a call or return. A set live bit
** means that the scratch register is initialized and safe to read. The
** caller's argument slice may write only above the prospective handle. */
static const Instruction *resumeslice (lua_State *L, LClosure *closure,
    const Instruction *pc, TValue *regs, unsigned first, unsigned *ticks) {
  const Proto *p = closure->p;
  const Instruction *end = p->code + p->sizecode;
  unsigned inputs = first ? first - 1 : p->numparams;
  uint32_t live = (UINT32_C(1) << inputs) - 1;
#define islive(r) ((r) < p->maxstacksize && (live & (UINT32_C(1) << (r))))
  while (pc < end && ++*ticks <= LUA_NATIVE_CALL_WORDS) {
    Instruction ins = *pc++;
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    unsigned c = getarg(ins, POS_C, SIZE_C), j;
    TValue *dst;
    if (a >= p->maxstacksize) return NULL;
    if (op == OP_CALL || op == OP_TAILCALL ||
        op == OP_RETURN || op == OP_RETURN0 || op == OP_RETURN1) {
      unsigned from = a, count;
      if (first) {
        /* Only the real resume can consume the unavailable handle. Both
        ** function and handle slots must be overwritten by its results. */
        if (op != OP_CALL || a + 2 != first || b < 2 || c < 3 ||
            a + c - 1 > p->maxstacksize) return NULL;
        from = first;
        count = b - 2;
      }
      else if (op == OP_CALL || op == OP_TAILCALL) {
        if (!islive(a) || !checktag(&regs[a], LUA_VBCF) ||
            bcfindex(&regs[a]) != LUA_LEAF_YIELD || b == 0) return NULL;
        from++;
        count = b - 1;
      }
      else if (op == OP_RETURN) {
        if (b == 0 || TESTARG_k(ins)) return NULL;
        count = b - 1;
      }
      else count = op == OP_RETURN1;
      if (from + count > p->maxstacksize) return NULL;
      for (j = 0; j < count; j++) {
        if (!islive(from + j) || iscollectable(&regs[from + j])) return NULL;
        setobj(L, &regs[j], &regs[from + j]);
      }
      return pc - 1;
    }
    if (a < first) return NULL;
    dst = &regs[a];
    switch (op) {
      case OP_MOVE:
        if (!islive(b)) return NULL;
        setobj(L, dst, &regs[b]);
        break;
      case OP_LOADI: setivalue(dst, GETARG_sBx(ins)); break;
      case OP_LOADF: setfltvalue(dst, cast_num(GETARG_sBx(ins))); break;
      case OP_LOADFALSE: setbfvalue(dst); break;
      case OP_LOADTRUE: setbtvalue(dst); break;
      case OP_LOADNIL:
        if (a + b >= p->maxstacksize) return NULL;
        for (j = a; j <= a + b; j++) {
          setnilvalue(&regs[j]);
          live |= UINT32_C(1) << j;
        }
        break;
      case OP_LOADK:
        if (GETARG_Bx(ins) >= p->sizek) return NULL;
        setobj(L, dst, &p->k[GETARG_Bx(ins)]);
        break;
      case OP_GETUPVAL:
        if (b >= cast_uint(p->sizeupvalues) ||
            !readcapture(L, closure, dst, b)) return NULL;
        break;
      case OP_GETTABUP:
        if (b >= cast_uint(p->sizeupvalues) || c >= cast_uint(p->sizek) ||
            !ttisshrstring(&p->k[c]) || !readcapturedfield(L, closure, dst, ins))
          return NULL;
        break;
      case OP_GETFIELD:
        if (!islive(b) || c >= cast_uint(p->sizek) || !ttisshrstring(&p->k[c]) ||
            !getfield(L, dst, &regs[b], &p->k[c])) return NULL;
        break;
      case OP_ADDI:
      case OP_ADDK: case OP_SUBK: case OP_MULK:
      case OP_ADD: case OP_SUB: case OP_MUL: {
        TValue imm;
        const TValue *right;
        int arith;
        if (!islive(b) || pc >= end) return NULL;
        if (op == OP_ADDI) {
          setivalue(&imm, GETARG_sC(ins));
          right = &imm;
          arith = LUA_OPADD;
        }
        else if (op <= OP_MULK) {
          if (c >= cast_uint(p->sizek)) return NULL;
          right = &p->k[c];
          arith = LUA_OPADD + (op - OP_ADDK);
        }
        else {
          if (!islive(c)) return NULL;
          right = &regs[c];
          arith = LUA_OPADD + (op - OP_ADD);
        }
        if (!luaO_rawarith(L, arith, &regs[b], right, dst)) return NULL;
        pc++;  /* no arithmetic metamethod */
        break;
      }
      case OP_EQI: case OP_TEST: {
        int condition, imm = GETARG_sB(ins);
        if (!islive(a) || pc >= end || GET_OPCODE(*pc) != OP_JMP) return NULL;
        if (op == OP_TEST) condition = !l_isfalse(dst);
        else if (ttisinteger(dst)) condition = ivalue(dst) == imm;
        else condition = ttisfloat(dst) && luai_numeq(fltvalue(dst), cast_num(imm));
        if (condition == GETARG_k(ins)) {
          int jump = GETARG_sJ(*pc);
          if (jump < 0 || jump >= end - pc) return NULL;
          pc += jump;
        }
        pc++;
        continue;
      }
      default: return NULL;
    }
    live |= UINT32_C(1) << a;
  }
#undef islive
  return NULL;
}

/* A thread passed directly to resume need not be materialized if neither
** the argument expressions nor the first activation can expose it. Any side
** exit leaves the original create and its operands intact. Neither slice
** crosses a safepoint. During tracing only scalars are committed. */
static const Instruction * __attribute__((noinline)) firstactivation (
    lua_State *L, StkId create, const Instruction *pc) {
  TValue regs[PORTABLE_REGISTERS];
  StkId base = L->ci->func.p + 1;
  unsigned slot = cast_uint(create - base), j, ticks = 0, nargs, wanted, count;
  LClosure *caller = ci_func(L->ci), *child = clLvalue(s2v(create + 1));
  const Proto *p = child->p;
  const Instruction *resume, *finish;
  if (caller->p->maxstacksize > PORTABLE_REGISTERS ||
      slot + 1 >= caller->p->maxstacksize || isvararg(p) ||
      p->maxstacksize > PORTABLE_REGISTERS ||
      p->numparams >= PORTABLE_REGISTERS) return NULL;
  for (j = 0; j < slot; j++) {
    setobj(L, &regs[j], s2v(base + j));
  }
  resume = resumeslice(L, caller, pc, regs, slot + 1, &ticks);
  if (resume == NULL) return NULL;
  nargs = GETARG_B(*resume) - 2;
  wanted = GETARG_C(*resume) - 2;
  if (L->stack_last.p - (create + 1 + nargs) <= LUA_MINSTACK) return NULL;
  for (j = nargs; j < p->numparams; j++) setnilvalue(&regs[j]);
  finish = resumeslice(L, child, p->code, regs, 0, &ticks);
  if (finish == NULL || L->poll_remaining <= ticks || gethookmask(L) ||
      L->ci->u.l.trap || luaTK_hasstops(L)) return NULL;
  count = GET_OPCODE(*finish) == OP_RETURN0 ? 0 :
          GET_OPCODE(*finish) == OP_RETURN1 ? 1 : GETARG_B(*finish) - 1;
  setbtvalue(s2v(create - 1));
  for (j = 0; j < wanted; j++) {
    if (j < count) { setobj2s(L, create + j, &regs[j]); }
    else setnilvalue2s(create + j);
  }
  L->top.p = create + wanted;
  L->poll_remaining -= ticks;
  return resume + 1;
}

const Instruction *luaJ_tryfirstresume (lua_State *L, StkId create,
                                         const Instruction *pc) {
  NativeStackContext *context;
  if (!checktag(s2v(create - 1), LUA_VMCF) ||
      fvalue(s2v(create - 1)) != luaB_coresume ||
      !ttisLclosure(s2v(create + 1)) || L->ci->u.l.captures != 0 ||
      gethookmask(L) || L->policy != NULL || L->state_poll != NULL ||
      luaTK_hasstops(L) || luaW_ownsheap(L) ||
      L->stack_last.p - L->top.p <= LUA_MINSTACK ||
      getCcalls(L) >= LUAI_MAXCCALLS - 2) return NULL;
  context = luaX_boundcontext(L);
  if (luaX_contextpolicy(context) != NULL ||
      (context->execution != NULL && context->execution->native_restore != NULL) ||
      luaD_nativeposition() <= luaD_nativelimit(context) + 4096) return NULL;
  return firstactivation(L, create, pc);
}

typedef struct YieldOp {
  Instruction ins;
  lu_byte dst, src, op, scratch;
} YieldOp;

typedef struct YieldLoop {
  CallInfo *caller;
  LClosure *closure;
  StkId base;
  const Instruction *edge;
  unsigned words, loop, function, args;
  uint32_t written;
  YieldOp body[PORTABLE_LOOP_OPS];
} YieldLoop;

/* The suspended frames retain their layout while the pair is reserved. */
static int yieldloopplan (lua_State *L, CallInfo *yielded, YieldLoop *plan) {
  CallInfo *caller = yielded->previous;
  LClosure *closure = ci_func(caller);
  const Proto *p = closure->p;
  const Instruction *edge = caller->u.l.savedpc;
  StkId base = caller->func.p + 1;
  unsigned words, loop, function, args;
  Instruction call;
  if (p->maxstacksize > PORTABLE_REGISTERS ||
      edge <= p->code || edge >= p->code + p->sizecode ||
      GET_OPCODE(*edge) != OP_FORLOOP)
    return 0;
  words = GETARG_Bx(*edge);
  loop = GETARG_A(*edge);
  if (words < 3 || words > PORTABLE_LOOP_OPS + 2 ||
      words > cast_uint(edge - p->code) + 1)
    return 0;
  call = edge[-1];
  if (GET_OPCODE(call) != OP_CALL || GETARG_C(call) != 1) return 0;
  function = GETARG_A(call);
  args = GETARG_B(call);
  if (function <= loop + 2 || args == 0 || function + args > p->maxstacksize ||
      base + function != yielded->func.p ||
      L->stack_last.p - (base + function + args) <= LUA_MINSTACK)
    return 0;
  /* Validate immutable register flow once for the whole reservation.
  ** Only values and interruption checks must be repeated at each yield. */
  YieldOp *op = plan->body;
  uint32_t written = UINT32_C(1) << (loop + 2);
  for (const Instruction *pc = edge + 1 - words; pc < edge - 1; pc++) {
    Instruction ins = *pc;
    unsigned dst = GETARG_A(ins), src = getarg(ins, POS_B, SIZE_B);
    if (dst < function || dst >= p->maxstacksize) return 0;
    switch (GET_OPCODE(ins)) {
      case OP_GETUPVAL: case OP_GETTABUP:
        if (src >= cast_uint(p->sizeupvalues)) return 0;
        break;
      case OP_MOVE: case OP_GETFIELD:
        if (src >= p->maxstacksize || src == loop || src == loop + 1 ||
            (src >= function && !(written & (UINT32_C(1) << src)))) return 0;
        break;
      case OP_LOADI: break;
      default: return 0;
    }
    if ((GET_OPCODE(ins) == OP_GETTABUP || GET_OPCODE(ins) == OP_GETFIELD) &&
        (GETARG_C(ins) >= p->sizek || !ttisshrstring(&p->k[GETARG_C(ins)])))
      return 0;
    /* The loop index and destinations already written by this body
    ** live in scratch. The other inputs still belong to the Lua frame. */
    *op++ = (YieldOp){ins, cast_byte(dst), cast_byte(src), cast_byte(GET_OPCODE(ins)),
                      src >= function || src == loop + 2};
    written |= UINT32_C(1) << dst;
  }
  for (unsigned i = function; i < function + args; i++)
    if (!(written & (UINT32_C(1) << i))) return 0;
  plan->caller = caller;
  plan->closure = closure;
  plan->base = base;
  plan->edge = edge;
  plan->words = words;
  plan->loop = loop;
  plan->function = function;
  plan->args = args;
  plan->written = written;
  return 1;
}

/* Validate the live operands before changing either suspended frame. */
static int resumeyieldloop (lua_State *L, CallInfo *yielded,
                            const YieldLoop *plan) {
  LClosure *closure = plan->closure;
  const Proto *p = closure->p;
  const Instruction *edge = plan->edge;
  StkId base = plan->base;
  const TValue *count, *step, *index;
  TValue regs[PORTABLE_REGISTERS];
  uint32_t changed;
  unsigned loop = plan->loop, function = plan->function, args = plan->args;
  lua_assert(L->ci == yielded && yielded->previous == plan->caller &&
             plan->caller->u.l.savedpc == edge && yielded->func.p == base + function);
  if (L->poll_remaining <= plan->words) return 0;
  count = s2v(base + loop);
  step = s2v(base + loop + 1);
  index = s2v(base + loop + 2);
  if (!ttisinteger(count) || ivalue(count) == 0 ||
      !ttisinteger(step) || !ttisinteger(index))
    return 0;
  setivalue(&regs[loop + 2], intop(+, ivalue(index), ivalue(step)));
  for (const YieldOp *op = plan->body; op < plan->body + (plan->words - 2); op++) {
    Instruction ins = op->ins;
    unsigned dst = op->dst, src = op->src;
    const TValue *value;
    switch (op->op) {
      case OP_GETUPVAL:
        if (!readcapture(L, closure, &regs[dst], src)) return 0;
        break;
      case OP_GETTABUP:
        if (!readcapturedfield(L, closure, &regs[dst], ins)) return 0;
        break;
      case OP_MOVE: case OP_GETFIELD:
        value = op->scratch ? &regs[src] : s2v(base + src);
        if (op->op == OP_MOVE) {
          setobj(L, &regs[dst], value);
        }
        else if (!getfield(L, &regs[dst], value, &p->k[GETARG_C(ins)])) return 0;
        break;
      case OP_LOADI:
        setivalue(&regs[dst], GETARG_sBx(ins));
        break;
      default: return 0;
    }
  }
  if (!checktag(&regs[function], LUA_VBCF) ||
      bcfindex(&regs[function]) != LUA_LEAF_YIELD || gethookmask(L) ||
      luaTK_hasstops(L) || luaC_tracing(L)) return 0;
  for (changed = plan->written; changed != 0; changed &= changed - 1)
    if (iscollectable(&regs[__builtin_ctz(changed)])) return 0;

  /* The next suspension reuses the same C CallInfo and saved back edge.
  ** Resume arguments are discarded by the original zero-result call. */
  for (changed = plan->written; changed != 0; changed &= changed - 1) {
    unsigned reg = __builtin_ctz(changed);
    setobj2s(L, base + reg, &regs[reg]);
  }
  chgivalue(s2v(base + loop), intop(-, ivalue(count), 1));
  L->top.p = base + function + args;
  yielded->top.p = L->top.p + LUA_MINSTACK;
  yielded->u2.nyield = cast_int(args) - 1;
  plan->caller->u.l.rootpc = edge - 1;
  L->poll_remaining -= plan->words;
  return 1;
}

int luaJ_resumeyield (lua_State *L, CallInfo *yielded) {
  YieldLoop plan;
  return yieldloopplan(L, yielded, &plan) && resumeyieldloop(L, yielded, &plan);
}

/* A wrapped iterator can keep the suspended child reserved while the parent
** executes a scalar loop body. Any resume that needs a wrapper frame or can
** run user code exits at TFORCALL with both stacks in their normal state. */
const Instruction *luaJ_wraploop (lua_State *L, const Proto *p,
                                   const Instruction *call, CClosure *closure) {
  const Instruction *edge = call + 1, *body, *next = NULL;
  unsigned control = GETARG_A(*call), words, cost, batch;
  CallInfo *ci = L->ci;
  CallInfo *yielded;
  NumericLoop plan;
  YieldLoop resume;
  lua_State *co;
  StkId base, iterator;
  l_uint32 previous_calls;
  lua_assert(GETARG_C(*call) == 1);
  if (control + 5 >= PORTABLE_REGISTERS || ci->u.l.trap || gethookmask(L) ||
      L->policy != NULL || luaTK_hasstops(L) || luaC_tracing(L) ||
      L->stack_peer != NULL || L->object_scopes != NULL || luaW_ownsheap(L))
    return NULL;
  /* The caller verifies the function identity. Only its owning state can
  ** access this private wrapper's capture while it retains admission. */
  if (closure->nupvalues != 1 || !luaA_local(L, obj2gco(closure)) ||
      !ttisthread(&closure->upvalue[0])) return NULL;
  co = thvalue(&closure->upvalue[0]);
  if (co == L) return NULL;
  lua_assert(GET_OPCODE(*edge) == OP_TFORLOOP &&
             cast_uint(GETARG_A(*edge)) == control);
  words = GETARG_Bx(*edge);
  if (words < 3 || words > PORTABLE_LOOP_OPS * 2 + 2 ||
      words > cast_uint(edge + 1 - p->code)) return NULL;
  body = edge + 1 - words;
  /* The iterator frame occupies the three control slots and the new
  ** result. Call scratch registers have no live inputs at body entry. */
  if (!(loopplan(p, body, call, control + 3, UINT32_C(7) << control,
                 &plan, 0) & LUA_LOOP_INTEGERS) ||
      (plan.live & (UINT32_C(3) << (control + 4))) ||
      (ci->u.l.captures & (plan.live | plan.writes | (UINT64_C(63) << control))))
    return NULL;
  cost = plan.count + 1;  /* charge each body and each iterator call */
  batch = (L->poll_remaining - 1) / cost;
  if (batch < 2) return NULL;
  if (batch > PORTABLE_LOOP_BATCH) batch = PORTABLE_LOOP_BATCH;
  ci->u.l.rootpc = call;
  ci->u.l.savedpc = edge;
  if (!luaX_joinpair(L, co)) return NULL;
  base = ci->func.p + 1;
  iterator = base + control;
  yielded = luaD_pairyieldframe(L, co, iterator + 3, 2, 2, &previous_calls);
  if (yielded == NULL) goto release;
  if (!yieldloopplan(co, yielded, &resume)) goto restore;
  for (; batch != 0; batch--) {
    TValue previous;
    StkId results;
    unsigned count;
    if (gethookmask(L) || luaTK_hasstops(L) || gethookmask(co) ||
        luaTK_hasstops(co) || luaC_tracing(co) ||
        !resumeyieldloop(co, yielded, &resume)) break;
    setobj(L, &previous, s2v(iterator + 3));
    count = yielded->u2.nyield;
    results = co->top.p - count;
    if (count != 0) { setobjs2s(L, iterator + 3, results); }
    else { setnilvalue2s(iterator + 3); }
    co->top.p = results;
    L->top.p = iterator + 4;
    setobjs2s(L, iterator + 4, iterator + 1);
    setobj2s(L, iterator + 5, &previous);
    L->poll_remaining--;
    if (ttisnil(s2v(iterator + 3))) {
      next = edge + 1;
      break;
    }
    if (!ttisinteger(s2v(iterator + 3)) ||
        !runintegerbatch(&plan, base, 1, control + 3,
                         l_castS2U(ivalue(s2v(iterator + 3))), 0, NULL)) {
      next = body;
      break;
    }
    next = call;
    L->poll_remaining -= plan.count;
  }
 restore:
  if (next == NULL) luaE_setcalls(co, previous_calls);
 release:
  luaX_transferpair(co, L);
  return next;
}

uint32_t luaJ_portableincrements (const Proto *p) {
  uint32_t increments = 0;
  unsigned pc;
  for (pc = 0; pc < cast_uint(p->sizecode); pc++) {
    if (GET_OPCODE(p->code[pc]) == OP_GETUPVAL && captureaddwords(p, pc, 0))
      increments |= UINT32_C(1) << pc;
  }
  return increments;
}

/* Check the operands and the live binding before changing the capture or
** its intermediate registers. A failed check restarts at GETUPVAL. */
l_sinline LUA_ARM_INLINE unsigned addcapture (lua_State *L, StkId base, LClosure *closure,
                                 const Instruction *pc, int write_intermediates) {
  int index = GETARG_B(pc[0]);
  UpVal *cell = luaF_capturecell(closure, index);
  uintptr_t sharing = __atomic_load_n(&cell->sharing, __ATOMIC_ACQUIRE);
  TValue *slot = NULL, *lengthslot = NULL;
  lua_Unsigned packed = 0;
  lua_Integer value, operand;
  if (sharing == cast(uintptr_t, L)) {
    if (!upisopen(cell)) return 0;
    slot = luaF_privateslot(L, cell);
    if (!ttisinteger(slot)) return 0;
    value = ivalue(slot);
  }
  else {
    if (!write_intermediates || sharing != LUA_OBJECT_SHARED) return 0;
    packed = __atomic_load_n(&cell->integer, __ATOMIC_ACQUIRE);
    if (packed == 0) return 0;
    value = luaF_unpackinteger(packed);
  }
  if (write_intermediates && GET_OPCODE(pc[1]) == OP_LEN) {
    const TValue *input = s2v(base + GETARG_B(pc[1]));
    if (!ttisstring(input)) return 0;
    operand = cast(lua_Integer, tsslen(tsvalue(input)));
    lengthslot = s2v(base + GETARG_A(pc[1]));
  }
#if LUA_PORTABLE_INTEGER_LOOPS
  else if (!write_intermediates && GET_OPCODE(pc[1]) == OP_ADD) {
    int reg = GETARG_A(pc[0]);
    int input = GETARG_B(pc[1]) == reg ? GETARG_C(pc[1]) : GETARG_B(pc[1]);
    const TValue *source = s2v(base + input);
    if (input == reg) operand = value;
    else {
      if (!ttisinteger(source)) return 0;
      operand = ivalue(source);
    }
  }
#endif
  else operand = GETARG_sC(pc[1]);
  value = intop(+, value, operand);
  if (luaF_capturecell(closure, index) != cell) return 0;
  if (slot != NULL) { setivalue(slot, value); }
  else {
    lua_Unsigned next = l_castS2U(value) ^ l_castS2U(LUA_MININTEGER);
    if (!luaF_replaceinteger(cell, packed, next)) return 0;
  }
  if (write_intermediates) setivalue(s2v(base + GETARG_A(pc[0])), value);
  if (lengthslot != NULL) { setivalue(lengthslot, operand); return 5; }
  return 4;
}

int luaJ_iscaptureadd (const Proto *p) {
  Instruction add;
  int target, input;
  if (p->sizecode != 5 || GET_OPCODE(p->code[0]) != OP_GETUPVAL ||
      captureaddwords(p, 0, 1) != 4) return 0;
  add = p->code[1];
  if (GET_OPCODE(add) == OP_ADDI) return 1;
  target = GETARG_A(p->code[0]);
  input = GETARG_B(add) == target ? GETARG_C(add) : GETARG_B(add);
  return input == target || input < p->numparams;
}

#if LUA_PORTABLE_INTEGER_LOOPS
/* The managed caller owns the open capture. The verified leaf returns no
** results, so its scratch registers need no materialization. */
int luaJ_captureadd (lua_State *L, StkId args, LClosure *closure) {
  return addcapture(L, args, closure, closure->p->code, 0) != 0;
}
#endif

#if LUA_PRIVATE_CALL_TRACE
enum {
  TRACE_FIRST_CAPTURE = LUA_TRACE_ARGS,
  TRACE_NIL = TRACE_FIRST_CAPTURE + LUA_TRACE_CAPTURES,
  TRACE_FALSE, TRACE_TRUE, TRACE_ASSERT, TRACE_NO_VALUE,
  TRACE_BRANCH, TRACE_REPLAY, TRACE_RETURN
};

typedef struct TraceRegisters {
  LuaTraceOperand registers[LUA_TRACE_REGISTERS];
  LuaTraceOperand write;
  unsigned target;
} TraceRegisters;

static LuaTraceOperand traceoperand (unsigned source) {
  return (LuaTraceOperand){ .source = cast_byte(source) };
}

/* callentry validates the register operands and forward targets. Lower
** each path into comparisons and a terminal action. Private reads stay
** symbolic, and each action can fall back before the only store. */
static int lowertracepath (const Proto *p, LuaCallTrace *trace, unsigned pc,
                            unsigned ticks, TraceRegisters registers) {
  for (; pc < cast_uint(p->sizecode); pc++, ticks++) {
    Instruction ins = p->code[pc];
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    LuaTraceOperand *dst = a < LUA_TRACE_REGISTERS ? &registers.registers[a] : NULL;
    LuaTraceOperand value;
    unsigned node;
    LuaTraceNode *step;
    switch (GET_OPCODE(ins)) {
      case OP_GETUPVAL:
        *dst = traceoperand(TRACE_FIRST_CAPTURE + b);
        trace->captures |= 1u << b;
        break;
      case OP_MOVE:
        *dst = registers.registers[b];
        break;
      case OP_ADDI:
        if (registers.target != TRACE_NO_VALUE) return -1;
        value = registers.registers[b];
        if (value.source >= TRACE_NIL) return -1;
        trace->integers |= 1u << value.source;
        value.add += GETARG_sC(ins);
        *dst = value;
        pc++;
        break;
      case OP_LOADNIL:
        for (; b != 0; b--) dst[b] = traceoperand(TRACE_NIL);
        *dst = traceoperand(TRACE_NIL);
        break;
      case OP_LFALSESKIP:
        pc++;
        /* fall through */
      case OP_LOADFALSE:
        *dst = traceoperand(TRACE_FALSE);
        break;
      case OP_LOADTRUE:
        *dst = traceoperand(TRACE_TRUE);
        break;
      case OP_JMP:
        pc += GETARG_sJ(ins);
        break;
      case OP_EQ: {
        unsigned target = pc + 2 + GETARG_sJ(p->code[pc + 1]);
        int equal, unequal;
        if (registers.target != TRACE_NO_VALUE || dst->source >= TRACE_ASSERT ||
            registers.registers[b].source >= TRACE_ASSERT ||
            trace->count == LUA_TRACE_NODES) return -1;
        node = trace->count++;
        step = trace->nodes + node;
        equal = lowertracepath(p, trace, GETARG_k(ins) ? target : pc + 2,
                               ticks + 1, registers);
        if (equal < 0) return -1;
        unequal = lowertracepath(p, trace, GETARG_k(ins) ? pc + 2 : target,
                                 ticks + 1, registers);
        if (unequal < 0) return -1;
        *step = (LuaTraceNode){*dst, registers.registers[b], TRACE_BRANCH,
                              cast_byte(equal), cast_byte(unequal), 0};
        return cast_int(node);
      }
      case OP_CALL:
        value = registers.registers[a + 1];
        if (registers.target != TRACE_NO_VALUE || dst->source != TRACE_ASSERT ||
            (value.source != TRACE_TRUE && value.source != TRACE_FALSE)) return -1;
        if (value.source == TRACE_TRUE) break;
        if (trace->count == LUA_TRACE_NODES) return -1;
        node = trace->count++;
        trace->nodes[node].kind = TRACE_REPLAY;
        return cast_int(node);
      case OP_SETUPVAL:
        if (registers.target != TRACE_NO_VALUE || dst->source >= TRACE_NIL)
          return -1;
        registers.target = TRACE_FIRST_CAPTURE + b;
        registers.write = *dst;
        trace->captures |= 1u << b;
        trace->writes |= 1u << b;
        trace->integers |= 1u << dst->source;
        break;
      case OP_RETURN0: case OP_RETURN1:
        if (GET_OPCODE(ins) == OP_RETURN0) value = traceoperand(TRACE_NO_VALUE);
        else {
          value = *dst;
          if (value.source >= TRACE_ASSERT) return -1;
        }
        if (trace->count == LUA_TRACE_NODES) return -1;
        node = trace->count++;
        trace->nodes[node] = (LuaTraceNode){value, registers.write,
          cast_byte(registers.target == TRACE_NO_VALUE ? TRACE_RETURN : registers.target),
          0, 0, cast_byte(ticks + 1)};
        return cast_int(node);
      default:
        return -1;
    }
  }
  return -1;
}

int luaJ_lowercalltrace (const Proto *p, LuaCallTrace *trace) {
  TraceRegisters registers = { .target = TRACE_NO_VALUE };
  Instruction first = *p->code;
  int i;
  if (p->numparams > LUA_TRACE_ARGS || p->sizeupvalues > LUA_TRACE_CAPTURES ||
      p->maxstacksize > LUA_TRACE_REGISTERS ||
      GET_OPCODE(first) != OP_GETTABUP) return 0;
  for (i = 0; i < p->maxstacksize; i++)
    registers.registers[i] = traceoperand(i < p->numparams ? i : TRACE_NO_VALUE);
  registers.registers[GETARG_A(first)] = traceoperand(TRACE_ASSERT);
  trace->arguments = p->numparams;
  trace->environment = cast_byte(GETARG_B(first));
  trace->name = cast_byte(GETARG_C(first));
  return lowertracepath(p, trace, 1, 1, registers) == 0 && trace->writes != 0;
}

/* Branches use the scalar comparison directly. Comparisons requiring
** conversion, string contents or a metamethod replay the original code. */
l_sinline int traceequal (const TValue *left, const TValue *right,
                           const LuaTraceNode *node) {
  int tag = rawtt(left);
  if (tag == LUA_VNUMINT && ttisinteger(right))
    return intop(+, ivalue(left), node->left.add) ==
           intop(+, ivalue(right), node->right.add);
  if (ttype(left) != ttype(right)) return 0;
  if (ttisstring(left)) {
    if (tsvalue(left) == tsvalue(right)) return 1;
    return ttisshrstring(left) && ttisshrstring(right) ? 0 : -1;
  }
  if ((ttistable(left) || ttisfulluserdata(left)) && tag == rawtt(right))
    return gcvalue(left) == gcvalue(right) ? 1 : -1;
  if (tag == LUA_VNIL || tag == LUA_VFALSE || tag == LUA_VTRUE)
    return tag == rawtt(right);
  if (tag == LUA_VNUMFLT && ttisfloat(right)) return fltvalue(left) == fltvalue(right);
  return -1;
}

#if defined(__arm__)
static int __attribute__((noinline)) lookuptraceassert (lua_State *L,
    Table *table, TString *key, unsigned *slot) {
  TValue builtin;
  LuaNamedBorrow borrow = {0};
  lu_byte tag;
  if (!luaH_trygetloophash(L, table, key, &builtin, &tag, &borrow) ||
      tagisempty(tag) || !checktag(&builtin, LUA_VBCF) ||
      bcfindex(&builtin) != LUA_LEAF_ASSERT)
    return 0;
  if (borrow.nodes && !luaH_recordshape(borrow.nodes) &&
      !(borrow.layout & LUA_TABLE_SPLIT_VALUES))
    __atomic_store_n(slot, cast_uint(borrow.node - borrow.nodes) + 1,
                      __ATOMIC_RELAXED);
  return 1;
}

/* A trace keeps a slot number only. Its existing storage claim retains the
** current node image. Validate the live binding before eliding the call. */
l_sinline LUA_ARM_INLINE int traceassert (lua_State *L, Table *table,
    TString *key, unsigned *slot) {
  unsigned index = __atomic_load_n(slot, __ATOMIC_RELAXED) - 1;
  uint64_t layout = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (!(layout & (1 | LUA_TABLE_SPLIT_VALUES)) &&
      !(cast(uintptr_t, nodes) & (LUA_RECORD_TAG | LUA_HASH_DIRECTORY_TAG)) &&
      index < twoto(nodes->u.lsize)) {
    const Node *node = nodes + index;
    if (__atomic_load_n(&node->u.tt_, __ATOMIC_ACQUIRE) == LUA_VBCF &&
        __atomic_load_n(&node->u.key_tt, __ATOMIC_ACQUIRE) == ctb(LUA_VSHRSTR) &&
        __atomic_load_n(&node->u.key_val.gc, __ATOMIC_ACQUIRE) == obj2gco(key) &&
        __atomic_load_n(&node->u.value_.i, __ATOMIC_ACQUIRE) == LUA_LEAF_ASSERT &&
        luaH_samelayout(table, layout) && !luaC_tracing(L))
      return 1;
  }
  return lookuptraceassert(L, table, key, slot);
}
#endif

luaAT_entry(, int, luaJ_calltrace,
            (lua_State *L, LClosure *closure, LuaCallTrace *trace,
             StkId base, TValue *result, unsigned *ticks),
            (L, closure, trace, base, result, ticks)) {
  static const TValue nil = {.tt_ = LUA_VNIL};
  static const TValue falsity = {.tt_ = LUA_VFALSE}, truth = {.tt_ = LUA_VTRUE};
  const TValue *values[TRACE_NO_VALUE];
  TValue *write = NULL;
  const TValue *returned = NULL;
  TValue environment;
#if !defined(__arm__)
  TValue builtin;
#endif
  const LuaTraceNode *node = trace->nodes;
  unsigned mask, i;
  if (__atomic_load_n(&closure->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
      !readcapture(L, closure, &environment, trace->environment))
    return -1;
#if defined(__arm__)
  if (!ttistable(&environment) ||
      !traceassert(L, hvalue(&environment), tsvalue(closure->p->k + trace->name),
                    &trace->builtin_slot))
    return -1;
#else
  if (!getfield(L, &builtin, &environment, closure->p->k + trace->name) ||
      !checktag(&builtin, LUA_VBCF) || bcfindex(&builtin) != LUA_LEAF_ASSERT)
    return -1;
#endif
  for (i = 0; i < LUA_TRACE_ARGS && i < trace->arguments; i++)
    values[i] = s2v(base + i);
  /* Take each private binding once while the stack claim stabilizes it.
  ** Aliases introduced by debug.upvaluejoin can resolve to the same slot. */
  for (mask = trace->captures; mask != 0; mask &= mask - 1) {
    i = __builtin_ctz(mask);
    UpVal *cell = luaF_capturecell(closure, i);
    if (!luaF_localupval(L, cell) || ((trace->writes & (1u << i)) && !upisopen(cell)))
      return -1;
    values[TRACE_FIRST_CAPTURE + i] = luaF_privateslot(L, cell);
  }
  for (mask = trace->integers; mask != 0; mask &= mask - 1)
    if (!ttisinteger(values[__builtin_ctz(mask)])) return -1;
  values[TRACE_NIL] = &nil;
  values[TRACE_FALSE] = &falsity;
  values[TRACE_TRUE] = &truth;
  while (node->kind == TRACE_BRANCH) {
    const TValue *left = values[node->left.source];
    const TValue *right = values[node->right.source];
    int equal = traceequal(left, right, node);
    if (equal < 0) return -1;
    node = trace->nodes + (equal ? node->equal : node->unequal);
  }
  if (node->kind == TRACE_REPLAY || gethookmask(L) || luaTK_hasstops(L)) return -1;
  if (node->kind != TRACE_RETURN) write = cast(TValue *, values[node->kind]);
  if (node->left.source != TRACE_NO_VALUE) {
    returned = values[node->left.source];
    /* A return can read an alias of the pending store. Replay its load. */
    if (returned == write) return -1;
    if (result != NULL) {
      if (node->left.add != 0) {
        setivalue(result, intop(+, ivalue(returned), node->left.add));
      }
      else { setobj(L, result, returned); }
    }
  }
  if (write != NULL) {
    const TValue *source = values[node->right.source];
    setivalue(write, intop(+, ivalue(source), node->right.add));
  }
  *ticks = node->ticks;
  return returned != NULL;
}
#endif

#define LUA_PORTABLE_TARGET
#define LUA_PORTABLE_CALL luaJ_portablecall
#include "ljitexecute.h"
#undef LUA_PORTABLE_CALL
#undef LUA_PORTABLE_TARGET

#if LUA_ARM_VARIANTS
#define LUA_PORTABLE_TARGET LUA_ARM_ORDERED
#define LUA_PORTABLE_CALL luaJ_portablecall_ordered
#include "ljitexecute.h"
#undef LUA_PORTABLE_CALL
#undef LUA_PORTABLE_TARGET
#endif
