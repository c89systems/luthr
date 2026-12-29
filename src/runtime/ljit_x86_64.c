/* System V x86-64 loop emitter. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "laccess.h"
#include "lbuiltin.h"
#include "ldebug.h"
#include "lfunc.h"
#include "ljit.h"
#include "ljitcall.h"
#include "lopcodes.h"
#include "lscheduler.h"
#include "ltableaccess.h"
#include "ltask.h"
#include "lvm.h"

/* Keep the growing emitters together, away from hot interpreter code. */
#define CODEGEN __attribute__((noinline, cold, section(".luthr_codegen")))

/* r12 = frame, r13 = Lua registers, r14 = thread, r15d = poll budget,
** ebx = side-exit PC.
** Generated code uses the interpreter's publication protocol for shared
** cell reads and its C accessors for operations with barriers. */
typedef struct Emitter {
  unsigned char *code, *next, *end;
  uint16_t exits[384];
  unsigned nexits;
  unsigned array_borrows, capture_borrows;
  int failed, table_writes, integer_reads, array_batch, iteration_budget, scan;
} Emitter;

typedef struct NativeJump {
  uint16_t patch, target;
} NativeJump;

/* Keep pending fixups in the worker's small stack frame. Only the offsets
** in this compilation are compact. Emitted branches still use rel32. */
static CODEGEN uint16_t codeoffset (Emitter *e, const unsigned char *address) {
  size_t offset = cast_sizet(address - e->code);
  if (offset > UINT16_MAX) {
    e->failed = 1;
    return 0;
  }
  return cast(uint16_t, offset);
}

static CODEGEN NativeJump pendingjump (Emitter *e, unsigned char *patch,
                                        unsigned target) {
  if (target > UINT16_MAX) {
    e->failed = 1;
    return (NativeJump){0, 0};
  }
  return (NativeJump){codeoffset(e, patch), cast(uint16_t, target)};
}

static void writebytes (Emitter *e, const void *bytes, size_t count) {
  if (count > cast_sizet(e->end - e->next)) e->failed = 1;
  if (!e->failed) {
    memcpy(e->next, bytes, count);
    e->next += count;
  }
}

#define emit(e, ...) \
  writebytes((e), (const unsigned char[]){__VA_ARGS__}, \
             sizeof((const unsigned char[]){__VA_ARGS__}))

static void word (Emitter *e, unsigned value) {
  writebytes(e, &value, sizeof(value));
}

static void immediate (Emitter *e, unsigned reg, uint64_t value) {
  emit(e, 0x48 | (reg >> 3), 0xb8 + (reg & 7));  /* movabs reg, imm64 */
  writebytes(e, &value, sizeof(value));
}

static unsigned char *branch (Emitter *e, unsigned condition) {
  unsigned char *patch;
  if (condition == 0) emit(e, 0xe9);         /* jmp rel32 */
  else emit(e, 0x0f, condition);             /* jcc rel32 */
  patch = e->next;
  word(e, 0);
  return patch;
}

enum {
  ABOVE_EQUAL = 0x83, EQUAL = 0x84, NOT_EQUAL = 0x85, BE = 0x86,
  NEGATIVE = 0x88, NONNEGATIVE = 0x89, LESS_EQUAL = 0x8e
};

static void linkbranch (Emitter *e, unsigned char *patch,
                        const unsigned char *target) {
  if (!e->failed) {
    int32_t displacement = cast(int32_t, target - (patch + sizeof(int32_t)));
    memcpy(patch, &displacement, sizeof(displacement));
  }
}

static void exitif (Emitter *e, unsigned condition) {
  if (e->nexits == sizeof(e->exits) / sizeof(e->exits[0])) {
    e->failed = 1;
    return;
  }
  e->exits[e->nexits++] = codeoffset(e, branch(e, condition));
}

static CODEGEN void linkexits (Emitter *e, unsigned first) {
  while (e->nexits > first)
    linkbranch(e, e->code + e->exits[--e->nexits], e->next);
}

static unsigned slot (unsigned reg) {
  return reg * sizeof(StackValue);
}

static unsigned tagoffset (unsigned reg) {
  return slot(reg) + offsetof(TValue, tt_);
}

static void loadvalue (Emitter *e, unsigned reg) {
  emit(e, 0x49, 0x8b, 0x85);  /* mov rax, [r13 + payload] */
  word(e, slot(reg));
}

static void storevalue (Emitter *e, unsigned reg) {
  emit(e, 0x49, 0x89, 0x85);  /* mov [r13 + payload], rax */
  word(e, slot(reg));
}

static void storetag (Emitter *e, unsigned reg, unsigned tag) {
  emit(e, 0x41, 0xc6, 0x85);  /* mov byte [r13 + tag], imm8 */
  word(e, tagoffset(reg));
  emit(e, tag);
}

static void comparetag (Emitter *e, unsigned reg, unsigned tag) {
  emit(e, 0x41, 0x80, 0xbd);  /* cmp byte [r13 + tag], imm8 */
  word(e, tagoffset(reg));
  emit(e, tag);
}

static void negate (Emitter *e, unsigned a, unsigned b) {
  unsigned char *floating, *done;
  comparetag(e, b, LUA_VNUMINT);
  floating = branch(e, NOT_EQUAL);
  loadvalue(e, b);
  emit(e, 0x48, 0xf7, 0xd8);  /* neg rax, with Lua's integer wraparound */
  storevalue(e, a);
  storetag(e, a, LUA_VNUMINT);
  done = branch(e, 0);
  linkbranch(e, floating, e->next);
  comparetag(e, b, LUA_VNUMFLT);
  exitif(e, NOT_EQUAL);
  loadvalue(e, b);
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63);  /* btc rax, 63: flip the double sign */
  storevalue(e, a);
  storetag(e, a, LUA_VNUMFLT);
  linkbranch(e, done, e->next);
}

static void opcodepc (Emitter *e, unsigned offset) {
  emit(e, 0xbb);  /* mov ebx, imm32 */
  word(e, offset);
}

static void checkbudget (Emitter *e, unsigned instructions) {
  _Static_assert(LUA_READ_MAX_WORDS <= INT8_MAX, "loop budget fits an immediate");
  emit(e, 0x41, 0x83, 0xff, instructions);  /* cmp r15d, work */
  exitif(e, BE);
}

static void beginstep (Emitter *e, unsigned offset) {
  opcodepc(e, offset);
  if (!e->iteration_budget) checkbudget(e, 1);
}

static void charge (Emitter *e) {
  emit(e, 0x41, 0xff, 0xcf);  /* dec r15d */
}

static void loadbudget (Emitter *e) {
  emit(e, 0x45, 0x8b, 0xbe);  /* mov r15d, [r14 + poll_remaining] */
  word(e, offsetof(lua_State, poll_remaining));
}

static void savebudget (Emitter *e) {
  emit(e, 0x45, 0x89, 0xbe);  /* mov [r14 + poll_remaining], r15d */
  word(e, offsetof(lua_State, poll_remaining));
}

static void checkhooks (Emitter *e) {
  _Static_assert(sizeof(l_signalT) == 4, "x86 hook test loads a dword");
  emit(e, 0x41, 0x83, 0xbe);  /* cmp dword [r14 + hookmask], 0 */
  word(e, offsetof(lua_State, hookmask));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
}


static CODEGEN void loadfloat (Emitter *e, unsigned reg, unsigned xmm) {
  unsigned char *numeric, *done;
  comparetag(e, reg, LUA_VNUMFLT);
  numeric = branch(e, NOT_EQUAL);
  emit(e, 0xf2, 0x41, 0x0f, 0x10, 0x85 + 8 * xmm);  /* movsd xmm, m64 */
  word(e, slot(reg));
  done = branch(e, 0);
  linkbranch(e, numeric, e->next);
  comparetag(e, reg, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  emit(e, 0xf2, 0x49, 0x0f, 0x2a, 0x85 + 8 * xmm);  /* cvtsi2sd xmm, m64 */
  word(e, slot(reg));
  linkbranch(e, done, e->next);
}

/* Keep the accumulator in rax or xmm0 until the final operation.
** The two paths never mix integer wraparound and floating-point rounding. */
static void arith (Emitter *e, const Proto *p, const Instruction *first,
                   unsigned count) {
  unsigned char *asfloat, *rightfloat = NULL, *done = NULL;
  unsigned a = GETARG_A(*first), b = GETARG_B(*first), c = GETARG_C(*first);
  OpCode op = GET_OPCODE(*first);
  int registers = op == OP_ADD || op == OP_SUB || op == OP_MUL;
  unsigned i;
  if (registers || op == OP_ADDI || ttisinteger(&p->k[c])) {
    comparetag(e, b, LUA_VNUMINT);
    asfloat = branch(e, NOT_EQUAL);
    if (registers) {
      comparetag(e, c, LUA_VNUMINT);
      rightfloat = branch(e, NOT_EQUAL);
    }
    loadvalue(e, b);
    for (i = 0; i < count; ++i) {
      Instruction ins = first[2 * i];
      OpCode step = GET_OPCODE(ins);
      if (i == 0 && registers) {
        emit(e, 0x49, 0x8b, 0x95);  /* mov rdx, [r13 + payload] */
        word(e, slot(c));
      }
      else {
        lua_Integer k = step == OP_ADDI ? GETARG_sC(ins) :
                        ivalue(&p->k[GETARG_C(ins)]);
        if (INT32_MIN <= k && k <= INT32_MAX) {
          /* The 64-bit forms sign-extend their immediate operand. */
          if (step == OP_MULK) { emit(e, 0x48, 0x69, 0xc0); }
          else { emit(e, 0x48, step == OP_SUBK ? 0x2d : 0x05); }
          word(e, cast_uint(k));
          continue;
        }
        immediate(e, 2, l_castS2U(k));
      }
      if (step == OP_MUL || step == OP_MULK)
        emit(e, 0x48, 0x0f, 0xaf, 0xc2);  /* imul rax, rdx */
      else emit(e, 0x48, step == OP_SUB || step == OP_SUBK ? 0x29 : 0x01, 0xd0);
    }
    storevalue(e, a);
    storetag(e, a, LUA_VNUMINT);
    done = branch(e, 0);
    linkbranch(e, asfloat, e->next);
    if (rightfloat != NULL) linkbranch(e, rightfloat, e->next);
  }
  loadfloat(e, b, 0);
  for (i = 0; i < count; ++i) {
    Instruction ins = first[2 * i];
    OpCode step = GET_OPCODE(ins);
    if (i == 0 && registers) loadfloat(e, c, 1);
    else {
      const TValue *k = step == OP_ADDI ? NULL : &p->k[GETARG_C(ins)];
      immediate(e, 2, k ? val_(k).bits : l_castS2U(GETARG_sC(ins)));
      if (k && ttisfloat(k)) { emit(e, 0x66, 0x48, 0x0f, 0x6e, 0xca); }
      else { emit(e, 0xf2, 0x48, 0x0f, 0x2a, 0xca); }
    }
    emit(e, 0xf2, 0x0f, step == OP_SUB || step == OP_SUBK ? 0x5c :
                        step == OP_MUL || step == OP_MULK ? 0x59 : 0x58, 0xc1);
  }
  emit(e, 0xf2, 0x41, 0x0f, 0x11, 0x85);  /* movsd [r13 + payload], xmm0 */
  word(e, slot(a));
  storetag(e, a, LUA_VNUMFLT);
  if (done != NULL) linkbranch(e, done, e->next);
}


static void divide (Emitter *e, OpCode op, unsigned a, unsigned b,
                    lua_Unsigned divisor) {
  comparetag(e, b, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  loadvalue(e, b);
  if (op == OP_MODK && (divisor & (divisor - 1)) == 0) {
    immediate(e, 2, divisor - 1);
    emit(e, 0x48, 0x21, 0xd0);  /* and rax, rdx */
  }
  else {
    unsigned char *done = NULL;
    /* Small divisors cover at least 48 dividend bits. Keep one path
    ** for larger divisors where the guard can alternate frequently. */
    if (op == OP_MODK && divisor <= UINT16_MAX) {
      /* With M = ceil(2^64/d), 0 <= x < M implies x*d < 2^64.
      ** The fractional part of x*M/2^64 lies in [r/d, (r+1)/d),
      ** where r = x mod d. Multiply the low word by d and take
      ** the high word to recover r. Negative x fails the unsigned guard. */
      unsigned char *wide;
      immediate(e, 2, UINT64_MAX / divisor + 1);
      emit(e, 0xb9);  /* mov ecx, d */
      word(e, cast_uint(divisor));
      emit(e, 0x48, 0x39, 0xd0);  /* cmp rax, rdx */
      wide = branch(e, ABOVE_EQUAL);
      emit(e, 0x48, 0x0f, 0xaf, 0xc2);  /* imul rax, rdx */
      emit(e, 0x48, 0xf7, 0xe1, 0x48, 0x89, 0xd0);  /* mul rcx; mov rax, rdx */
      done = branch(e, 0);
      linkbranch(e, wide, e->next);
    }
    else immediate(e, 1, divisor);  /* rcx */
    emit(e, 0x48, 0x99, 0x48, 0xf7, 0xf9);  /* cqo; idiv rcx */
    if (op == OP_IDIVK) {
      /* Lua rounds toward minus infinity for a positive divisor. */
      emit(e, 0x48, 0xc1, 0xea, 63, 0x48, 0x29, 0xd0);  /* shr rdx; sub */
    }
    else if (done != NULL) {
      /* Both signs reach the fallback. Avoid branching again on the sign. */
      emit(e, 0x48, 0x8d, 0x04, 0x0a);  /* lea rax, [rdx + rcx] */
      emit(e, 0x48, 0x85, 0xd2);  /* test rdx, rdx */
      emit(e, 0x48, 0x0f, 0x49, 0xc2);  /* cmovns rax, rdx */
      linkbranch(e, done, e->next);
    }
    else {
      unsigned char *positive;
      emit(e, 0x48, 0x85, 0xd2);  /* test rdx, rdx */
      positive = branch(e, NONNEGATIVE);
      emit(e, 0x48, 0x01, 0xca);  /* add rdx, rcx */
      linkbranch(e, positive, e->next);
      emit(e, 0x48, 0x89, 0xd0);  /* mov rax, rdx */
    }
  }
  storevalue(e, a);
  storetag(e, a, LUA_VNUMINT);
}


#include "ljit_table.h"

static int getupval (LuaLoopFrame *frame, TValue *dst, unsigned index) {
  if (frame->detached != NULL)
    return readcapture(frame->thread, frame->closure, dst, index);
  luaF_loadupval(frame->thread, luaF_capturecell(frame->closure, index), dst);
  return 1;
}

/* The store batch cannot stay live during a contended upvalue load. */
static int tryloopupval (LuaLoopFrame *frame, TValue *dst, unsigned index) {
  return readcapture(frame->thread, frame->closure, dst, index);
}

static void argument (Emitter *e, unsigned reg, unsigned index) {
  /* lea reg, [r13 + payload] */
  emit(e, 0x49 | ((reg >> 3) << 2), 0x8d, 0x85 + 8 * (reg & 7));
  word(e, slot(index));
}

/* A replacement callee or a failing argument resumes the uncharged
** CALL with its operands intact. Stack values use canonical nil. */
l_sinline __attribute__((always_inline)) void guardassert (Emitter *e, unsigned a) {
  _Static_assert(LUA_VNIL == 0 && LUA_VFALSE == 1, "falsy Lua tags");
  checkhooks(e);
  comparetag(e, a, LUA_VBCF);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x83, 0xbd);  /* cmp qword [r13 + payload], imm8 */
  word(e, slot(a));
  emit(e, LUA_LEAF_ASSERT);
  exitif(e, NOT_EQUAL);
  comparetag(e, a + 1, LUA_VFALSE);
  exitif(e, BE);
}

static CODEGEN void checkassertframe (Emitter *e) {
  emit(e, 0x49, 0x8b, 0x86);  /* mov rax, [r14 + ci] */
  word(e, offsetof(lua_State, ci));
  emit(e, 0x48, 0x83, 0xb8);  /* cmp qword [rax + captures], 0 */
  word(e, offsetof(CallInfo, u.l.captures));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x83, 0xbe);  /* cmp qword [r14 + policy], 0 */
  word(e, offsetof(lua_State, policy));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
}

