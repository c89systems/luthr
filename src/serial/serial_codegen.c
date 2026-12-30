#define LUA_CORE

#include "lprefix.h"

#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include "lauxlib.h"
#include "lopcodes.h"
#include "lstate.h"
#include "ltable.h"
#include "serial_read.h"
#include "serial_stack.h"

/* SysV x86-64: rdi points to arguments, rsi to results or pending capture
 * values, and rdx to the closure. Leaf code uses the red zone as scratch. */
enum { CODE_SIZE = 1024, MAX_FIXUPS = 48 };

_Static_assert(sizeof(lua_Integer) == 8,
               "the emitter requires 64-bit integers");
_Static_assert(offsetof(TValue, value_) == 0,
               "the emitter stores the payload first");
_Static_assert(SERIAL_EFFECT_REGISTERS * sizeof(TValue) <= 128,
               "capture callback registers must fit in the red zone");

typedef struct Code {
  unsigned char bytes[CODE_SIZE];
  unsigned used;
  unsigned guards[MAX_FIXUPS];
  int resumes[MAX_FIXUPS];
  unsigned guard_count;
  unsigned checked;
  unsigned written;
  int too_large;
  int effects;
  int loop;
  int resume;
} Code;

static void emitbytes(Code *code, const void *data, size_t count) {
  if (count > sizeof(code->bytes) - code->used) {
    code->too_large = 1;
    return;
  }
  memcpy(code->bytes + code->used, data, count);
  code->used += count;
}

#define emit(code, ...)                                                        \
  emitbytes(code, (const unsigned char[]){__VA_ARGS__},                        \
            sizeof((const unsigned char[]){__VA_ARGS__}))

static void word(Code *code, int32_t n) { emitbytes(code, &n, sizeof(n)); }

static unsigned branch(Code *code, unsigned condition) {
  if (condition == 0)
    emit(code, 0xe9);
  else
    emit(code, 0x0f, condition);
  unsigned at = code->used;
  word(code, 0);
  return at;
}

static void linkbranch(Code *code, unsigned at, unsigned destination) {
  int32_t displacement = (int32_t)destination - (int32_t)(at + 4);
  if (!code->too_large)
    memcpy(code->bytes + at, &displacement, sizeof(displacement));
}

static void guard(Code *code, unsigned condition) {
  if (code->guard_count == MAX_FIXUPS) {
    code->too_large = 1;
    return;
  }
  code->resumes[code->guard_count] = code->resume;
  code->guards[code->guard_count++] = branch(code, condition);
}

static int finish(Code *code) {
  unsigned failure = code->used;
  emit(code, 0x31, 0xc0, 0xc3); /* return fallback */
  for (unsigned j = 0; j < code->guard_count; ++j)
    linkbranch(code, code->guards[j], failure);
  return !code->too_large;
}

static void immediate(Code *code, int target, lua_Integer value) {
  emit(code, 0x48, 0xb8 + target); /* movabs */
  emitbytes(code, &value, sizeof(value));
}

static unsigned tempoffset(unsigned reg) { return 256 - 8 * (reg + 1); }

static unsigned valueoffset(unsigned reg) {
  return 256 - sizeof(TValue) * (reg + 1);
}

static unsigned tagoffset(unsigned reg) {
  return valueoffset(reg) + offsetof(TValue, tt_);
}

static int32_t stackoffset(unsigned reg) {
  return cast_int(reg * sizeof(StackValue));
}

/* Numeric loops keep the stack base in r14. StackValue has bookkeeping
 * outside TValue, so copies write only the payload and tag. */
static void looptag(Code *code, unsigned reg, unsigned tag) {
  emit(code, 0x41, 0x80, 0xbe); /* cmp byte [r14 + offset], tag */
  word(code, stackoffset(reg) + offsetof(TValue, tt_));
  emit(code, tag);
}

static void load(Code *code, unsigned reg, unsigned target) {
  if (code->loop) {
    looptag(code, reg, LUA_VNUMINT);
    guard(code, 0x85);
    emit(code, 0x49, 0x8b, 0x86 + 8 * target);
    word(code, stackoffset(reg));
    return;
  }
  if (code->effects) {
    emit(code, 0x80, 0x7c, 0x24, tagoffset(reg), LUA_VNUMINT);
    guard(code, 0x85);
    emit(code, 0x48, 0x8b, 0x44 + 8 * target, 0x24, valueoffset(reg));
    return;
  }
  unsigned bit = 1u << reg;
  if (code->written & bit) {
    emit(code, 0x48, 0x8b, 0x44 + 8 * target, 0x24, tempoffset(reg));
    return;
  }
  unsigned offset = reg * sizeof(StackValue);
  if (!(code->checked & bit)) {
    emit(code, 0x80, 0xbf); /* cmp byte [rdi + displacement], integer tag */
    word(code, offset + offsetof(TValue, tt_));
    emit(code, LUA_VNUMINT);
    guard(code, 0x85);
    code->checked |= bit;
  }
  emit(code, 0x48, 0x8b, 0x87 + 8 * target); /* mov reg, [rdi + offset] */
  word(code, offset);
}

