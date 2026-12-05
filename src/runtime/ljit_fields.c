/* Bounded numeric loops with field access. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"

#include "laccess.h"
#include "ljit.h"
#include "lopcodes.h"
#include "ltableaccess.h"
#include "ltask.h"
#include "ltm.h"
#include "lvm.h"

enum { FIELD_LOOP_STEPS = 8, FIELD_LOOP_BATCH = 128 };

typedef struct FieldLoopStep {
  OpCode code;
  unsigned offset;
  TValue *dst;
  const TValue *left, *right;
  lua_Integer immediate;
  Table *receiver;
  Value *cell;
  TValue method;
} FieldLoopStep;

typedef struct FieldLoop {
  unsigned count, bound;
  FieldLoopStep steps[FIELD_LOOP_STEPS];
} FieldLoop;

/* The general verifier has already checked registers, keys and arithmetic
** fallbacks. Only straight-line operations with bounded helpers enter here. */
static int fieldloopplan (const Proto *p, const Instruction *body, unsigned words,
                          StkId base, FieldLoop *plan) {
  const Instruction *end = body + words - 1, *at = body;
  unsigned count = 0, reads = 0;
  while (at < end && count < FIELD_LOOP_STEPS) {
    Instruction ins = *at;
    unsigned a = GETARG_A(ins), b = getarg(ins, POS_B, SIZE_B);
    unsigned c = getarg(ins, POS_C, SIZE_C);
    FieldLoopStep step = { .code = GET_OPCODE(ins), .offset = cast_uint(at - body) };
    if (plan != NULL) step.dst = s2v(base + a);
    at++;
    switch (step.code) {
      case OP_LOADI:
        step.immediate = GETARG_sBx(ins);
        break;
      case OP_LOADK:
        if (plan != NULL) step.left = p->k + GETARG_Bx(ins);
        step.code = OP_MOVE;
        break;
      case OP_MOVE:
        if (plan != NULL) step.left = s2v(base + b);
        break;
      case OP_GETFIELD:
        if (plan != NULL) {
          step.left = s2v(base + b);
          step.right = p->k + c;
        }
        ++reads;
        break;
      case OP_SETFIELD:
        if (plan != NULL) {
          step.left = p->k + b;
          step.right = TESTARG_k(ins) ? p->k + c : s2v(base + c);
        }
        break;
      case OP_ADDI:
        step.code = OP_ADD;
        step.immediate = GETARG_sC(ins);
        if (plan != NULL) step.left = s2v(base + b);
        ++at;
        break;
      case OP_ADDK: case OP_SUBK: case OP_MULK:
        step.code = step.code == OP_ADDK ? OP_ADD :
                    step.code == OP_SUBK ? OP_SUB : OP_MUL;
        if (plan != NULL) {
          step.left = s2v(base + b);
          step.right = p->k + c;
        }
        ++at;
        break;
      case OP_ADD: case OP_SUB: case OP_MUL:
        if (plan != NULL) {
          step.left = s2v(base + b);
          step.right = s2v(base + c);
        }
        ++at;
        break;
      default: return 0;
    }
    if (plan != NULL) plan->steps[count] = step;
    ++count;
  }
  if (at != end || reads == 0) return 0;
  if (plan != NULL) {
    plan->count = count;
    plan->bound = 1 + count + reads * LUA_NATIVE_CALL_WORDS;
  }
  return 1;
}

int luaJ_fieldloopvalid (const Instruction *body, unsigned words) {
  return fieldloopplan(NULL, body, words, NULL, NULL);
}

/* Each batch runs under the same stack ownership. Its writes preserve keys
** and cannot replace a function, and its callees are bounded readers. */
static void bindfield (lua_State *L, FieldLoopStep *step, Table *table,
                        TString *key) {
  step->receiver = table;
  step->cell = luaH_localintegerfield(L, table, key);
  setnilvalue(&step->method);
}

#if !defined(HARDSTACKTESTS)
static int bindfieldmethod (lua_State *L, FieldLoopStep *step, Table *table) {
  Table *meta;
  lu_byte tag;
  if (!luaA_localtable(L, table) ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1)) return 0;
  meta = table->metatable;
  if (meta == NULL || !luaA_localtable(L, meta) || meta->metatable != NULL ||
      (__atomic_load_n(&meta->sequence, __ATOMIC_RELAXED) & 1)) return 0;
  tag = luaH_getshortowned(meta, G(L)->tmname[TM_INDEX], &step->method);
  if (!tagisempty(tag) && ttisLclosure(&step->method)) return 1;
  setnilvalue(&step->method);
  return 0;
}
#endif