#if !defined(HARDSTACKTESTS)
static CODEGEN void loopassert (Emitter *e, unsigned a) {
  _Static_assert(sizeof(((global_State *)0)->task_stops) == 4,
                 "x86 stop count loads a dword");
  guardassert(e, a);
  if (!e->scan) checkassertframe(e);
  emit(e, 0x49, 0x8b, 0x86);  /* mov rax, [r14 + l_G] */
  word(e, offsetof(lua_State, l_G));
  emit(e, 0x83, 0xb8);  /* cmp dword [rax + task_stops], 0 */
  word(e, offsetof(global_State, task_stops));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
  argument(e, 0, a);
  emit(e, 0x49, 0x89, 0x86);  /* mov [r14 + top], rax */
  word(e, offsetof(lua_State, top.p));
}
#endif

/* Emit a call to a helper that neither uses nor changes the poll budget. */
static void call (Emitter *e, uintptr_t target, int guarded) {
  immediate(e, 0, target);
  emit(e, 0xff, 0xd0);  /* call rax */
  if (guarded) {
    emit(e, 0x85, 0xc0);  /* test eax, eax */
    exitif(e, EQUAL);
  }
}

/* An interpreter helper can charge work, request a poll, or unwind. Both
** the helper and any side exit must see the current counter. */
static CODEGEN void budgetcall (Emitter *e, uintptr_t target, int guarded) {
  savebudget(e);
  call(e, target, 0);
  loadbudget(e);
  if (guarded) {
    emit(e, 0x85, 0xc0);  /* test eax, eax */
    exitif(e, EQUAL);
  }
}

static void loadbase (Emitter *e) {
  emit(e, 0x4d, 0x8b, 0xac, 0x24);  /* mov r13, [r12 + base] */
  word(e, offsetof(LuaLoopFrame, base));
}

static void indexarg (Emitter *e, unsigned reg, unsigned value) {
  emit(e, 0xb8 + reg);  /* mov 32-bit argument register, imm32 */
  word(e, value);
}

/* rax holds the cell. x86 loads provide the acquire ordering of
** luaF_tryloadshared. Only commit rdx/r8b after validating both words. */
static void loadwidecapture (Emitter *e, int integer) {
  emit(e, 0x48, 0x8b, 0x88);  /* mov rcx, [rax + sequence] */
  word(e, offsetof(UpVal, sequence));
  emit(e, 0xf6, 0xc1, LUA_CELL_WRITING);
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x8b, 0x90);  /* mov rdx, [rax + payload] */
  word(e, offsetof(UpVal, value) + offsetof(TValue, value_));
  if (integer) {
    emit(e, 0x80, 0xb8);
    word(e, offsetof(UpVal, value) + offsetof(TValue, tt_));
    emit(e, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
  }
  else {
    emit(e, 0x44, 0x0f, 0xb6, 0x80);  /* movzx r8d, byte [rax + tag] */
    word(e, offsetof(UpVal, value) + offsetof(TValue, tt_));
  }
  emit(e, 0x48, 0x83, 0xb8);  /* cmp qword [rax + integer], 0 */
  word(e, offsetof(UpVal, integer));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x39, 0x88);  /* cmp [rax + sequence], rcx */
  word(e, offsetof(UpVal, sequence));
  exitif(e, NOT_EQUAL);
}