static void store(Code *code, unsigned reg) {
  emit(code, 0x48, 0x89, 0x44, 0x24, tempoffset(reg));
  code->written |= 1u << reg;
}

static int arithmetic(Code *code, const Proto *p, Instruction i) {
  OpCode op = GET_OPCODE(i);
  switch (op) {
  case OP_ADDI:
    load(code, GETARG_B(i), 0);
    emit(code, 0x48, 0x05); /* add rax, imm32 */
    word(code, GETARG_sC(i));
    return 1;
  case OP_ADDK:
  case OP_SUBK:
  case OP_MULK:
  case OP_BANDK:
  case OP_BORK:
  case OP_BXORK: {
    const TValue *constant = p->k + GETARG_C(i);
    if (!ttisinteger(constant))
      return 0;
    immediate(code, 1, ivalue(constant));
    op = cast(OpCode, OP_ADD + op - OP_ADDK);
    break;
  }
  case OP_ADD:
  case OP_SUB:
  case OP_MUL:
  case OP_BAND:
  case OP_BOR:
  case OP_BXOR:
    load(code, GETARG_C(i), 1);
    break;
  default:
    return 0;
  }
  load(code, GETARG_B(i), 0);
  switch (op) {
  case OP_ADD:
    emit(code, 0x48, 0x01, 0xc8);
    break;
  case OP_SUB:
    emit(code, 0x48, 0x29, 0xc8);
    break;
  case OP_MUL:
    emit(code, 0x48, 0x0f, 0xaf, 0xc1);
    break;
  case OP_BAND:
    emit(code, 0x48, 0x21, 0xc8);
    break;
  case OP_BOR:
    emit(code, 0x48, 0x09, 0xc8);
    break;
  case OP_BXOR:
    emit(code, 0x48, 0x31, 0xc8);
    break;
  default:
    return 0;
  }
  return 1;
}

/* Input is a verified leaf span. A rejected operation falls back to the
 * interpreter. The generated code writes only its result on success. */
static int generate(Code *code, const Proto *p, int length) {
  if (length < 3 || GET_OPCODE(p->code[length - 1]) != OP_RETURN1)
    return 0;
  emit(code, 0xf3, 0x0f, 0x1e, 0xfa); /* endbr64 */
  for (int pc = 0; pc < length - 1; ++pc) {
    Instruction i = p->code[pc];
    switch (GET_OPCODE(i)) {
    case OP_LOADI:
      immediate(code, 0, GETARG_sBx(i));
      break;
    case OP_LOADK: {
      const TValue *k = p->k + GETARG_Bx(i);
      if (!ttisinteger(k))
        return 0;
      immediate(code, 0, ivalue(k));
      break;
    }
    case OP_MOVE:
      load(code, GETARG_B(i), 0);
      break;
    case OP_UNM:
      load(code, GETARG_B(i), 0);
      emit(code, 0x48, 0xf7, 0xd8); /* neg rax */
      break;
    case OP_BNOT:
      load(code, GETARG_B(i), 0);
      emit(code, 0x48, 0xf7, 0xd0); /* not rax */
      break;
    default:
      if (!arithmetic(code, p, i))
        return 0;
      ++pc; /* skip the metamethod instruction */
      break;
    }
    unsigned reg = GETARG_A(i);
    if (pc == length - 2 && reg == GETARG_A(p->code[length - 1]))
      goto result; /* the last value is already in rax */
    store(code, reg);
  }
  load(code, GETARG_A(p->code[length - 1]), 0);
result:
  emit(code, 0x48, 0x89, 0x06); /* store result payload */
  emit(code, 0xc6, 0x46, offsetof(TValue, tt_), LUA_VNUMINT);
  emit(code, 0xb8, 1, 0, 0, 0, 0xc3); /* return success */
  return finish(code);
}

/* Capture code moves tagged values through rax/cl. r8d records the writes
 * in this invocation. Lua state changes only after the caller validates the
 * successful exit and applies the pending values with ordinary barriers. */