static int fieldloopread (lua_State *L, FieldLoopStep *step) {
  const TValue *object = step->left, *key = step->right;
  TValue result, method;
  Table *table;
  lu_byte tag;
  if (!ttistable(object)) return 0;
  table = hvalue(object);
  if (step->receiver != table) bindfield(L, step, table, tsvalue(key));
  if (step->cell != NULL) {
    setivalue(step->dst, __atomic_load_n(&step->cell->i, __ATOMIC_RELAXED));
    return 1;
  }
#if !defined(HARDSTACKTESTS)
  if (ttisLclosure(&step->method))
    return luaT_tryTMres(L, &step->method, object, key, cast(StkId, step->dst));
#endif
  if (!luaH_trygetshortstr(L, table, tsvalue(key), &result, &tag)) return 0;
  if (luaV_needsindex(tag)) {
#if !defined(HARDSTACKTESTS)
    if (bindfieldmethod(L, step, table))
      return luaT_tryTMres(L, &step->method, object, key, cast(StkId, step->dst));
#endif
    if (!luaA_tryindex(L, table, key, &result, &method, &tag, 1)) return 0;
    if (ttistable(&method)) {
      luaC_tracevalue(L, &method);
      if (!luaH_trygetshortstr(L, hvalue(&method), tsvalue(key), &result, &tag) ||
          luaV_needsindex(tag)) return 0;
    }
    else if (!ttisnil(&method)) {
#if !defined(HARDSTACKTESTS)
      luaC_tracevalue(L, &method);
      return luaT_tryTMres(L, &method, object, key, cast(StkId, step->dst));
#else
      return 0;
#endif
    }
  }
  setobj(L, step->dst, &result);
  return 1;
}

static int runfieldstep (lua_State *L, FieldLoopStep *step) {
  lua_Integer left, right, value;
  switch (step->code) {
    case OP_LOADI: { setivalue(step->dst, step->immediate); return 1; }
    case OP_MOVE: { setobj(L, step->dst, step->left); return 1; }
    case OP_GETFIELD: return fieldloopread(L, step);
    case OP_SETFIELD: {
      Table *table;
      if (!ttistable(step->dst) || !ttisinteger(step->right)) return 0;
      table = hvalue(step->dst);
      if (step->receiver != table) bindfield(L, step, table, tsvalue(step->left));
      if (step->cell != NULL) {
        __atomic_store_n(&step->cell->i, ivalue(step->right), __ATOMIC_RELAXED);
        return 1;
      }
      return luaH_trylocalscalarfield(L, table, tsvalue(step->left), step->right);
    }
    default: break;
  }
  if (!ttisinteger(step->left) ||
      (step->right != NULL && !ttisinteger(step->right))) return 0;
  left = ivalue(step->left);
  right = step->right != NULL ? ivalue(step->right) : step->immediate;
  value = step->code == OP_ADD ? intop(+, left, right) :
          step->code == OP_SUB ? intop(-, left, right) : intop(*, left, right);
  setivalue(step->dst, value);
  return 1;
}

unsigned luaJ_fieldloop (LuaLoopFrame *frame) {
  lua_State *L = frame->thread;
  const Proto *p = frame->closure->p;
  const LuaLoopSite *site = luaJ_loopat(p, cast_int(frame->entry - p->code));
  unsigned control = GETARG_A(frame->entry[site->words - 1]), iteration, resume = 0;
  StkId loop = frame->base + control, top = L->top.p;
  FieldLoop plan;
  if (frame->call->u.l.captures != 0 || L->policy != NULL ||
      luaTK_hasstops(L) || luaC_tracing(L) ||
      !ttisinteger(s2v(loop)) || !ttisinteger(s2v(loop + 2)) ||
      !fieldloopplan(p, frame->entry, site->words, frame->base, &plan))
    return 0;
  if (L->top.p < frame->call->top.p) L->top.p = frame->call->top.p;
  for (iteration = 0; iteration < FIELD_LOOP_BATCH &&
      L->poll_remaining > plan.bound; iteration++) {
    unsigned i;
    for (i = 0; i < plan.count; i++) {
      FieldLoopStep *step = &plan.steps[i];
      if (!runfieldstep(L, step)) {
        resume = step->offset;
        goto done;
      }
      --L->poll_remaining;
    }
    --L->poll_remaining;
    if (ivalue(s2v(loop)) == 0) {
      resume = site->words;
      break;
    }
    chgivalue(s2v(loop), intop(-, ivalue(s2v(loop)), 1));
    chgivalue(s2v(loop + 2), intop(+, ivalue(s2v(loop + 2)), ivalue(s2v(loop + 1))));
  }
 done:
  L->top.p = top;
  return resume;
}