/* The activation owns private slots and retains the live binding under its
** bounded claim. A shared read that races a wide store resumes at GETUPVAL. */
static void loadcapture (Emitter *e, int integer) {
  unsigned char *local, *wide, *open, *privatevalue, *integer_done, *wide_done;
  emit(e, 0x4c, 0x39, 0xb0);  /* cmp [rax + sharing], r14 */
  word(e, offsetof(UpVal, sharing));
  local = branch(e, EQUAL);
  emit(e, 0x48, 0x8b, 0x90);  /* mov rdx, [rax + packed integer] */
  word(e, offsetof(UpVal, integer));
  emit(e, 0x48, 0x85, 0xd2);  /* test rdx, rdx */
  wide = branch(e, EQUAL);
  emit(e, 0x48, 0x0f, 0xba, 0xfa, 63);  /* btc rdx, 63 */
  if (!integer) emit(e, 0x41, 0xb0, LUA_VNUMINT);  /* mov r8b, integer tag */
  integer_done = branch(e, 0);
  linkbranch(e, wide, e->next);
  loadwidecapture(e, integer);
  wide_done = branch(e, 0);
  linkbranch(e, local, e->next);
  emit(e, 0x48, 0x83, 0xb8);  /* cmp qword [rax + owner], 0 */
  word(e, offsetof(UpVal, owner));
  emit(e, 0);
  open = branch(e, NOT_EQUAL);
  emit(e, 0x48, 0x8d, 0x80);  /* lea rax, [rax + value] */
  word(e, offsetof(UpVal, value));
  privatevalue = branch(e, 0);
  linkbranch(e, open, e->next);
  emit(e, 0x48, 0x8b, 0x80);  /* mov rax, [rax + level] */
  word(e, offsetof(UpVal, level));
  emit(e, 0x49, 0x03, 0x86);  /* add rax, [r14 + stack] */
  word(e, offsetof(lua_State, stack.p));
  linkbranch(e, privatevalue, e->next);
  emit(e, 0x48, 0x8b, 0x10);  /* mov rdx, [rax + payload] */
  _Static_assert(offsetof(TValue, value_) == 0, "payload at slot start");
  if (integer) {
    emit(e, 0x80, 0x78, offsetof(TValue, tt_), LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
  }
  else emit(e, 0x44, 0x0f, 0xb6, 0x40, offsetof(TValue, tt_));
  linkbranch(e, integer_done, e->next);
  linkbranch(e, wide_done, e->next);
}

static void readstackcapture (Emitter *e, unsigned index, int integer) {
  emit(e, 0x49, 0x8b, 0x84, 0x24);  /* mov rax, [r12 + upval] */
  word(e, offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  loadcapture(e, integer);
}

static void storecapture (Emitter *e, unsigned a) {
  emit(e, 0x49, 0x89, 0x95);  /* mov [r13 + slot], rdx */
  word(e, slot(a));
  emit(e, 0x45, 0x88, 0x85);  /* mov [r13 + tag], r8b */
  word(e, tagoffset(a));
}

static CODEGEN void readupval (Emitter *e, unsigned a, unsigned b) {
  unsigned guards = e->nexits;
  unsigned char *done;
  /* After a native call the renewed stack claim protects this same
  ** nonblocking read. Reload the binding even if the closure is unchanged. */
  emit(e, 0x49, 0x8b, 0x84, 0x24);  /* mov rax, [frame + closure] */
  word(e, offsetof(LuaLoopFrame, closure));
  emit(e, 0x48, 0x8b, 0x80);        /* mov rax, [rax + upval] */
  word(e, offsetof(LClosure, upvals) + b * sizeof(UpVal *));
  loadcapture(e, 0);
  storecapture(e, a);
  done = branch(e, 0);
  linkexits(e, guards);
  emit(e, 0x4c, 0x89, 0xe7);        /* rdi = frame */
  argument(e, 6, a);
  indexarg(e, 2, b);
  if (e->iteration_budget) call(e, cast(uintptr_t, tryloopupval), 1);
  else budgetcall(e, cast(uintptr_t, getupval), 1);
  linkbranch(e, done, e->next);
}

static unsigned arrayborrowoffset (unsigned site) {
  return offsetof(LoopBorrows, arrays) + site * sizeof(LuaArrayBorrow);
}

static unsigned captureborrowoffset (const Emitter *e, unsigned site) {
  unsigned arrays = e->table_writes ? arrayborrowoffset(e->array_borrows) :
    e->integer_reads ? arrayborrowoffset(0) : 0;
  return arrays + site * sizeof(LuaCapturedField);
}

static void arrayborrowarg (Emitter *e, unsigned site) {
  emit(e, 0x4c, 0x8d, 0x8c, 0x24);  /* r9 = array borrow at rsp + offset */
  word(e, arrayborrowoffset(site));
}

/* Fast hits use the same layout, collector, and sentinel checks as the C
** accessor. x86-64 loads provide acquire ordering, and the locked compare
** cannot overwrite a cell a concurrent layout change has sealed or frozen. */
static CODEGEN
unsigned char *borrowedindex (Emitter *e, unsigned site, unsigned table,
                                     unsigned key, unsigned value, int write,
                                     const TValue *constant) {
  unsigned borrow = e->scan ? offsetof(LuaScanCache, dense) : arrayborrowoffset(site);
  _Static_assert(offsetof(LuaScanArray, layout) == offsetof(LuaArrayBorrow, layout) &&
                 offsetof(LuaScanArray, first) == offsetof(LuaArrayBorrow, first),
                 "shared borrow offsets");
  unsigned char *misses[11], **miss = misses, *admitted = NULL, *linear, *done;
  _Static_assert(sizeof(Value) == 8, "packed cells are addressed by qword");
  _Static_assert(LUA_ARRAY_LANES == 8, "the packed prefix swaps two three-bit fields");
  _Static_assert(LUA_TABLE_WRITER_GROUP_MASK < INT32_MAX,
                 "the layout mask sign extends from an immediate");
  _Static_assert(LUA_PART_FROZEN + 1 == LUA_ARRAY_SEALED,
                 "the packed write rejects two adjacent sentinels");
  if (constant != NULL && !luaH_arrayintfits(constant)) return NULL;

  /* An ordinary hash site never fills the borrow. Test identity first to
  ** reach the C handler before doing any of the array checks. */
  emit(e, 0x49, 0x8b, 0xb5);  /* mov rsi, [r13 + table] */
  word(e, slot(table));
  emit(e, 0x48, 0x3b, 0xb4, 0x24);  /* cmp rsi, [rsp + borrow.table] */
  word(e, borrow + offsetof(LuaArrayBorrow, table));
  *miss++ = branch(e, NOT_EQUAL);
  comparetag(e, table, ctb(LUA_VTABLE));
  *miss++ = branch(e, NOT_EQUAL);
  comparetag(e, key, LUA_VNUMINT);
  *miss++ = branch(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x95);  /* mov rdx, [r13 + key] */
  word(e, slot(key));
  if (e->scan) {
    emit(e, 0x48, 0xff, 0xca);  /* dec rdx */
    emit(e, 0x8b, 0x8c, 0x24);
    word(e, borrow + offsetof(LuaScanArray, size));
    emit(e, 0x83, 0xe1, 0x100 - LUA_ARRAY_STRIPE);  /* complete stripes only */
  }
  else {
    emit(e, 0x8b, 0x8c, 0x24);  /* mov ecx, [rsp + borrow.index] */
    word(e, borrow + offsetof(LuaArrayBorrow, index));
    emit(e, 0x48, 0x29, 0xca);  /* sub rdx, rcx */
    emit(e, 0x0f, 0xb7, 0x8c, 0x24);  /* movzx ecx, word [rsp + borrow.size] */
    word(e, borrow + offsetof(LuaArrayBorrow, size));
  }
  emit(e, 0x48, 0x39, 0xca);  /* cmp rdx, rcx */
  *miss++ = branch(e, ABOVE_EQUAL);
  emit(e, 0x48, 0x8b, 0x8e);  /* mov rcx, [rsi + sequence] */
  word(e, offsetof(Table, sequence));
  emit(e, 0x48, 0x33, 0x8c, 0x24);  /* xor rcx, [rsp + borrow.layout] */
  word(e, borrow + offsetof(LuaArrayBorrow, layout));
  emit(e, 0x48, 0xf7, 0xc1);  /* test rcx, sign-extended layout mask */
  word(e, ~cast_uint(LUA_TABLE_WRITER_GROUP_MASK));
  *miss++ = branch(e, NOT_EQUAL);
  if (e->array_batch) {
    /* An admitted writer keeps the strong layout in place. A stop can
    ** finish only after this bounded burst leaves admission. */
    emit(e, 0x4c, 0x8b, 0x94, 0x24);  /* mov r10, [rsp + array_table] */
    word(e, offsetof(LoopBorrows, array_table));
    emit(e, 0x4c, 0x39, 0xd6);  /* cmp rsi, r10 */
    admitted = branch(e, EQUAL);
  }
  emit(e, 0x49, 0x8b, 0x8e);  /* mov rcx, [r14 + global] */
  word(e, offsetof(lua_State, l_G));
  emit(e, 0x48, 0xf7, 0x81);  /* test qword [rcx + world.control], imm32 */
  word(e, offsetof(global_State, world) + offsetof(LuaWorld, control));
  word(e, LUA_MARK_ACTIVE | (write ? LUA_WORLD_STOPPED : 0));
  *miss++ = branch(e, NOT_EQUAL);
  if (write) {
    emit(e, 0xf6, 0x86);  /* test byte [rsi + table.flags], imm8 */
    word(e, offsetof(Table, flags));
    emit(e, LUA_TABLE_DIRECT_INDEX | LUA_TABLE_STRING_RANGES);
    *miss++ = branch(e, NOT_EQUAL);
  }
  if (admitted != NULL) linkbranch(e, admitted, e->next);

  if (e->scan) {
    /* Exchange the low two groups of three bits, keeping the stripe number. */
    emit(e, 0x89, 0xd1,         /* mov ecx, edx */
            0xc1, 0xe9, 3,      /* shr ecx, 3 */
            0x31, 0xd1,         /* xor ecx, edx */
            0x83, 0xe1, 7,      /* and ecx, 7 */
            0x6b, 0xc9, 9,      /* imul ecx, ecx, 9 */
            0x31, 0xca);        /* xor edx, ecx */
  }
  else {
    emit(e, 0x80, 0xbc, 0x24);  /* cmp byte [rsp + borrow.transposed], 0 */
    word(e, borrow + offsetof(LuaArrayBorrow, transposed));
    emit(e, 0);
    linear = branch(e, EQUAL);
    emit(e, 0x89, 0xd1,         /* mov ecx, edx */
            0x83, 0xe2, 7,      /* and edx, 7 */
            0xc1, 0xe2, 3,      /* shl edx, 3 */
            0xc1, 0xe9, 3,      /* shr ecx, 3 */
            0x09, 0xca);        /* or edx, ecx */
    linkbranch(e, linear, e->next);
  }
  emit(e, 0x48, 0x8b, 0xbc, 0x24);  /* mov rdi, [rsp + borrow.first] */
  word(e, borrow + offsetof(LuaArrayBorrow, first));
  emit(e, 0x48, 0xf7, 0xda);  /* neg rdx */
  immediate(e, 8, l_castS2U(LUA_ARRAY_SEALED));
  if (write) {
    unsigned char *stored = NULL;
    if (constant == NULL) {
      comparetag(e, value, LUA_VNUMINT);
      *miss++ = branch(e, NOT_EQUAL);
      emit(e, 0x49, 0x8b, 0x8d);  /* mov rcx, [r13 + value] */
      word(e, slot(value));
      emit(e, 0x4c, 0x39, 0xc1);  /* cmp rcx, r8 */
      *miss++ = branch(e, LESS_EQUAL);
    }
    else immediate(e, 1, l_castS2U(ivalue(constant)));
    if (e->array_batch) {
      unsigned char *unclaimed;
      emit(e, 0x4c, 0x39, 0xd6);  /* cmp rsi, r10 */
      unclaimed = branch(e, NOT_EQUAL);
      emit(e, 0x48, 0x89, 0x0c, 0xd7);  /* mov [rdi + rdx*8], rcx */
      stored = branch(e, 0);
      linkbranch(e, unclaimed, e->next);
    }
    emit(e, 0x48, 0x8b, 0x04, 0xd7);  /* mov rax, [rdi + rdx*8] */
    emit(e, 0x49, 0xff, 0xc8);  /* dec r8, to LUA_PART_FROZEN */
    emit(e, 0x49, 0x89, 0xc1);  /* mov r9, rax */
    emit(e, 0x4d, 0x29, 0xc1);  /* sub r9, r8 */
    emit(e, 0x49, 0x83, 0xf9, 1);  /* cmp r9, 1, excluding frozen and sealed */
    *miss++ = branch(e, BE);
    emit(e, 0xf0, 0x48, 0x0f, 0xb1, 0x0c, 0xd7);  /* lock cmpxchg [rdi + rdx*8], rcx */
    *miss++ = branch(e, NOT_EQUAL);
    if (stored != NULL) linkbranch(e, stored, e->next);
    charge(e);
  }
  else {
    emit(e, 0x48, 0x8b, 0x04, 0xd7);  /* mov rax, [rdi + rdx*8] */
    emit(e, 0x4c, 0x39, 0xc0);  /* cmp rax, r8 */
    *miss++ = branch(e, LESS_EQUAL);
    storevalue(e, value);
    storetag(e, value, LUA_VNUMINT);
  }
  done = branch(e, 0);
  for (unsigned char **patch = misses; patch < miss; ++patch)
    linkbranch(e, *patch, e->next);
  return done;
}

/* rax holds the sampled payload and cl the tag. A node supplies a
** regular Lua value. A record can also hold a packed integer. */
static CODEGEN unsigned char *finishfield (Emitter *e, unsigned dst,
                                           unsigned guards) {
  unsigned char *plain, *done;
  emit(e, 0x80, 0xf9, LUA_RECORD_FLOAT);
  exitif(e, EQUAL);
  emit(e, 0x80, 0xf9, LUA_RECORD_PACKED);
  plain = branch(e, NOT_EQUAL);
  emit(e, 0x3c, LUA_VNUMINT);  /* cmp al, integer */
  exitif(e, NOT_EQUAL);
  /* Undo the 56-bit bias and sign-extend, as in luaH_unpackrecord. */
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63, 0x48, 0xc1, 0xf8, 8);  /* btc; sar */
  emit(e, 0xb1, LUA_VNUMINT);
  linkbranch(e, plain, e->next);
  storevalue(e, dst);
  emit(e, 0x41, 0x88, 0x8d);  /* mov [r13 + tag], cl */
  word(e, tagoffset(dst));
  done = branch(e, 0);
  linkexits(e, guards);
  return done;
}

/* A bounded loop retains the table storage. Match the live cell and
** its binding before following the borrowed location in r8. */
static CODEGEN unsigned char *scancapture (Emitter *e, unsigned index,
                                          unsigned dst) {
  unsigned guards = e->nexits;
  unsigned char *record, *validate, *unsplit, *integer;
  _Static_assert(offsetof(UpVal, sequence) < 128 && sizeof(LuaCapturedField) < 128 &&
                 offsetof(Node, u.value_) == 0 && LUA_TNIL == 0,
                 "capture displacements and node layout");
  emit(e, 0x49, 0x8b, 0x84, 0x24);  /* rax = frame->closure */
  word(e, offsetof(LuaLoopFrame, closure));
  emit(e, 0x48, 0x8b, 0x80);  /* rax = closure->upvals[index] */
  word(e, offsetof(LClosure, upvals) + index * sizeof(UpVal *));
  emit(e, 0x49, 0x39, 0x00);  /* cmp [r8], rax */
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x8b, 0x40, offsetof(UpVal, sequence));
  emit(e, 0x49, 0x3b, 0x40, offsetof(LuaCapturedField, binding));
  exitif(e, NOT_EQUAL);
  emit(e, 0x4d, 0x8b, 0x50, offsetof(LuaCapturedField, table));
  emit(e, 0x49, 0x8b, 0x50, offsetof(LuaCapturedField, field.layout));
  emit(e, 0xf6, 0xc2, LUA_TABLE_SPLIT_VALUES);
  unsplit = branch(e, EQUAL);
  emit(e, 0x49, 0x8b, 0x40, offsetof(LuaCapturedField, field.compact));
  emit(e, 0x48, 0x85, 0xc0);
  exitif(e, EQUAL);
  emit(e, 0x48, 0x8b, 0x00);  /* mov rax, [rax] */
  emit(e, 0x89, 0xc1, 0x83, 0xe1, 127);  /* ecx = tag */
  emit(e, 0x80, 0xf9, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  /* Discard the revision, undo the bias and sign-extend the body. */
  emit(e, 0x48, 0xc1, 0xe0, 12);
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63, 0x48, 0xc1, 0xf8, 19);  /* btc; sar */
  integer = branch(e, 0);
  linkbranch(e, unsplit, e->next);
  emit(e, 0x41, 0xf6, 0x40, offsetof(LuaCapturedField, field.nodes), LUA_RECORD_TAG);
  record = branch(e, NOT_EQUAL);
  emit(e, 0x49, 0x3b, 0x52, offsetof(Table, sequence));
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x40, offsetof(LuaCapturedField, field.node));
  emit(e, 0x8a, 0x48, offsetof(Node, u.tt_));
  emit(e, 0xf6, 0xc1, novariant(255));  /* test cl, Lua type mask */
  exitif(e, EQUAL);
  emit(e, 0x48, 0x8b, 0x00);  /* mov rax, [rax] */
  validate = branch(e, 0);
  linkbranch(e, record, e->next);
  emit(e, 0x41, 0x0f, 0xb6, 0x48, offsetof(LuaCapturedField, field.record.index));
  emit(e, 0x49, 0x8b, 0x44, 0xca, sizeof(Table));
  emit(e, 0x41, 0x8a, 0x48, offsetof(LuaCapturedField, field.record.kind));
  linkbranch(e, validate, e->next);
  if (!e->scan) {
    /* Ordinary loops can enter during marking. Keep collectable values
    ** on the checked path so weak reads and trace barriers still run. */
    emit(e, 0xf6, 0xc1, BIT_ISCOLLECTABLE);
    exitif(e, NOT_EQUAL);
  }
  linkbranch(e, integer, e->next);
  emit(e, 0x49, 0x3b, 0x52, offsetof(Table, sequence));
  exitif(e, NOT_EQUAL);
  return finishfield(e, dst, guards);
}

/* Reuse the version on the same receiver. For another shared record
** require the same immutable field names and inline tags, and take a
** fresh version. Both paths validate after loading the live payload. */
static unsigned char *scanrecord (Emitter *e, unsigned site,
                                  unsigned receiver, unsigned dst) {
  unsigned offset = offsetof(LuaScanCache, fields) + site * sizeof(LuaRecordBorrow);
  unsigned guards;
  unsigned char *same;
  _Static_assert(sizeof(Table) <= 127, "short table displacements");
  _Static_assert(sizeof(Value) == 8, "eight-byte record payloads");
  _Static_assert(LUA_RECORD_FROZEN == UINT64_MAX && LUA_VNUMINT != 255,
                 "packed integer test must reject frozen cells");
  comparetag(e, receiver, ctb(LUA_VTABLE));
  exitif(e, NOT_EQUAL);
  guards = e->nexits;
  emit(e, 0x4d, 0x8b, 0x95);  /* r10 = receiver */
  word(e, slot(receiver));
  emit(e, 0x4c, 0x8d, 0x84, 0x24);  /* r8 = hint */
  word(e, offset);
  emit(e, 0x49, 0x8b, 0x50, offsetof(LuaRecordBorrow, layout));
  emit(e, 0x4d, 0x3b, 0x10);  /* cmp r10, [r8] */
  same = branch(e, EQUAL);
  emit(e, 0x49, 0x83, 0x7a, offsetof(Table, sharing), LUA_OBJECT_SHARED);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x52, offsetof(Table, sequence));  /* rdx = layout */
  emit(e, 0xf6, 0xc2, 1 | LUA_TABLE_SPLIT_VALUES);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x42, offsetof(Table, node));
  emit(e, 0xa8, LUA_RECORD_TAG);  /* test al, record (reject an empty hint) */
  exitif(e, EQUAL);
  emit(e, 0x49, 0x3b, 0x40, offsetof(LuaRecordBorrow, shape));
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x42, offsetof(Table, arraydata));
  emit(e, 0x49, 0x3b, 0x40, offsetof(LuaRecordBorrow, image));
  exitif(e, NOT_EQUAL);
  linkbranch(e, same, e->next);
  emit(e, 0x41, 0x8b, 0x48, offsetof(LuaRecordBorrow, index));
  emit(e, 0x49, 0x8b, 0x44, 0xca, sizeof(Table));  /* rax = inline payload */
  emit(e, 0x49, 0x3b, 0x52, offsetof(Table, sequence));
  exitif(e, NOT_EQUAL);
  emit(e, 0x41, 0x0f, 0xb6, 0x48, offsetof(LuaRecordBorrow, kind));
  return finishfield(e, dst, guards);
}