static void loadvalue(Code *code, unsigned reg) {
  emit(code, 0x48, 0x8b, 0x44, 0x24, valueoffset(reg));
  emit(code, 0x0f, 0xb6, 0x4c, 0x24, tagoffset(reg));
}

static void storevalue(Code *code, unsigned reg) {
  emit(code, 0x48, 0x89, 0x44, 0x24, valueoffset(reg));
  emit(code, 0x88, 0x4c, 0x24, tagoffset(reg));
}

static unsigned captureoffset(unsigned i) {
  return offsetof(LClosure, upvals) + sizeof(UpVal *) * i;
}

static void captureguards(Code *code, unsigned captures) {
  for (unsigned i = 0; i + 1 < captures; ++i) {
    emit(code, 0x4c, 0x8b, 0x4a, captureoffset(i)); /* r9 = upvalue[i] */
    for (unsigned j = i + 1; j < captures; ++j) {
      emit(code, 0x4c, 0x3b, 0x4a, captureoffset(j));
      guard(code, 0x84); /* aliased binding */
    }
  }
}

static void loadcapture(Code *code, unsigned capture) {
  emit(code, 0x4c, 0x8b, 0x4a, captureoffset(capture));
  emit(code, 0x4d, 0x8b, 0x49, offsetof(UpVal, v)); /* r9 = upvalue->v.p */
  emit(code, 0x49, 0x8b, 0x01);
  emit(code, 0x41, 0x0f, 0xb6, 0x49, offsetof(TValue, tt_));
}

/* A read leaf can call the ordinary raw hash probes. r12-r15 hold the
 * state, closure, function slot and hook mask. The result count requested
 * by the caller is kept above the tagged temporaries. */
enum { LOOKUP_FRAME = SERIAL_LOOKUP_REGISTERS * sizeof(TValue) + 8 };

_Static_assert(sizeof(TValue) == 16, "lookup loads require 16-byte values");
_Static_assert(LOOKUP_FRAME % 16 == 8 && LOOKUP_FRAME <= 136,
               "lookup temporaries require aligned calls and byte offsets");

static unsigned lookupslot(unsigned reg) { return reg * sizeof(TValue); }

static void lookupvalue(Code *code, unsigned reg) {
  emit(code, 0xf3, 0x0f, 0x6f, 0x44, 0x24, lookupslot(reg));
}

static void lookupstore(Code *code, unsigned reg) {
  emit(code, 0xf3, 0x0f, 0x7f, 0x44, 0x24, lookupslot(reg));
}

static void lookupcapture(Code *code, unsigned capture) {
  emit(code, 0x49, 0x8b, 0x85); /* rax = r13->upvals[capture] */
  word(code, cast_int(captureoffset(capture)));
  emit(code, 0x48, 0x8b, 0x40, offsetof(UpVal, v)); /* rax = upvalue->v.p */
}

static void lookuptable(Code *code, unsigned reg, int capture) {
  if (capture)
    lookupcapture(code, reg);
  else
    emit(code, 0x48, 0x8d, 0x44, 0x24, lookupslot(reg));
  emit(code, 0x80, 0x78, offsetof(TValue, tt_), ctb(LUA_VTABLE));
  guard(code, 0x85);
  emit(code, 0x48, 0x8b, 0x38); /* rdi = table */
}

static void lookupcall(Code *code, uintptr_t target, unsigned out) {
  emit(code, 0x48, 0x8d, 0x54, 0x24, lookupslot(out)); /* rdx = output */
  immediate(code, 0, cast(lua_Integer, target));
  emit(code, 0xff, 0xd0, 0xa8, 0x0f); /* call rax; test returned base tag */
  guard(code, 0x84);                  /* a miss can require __index */
}

static void lookuparray(Code *code, unsigned out, unsigned index) {
  /* The pinned Lua array stores tags after the length hint and payloads
   * before the array base. A miss or hash key uses the portable read path. */
  emit(code, 0x81, 0xbf);
  word(code, offsetof(Table, asize));
  word(code, index);
  guard(code, 0x82); /* asize < index */
  emit(code, 0x48, 0x8b, 0x87);
  word(code, offsetof(Table, array));
  emit(code, 0x0f, 0xb6, 0x88);
  word(code, sizeof(unsigned) + index - 1);
  emit(code, 0xf6, 0xc1, 0x0f);
  guard(code, 0x84);
  emit(code, 0x48, 0x8b, 0x80);
  word(code, -cast_int(index * sizeof(Value)));
  emit(code, 0x48, 0x89, 0x44, 0x24, lookupslot(out));
  emit(code, 0x88, 0x4c, 0x24, lookupslot(out) + offsetof(TValue, tt_));
}