static CODEGEN
void readtable (Emitter *e, const Proto *p, OpCode op,
                unsigned a, unsigned b, unsigned c, unsigned site) {
  unsigned char *done = op == OP_GETTABLE && (e->table_writes || e->scan)
    ? borrowedindex(e, site, b, c, a, 0, NULL) : NULL;
  if (op == OP_GETFIELD && site < LUA_SCAN_FIELDS)
    done = scanrecord(e, site, b, a);
  switch (op) {
    case OP_GETUPVAL:
      readupval(e, a, b);
      break;
    case OP_GETTABUP:
      if (e->capture_borrows || (e->scan && site < LUA_SCAN_CAPTURES)) {
        emit(e, 0x4c, 0x8d, 0x84, 0x24);  /* lea r8, [rsp + captured field] */
        word(e, e->scan ? offsetof(LuaScanCache, captures) +
                          site * sizeof(LuaCapturedField)
                        : captureborrowoffset(e, site));
        if (site < LUA_SCAN_CAPTURES) done = scancapture(e, b, a);
      }
      emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
      argument(e, 6, a);          /* rsi = destination */
      indexarg(e, 2, b);          /* edx = upvalue number */
      immediate(e, 1, cast(uintptr_t, &p->k[c]));  /* rcx = key */
      if (e->capture_borrows || done != NULL)
        call(e, cast(uintptr_t, getborrowedtabup), 1);
      else call(e, cast(uintptr_t, readloopfield), 1);
      break;
    default:
      emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
      argument(e, 6, a);          /* rsi = destination */
      argument(e, 2, b);          /* rdx = receiver */
      if (op == OP_GETFIELD) {
        immediate(e, 1, cast(uintptr_t, &p->k[c]));
        if (site < LUA_SCAN_FIELDS) call(e, cast(uintptr_t, scanfield), 1);
        else call(e, cast(uintptr_t, getfield), 1);
      }
      else if (op == OP_GETI) {
        indexarg(e, 1, c);
        call(e, cast(uintptr_t, getinteger), 1);
      }
      else {
        argument(e, 1, c);
        if (e->table_writes || e->integer_reads) {
          emit(e, 0x49, 0x89, 0xe0);  /* r8 = borrowed table storage at rsp */
          if (e->table_writes) arrayborrowarg(e, site);
          else emit(e, 0x45, 0x31, 0xc9);  /* xor r9d, r9d */
          call(e, cast(uintptr_t, getloopindex), 1);
        }
        else if (e->scan) {
          emit(e, 0x4c, 0x8d, 0x84, 0x24);
          word(e, offsetof(LuaScanCache, dense));
          call(e, cast(uintptr_t, scanindex), 1);
        }
        else call(e, cast(uintptr_t, gettable), 1);
      }
  }
  if (done != NULL) linkbranch(e, done, e->next);
}

/* A call that can drop admission invalidates the native stack's borrows. */
static void forgettableborrows (Emitter *e) {
  _Static_assert(offsetof(LuaHashBorrow, table) == 0 &&
                   offsetof(LuaArrayBorrow, table) == 0,
                 "the first borrow word is its validity guard");
  if (e->table_writes || e->integer_reads) {
    unsigned i;
    emit(e, 0x31, 0xc0);  /* xor eax, eax */
    emit(e, 0x48, 0x89, 0x04, 0x24);  /* mov [rsp], rax */
    emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_read.table], rax */
    word(e, offsetof(LoopBorrows, integer_read) + offsetof(LuaIntegerBorrow, table));
    for (i = 0; e->table_writes && i < e->array_borrows; ++i) {
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + offset], rax */
      word(e, arrayborrowoffset(i));
    }
  }
}

static void readfield (Emitter *e, const Proto *p, unsigned pc,
                       unsigned a, unsigned b, unsigned c) {
  unsigned char *ordinary, *done;
  comparetag(e, b, ctb(LUA_VUSERDATA));
  ordinary = branch(e, NOT_EQUAL);
  forgettableborrows(e);
  emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
  argument(e, 6, b);          /* rsi = receiver */
  immediate(e, 2, cast(uintptr_t, &p->k[c]));
  indexarg(e, 1, pc);         /* ecx = original instruction offset */
#if !defined(HARDSTACKTESTS)
  immediate(e, 8, luaW_packargument(&p->k[c]));
#else
  emit(e, 0x45, 0x31, 0xc0);  /* xor r8d, r8d */
#endif
  budgetcall(e, cast(uintptr_t, luaD_loopfieldmethod), 1);
  loadbase(e);
  opcodepc(e, pc + 1);
  exitif(e, NEGATIVE);         /* the completed call set a trap */
  done = branch(e, 0);
  linkbranch(e, ordinary, e->next);
  emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
  argument(e, 6, a);          /* rsi = destination */
  argument(e, 2, b);          /* rdx = receiver */
  immediate(e, 1, cast(uintptr_t, &p->k[c]));
  budgetcall(e, cast(uintptr_t, getfieldormethod), 1);
  charge(e);
  linkbranch(e, done, e->next);
}

static unsigned char *readownedrowfield (Emitter *e, const Proto *p,
    unsigned a, unsigned b, unsigned c, Instruction field) {
  emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
  argument(e, 6, a);          /* rsi = row */
  argument(e, 2, b);          /* rdx = array */
  argument(e, 1, c);          /* rcx = array index */
  immediate(e, 8, cast(uintptr_t, tsvalue(&p->k[GETARG_C(field)])));
  argument(e, 9, GETARG_A(field));
  budgetcall(e, cast(uintptr_t, getownedrowfield), 0);
  emit(e, 0x85, 0xc0);  /* test eax, eax */
  return branch(e, NOT_EQUAL);
}

static void writefield (Emitter *e, const Proto *p, int pc,
                        unsigned a, unsigned b, unsigned c) {
  emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
  argument(e, 6, a);           /* rsi = receiver */
  immediate(e, 2, cast(uintptr_t, &p->k[b]));
  if (TESTARG_k(p->code[pc])) immediate(e, 1, cast(uintptr_t, &p->k[c]));
  else argument(e, 1, c);
  emit(e, 0x41, 0xb8);  /* r8d = optional constructor field */
  word(e, cast_uint(luaV_recordfield(p, pc)));
  emit(e, 0x49, 0x89, 0xe1);  /* r9 = borrowed hash record at rsp */
  budgetcall(e, cast(uintptr_t, setfield), 1);
}

static CODEGEN
unsigned char *equalitybranch (Emitter *e, const Proto *p, Instruction ins) {
  unsigned a = GETARG_A(ins), b = GETARG_B(ins);
  OpCode op = GET_OPCODE(ins);
  unsigned char *unequal_tags, *integers, *short_strings, *other_type;
  unsigned char *other_string, *identical, *compared;
  if (op == OP_EQK && ttisnil(&p->k[b])) {
    charge(e);
    comparetag(e, a, LUA_VNIL);
    return branch(e, GETARG_k(ins) ? EQUAL : NOT_EQUAL);
  }
  if (op == OP_EQ) {
    emit(e, 0x41, 0x0f, 0xb6, 0x85);  /* movzx eax, byte [r13 + tag a] */
    word(e, tagoffset(a));
    emit(e, 0x41, 0x38, 0x85);  /* cmp [r13 + tag b], al */
    word(e, tagoffset(b));
    unequal_tags = branch(e, NOT_EQUAL);
    emit(e, 0x3c, LUA_VNUMINT);  /* cmp al, integer */
    integers = branch(e, EQUAL);
    emit(e, 0x3c, ctb(LUA_VSHRSTR));
    short_strings = branch(e, EQUAL);
    emit(e, 0x3c, ctb(LUA_VLNGSTR));
    other_type = branch(e, NOT_EQUAL);
    /* Only identical long strings are decided by pointer equality. */
    loadvalue(e, a);
    emit(e, 0x49, 0x3b, 0x85);  /* cmp rax, [r13 + payload b] */
    word(e, slot(b));
    other_string = branch(e, NOT_EQUAL);
    indexarg(e, 0, 1);  /* eax = true */
    identical = branch(e, 0);
    linkbranch(e, integers, e->next);
    linkbranch(e, short_strings, e->next);
    loadvalue(e, a);
    emit(e, 0x49, 0x3b, 0x85);
    word(e, slot(b));
    emit(e, 0x0f, 0x94, 0xc0);  /* sete al */
    emit(e, 0x0f, 0xb6, 0xc0);  /* movzx eax, al */
    compared = branch(e, 0);
    linkbranch(e, unequal_tags, e->next);
    linkbranch(e, other_type, e->next);
    linkbranch(e, other_string, e->next);
  }
  argument(e, 7, a);
  if (op == OP_EQ) argument(e, 6, b);
  else immediate(e, 6, cast(uintptr_t, &p->k[b]));
  call(e, cast(uintptr_t, comparevalues), 0);
  emit(e, 0x85, 0xc0);  /* test eax, eax */
  exitif(e, NEGATIVE);
  if (op == OP_EQ) {
    linkbranch(e, identical, e->next);
    linkbranch(e, compared, e->next);
  }
  charge(e);
  emit(e, 0x85, 0xc0);
  return branch(e, GETARG_k(ins) ? NOT_EQUAL : EQUAL);
}


static void checkintegerloop (Emitter *e, unsigned control) {
  for (unsigned i = 0; i < 3; i++) {
    comparetag(e, control + i, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
  }
}

static void loadcontrol (Emitter *e, unsigned control) {
  emit(e, 0x4d, 0x8b, 0x9d);  /* mov r11, [r13 + count] */
  word(e, slot(control));
  emit(e, 0x4d, 0x8b, 0x95);  /* mov r10, [r13 + index] */
  word(e, slot(control + 2));
}

static void backedge (Emitter *e, unsigned control, unsigned words,
                      unsigned char *loop, int keepcontrol) {
  unsigned char *more, *again;
  if (!keepcontrol) {
    checkintegerloop(e, control);
    loadcontrol(e, control);
  }
  charge(e);
  emit(e, 0x4d, 0x85, 0xdb);  /* test r11, r11 */
  more = branch(e, NOT_EQUAL);
  opcodepc(e, words);
  exitif(e, 0);
  linkbranch(e, more, e->next);
  /* Publish both slots on every iteration, including before hook and
  ** budget exits. Reentry always starts from the current Lua stack. */
  emit(e, 0x49, 0xff, 0xcb);  /* dec r11 */
  emit(e, 0x4d, 0x89, 0x9d);  /* mov [r13 + count], r11 */
  word(e, slot(control));
  emit(e, 0x4d, 0x03, 0x95);  /* add r10, [r13 + step] */
  word(e, slot(control + 1));
  emit(e, 0x4d, 0x89, 0x95);  /* mov [r13 + index], r10 */
  word(e, slot(control + 2));
  again = branch(e, 0);
  linkbranch(e, again, loop);
}

static void preserveregisters (Emitter *e) {
  emit(e, 0xf3, 0x0f, 0x1e, 0xfa);  /* endbr64 */
  emit(e, 0x53, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57);
}

static unsigned framebytes (const Emitter *e) {
  if (e->scan) return sizeof(LuaScanCache);
  return captureborrowoffset(e, e->capture_borrows);
}

static void entryframe (Emitter *e) {
  preserveregisters(e);
  _Static_assert(offsetof(LoopBorrows, hash) == 0 &&
                   offsetof(LoopBorrows, arrays) % 16 == 0 &&
                   sizeof(LuaArrayBorrow) % 16 == 0 &&
                   sizeof(LuaCapturedField) % 16 == 0,
                 "the borrow record must keep call alignment");
  if (framebytes(e)) {
    emit(e, 0x48, 0x81, 0xec);  /* sub rsp, size */
    word(e, framebytes(e));
    if (e->scan) {
      _Static_assert(offsetof(LuaScanCache, fields) == 0 &&
                     offsetof(LuaRecordBorrow, table) == 0 &&
                     offsetof(LuaScanArray, table) == 0 &&
                     sizeof(LuaScanCache) % 16 == 0, "aligned scan hints");
      emit(e, 0x31, 0xc0);
      for (unsigned i = 0; i < LUA_SCAN_FIELDS; i++) {
        emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + hint.table], rax */
        word(e, i * sizeof(LuaRecordBorrow));
        emit(e, 0x48, 0x89, 0x84, 0x24);
        word(e, i * sizeof(LuaRecordBorrow) + offsetof(LuaRecordBorrow, shape));
      }
      emit(e, 0x48, 0x89, 0x84, 0x24);
      word(e, offsetof(LuaScanCache, dense));
      for (unsigned i = 0; i < LUA_SCAN_CAPTURES; i++) {
        emit(e, 0x48, 0x89, 0x84, 0x24);
        word(e, offsetof(LuaScanCache, captures) + i * sizeof(LuaCapturedField));
      }
    }
    forgettableborrows(e);
    for (unsigned i = 0; i < e->capture_borrows; i++) {
      _Static_assert(offsetof(LuaCapturedField, cell) == 0,
                    "the first capture word is its validity guard");
      emit(e, 0x48, 0xc7, 0x84, 0x24);  /* mov qword [rsp + captured cell], 0 */
      word(e, captureborrowoffset(e, i));
      word(e, 0);
    }
    if (e->array_batch) {
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + array_table], rax (zero) */
      word(e, offsetof(LoopBorrows, array_table));
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_write.table], rax */
      word(e, offsetof(LoopBorrows, integer_write) + offsetof(LuaIntegerBorrow, table));
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_part], rax */
      word(e, offsetof(LoopBorrows, integer_part));
      emit(e, 0x48, 0x89, 0x84, 0x24);  /* mov [rsp + integer_misses], rax */
      word(e, offsetof(LoopBorrows, integer_misses));
    }
  }
  emit(e, 0x49, 0x89, 0xfc);        /* r12 = frame */
  emit(e, 0x4d, 0x8b, 0xb4, 0x24);  /* mov r14, [r12 + thread] */
  word(e, offsetof(LuaLoopFrame, thread));
  loadbase(e);
  loadbudget(e);
}