static void lookupexit(Code *code) {
  emit(code, 0x48, 0x81, 0xc4); /* restore the temporary frame */
  word(code, LOOKUP_FRAME);
  emit(code, 0x41, 0x5f, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c, 0xc3);
}

static void lookupresults(Code *code, unsigned first, unsigned count,
                          unsigned steps) {
  /* The common commit routine consumes these contiguous live values
   * while the generated frame still owns them. */
  emit(code, 0x4c, 0x89, 0xe7, 0x4c, 0x89, 0xf6, 0x44, 0x89, 0xfa);
  emit(code, 0x8b, 0x8c, 0x24);
  word(code, LOOKUP_FRAME - 8);
  emit(code, 0x41, 0xb8);
  word(code, (steps << 8) | count);
  emit(code, 0x4c, 0x8d, 0x4c, 0x24, lookupslot(first));
  immediate(code, 0, cast(lua_Integer, cast(uintptr_t, seriallookupresults)));
  emit(code, 0xff, 0xd0);
  lookupexit(code);
}

/* readlength has already proved initialization, operand bounds and the
 * fixed return shape. Compile just the leaves that perform table reads. */
static int generatelookup(Code *code, const Proto *p, int length) {
  if (p->maxstacksize > SERIAL_LOOKUP_REGISTERS)
    return 0;
  emit(code, 0xf3, 0x0f, 0x1e, 0xfa, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
       0x41, 0x57);
  emit(code, 0x48, 0x81, 0xec);
  word(code, LOOKUP_FRAME);
  emit(code, 0x49, 0x89, 0xfc, 0x49, 0x89, 0xf5, 0x49, 0x89, 0xd6, 0x41,
       0x89, 0xcf);
  emit(code, 0x44, 0x89, 0x84, 0x24); /* save r8d above the temporaries */
  word(code, LOOKUP_FRAME - 8);
  for (unsigned i = 0; i < p->numparams; ++i) {
    emit(code, 0xf3, 0x41, 0x0f, 0x6f, 0x86); /* xmm0 = func[i + 1] */
    word(code, stackoffset(i + 1));
    lookupstore(code, i);
  }
  int reads = 0;
  for (int pc = 0; pc < length; ++pc) {
    Instruction ins = p->code[pc];
    unsigned a = GETARG_A(ins), b = GETARG_B(ins), c = GETARG_C(ins);
    OpCode op = GET_OPCODE(ins);
    switch (op) {
    case OP_MOVE:
      lookupvalue(code, b);
      lookupstore(code, a);
      break;
    case OP_LOADK:
      immediate(code, 0,
                cast(lua_Integer, cast(uintptr_t, p->k + GETARG_Bx(ins))));
      emit(code, 0xf3, 0x0f, 0x6f, 0x00);
      lookupstore(code, a);
      break;
    case OP_GETUPVAL:
      lookupcapture(code, b);
      emit(code, 0xf3, 0x0f, 0x6f, 0x00);
      lookupstore(code, a);
      break;
    case OP_GETTABUP:
    case OP_GETFIELD:
      lookuptable(code, b, op == OP_GETTABUP);
      immediate(code, 6, cast(lua_Integer, cast(uintptr_t, tsvalue(p->k + c))));
      lookupcall(code, cast(uintptr_t, luaH_getshortstr), a);
      ++reads;
      break;
    case OP_GETTABLE:
      lookuptable(code, b, 0);
      emit(code, 0x48, 0x8d, 0x74, 0x24, lookupslot(c));
      lookupcall(code, cast(uintptr_t, luaH_get), a);
      ++reads;
      break;
    case OP_GETI:
      if (c == 0)
        return 0;
      lookuptable(code, b, 0);
      lookuparray(code, a, c);
      ++reads;
      break;
    case OP_RETURN0:
    case OP_RETURN1:
    case OP_RETURN: {
      if (reads == 0)
        return 0;
      unsigned count = op == OP_RETURN0 ? 0 : op == OP_RETURN1 ? 1 : b - 1;
      lookupresults(code, count == 0 ? 0 : a, count, cast_uint(length));
      unsigned miss = code->used;
      emit(code, 0x31, 0xc0); /* fall back with the original call frame */
      lookupexit(code);
      for (unsigned i = 0; i < code->guard_count; ++i)
        linkbranch(code, code->guards[i], miss);
      return !code->too_large;
    }
    default:
      return 0;
    }
  }
  return 0;
}

static void stagecapture(Code *code, unsigned reg, unsigned capture) {
  loadvalue(code, reg);
  unsigned offset = capture * sizeof(TValue);
  emit(code, 0x48, 0x89, 0x46, offset);
  emit(code, 0x88, 0x4e, offset + offsetof(TValue, tt_));
  emit(code, 0x41, 0x83, 0xc8, 1u << capture); /* r8d |= capture bit */
}

static void stringlength(Code *code, unsigned reg) {
  emit(code, 0x0f, 0xb6, 0x4c, 0x24, tagoffset(reg));
  emit(code, 0x80, 0xe1, 0x0f, 0x80, 0xf9, LUA_TSTRING); /* base type */
  guard(code, 0x85);
  emit(code, 0x4c, 0x8b, 0x4c, 0x24, valueoffset(reg));
  emit(code, 0x49, 0x0f, 0xbe, 0x41, offsetof(TString, shrlen));
  emit(code, 0x48, 0x85, 0xc0); /* short-string lengths are nonnegative */
  unsigned short_string = branch(code, 0x89);
  emit(code, 0x49, 0x8b, 0x41, offsetof(TString, u.lnglen));
  linkbranch(code, short_string, code->used);
}

typedef struct Branch {
  unsigned at;
  int pc;
} Branch;

static int generateeffects(Code *code, const Proto *p, unsigned reachable) {
  unsigned labels[SERIAL_INSTRUCTIONS];
  Branch branches[SERIAL_INSTRUCTIONS];
  unsigned count = 0;
  code->effects = 1;
  emit(code, 0xf3, 0x0f, 0x1e, 0xfa);
  emit(code, 0x45, 0x31, 0xc0); /* clear pending capture bits */
  captureguards(code, p->sizeupvalues);
  for (unsigned reg = 0; reg < p->numparams; ++reg) {
    unsigned offset = reg * sizeof(StackValue);
    emit(code, 0x48, 0x8b, 0x47, offset);
    emit(code, 0x0f, 0xb6, 0x4f, offset + offsetof(TValue, tt_));
    storevalue(code, reg);
  }
  for (int pc = 0; pc < p->sizecode; ++pc) {
    if (!(reachable & (1u << pc)))
      continue;
    labels[pc] = code->used;
    Instruction i = p->code[pc];
    unsigned a = GETARG_A(i), b = GETARG_B(i);
    unsigned tag = LUA_VNUMINT;
    switch (GET_OPCODE(i)) {
    case OP_GETUPVAL:
      loadcapture(code, b);
      storevalue(code, a);
      continue;
    case OP_SETUPVAL:
      stagecapture(code, a, b);
      continue;
    case OP_EQK:
      emit(code, 0x80, 0x7c, 0x24, tagoffset(a), rawtt(p->k + b));
      branches[count++] = (Branch){branch(code, GETARG_k(i) ? 0x84 : 0x85),
                                   pc + 2 + GETARG_sJ(p->code[pc + 1])};
      continue;
    case OP_JMP:
      branches[count++] = (Branch){branch(code, 0), pc + 1 + GETARG_sJ(i)};
      continue;
    case OP_MOVE:
      loadvalue(code, b);
      storevalue(code, a);
      continue;
    case OP_LEN:
      stringlength(code, b);
      break;
    case OP_LOADI:
      immediate(code, 0, GETARG_sBx(i));
      break;
    case OP_LOADTRUE:
    case OP_LOADFALSE:
      emit(code, 0x31, 0xc0);
      tag = GET_OPCODE(i) == OP_LOADTRUE ? LUA_VTRUE : LUA_VFALSE;
      break;
    case OP_UNM:
      load(code, b, 0);
      emit(code, 0x48, 0xf7, 0xd8);
      break;
    case OP_BNOT:
      load(code, b, 0);
      emit(code, 0x48, 0xf7, 0xd0);
      break;
    case OP_RETURN0:
      emit(code, 0x44, 0x89, 0xc0); /* result = (pending bits << 2) | 2 */
      emit(code, 0x8d, 0x04, 0x85, 2, 0, 0, 0, 0xc3);
      continue;
    default:
      if (!arithmetic(code, p, i))
        return 0;
      break;
    }
    emit(code, 0x48, 0x89, 0x44, 0x24, valueoffset(a));
    emit(code, 0xc6, 0x44, 0x24, tagoffset(a), tag);
  }
  for (unsigned j = 0; j < count; ++j)
    linkbranch(code, branches[j].at, labels[branches[j].pc]);
  return finish(code);
}