static CODEGEN void leaveframe (Emitter *e) {
  savebudget(e);
  if (e->array_batch) {
    unsigned char *unclaimed;
    emit(e, 0x48, 0x8b, 0x84, 0x24);  /* mov rax, [rsp + array_table] */
    word(e, offsetof(LoopBorrows, array_table));
    emit(e, 0x48, 0x0b, 0x84, 0x24);  /* or rax, [rsp + integer_part] */
    word(e, offsetof(LoopBorrows, integer_part));
    unclaimed = branch(e, EQUAL);
    emit(e, 0x4c, 0x89, 0xf7, 0x48, 0x89, 0xe6);  /* rdi = thread; rsi = rsp */
    call(e, cast(uintptr_t, endindexbatch), 0);
    linkbranch(e, unclaimed, e->next);
  }
  emit(e, 0x89, 0xd8);  /* eax = exit PC offset */
  if (framebytes(e)) {
    emit(e, 0x48, 0x81, 0xc4);  /* add rsp, size */
    word(e, framebytes(e));
  }
  emit(e, 0x41, 0x5f, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c, 0x5b, 0xc3);
}

static void moveorload (Emitter *e, const Proto *p, Instruction ins) {
  unsigned a = GETARG_A(ins);
  switch (GET_OPCODE(ins)) {
    case OP_MOVE: case OP_TESTSET: {
      unsigned b = GETARG_B(ins);
      loadvalue(e, b);
      emit(e, 0x41, 0x0f, 0xb6, 0x95);  /* movzx edx, byte [tag] */
      word(e, tagoffset(b));
      storevalue(e, a);
      emit(e, 0x41, 0x88, 0x95);        /* mov byte [tag], dl */
      word(e, tagoffset(a));
      break;
    }
    case OP_LOADI:
      immediate(e, 0, l_castS2U(GETARG_sBx(ins)));
      storevalue(e, a);
      storetag(e, a, LUA_VNUMINT);
      break;
    case OP_LOADTRUE: case OP_LOADFALSE:
      storetag(e, a, GET_OPCODE(ins) == OP_LOADTRUE ? LUA_VTRUE : LUA_VFALSE);
      break;
    case OP_LOADF: {
      double value = cast_num(GETARG_sBx(ins));
      uint64_t bits;
      memcpy(&bits, &value, sizeof(bits));
      immediate(e, 0, bits);
      storevalue(e, a);
      storetag(e, a, LUA_VNUMFLT);
      break;
    }
    default: {
      const TValue *value = &p->k[GETARG_Bx(ins)];
      lua_assert(GET_OPCODE(ins) == OP_LOADK);
      /* The active frame's prototype retains its immutable constants. */
      immediate(e, 0, ttisnil(value) ? 0 : val_(value).bits);
      storevalue(e, a);
      storetag(e, a, rawtt(value));
      break;
    }
  }
}


#include "ljit_arguments.h"

#if !defined(HARDSTACKTESTS)
static __attribute__((noinline, cold)) uintptr_t argumentpublisher (
    Emitter *e, const Proto *p,
    const Instruction *body, unsigned pc, unsigned base, unsigned count) {
  uint64_t literals[LUA_NATIVE_ARGUMENTS];
  unsigned i, dynamic;
  unsigned limit = count < LUA_NATIVE_ARGUMENTS ? count : LUA_NATIVE_ARGUMENTS;
  unsigned char *skip, *entry;
  if (!planarguments(p, literals, &dynamic, body, pc, base, count)) return 0;
  skip = branch(e, 0);
  entry = e->next;
  emit(e, 0xf3, 0x0f, 0x1e, 0xfa);  /* endbr64 */
  for (i = 0; i < limit; ++i) {
    if ((dynamic >> i) & 1u) continue;
    if (literals[i] == ARGUMENT_LIVE_TAG) {
      emit(e, 0x0f, 0xb6, 0x86);  /* movzx eax, byte [rsi + tag] */
      word(e, tagoffset(i));
      emit(e, 0xff, 0xc0);  /* inc eax */
      emit(e, 0x48, 0xc1, 0xe0, LUA_ARGUMENT_TAG_SHIFT);  /* shl rax */
    }
    else immediate(e, 0, literals[i]);
    emit(e, 0x48, 0x89, 0x87);  /* release store to [rdi + argument offset] */
    word(e, offsetof(LuaStackGate, arguments) + i * sizeof(uintptr_t));
  }
  if (dynamic != 0) {
    indexarg(e, 2, dynamic);  /* edx = remaining argument positions */
    immediate(e, 0, cast(uintptr_t, luaW_publishdynamicarguments));
    emit(e, 0xff, 0xe0);  /* tail call with the original gate and argument base */
  }
  else emit(e, 0xc3);
  linkbranch(e, skip, e->next);
  return cast(uintptr_t, entry);
}
#endif



#include "ljit_trace_x86_64.h"

/* Numeric scan operands are guarded before touching the destination.
** A float, a user-defined operator or an exceptional divisor returns
** to the original instruction with both operands still live. */
static void readintegerop (Emitter *e, const Proto *p, OpCode op,
                           unsigned a, unsigned b, unsigned c) {
  int constant = op == OP_BANDK || op == OP_BORK || op == OP_BXORK;
  comparetag(e, b, LUA_VNUMINT);
  exitif(e, NOT_EQUAL);
  if (constant) {
    if (!ttisinteger(&p->k[c])) { exitif(e, 0); return; }
    immediate(e, 1, l_castS2U(ivalue(&p->k[c])));
  }
  else {
    comparetag(e, c, LUA_VNUMINT);
    exitif(e, NOT_EQUAL);
    emit(e, 0x49, 0x8b, 0x8d);  /* mov rcx, [r13 + payload] */
    word(e, slot(c));
  }
  loadvalue(e, b);
  if (op == OP_IDIV) tracediv(e);
  else {
    unsigned operation = (op == OP_BAND || op == OP_BANDK) ? 0x21 :
                         (op == OP_BOR || op == OP_BORK) ? 0x09 : 0x31;
    emit(e, 0x48, operation, 0xc8);  /* and/or/xor rax, rcx */
  }
  storevalue(e, a);
  storetag(e, a, LUA_VNUMINT);
}

enum { FOLD_COUNT = 32, FOLD_TICKS = 4 * FOLD_COUNT };

/* The same low product as divide(). Both dividends are below 2^48. */
l_sinline lua_Unsigned smallmod (lua_Unsigned x, unsigned d, uint64_t scale) {
  uint64_t low = x * scale;
  return cast(uint64_t, (cast(__uint128_t, low) * d) >> 64);
}

/* Evaluate a block of x = (x*m + y) % d, where y is invariant or
** the integer loop index. The first FOLD_COUNT-1 iterations form an
** affine expression in x, y and step. Perform the last update separately
** to materialize the unmodified dividend in the scratch register. */
static LUA_SCALAR_ENTRY void foldintegers (LuaLoopFrame *frame, unsigned a,
    unsigned b, unsigned c, uint64_t factors, uint64_t scale) {
  unsigned m = cast_uint(factors >> 32), d = cast_uint(factors);
  const Instruction *body = frame->entry;
  unsigned control = GETARG_A(body[6]), src = GETARG_B(body[0]);
  unsigned tmp = GETARG_A(body[0]);
  unsigned add = GETARG_B(body[2]) == tmp ? GETARG_C(body[2])
                                         : GETARG_B(body[2]);
  StkId base = frame->base, loop = base + control;
  lua_State *L = frame->thread;
  lua_Unsigned x, y, step, stride, dividend = 0, remaining, index;
  unsigned budget = L->poll_remaining;
  if (frame->call->u.l.captures || budget <= FOLD_TICKS ||
      !ttisinteger(s2v(base + src)) || !ttisinteger(s2v(base + add))) return;
  remaining = l_castS2U(ivalue(s2v(loop)));
  index = l_castS2U(ivalue(s2v(loop + 2)));
  stride = l_castS2U(ivalue(s2v(loop + 1)));
  step = add == control + 2 ? stride : 0;
  x = l_castS2U(ivalue(s2v(base + src)));
  y = l_castS2U(ivalue(s2v(base + add)));
  if (x > INT32_MAX || step > INT32_MAX) return;
  /* The original products fit in signed Lua integers. Each coefficient
  ** is below d <= 65535, and x + y + step < 2^32, so the folded sum
  ** fits in 48 bits. The final product uses a reduced x and m < 2^31.
  ** Leave the terminating iteration and any partial block to native code. */
  while (remaining >= FOLD_COUNT && budget > FOLD_TICKS &&
         y <= INT32_MAX && y + (FOLD_COUNT - 1) * step <= INT32_MAX) {
    /* Sample once per iteration. A hook change can reject the entire
    ** block before it has modified any register or charged any ticks. */
    unsigned mask = 0;
#pragma GCC unroll 32
    for (unsigned i = 0; i < FOLD_COUNT; ++i)
      mask |= gethookmask(L);
    if (mask) break;
    x = smallmod(a * x + b * y + c * step, d, scale);
    dividend = x * m + y + (FOLD_COUNT - 1) * step;
    x = smallmod(dividend, d, scale);
    y += FOLD_COUNT * step;
    index += FOLD_COUNT * stride;
    remaining -= FOLD_COUNT;
    budget -= FOLD_TICKS;
  }
  if (budget == L->poll_remaining) return;
  L->poll_remaining = budget;
  setivalue(s2v(base + tmp), l_castU2S(dividend));
  chgivalue(s2v(base + src), l_castU2S(x));
  chgivalue(s2v(loop), l_castU2S(remaining));
  chgivalue(s2v(loop + 2), l_castU2S(index));
}

static CODEGEN void foldloop (Emitter *e, const Proto *p,
                              const Instruction *body) {
  unsigned tmp, src, add, control;
  lua_Unsigned m, d, a = 1, b = 0, c = 0;
  if (GET_OPCODE(body[0]) != OP_MULK || GET_OPCODE(body[2]) != OP_ADD ||
      GET_OPCODE(body[4]) != OP_MODK) return;
  tmp = GETARG_A(body[0]);
  src = GETARG_B(body[0]);
  control = GETARG_A(body[6]);
  if (src >= control || tmp == src || GETARG_A(body[2]) != tmp ||
      GETARG_A(body[4]) != src || GETARG_B(body[4]) != tmp) return;
  if (GETARG_B(body[2]) == tmp) add = GETARG_C(body[2]);
  else if (cast_uint(GETARG_C(body[2])) == tmp) add = GETARG_B(body[2]);
  else return;
  if (add == tmp || add == src || (add >= control && add < control + 2) ||
      !ttisinteger(&p->k[GETARG_C(body[0])])) return;
  m = l_castS2U(ivalue(&p->k[GETARG_C(body[0])]));
  d = l_castS2U(ivalue(&p->k[GETARG_C(body[4])]));
  if (m > INT32_MAX || d > UINT16_MAX || d <= 1) return;
  /* If x_i = a*x + b*y + c*step, expand x_(i+1) = m*x_i + y + i*step.
  ** Only compile-time coefficients become immediates. */
  for (unsigned i = 0; i < FOLD_COUNT - 1; ++i) {
    a = a * m % d;
    b = (b * m + 1) % d;
    c = (c * m + i) % d;
  }
  emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
  indexarg(e, 6, cast_uint(a));
  indexarg(e, 2, cast_uint(b));
  indexarg(e, 1, cast_uint(c));
  immediate(e, 8, (m << 32) | d);
  immediate(e, 9, UINT64_MAX / d + 1);
  call(e, cast(uintptr_t, foldintegers), 0);
  loadbudget(e);
}