/* SysV x86-64 loop code holds L, CallInfo and base in r12, r13, r14.
 * The stack remains canonical across native calls and interpreter exits. */
static void loopload(Code *code, unsigned reg) {
  emit(code, 0x49, 0x8b, 0x86); /* mov rax, [r14 + offset] */
  word(code, stackoffset(reg));
  emit(code, 0x41, 0x0f, 0xb6, 0x8e); /* movzx ecx, byte [r14 + offset] */
  word(code, stackoffset(reg) + offsetof(TValue, tt_));
}

static void loopstore(Code *code, unsigned reg, int tag) {
  emit(code, 0x49, 0x89, 0x86); /* mov [r14 + offset], rax */
  word(code, stackoffset(reg));
  if (tag < 0) {
    emit(code, 0x41, 0x88, 0x8e); /* mov byte [r14 + offset], cl */
    word(code, stackoffset(reg) + offsetof(TValue, tt_));
  } else {
    emit(code, 0x41, 0xc6, 0x86); /* mov byte [r14 + offset], imm8 */
    word(code, stackoffset(reg) + offsetof(TValue, tt_));
    emit(code, tag);
  }
}

static void loopcapture(Code *code, unsigned capture) {
  emit(code, 0x49, 0x8b, 0x96); /* rdx = closure from the function slot */
  word(code, -cast_int(sizeof(StackValue)));
  emit(code, 0x48, 0x8b, 0x92); /* rdx = closure->upvals[capture] */
  word(code, captureoffset(capture));
  emit(code, 0x48, 0x8b, 0x52, offsetof(UpVal, v)); /* rdx = upvalue->v.p */
}

static void looploadrdx(Code *code) {
  emit(code, 0x48, 0x8b, 0x02, 0x0f, 0xb6, 0x4a, offsetof(TValue, tt_));
}

static void loophooks(Code *code) {
  _Static_assert(sizeof(((lua_State *)0)->hookmask) == 4,
                 "the loop emitter checks a 32-bit hook mask");
  emit(code, 0x41, 0x83, 0xbc, 0x24); /* cmp dword [r12 + offset], 0 */
  word(code, offsetof(lua_State, hookmask));
  emit(code, 0);
  guard(code, 0x85);
}

static void loopcall(Code *code, const Instruction *pc) {
  Instruction i = *pc;
  emit(code, 0x4c, 0x89, 0xe7, 0x4c, 0x89, 0xee); /* rdi = L, rsi = ci */
  immediate(code, 2, cast(lua_Integer, (uintptr_t)pc));
  emit(code, 0x49, 0x8d, 0x8e); /* rcx = function slot */
  word(code, stackoffset(GETARG_A(i)));
  emit(code, 0x41, 0xb8);
  word(code, GETARG_B(i));
  emit(code, 0x41, 0xb9);
  word(code, GETARG_C(i));
  immediate(code, 0, cast(lua_Integer, (uintptr_t)serialloopcall));
  emit(code, 0xff, 0xd0, 0x48, 0x85, 0xc0); /* call rax; test rax, rax */
  guard(code, 0x84);
  emit(code, 0x49, 0x89, 0xc6); /* r14 = current stack base */
  ++code->resume;
  loophooks(code); /* hooks enabled by the call start at the next opcode */
}

static int loopfield(const TValue *receiver, TString *key, StkId result) {
  if (!ttistable(receiver))
    return 0;
  Table *table = hvalue(receiver);
  lu_byte tag = luaH_getshortstr(table, key, s2v(result));
  if (!tagisempty(tag))
    return 1;
  if (table->metatable != NULL)
    return 0;
  setnilvalue2s(result);
  return 1;
}

static void loopgetfield(Code *code, const Proto *p, Instruction i) {
  if (GET_OPCODE(i) == OP_GETTABUP) {
    loopcapture(code, GETARG_B(i)); /* rdx = receiver */
    emit(code, 0x48, 0x89, 0xd7);   /* rdi = receiver */
  } else {
    emit(code, 0x49, 0x8d, 0xbe); /* rdi = &base[B] */
    word(code, stackoffset(GETARG_B(i)));
  }
  immediate(code, 6, cast(lua_Integer, (uintptr_t)tsvalue(p->k + GETARG_C(i))));
  emit(code, 0x49, 0x8d, 0x96); /* rdx = &base[A] */
  word(code, stackoffset(GETARG_A(i)));
  immediate(code, 0, cast(lua_Integer, (uintptr_t)loopfield));
  emit(code, 0xff, 0xd0, 0x85, 0xc0);
  guard(code, 0x84);
}

static void loopleave(Code *code) {
  emit(code, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c);
}

static void loopreturn(Code *code, int pc) {
  emit(code, 0xb8); /* return the next bytecode offset */
  word(code, pc);
  loopleave(code);
  emit(code, 0xc3);
}

static int loopvector(lua_State *L, CallInfo *ci, StkId base, int pc) {
  const Proto *p = clLvalue(s2v(ci->func.p))->p;
  return cast_int(serialvectorloop(L, ci, p, base, p->code + pc) - p->code);
}

/* A native guard at the start has yet to execute any of this iteration.
 * The vector executor can still accept it using the live numeric types. */
static void loopvectorreturn(Code *code, int pc) {
  emit(code, 0x4c, 0x89, 0xe7, 0x4c, 0x89, 0xee, 0x4c, 0x89, 0xf2);
  emit(code, 0xb9); /* ecx = bytecode offset */
  word(code, pc);
  immediate(code, 0, cast(lua_Integer, (uintptr_t)loopvector));
  loopleave(code);
  emit(code, 0xff, 0xe0); /* tail jump to the C executor */
}

static void loopfooter(Code *code, unsigned first, unsigned control, int end) {
  code->resume = end;
  loophooks(code);
  for (unsigned reg = control; reg <= control + 2; ++reg) {
    looptag(code, reg, LUA_VNUMINT);
    guard(code, 0x85);
  }
  emit(code, 0x49, 0x83, 0xbe); /* cmp qword [r14 + count], 0 */
  word(code, stackoffset(control));
  emit(code, 0);
  unsigned complete = branch(code, 0x84);
  emit(code, 0x49, 0xff, 0x8e); /* dec qword [r14 + count] */
  word(code, stackoffset(control));
  emit(code, 0x49, 0x8b, 0x86); /* rax = step */
  word(code, stackoffset(control + 1));
  emit(code, 0x49, 0x01, 0x86); /* add [r14 + index], rax */
  word(code, stackoffset(control + 2));
  unsigned backedge = branch(code, 0);
  linkbranch(code, backedge, first);
  linkbranch(code, complete, code->used);
  loopreturn(code, end + 1);
}

static int generateloop(Code *code, const Proto *p, int start, int end) {
  code->loop = 1;
  emit(code, 0xf3, 0x0f, 0x1e, 0xfa);             /* endbr64 */
  emit(code, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56); /* save r12-r14 */
  emit(code, 0x49, 0x89, 0xfc, 0x49, 0x89, 0xf5, 0x49, 0x89, 0xd6);
  unsigned first = code->used;
  for (int pc = start; pc < end; ++pc) {
    Instruction i = p->code[pc];
    unsigned a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i);
    code->resume = pc;
    switch (GET_OPCODE(i)) {
    case OP_MOVE:
      if (b >= p->maxstacksize)
        return 0;
      loopload(code, b);
      loopstore(code, a, -1);
      break;
    case OP_GETUPVAL:
      if (b >= cast_uint(p->sizeupvalues))
        return 0;
      loopcapture(code, b);
      looploadrdx(code);
      loopstore(code, a, -1);
      break;
    case OP_GETTABUP:
    case OP_GETFIELD:
      if (c >= cast_uint(p->sizek) || !ttisshrstring(p->k + c) ||
          b >= (GET_OPCODE(i) == OP_GETTABUP ? cast_uint(p->sizeupvalues)
                                             : p->maxstacksize))
        return 0;
      loopgetfield(code, p, i);
      break;
    case OP_LOADK:
      if (GETARG_Bx(i) >= p->sizek)
        return 0;
      immediate(code, 2, cast(lua_Integer, (uintptr_t)(p->k + GETARG_Bx(i))));
      looploadrdx(code);
      loopstore(code, a, -1);
      break;
    case OP_LOADI:
      immediate(code, 0, GETARG_sBx(i));
      loopstore(code, a, LUA_VNUMINT);
      break;
    case OP_LOADTRUE:
    case OP_LOADFALSE:
      emit(code, 0x31, 0xc0);
      loopstore(code, a, GET_OPCODE(i) == OP_LOADTRUE ? LUA_VTRUE : LUA_VFALSE);
      break;
    case OP_CALL:
      if (b == 0 || c == 0 || a + b > p->maxstacksize ||
          a + c - 1 > p->maxstacksize)
        return 0;
      loopcall(code, p->code + pc);
      break;
    case OP_ADDI:
    case OP_ADDK:
    case OP_SUBK:
    case OP_MULK:
    case OP_BANDK:
    case OP_BORK:
    case OP_BXORK:
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_BAND:
    case OP_BOR:
    case OP_BXOR: {
      OpCode op = GET_OPCODE(i);
      OpCode companion = op == OP_ADDI  ? OP_MMBINI
                         : op >= OP_ADD ? OP_MMBIN
                                        : OP_MMBINK;
      if (++pc >= end || GET_OPCODE(p->code[pc]) != companion ||
          b >= p->maxstacksize || (op >= OP_ADD && c >= p->maxstacksize) ||
          (companion == OP_MMBINK && c >= cast_uint(p->sizek)) ||
          !arithmetic(code, p, i))
        return 0;
      loopstore(code, a, LUA_VNUMINT);
      break;
    }
    default:
      return 0;
    }
    if (a >= p->maxstacksize)
      return 0;
  }
  loopfooter(code, first, GETARG_A(p->code[end]), end);
  unsigned exit = 0;
  int prior = -1;
  for (unsigned j = 0; j < code->guard_count; ++j) {
    int resume = code->resumes[j];
    if (resume != prior) {
      exit = code->used;
      if (resume == start && serialvectorcandidate(p, p->code + start))
        loopvectorreturn(code, resume);
      else
        loopreturn(code, resume);
      prior = resume;
    }
    linkbranch(code, code->guards[j], exit);
  }
  return !code->too_large;
}