CODEGEN int luaJ_emit (const Proto *p, const LuaLoopSite *site,
                       unsigned char *code, size_t capacity) {
  Emitter e = { .code = code, .next = code, .end = code + capacity };
  const Instruction *body = p->code + site->pc;
  unsigned pc, last = site->words - 1, control = GETARG_A(body[last]);
  unsigned char *loop;
  uint16_t positions[LUA_READ_MAX_WORDS] = {0};
  NativeJump jumps[LUA_READ_MAX_WORDS];
  unsigned njumps = 0, array_site = 0, capture_site = 0;
  LuaScanKeys keys = {0};
  unsigned blockend = 0;
  int array_writes = 0, can_park = 0, keepcontrol = 1, hascalls = 0;
  _Static_assert(sizeof(lua_Integer) == 8 && sizeof(lua_Number) == 8,
                 "x86 loop primitives implement the 64-bit Lua number model");
  _Static_assert(LUA_LOOP_MAX_WORDS <= 64, "the failed claims fit the site mask");
  if (site->flags == LUA_LOOP_WHILE) return emittrace(&e, p, site);
  for (pc = 0; pc < last; pc++) {
    OpCode op = GET_OPCODE(body[pc]);
    if (op == OP_SETFIELD || op == OP_SETTABLE) e.table_writes = 1;
    if (op == OP_GETTABLE || op == OP_SETTABLE) ++e.array_borrows;
    if (op == OP_GETTABLE) e.integer_reads = 1;
    if (op == OP_GETTABUP) ++e.capture_borrows;
    array_writes |= op == OP_SETTABLE;
    hascalls |= op == OP_CALL;
    can_park |= !boundedloopop(op);
    keepcontrol &= localoperation(op);
  }
  e.scan = site->flags == LUA_LOOP_READ;
  e.iteration_budget = !can_park || e.scan;
  if (can_park || e.scan) e.integer_reads = 0;
  if (can_park || e.scan) e.capture_borrows = 0;
  e.array_batch = array_writes && !can_park;
  entryframe(&e);
  opcodepc(&e, 0);
  checkintegerloop(&e, control);
  if (last == 6) foldloop(&e, p, body);
  if (e.scan) {
    /* A scan cannot change its active frame or install a policy.
    ** Hooks and task stops remain live at each assertion. */
    if (hascalls) checkassertframe(&e);
    /* Starting a trace requires quiescence. The scan cannot park or
    ** call user code between this test and its next poll. */
    emit(&e, 0x49, 0x8b, 0x8e);
    word(&e, offsetof(lua_State, l_G));
    emit(&e, 0x48, 0xf7, 0x81);
    word(&e, offsetof(global_State, world) + offsetof(LuaWorld, control));
    word(&e, LUA_MARK_ACTIVE);
    exitif(&e, NOT_EQUAL);
  }
  /* Loop validation excludes writes to all three control slots. Only
  ** carry their values across a body that cannot call out or park. */
  if (keepcontrol) loadcontrol(&e, control);
  loop = e.next;
  opcodepc(&e, 0);
  checkhooks(&e);
  if (e.iteration_budget) checkbudget(&e, site->words);
  for (pc = 0; pc <= last; pc++) {
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    /* Some instructions use the same bit positions in a different format. */
    unsigned b = getarg(ins, POS_B, SIZE_B), c = getarg(ins, POS_C, SIZE_C);
    positions[pc] = codeoffset(&e, e.next);
    beginstep(&e, pc);
    if (e.scan && blockcandidate(op, pc, blockend, site->words)) {
      unsigned steps = readblock(&e, p, body, pc, &jumps[njumps]);
      if (steps) {
        njumps++;
        blockend = pc + 2 * steps;
      }
    }
    switch (op) {
      case OP_FORLOOP:
        backedge(&e, control, site->words, loop, keepcontrol);
        continue;
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
      case OP_LOADTRUE: case OP_LOADFALSE:
        moveorload(&e, p, ins);
        break;
      case OP_LFALSESKIP:
        storetag(&e, a, LUA_VFALSE);
        charge(&e);
        jumps[njumps++] = pendingjump(&e, branch(&e, 0), pc + 2);
        continue;
      case OP_CLOSURE:
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        immediate(&e, 6, cast(uintptr_t, p->p[GETARG_Bx(ins)]));
        argument(&e, 2, a);
        call(&e, cast(uintptr_t, luaV_loopclosure), 1);
        break;
      case OP_UNM:
        negate(&e, a, b);
        break;
      case OP_GETFIELD:
        if (e.scan) {
          readtable(&e, p, op, a, b, c, scanslot(keys.fields, LUA_SCAN_FIELDS, c));
          break;
        }
        readfield(&e, p, pc, a, b, c);
        continue;
      case OP_SELF:
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        argument(&e, 6, a);          /* rsi = callee slot */
        argument(&e, 2, b);          /* rdx = receiver slot */
        immediate(&e, 1, cast(uintptr_t, &p->k[c]));
        call(&e, cast(uintptr_t, getself), 1);
        break;
      case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI:
      case OP_LT: case OP_LE: case OP_EQ: case OP_EQI: case OP_EQK: {
        if (op != OP_EQK && op != OP_EQ) {
          unsigned condition = tracecondition(op);
          int literal = op != OP_LT && op != OP_LE;
          comparetag(&e, a, LUA_VNUMINT);
          exitif(&e, NOT_EQUAL);
          if (!literal) {
            comparetag(&e, b, LUA_VNUMINT);
            exitif(&e, NOT_EQUAL);
          }
          charge(&e);
          loadvalue(&e, a);
          if (literal) {
            emit(&e, 0x48, 0x3d);  /* cmp rax, sign-extended immediate */
            word(&e, cast_uint(GETARG_sB(ins)));
          }
          else {
            emit(&e, 0x49, 0x3b, 0x85);  /* cmp rax, [r13 + payload b] */
            word(&e, slot(b));
          }
          ++pc;
          jumps[njumps++] = pendingjump(&e,
            branch(&e, GETARG_k(ins) ? condition : condition ^ 1),
            cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc])));
          continue;
        }
        unsigned char *patch = equalitybranch(&e, p, ins);
        ++pc;  /* the comparison's following JMP */
        jumps[njumps++] = pendingjump(&e, patch,
          cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc])));
        continue;
      }
      case OP_TEST: case OP_TESTSET: {
        unsigned source = op == OP_TESTSET ? b : a;
        int truthy = GETARG_k(ins);
        unsigned char *nil, *skip;
        comparetag(&e, source, LUA_VNIL);
        nil = branch(&e, EQUAL);
        comparetag(&e, source, LUA_VFALSE);
        skip = branch(&e, truthy ? EQUAL : NOT_EQUAL);
        if (!truthy) linkbranch(&e, nil, e.next);
        if (op == OP_TESTSET) moveorload(&e, p, ins);
        charge(&e);
        ++pc;  /* the conditional's following JMP */
        jumps[njumps++] = pendingjump(&e, branch(&e, 0),
          cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc])));
        if (truthy) linkbranch(&e, nil, e.next);
        linkbranch(&e, skip, e.next);
        charge(&e);
        continue;
      }
      case OP_JMP:
        charge(&e);
        jumps[njumps++] = pendingjump(&e, branch(&e, 0),
          cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins)));
        continue;
#if !defined(HARDSTACKTESTS)
      case OP_CALL: {
        uintptr_t publish;
        unsigned char *done = NULL;
        if (e.scan && (b != 2 || c != 1)) {
          exitif(&e, 0);
          continue;
        }
        if (!(site->flags & LUA_LOOP_BOUNDED)) {
          lua_assert(b == 2 && c == 1);
          loopassert(&e, a);
          charge(&e);
          continue;
        }
        /* An open list with one live argument can use the fixed assertion.
        ** A miss enters the normal CALL with the producer already complete. */
        if (b == 0 && c == 1) {
          unsigned first = e.nexits;
          argument(&e, 0, a + 2);
          emit(&e, 0x49, 0x39, 0x86);  /* cmp [r14 + top], rax */
          word(&e, offsetof(lua_State, top.p));
          exitif(&e, NOT_EQUAL);
          loopassert(&e, a);
          charge(&e);
          done = branch(&e, 0);
          linkexits(&e, first);
        }
        publish = b > 1 ? argumentpublisher(&e, p, body, pc, a + 1, b - 1) : 0;
        forgettableborrows(&e);
        emit(&e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
        argument(&e, 6, a);
        indexarg(&e, 2, pc);
        if (publish != 0) immediate(&e, 1, publish);
        else emit(&e, 0x31, 0xc9);  /* rcx = optional argument publisher */
        budgetcall(&e, luaJ_calltarget(site->flags, b, c), 1);
        loadbase(&e);
        opcodepc(&e, pc + 1);
        exitif(&e, NEGATIVE);
        if (done) linkbranch(&e, done, e.next);
        continue;
      }
#endif
      case OP_GETTABLE: {
        Instruction field = body[pc + 1];
        unsigned char *done = NULL;
        if (e.scan && dependentindex(ins, field)) {
          /* Keep the second instruction as an independent jump target. */
          emit(&e, 0x4c, 0x89, 0xf7);
          argument(&e, 6, a);
          argument(&e, 2, b);
          argument(&e, 1, c);
          argument(&e, 8, GETARG_A(field));
          argument(&e, 9, GETARG_B(field));
          call(&e, cast(uintptr_t, luaJ_scanpair), 1);
          charge(&e);
          opcodepc(&e, pc + 1);
          emit(&e, 0x83, 0xf8, 2);  /* cmp eax, completed pair */
          exitif(&e, NOT_EQUAL);
          charge(&e);
          jumps[njumps++] = pendingjump(&e, branch(&e, 0), pc + 2);
          continue;
        }
        if (!e.scan &&
            GET_OPCODE(field) == OP_GETFIELD && GETARG_B(field) == a)
          done = readownedrowfield(&e, p, a, b, c, field);
        readtable(&e, p, op, a, b, c, array_site++);
        if (done == NULL) break;
        charge(&e);
        positions[++pc] = codeoffset(&e, e.next);  /* independent entry for a forward jump */
        beginstep(&e, pc);
        readfield(&e, p, pc, GETARG_A(field), a, GETARG_C(field));
        linkbranch(&e, done, e.next);
        continue;
      }
      case OP_GETTABUP:
        readtable(&e, p, op, a, b, c, e.scan
                  ? captureslot(&keys, ins)
                  : capture_site++);
        break;
      case OP_GETUPVAL: case OP_GETI:
        readtable(&e, p, op, a, b, c, 0);
        break;
      case OP_SETFIELD:
        writefield(&e, p, site->pc + cast_int(pc), a, b, c);
        continue;  /* charge is part of the call */
      case OP_SETTABLE: {
        const TValue *constant = TESTARG_k(ins) ? &p->k[c] : NULL;
        unsigned char *done = borrowedindex(&e, array_site, a, b, c, 1, constant);
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        argument(&e, 6, a);
        argument(&e, 2, b);
        if (constant != NULL) immediate(&e, 1, cast(uintptr_t, constant));
        else argument(&e, 1, c);
        emit(&e, 0x49, 0x89, 0xe0);  /* r8 = borrowed hash record at rsp */
        arrayborrowarg(&e, array_site++);
        budgetcall(&e, e.array_batch ? cast(uintptr_t, setbatchindex) :
                                      cast(uintptr_t, setindex), 1);
        if (e.iteration_budget) {
          opcodepc(&e, pc + 1);
          checkbudget(&e, last - pc);
        }
        if (done != NULL) linkbranch(&e, done, e.next);
        continue;  /* either store path charges the instruction */
      }
      case OP_NEWTABLE: {
        unsigned fields;
        const LuaRecordSite *record =
          looprecord(p, site->pc + cast_int(pc), last - pc, &fields);
        if (record != NULL) {
          emit(&e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
          immediate(&e, 6, cast(uintptr_t, record));
          indexarg(&e, 2, fields);
          budgetcall(&e, cast(uintptr_t, luaV_trylooprecord), 0);
          emit(&e, 0x85, 0xc0);  /* test eax, eax */
          jumps[njumps++] = pendingjump(&e, branch(&e, NOT_EQUAL), pc + 2 + fields);
          checkbudget(&e, 1);  /* the nursery can request a poll on a miss */
        }
        forgettableborrows(&e);
        charge(&e);
        opcodepc(&e, pc + 2);
        emit(&e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
        indexarg(&e, 6, pc);
        budgetcall(&e, cast(uintptr_t, luaV_loopnewtable), 1);
        loadbase(&e);
        pc++;  /* the helper consumes EXTRAARG */
        continue;
      }
      case OP_SHRI: {
        int shift = GETARG_sC(ins);
        comparetag(&e, b, LUA_VNUMINT);
        exitif(&e, NOT_EQUAL);
        if (shift <= -64 || shift >= 64) emit(&e, 0x31, 0xc0);
        else {
          loadvalue(&e, b);
          if (shift > 0) emit(&e, 0x48, 0xc1, 0xe8, shift);
          if (shift < 0) emit(&e, 0x48, 0xc1, 0xe0, -shift);
        }
        storevalue(&e, a);
        storetag(&e, a, LUA_VNUMINT);
        pc++;
        break;
      }
      case OP_BAND: case OP_BOR: case OP_BXOR: case OP_IDIV:
      case OP_BANDK: case OP_BORK: case OP_BXORK:
        readintegerop(&e, p, op, a, b, c);
        pc++;
        break;
      case OP_IDIVK: case OP_MODK:
        divide(&e, op, a, b, l_castS2U(ivalue(&p->k[c])));
        pc++;  /* successful numeric operation skips the metamethod */
        break;
      case OP_ADDI: case OP_ADDK: case OP_SUBK: case OP_MULK:
      case OP_ADD: case OP_SUB: case OP_MUL:
        arith(&e, p, body + pc, 1);
        pc++;
        break;
      default:
        return 0;
    }
    charge(&e);
  }
  for (pc = 0; pc < njumps; pc++) {
    lua_assert(e.failed || (jumps[pc].target <= last && positions[jumps[pc].target]));
    linkbranch(&e, code + jumps[pc].patch, code + positions[jumps[pc].target]);
  }
  linkexits(&e, 0);
  leaveframe(&e);
  return !e.failed;
}