static int serialcancompile(SerialGlobal *g) {
  /* Embedders with their own allocator retain control of the storage budget. */
  return g->heap.allocator == luaL_alloc &&
         g->native_pages < SERIAL_NATIVE_PAGES;
}

static SerialNative publishcode(SerialGlobal *g, const Code *code) {
  void *page = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page == MAP_FAILED)
    return NULL;
  memcpy(page, code->bytes, code->used);
  if (mprotect(page, CODE_SIZE, PROT_READ | PROT_EXEC) != 0) {
    munmap(page, CODE_SIZE);
    return NULL;
  }
  ++g->native_pages;
  return cast(SerialNative, page);
}

SerialNative serialcompile(lua_State *L, const Proto *p, int length,
                           unsigned reachable) {
  SerialGlobal *g = cast(SerialGlobal *, G(L));
  if (!serialcancompile(g))
    return NULL;
  Code code = {0};
  if (!(reachable ? generateeffects(&code, p, reachable)
                  : generate(&code, p, length)))
    return NULL;
  return publishcode(g, &code);
}

SerialNative serialcompilelookup(lua_State *L, const Proto *p, int length) {
  SerialGlobal *g = cast(SerialGlobal *, G(L));
  if (!serialcancompile(g))
    return NULL;
  Code code = {0};
  return generatelookup(&code, p, length) ? publishcode(g, &code) : NULL;
}

SerialNative serialcompileloop(lua_State *L, const Proto *p,
                               unsigned short *body) {
  SerialGlobal *g = cast(SerialGlobal *, G(L));
  if (!serialcancompile(g))
    return NULL;
  for (int i = 0; i < p->sizecode && i < USHRT_MAX; ++i) {
    Instruction prep = p->code[i];
    if (GET_OPCODE(prep) != OP_FORPREP)
      continue;
    int length = GETARG_Bx(prep);
    if (length == 0 || length > SERIAL_INSTRUCTIONS ||
        length >= p->sizecode - i - 1)
      continue;
    int end = i + 1 + length;
    Instruction loop = p->code[end];
    if (GET_OPCODE(loop) != OP_FORLOOP || GETARG_A(loop) != GETARG_A(prep) ||
        GETARG_A(loop) + 2 >= p->maxstacksize || GETARG_Bx(loop) != length + 1)
      continue;
    Code code = {0};
    if (!generateloop(&code, p, i + 1, end))
      continue;
    SerialNative native = publishcode(g, &code);
    if (native != NULL)
      *body = cast(unsigned short, i + 1);
    return native;
  }
  return NULL;
}

void serialfreecompiled(lua_State *L, SerialProto *proto) {
  if (proto->callback_size != 0) {
    serialcallbackfree(L, proto->callback);
    return;
  }
  SerialNative native = proto->native;
  if (native != NULL) {
    SerialGlobal *g = cast(SerialGlobal *, G(L));
    munmap(cast(void *, native), CODE_SIZE);
    --g->native_pages;
  }
}