static void loadstringlength (Emitter *e, unsigned source) {
  unsigned char *is_short;
  emit(e, 0x41, 0x0f, 0xb6, 0x95);  /* movzx edx, byte [r13 + tag] */
  word(e, tagoffset(source));
  emit(e, 0x83, 0xe2, novariant(0xff));  /* and edx, basic type mask */
  emit(e, 0x80, 0xfa, LUA_TSTRING);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x95);  /* mov rdx, [r13 + source] */
  word(e, slot(source));
  emit(e, 0x4c, 0x0f, 0xbe, 0x82);  /* movsx r8, byte [rdx + shrlen] */
  word(e, offsetof(TString, shrlen));
  emit(e, 0x4d, 0x85, 0xc0);  /* test r8, r8 */
  is_short = branch(e, NONNEGATIVE);
  emit(e, 0x4c, 0x8b, 0x82);  /* mov r8, [rdx + lnglen] */
  word(e, offsetof(TString, u.lnglen));
  linkbranch(e, is_short, e->next);
}

static void storelength (Emitter *e, unsigned dst) {
  emit(e, 0x4d, 0x89, 0x85);  /* mov [r13 + payload], r8 */
  word(e, slot(dst));
  storetag(e, dst, LUA_VNUMINT);
}

/* Carry the packed integer through the addition. Its sign-bit encoding
** preserves modular addition. All guards precede the first write, so a
** miss falls through to the original compiled instructions. */
static void captureadd (Emitter *e, const Proto *p, unsigned pc,
                         NativeJump *jumps, unsigned *njumps) {
  const Instruction *code = p->code + pc;
  unsigned slot_index = GETARG_A(code[0]), index = GETARG_B(code[0]);
  unsigned binding = offsetof(LClosure, upvals) + index * sizeof(UpVal *);
  unsigned words = captureaddwords(p, pc, 0), guards = e->nexits;
  int length = words == 5;
  if (words == 0) return;
  if (length) loadstringlength(e, GETARG_B(code[1]));
  emit(e, 0x49, 0x8b, 0x94, 0x24);  /* mov rdx, [r12 + upval] */
  word(e, binding);
  emit(e, 0x48, 0x83, 0xba);  /* cmp qword [rdx + sharing], shared */
  word(e, offsetof(UpVal, sharing));
  emit(e, LUA_OBJECT_SHARED);
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x8b, 0x82);  /* mov rax, [rdx + packed integer] */
  word(e, offsetof(UpVal, integer));
  emit(e, 0x48, 0x85, 0xc0);
  exitif(e, EQUAL);
  emit(e, 0x48, 0x89, 0xc1);  /* mov rcx, rax */
  if (length) emit(e, 0x4c, 0x01, 0xc1);  /* add rcx, r8 */
  else {
    emit(e, 0x48, 0x81, 0xc1);  /* add rcx, sign-extended imm32 */
    word(e, cast_uint(GETARG_sC(code[1])));
  }
  exitif(e, EQUAL);  /* the minimum integer uses the general slot */
  /* A join can replace the cell and a wide writer can clear its integer. */
  emit(e, 0x49, 0x3b, 0x94, 0x24);  /* cmp rdx, [r12 + upval] */
  word(e, binding);
  exitif(e, NOT_EQUAL);
  emit(e, 0xf0, 0x48, 0x0f, 0xb1, 0x8a);  /* lock cmpxchg [rdx + integer], rcx */
  word(e, offsetof(UpVal, integer));
  exitif(e, NOT_EQUAL);
  emit(e, 0x48, 0x89, 0xc8);  /* mov rax, rcx */
  if (length) storelength(e, GETARG_A(code[1]));
  emit(e, 0x48, 0x0f, 0xba, 0xf8, 63);  /* decode to the ordinary stack slot */
  storevalue(e, slot_index);
  storetag(e, slot_index, LUA_VNUMINT);
  emit(e, 0x41, 0x83, 0xef, words - 1);  /* opcode count excludes metamethod */
  jumps[(*njumps)++] = pendingjump(e, branch(e, 0), pc + words);
  linkexits(e, guards);
}

/* Keep compile-time dataflow analysis out of the interpreter and scheduler. */
#define JIT_ANALYSIS __attribute__((noinline, cold, section(".luthr_analysis")))
#include "ljit_recursive.h"
#undef JIT_ANALYSIS

static CODEGEN void testtracing (Emitter *e) {
  emit(e, 0x49, 0x8b, 0x8e);  /* rcx = global */
  word(e, offsetof(lua_State, l_G));
  emit(e, 0x48, 0xf7, 0x81);
  word(e, offsetof(global_State, world) + offsetof(LuaWorld, control));
  word(e, LUA_MARK_ACTIVE);
}

static unsigned char *tracingmiss (Emitter *e) {
  testtracing(e);
  return branch(e, NOT_EQUAL);
}

/* The cursor describes only reserved CallInfo entries. Leave it and the
** caller's stack untouched until every guard on this edge succeeds. */
static CODEGEN void checkself (Emitter *e, unsigned ticks) {
  checkbudget(e, ticks);
  checkhooks(e);
  testtracing(e);
  exitif(e, NOT_EQUAL);
  emit(e, 0x83, 0xb9);  /* cmp dword [rcx + task_stops], 0 */
  word(e, offsetof(global_State, task_stops));
  emit(e, 0);
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x44, 0x24, offsetof(LuaRecursiveFrame, cursor));
}

static CODEGEN void pushself (Emitter *e, const Proto *p, unsigned a, unsigned pc,
                              unsigned ticks) {
  checkself(e, ticks);
  comparetag(e, a, ctb(LUA_VLCL));
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x4c, 0x24, offsetof(LuaRecursiveFrame, closure));
  emit(e, 0x49, 0x39, 0x8d);  /* cmp [r13 + func], rcx */
  word(e, slot(a));
  exitif(e, NOT_EQUAL);
  emit(e, 0x49, 0x8b, 0x8e);  /* rcx = stack_last - base in bytes */
  word(e, offsetof(lua_State, stack_last.p));
  emit(e, 0x4c, 0x29, 0xe9, 0x48, 0x81, 0xf9);
  word(e, childbytes(p, a));
  exitif(e, BE);
  emit(e, 0x48, 0x8b, 0x40, offsetof(CallInfo, next));
  emit(e, 0x48, 0x85, 0xc0);
  exitif(e, EQUAL);
  emit(e, 0xc7, 0x40, offsetof(CallInfo, u.continuation));
  word(e, pc + 1);
  emit(e, 0x49, 0x89, 0x44, 0x24, offsetof(LuaRecursiveFrame, cursor));
  emit(e, 0x49, 0x81, 0xc5);  /* add r13, child offset */
  word(e, slot(a + 1));
  charge(e);
}

/* rsi points at the live result. Copy only the TValue, preserving the
** stack slot's close-list delta. The root returns through the VM. */
static CODEGEN void popself (Emitter *e, unsigned ticks, unsigned calls) {
  checkself(e, ticks);
  emit(e, 0x49, 0x39, 0x86);  /* cmp [r14 + ci], rax */
  word(e, offsetof(lua_State, ci));
  exitif(e, EQUAL);
  emit(e, 0x48, 0x8b, 0x16, 0x0f, 0xb6, 0x4e, offsetof(TValue, tt_));
  emit(e, 0x49, 0x89, 0x55, cast_byte(-sizeof(StackValue)));
  emit(e, 0x41, 0x88, 0x4d, cast_byte(offsetof(TValue, tt_) - sizeof(StackValue)));
  emit(e, 0x48, 0x8b, 0x48, offsetof(CallInfo, previous));
  emit(e, 0x49, 0x89, 0x4c, 0x24, offsetof(LuaRecursiveFrame, cursor));
  if (calls > 1)
    emit(e, 0x8b, 0x40, offsetof(CallInfo, u.continuation));
  charge(e);
}

/* Re-read the live binding. The ordinary capture guards handle private
** stack slots, closed cells, packed integers and versioned shared values. */
static CODEGEN void selfcapture (Emitter *e, unsigned a, unsigned b) {
  emit(e, 0x49, 0x8b, 0x44, 0x24, offsetof(LuaRecursiveFrame, closure));
  emit(e, 0x48, 0x8b, 0x80);
  word(e, offsetof(LClosure, upvals) + b * sizeof(UpVal *));
  loadcapture(e, 0);
  storecapture(e, a);
}

/* Private records have inline values and one tag byte per slot. Never
** read a missing payload or overwrite an aliased source on a miss. */
static CODEGEN void callfield (Emitter *e, unsigned a, unsigned b, unsigned k,
                               const TValue *key, int table) {
  unsigned char *miss[6], *empty, *done, *nil;
  unsigned i;
  _Static_assert(LUA_RECORD_TAG_WIDTH == 8 && LUA_RECORD_TAG_BASE == 8 &&
                 sizeof(Value) == 8, "indexed record slots");
  if (key) {
    argument(e, 6, a);
    argument(e, 2, b);
    emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
    immediate(e, 1, cast(uintptr_t, key));
    call(e, cast(uintptr_t, getfield), 1);
    return;
  }
  if (!table) {
    comparetag(e, b, ctb(LUA_VTABLE));
    miss[0] = branch(e, NOT_EQUAL);
  }
  loadvalue(e, b);
  emit(e, 0x4c, 0x39, 0xb0);  /* cmp [rax + sharing], r14 */
  word(e, offsetof(Table, sharing));
  miss[1] = branch(e, NOT_EQUAL);
  miss[2] = tracingmiss(e);
  emit(e, 0x49, 0x8b, 0x8c, 0x24);  /* rcx = frame->layout[k] */
  word(e, offsetof(LuaRecursiveFrame, layout) + k * sizeof(Node *));
  emit(e, 0x48, 0x85, 0xc9);
  miss[3] = branch(e, EQUAL);
  emit(e, 0x48, 0x39, 0x88);
  word(e, offsetof(Table, node));
  miss[4] = branch(e, NOT_EQUAL);
  emit(e, 0x41, 0x0f, 0xb6, 0x8c, 0x24);  /* ecx = frame->index[k] */
  word(e, offsetof(LuaRecursiveFrame, index) + k);
  emit(e, 0x0f, 0xb6, 0x94, 0x08);  /* edx = tag at slot rcx */
  word(e, offsetof(Table, arraydata) + 1);
  emit(e, 0xf6, 0xc2, 0x0f);  /* tagisempty */
  empty = branch(e, EQUAL);
  emit(e, 0x48, 0x8b, 0x84, 0xc8);  /* rax = inline payload */
  word(e, sizeof(Table));
  storevalue(e, a);
  emit(e, 0x41, 0x88, 0x95);  /* mov [r13 + tag], dl */
  word(e, tagoffset(a));
  done = branch(e, 0);
  linkbranch(e, empty, e->next);
  emit(e, 0x48, 0x83, 0xb8);
  word(e, offsetof(Table, metatable));
  emit(e, 0);
  miss[5] = branch(e, NOT_EQUAL);
  storetag(e, a, LUA_VNIL);
  nil = branch(e, 0);
  for (i = table ? 1 : 0; i < sizeof(miss) / sizeof(*miss); i++)
    linkbranch(e, miss[i], e->next);
  emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
  argument(e, 6, a);
  argument(e, 2, b);
  indexarg(e, 1, k);
  call(e, cast(uintptr_t, recordmiss), 1);
  linkbranch(e, done, e->next);
  linkbranch(e, nil, e->next);
}

/* For a proven young link, mark the private receiver before publishing
** the payload and tag. An aligned x86-64 store provides release ordering. */
static CODEGEN unsigned char *recordinit (Emitter *e, unsigned a, unsigned c,
                                          const RecordStore *store) {
  unsigned field = store->field;
  unsigned char *other = NULL, *trace, *done;
  if (store->source == RECORD_LINK) {
    emit(e, 0x49, 0x83, 0x7c, 0x24, batchoffset(page), 0);
    other = branch(e, EQUAL);
    immediate(e, 2, luaH_recordtagbits(field, ctb(LUA_VTABLE)));
  }
  else {
    emit(e, 0x41, 0x0f, 0xb6, 0x95);  /* edx = source tag */
    word(e, tagoffset(c));
    if (store->source == RECORD_DYNAMIC) {
      emit(e, 0x89, 0xd1, 0x80, 0xe1, 0x0f, 0x80, 0xf9, LUA_TNUMBER);
      other = branch(e, NOT_EQUAL);
    }
  }
  trace = tracingmiss(e);
  loadvalue(e, a);
  if (store->source == RECORD_LINK) {
    unsigned char *marked;
    emit(e, 0xf6, 0x40, offsetof(Table, gcstate), NURSERY_TASK_EDGES);
    marked = branch(e, NOT_EQUAL);
    emit(e, 0x48, 0x83, 0x48, offsetof(Table, gcstate), NURSERY_TASK_EDGES);
    linkbranch(e, marked, e->next);
  }
  emit(e, 0x49, 0x8b, 0x8d);  /* rcx = payload */
  word(e, slot(c));
  emit(e, 0x48, 0x89, 0x88);
  word(e, sizeof(Table) + field * sizeof(Value));
  immediate(e, 1, ~luaH_recordtagbits(field, LUA_RECORD_TAG_MASK));
  emit(e, 0x48, 0x23, 0x88);  /* and rcx, [rax + arraydata] */
  word(e, offsetof(Table, arraydata));
  if (store->source != RECORD_LINK)
    emit(e, 0x48, 0xc1, 0xe2, luaH_recordtagshift(field));
  emit(e, 0x48, 0x09, 0xd1, 0x48, 0x89, 0x88);
  word(e, offsetof(Table, arraydata));
  done = branch(e, 0);
  if (other) linkbranch(e, other, e->next);
  linkbranch(e, trace, e->next);
  return done;
}

/* Keep the shape in rdx for the slow call. No exits between advancing
** the batch cursor and publishing the initialized table on the Lua stack. */
static CODEGEN unsigned char *recordallocation (Emitter *e, unsigned a,
                                                LuaRecordShape keys) {
  unsigned char *miss[4], *done;
  unsigned i;
  _Static_assert(batchoffset(cursor) < 128 && sizeof(Table) < 128,
                 "short frame and table offsets");
  immediate(e, 2, keys);
  emit(e, 0x49, 0x8b, 0x7c, 0x24, batchoffset(cursor));  /* rdi = block */
  emit(e, 0x48, 0x85, 0xff);
  miss[0] = branch(e, EQUAL);
  emit(e, 0x49, 0x39, 0x54, 0x24, batchoffset(retained));
  miss[1] = branch(e, NOT_EQUAL);
  emit(e, 0x45, 0x8b, 0x44, 0x24, batchoffset(count), 0x41, 0xff, 0xc0);
  emit(e, 0x45, 0x3b, 0x44, 0x24, batchoffset(limit));
  miss[2] = branch(e, ABOVE_EQUAL);
  checkhooks(e);
  emit(e, 0x49, 0x8b, 0x86);
  word(e, offsetof(lua_State, l_G));
  emit(e, 0x80, 0xb8);
  word(e, offsetof(global_State, gcstp));
  emit(e, 0);
  miss[3] = branch(e, NOT_EQUAL);

  emit(e, 0x49, 0x8b, 0x44, 0x24, batchoffset(page));
  emit(e, 0x48, 0x83, 0xc0, LUA_BLOCK_COLLECTABLE);
  emit(e, 0x48, 0x89, 0x07);  /* block->page = tagged page */
  emit(e, 0x48, 0x8d, 0x87);  /* next block */
  word(e, recordstride(keys));
  emit(e, 0x49, 0x89, 0x44, 0x24, batchoffset(cursor));
  emit(e, 0x48, 0x8d, 0x47, sizeof(LuaAllocBlock));  /* rax = table */

  emit(e, 0x31, 0xc9, 0x48, 0x89, 0x48, offsetof(Table, next));
  emit(e, 0xc7, 0x40, offsetof(Table, tt));
  word(e, recordheader(keys));
  emit(e, 0x89, 0x48, offsetof(Table, asize));
  emit(e, 0x4c, 0x89, 0x70, offsetof(Table, sharing));
  emit(e, 0x48, 0x89, 0x48, offsetof(Table, sequence));
  emit(e, 0x48, 0x89, 0x48, offsetof(Table, access));
  emit(e, 0x48, 0x89, 0x48, offsetof(Table, metatable));
  immediate(e, 1, luaH_emptyrecordtags());
  emit(e, 0x48, 0x89, 0x48, offsetof(Table, arraydata));
  emit(e, 0x48, 0x89, 0x50, offsetof(Table, node));
  emit(e, 0x48, 0xc7, 0x40, offsetof(Table, gcstate));
  word(e, LUA_TASK_PAGE_STATE);
  emit(e, 0x45, 0x89, 0x44, 0x24, batchoffset(count));
  storevalue(e, a);
  storetag(e, a, ctb(LUA_VTABLE));
  done = branch(e, 0);
  for (i = 0; i < 4; i++) linkbranch(e, miss[i], e->next);
  return done;
}

static CODEGEN unsigned recordwrite (Emitter *e, const Proto *p, unsigned pc) {
  Instruction ins = p->code[pc];
  unsigned a = GETARG_A(ins);
  unsigned char *done = NULL;
  if (GET_OPCODE(ins) == OP_NEWTABLE) {
    done = recordallocation(e, a, luaF_recordsite(p, cast_int(pc))->keys);
    argument(e, 6, a);
    emit(e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
    emit(e, 0x49, 0x8d, 0x8c, 0x24);  /* rcx = &frame->batch */
    word(e, offsetof(LuaRecursiveFrame, batch));
    budgetcall(e, cast(uintptr_t, luaH_tryemptyrecord), 1);
    pc++;  /* EXTRAARG */
  }
  else {
    unsigned c = GETARG_C(ins);
    RecordStore store = recordstore(p, cast_int(pc));
    if (store.field != NO_REG)
      done = recordinit(e, a, c, &store);
    argument(e, 6, a);
    emit(e, 0x4c, 0x89, 0xe7);  /* rdi = frame */
    immediate(e, 2, store.operand);
    if (TESTARG_k(ins)) immediate(e, 1, cast(uintptr_t, p->k + c));
    else argument(e, 1, c);
    budgetcall(e, store.helper, 1);
  }
  /* A nursery poll requested by a committed operation must resume
  ** after it, with the newly rooted value still in its register. */
  opcodepc(e, pc + 1);
  checkbudget(e, 1);
  if (done) linkbranch(e, done, e->next);
  return pc;
}

/* The call reserves a whole straight-line body's poll budget. Charge actual
** instructions in r15d and publish it when the still-live frame returns.
** A detached body cannot publish collectable values outside its frame.
** luaD_trycompiledstack relies on this when discarding a fresh argument. */
CODEGEN int luaJ_emitcall (const Proto *p, unsigned char *code, size_t capacity) {
  Emitter e = { .code = code, .next = code, .end = code + capacity };
  const int recursive = p->loops && p->loops->flags == LUA_CALL_RECURSIVE;
  const unsigned char *labels[LUA_NATIVE_CALL_WORDS + 1] = {NULL};
  NativeJump jumps[3 * LUA_NATIVE_CALL_WORDS];
  SelfCalls calls = {0};
  unsigned pc, njumps = 0;
  preserveregisters(&e);
  emit(&e, 0x49, 0x89, 0xfe);  /* r14 = thread */
  emit(&e, 0x49, 0x89, 0xf5);  /* r13 = base */
  emit(&e, 0x49, 0x89, 0xd4);  /* r12 = closure or recursive frame */
  loadbudget(&e);
  if (recursive) selfbudgets(p, &calls);
  for (pc = 0; pc < cast_uint(p->sizecode); pc++) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    unsigned b = getarg(ins, POS_B, SIZE_B), c = getarg(ins, POS_C, SIZE_C);
    labels[pc] = e.next;
    if (recursive && pc == 0) {
      unsigned reg;
      for (reg = p->numparams; reg < p->maxstacksize; ++reg)
        storetag(&e, reg, LUA_VNIL);
    }
    opcodepc(&e, pc);
    switch (op) {
      case OP_RETURN1:
        if (recursive) {
          argument(&e, 6, a);  /* rsi = result */
          jumps[njumps++] = pendingjump(&e, branch(&e, 0), LUA_NATIVE_CALL_WORDS);
          continue;
        }
        /* FALLTHROUGH */
      case OP_RETURN0:
        exitif(&e, 0);  /* call completion uses the ordinary Lua result range */
        continue;
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
        moveorload(&e, p, ins);
        break;
      case OP_LOADNIL:
        for (; b != 0; b--) storetag(&e, a + b, LUA_VNIL);
        storetag(&e, a, LUA_VNIL);
        break;
      case OP_LOADFALSE: case OP_LOADTRUE:
        storetag(&e, a, op == OP_LOADFALSE ? LUA_VFALSE : LUA_VTRUE);
        break;
      case OP_LFALSESKIP:
        checkhooks(&e);
        storetag(&e, a, LUA_VFALSE);
        charge(&e);
        jumps[njumps++] = pendingjump(&e, branch(&e, 0), pc + 2);
        continue;
      case OP_GETUPVAL:
        if (recursive) {
          selfcapture(&e, a, b);
          break;
        }
        captureadd(&e, p, pc, jumps, &njumps);
        readstackcapture(&e, b, 0);
        storecapture(&e, a);
        break;
      case OP_SETUPVAL: case OP_GETTABUP:
        emit(&e, 0x4c, 0x89, 0xf7);  /* rdi = thread */
        emit(&e, 0x4c, 0x89, 0xe6);  /* rsi = closure */
        argument(&e, 2, a);          /* rdx = register */
        indexarg(&e, 1, op == OP_GETTABUP ? ins : b);
        call(&e, op == OP_GETTABUP ? cast(uintptr_t, readcapturedfield) :
                                    cast(uintptr_t, writecapture), 1);
        break;
      case OP_NEWTABLE: case OP_SETFIELD:
        pc = recordwrite(&e, p, pc);
        break;
      case OP_CALL:
        if (recursive) {
          calls.pc[calls.count++] = cast_byte(pc);
          pushself(&e, p, a, pc, calls.entry);
          jumps[njumps++] = pendingjump(&e, branch(&e, 0), 0);
          continue;
        }
        guardassert(&e, a);
        break;
      case OP_GETFIELD: {
        int cached = recursive && c < LUA_RECURSIVE_HINTS;
        callfield(&e, a, b, c, cached ? NULL : p->k + c,
                  cached && registerfacts(p, cast_int(pc), b).table);
        break;
      }
      case OP_LEN:
        loadstringlength(&e, b);
        storelength(&e, a);
        break;
      case OP_ADD: case OP_SUB: case OP_MUL:
      case OP_ADDI: case OP_ADDK: case OP_SUBK: case OP_MULK: {
        unsigned count = arithcount(p, pc);
        arith(&e, p, p->code + pc, count);
        emit(&e, 0x41, 0x83, 0xef, count);  /* sub r15d, count */
        pc += 2 * count - 1;
        continue;
      }
      case OP_JMP: {
        unsigned target = cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins));
        checkhooks(&e);
        charge(&e);
        jumps[njumps++] = pendingjump(&e, branch(&e, 0), target);
        continue;
      }
      case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI: {
        unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
        checkhooks(&e);
        comparetag(&e, a, LUA_VNUMINT);
        exitif(&e, NOT_EQUAL);
        charge(&e);
        emit(&e, 0x49, 0x81, 0xbd);  /* cmp qword [r13 + slot], imm32 */
        word(&e, slot(a));
        word(&e, cast_uint(GETARG_sB(ins)));
        jumps[njumps++] = pendingjump(&e,
          branch(&e, tracecondition(op) ^ !GETARG_k(ins)), target);
        pc++;
        continue;
      }
      case OP_EQ: case OP_EQK: {
        unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
        checkhooks(&e);
        jumps[njumps++] = pendingjump(&e, equalitybranch(&e, p, ins), target);
        pc++;
        continue;
      }
      case OP_TEST: {
        unsigned target = cast_uint(cast_int(pc) + 2 + GETARG_sJ(p->code[pc + 1]));
        checkhooks(&e);
        _Static_assert(LUA_VNIL == 0 && LUA_VFALSE == 1, "falsy Lua tags");
        charge(&e);
        comparetag(&e, a, LUA_VFALSE);
        jumps[njumps++] = pendingjump(&e, branch(&e, BE ^ GETARG_k(ins)), target);
        pc++;
        continue;
      }
      default: return 0;
    }
    charge(&e);
  }
  if (recursive) {
    unsigned i;
    labels[LUA_NATIVE_CALL_WORDS] = e.next;
    popself(&e, calls.resume, calls.count);
    for (i = 0; i < calls.count; i++) {
      unsigned char *next = NULL;
      pc = calls.pc[i];
      if (i + 1 < calls.count) {
        emit(&e, 0x83, 0xf8, pc + 1);  /* cmp eax, continuation */
        next = branch(&e, NOT_EQUAL);
      }
      emit(&e, 0x49, 0x81, 0xed);  /* sub r13, child offset */
      word(&e, slot(GETARG_A(p->code[pc]) + 1));
      linkbranch(&e, branch(&e, 0), labels[pc + 1]);
      if (next) linkbranch(&e, next, e.next);
    }
  }
  for (pc = 0; pc < njumps; pc++)
    linkbranch(&e, code + jumps[pc].patch, labels[jumps[pc].target]);
  linkexits(&e, 0);
  leaveframe(&e);
  return !e.failed;
}
