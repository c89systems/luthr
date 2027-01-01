/* Native execution of bounded bytecode loops. See lua.h for license. */
#ifndef ljit_h
#define ljit_h

#include "ldo.h"
#include "lmempage.h"
#include "lopcodes.h"

enum LuaLoopAccess {
  LUA_LOOP_STORAGE,    /* the next instruction can read table storage */
  LUA_LOOP_REGISTERS,  /* the verifier excluded all table accesses */
  LUA_LOOP_GUARDED     /* upgrade before borrowing separate table storage */
};

#ifndef LUA_LOOP_BINDING_HINTS
#define LUA_LOOP_BINDING_HINTS 1
#endif
_Static_assert(LUA_LOOP_BINDING_HINTS == 0 || LUA_LOOP_BINDING_HINTS == 1,
               "loop binding hints must be 0 or 1");

#ifndef LUA_ARM_LOOP_ARRAY_HINTS
#define LUA_ARM_LOOP_ARRAY_HINTS 8
#endif
#ifndef LUA_ARM_LOOP_CAPTURE_HINTS
#define LUA_ARM_LOOP_CAPTURE_HINTS 8
#endif
_Static_assert(LUA_ARM_LOOP_ARRAY_HINTS >= 0 && LUA_ARM_LOOP_ARRAY_HINTS <= 8 &&
               LUA_ARM_LOOP_CAPTURE_HINTS >= 0 && LUA_ARM_LOOP_CAPTURE_HINTS <= 8,
               "ARM loop hint capacities must be between 0 and 8");

typedef struct LuaLoopBindings {
  LuaLoopBinding method, capture;
} LuaLoopBindings;

typedef struct LuaLoopFrame {
  lua_State *thread;
  CallInfo *call;
  StkId base;
  LClosure *closure;
  const Instruction *entry;  /* entry, replaced by a committed side exit's continuation */
  NativeStackContext *detached;
  unsigned bounded;
  enum LuaLoopAccess access;
  unsigned stack_ticket;
  unsigned index_hint, capture_hint;
  LuaLoopBindings *bindings;
} LuaLoopFrame;

typedef unsigned (*LuaLoopCode)(LuaLoopFrame *frame);
typedef unsigned (*LuaCallCode)(lua_State *L, StkId base, LClosure *closure);

/* Nonparking recursion borrows unused CallInfo entries for continuations. */
#ifndef LUA_RECURSIVE_FIELD_HINTS
#define LUA_RECURSIVE_FIELD_HINTS 1
#endif
enum { LUA_RECURSIVE_HINTS = 4 };
typedef struct LuaRecursiveFrame {
  LClosure *closure;
  CallInfo *cursor;
  lua_State *thread;
  LuaTableBatch batch;
  Node *layout[LUA_RECURSIVE_HINTS];
  lu_byte index[LUA_RECURSIVE_HINTS];
} LuaRecursiveFrame;

typedef unsigned (*LuaRecursiveCode)(lua_State *L, StkId base,
                                     LuaRecursiveFrame *frame);
LUAI_FUNC unsigned luaJ_runrecursive (uintptr_t code, lua_State *L,
                                      StkId base, LClosure *closure);

enum { LUA_LOOP_COLD, LUA_LOOP_BUILDING, LUA_LOOP_UNAVAILABLE };
/* Read loops never claim storage by PC. Their poll reservation fits a
** positive signed byte, while other loops retain a 64-bit claim mask. */
enum { LUA_LOOP_MAX_WORDS = 64, LUA_READ_MAX_WORDS = 127 };
enum { LUA_NATIVE_CALL_WORDS = 32 };
enum { LUA_CALL_STORAGE_CLAIM = 4 };  /* compiled entry already retains layouts */
enum { LUA_CALL_NATIVE_STORAGE = 8 };  /* carrier holds the compiled entry */
#if defined(__aarch64__) || defined(__arm__)
#define LUA_PORTABLE_INTEGER_LOOPS 1
#else
#define LUA_PORTABLE_INTEGER_LOOPS 0
#endif
#if defined(__aarch64__) && defined(__linux__) && !defined(HARDSTACKTESTS)
#define LUA_AARCH64_NATIVE_LOOPS 1
#else
#define LUA_AARCH64_NATIVE_LOOPS 0
#endif
/* arm64e requires authenticated function pointers. */
#if LUA_PORTABLE_INTEGER_LOOPS && !defined(HARDSTACKTESTS) && !defined(__arm64e__)
#define LUA_ARM_JIT 1
#else
#define LUA_ARM_JIT 0
#endif
#if defined(__arm__) && defined(__linux__)
#ifndef LUA_ARMHF_JIT_BYTES
#define LUA_ARMHF_JIT_BYTES (2 * 1024 * 1024)
#endif
_Static_assert(LUA_ARMHF_JIT_BYTES >= 0 && LUA_ARMHF_JIT_BYTES <= 2 * 1024 * 1024,
               "ARMhf JIT byte limit must be between 0 and 2 MiB");
#endif
#if LUA_PORTABLE_INTEGER_LOOPS && !LUA_AARCH64_NATIVE_LOOPS && !defined(HARDSTACKTESTS)
#define LUA_PORTABLE_NATIVE_LOOPS 1
#else
#define LUA_PORTABLE_NATIVE_LOOPS 0
#endif
#if defined(__APPLE__) && defined(__aarch64__) && LUA_FLOAT_TYPE == LUA_FLOAT_DOUBLE
#define LUA_PORTABLE_FLOAT_PLAN 1
#else
#define LUA_PORTABLE_FLOAT_PLAN 0
#endif
#if LUA_FLOAT_TYPE == LUA_FLOAT_DOUBLE && \
    ((defined(__arm__) && defined(__ARM_PCS_VFP)) || \
     (defined(__linux__) && defined(__aarch64__)) || LUA_PORTABLE_FLOAT_PLAN)
#define LUA_PORTABLE_FLOAT_LOOPS 1
#else
#define LUA_PORTABLE_FLOAT_LOOPS 0
#endif
#define LUA_PORTABLE_NUMERIC_LOOPS \
  (LUA_PORTABLE_INTEGER_LOOPS || LUA_PORTABLE_FLOAT_LOOPS)
#if defined(__aarch64__) || defined(__arm__)
#define LUA_PORTABLE_FIELD_LOOPS 1
#else
#define LUA_PORTABLE_FIELD_LOOPS 0
#endif
#if defined(__arm__) || defined(__APPLE__)
#define LUA_PORTABLE_CALLBACKS 1
#else
#define LUA_PORTABLE_CALLBACKS 0
#endif
/* Method sites store a receiver register in the high byte. Keep all
** batch flags below that byte so dispatch can test them together. */
enum {
  LUA_LOOP_BOUNDED = 1, LUA_LOOP_CAPTURE = 2,
  LUA_LOOP_STACK_ONLY = 8, LUA_LOOP_FILL_TABLES = 16, LUA_LOOP_FILL_INTS = 32,
  LUA_LOOP_METHOD = 64, LUA_LOOP_FILL_RECORDS = 128,
  LUA_LOOP_METHOD_SHIFT = 8,  /* receiver register when LUA_LOOP_METHOD is set */
  LUA_LOOP_INTEGERS = 1u << 8, LUA_LOOP_FLOATS = 1u << 9,
  LUA_LOOP_NUMERIC = LUA_LOOP_INTEGERS | LUA_LOOP_FLOATS,
  LUA_LOOP_FIELDS = 1u << 10, LUA_LOOP_LITERAL = 1u << 11,
  LUA_LOOP_NATIVE_CALLS = 1u << 13,
  LUA_LOOP_WHILE = 1u << 14, LUA_LOOP_READ = 1u << 15
};
/* Nonrecursive bodies live in nativecall. The recursive entry in the
** loop list uses a bit reserved by the loop flags above. */
enum { LUA_CALL_READS_STORAGE = 2, LUA_CALL_RECURSIVE = 4,
       LUA_CALL_REPLAYABLE = 8, LUA_CALL_CAPTURE_ADD = 1u << 8,
       LUA_CALL_PRIVATE_TRACE = 1u << 9 };

#define LUA_PRIVATE_CALL_TRACE LUA_PORTABLE_NATIVE_LOOPS
#if LUA_PRIVATE_CALL_TRACE
enum { LUA_TRACE_NODES = 8, LUA_TRACE_ARGS = 4, LUA_TRACE_CAPTURES = 8,
       LUA_TRACE_REGISTERS = 8 };
typedef struct LuaTraceOperand {
  short add;
  lu_byte source;
} LuaTraceOperand;

typedef struct LuaTraceNode {
  LuaTraceOperand left, right;
  lu_byte kind, equal, unequal, ticks;
} LuaTraceNode;

typedef struct LuaCallTrace {
#if defined(__arm__)
  unsigned builtin_slot;  /* atomic, one-based hash slot hint */
#endif
  unsigned short integers;
  lu_byte captures, writes, arguments, environment, name, count;
  LuaTraceNode nodes[LUA_TRACE_NODES];
} LuaCallTrace;

LUAI_FUNC int luaJ_lowercalltrace (const Proto *, LuaCallTrace *);
LUAI_FUNC int luaJ_calltrace (lua_State *, LClosure *, LuaCallTrace *,
                             StkId, TValue *, unsigned *);
#endif

#if LUA_PORTABLE_INTEGER_LOOPS
LUAI_FUNC unsigned luaJ_readloop (LuaLoopFrame *);
#endif
#if LUA_PORTABLE_NUMERIC_LOOPS
LUAI_FUNC unsigned luaJ_numericloopflags (const Proto *, const Instruction *,
                                          unsigned);
LUAI_FUNC unsigned luaJ_numericloop (LuaLoopFrame *);
#endif
LUAI_FUNC int luaJ_resumeyield (lua_State *L, CallInfo *yielded);
LUAI_FUNC const Instruction *luaJ_wraploop (lua_State *L, const Proto *p,
                                             const Instruction *call,
                                             CClosure *closure);
#if defined(__arm__)
LUAI_FUNC int luaJ_literalloopvalid (const Proto *, const Instruction *, unsigned);
LUAI_FUNC unsigned luaJ_literalloop (LuaLoopFrame *);
#endif
LUAI_FUNC int luaJ_captureloopvalid (const Proto *, const Instruction *, unsigned);
LUAI_FUNC int luaJ_trycaptureloop (lua_State *, const Proto *, StkId,
                                   const Instruction *, unsigned);
LUAI_FUNC int luaJ_iscaptureadd (const Proto *prototype);
#if LUA_PORTABLE_INTEGER_LOOPS
LUAI_FUNC int luaJ_captureadd (lua_State *L, StkId args, LClosure *closure);
#endif
#if LUA_PORTABLE_FIELD_LOOPS
LUAI_FUNC int luaJ_fieldloopvalid (const Instruction *, unsigned);
LUAI_FUNC unsigned luaJ_fieldloop (LuaLoopFrame *);
#endif
#if LUA_PORTABLE_NATIVE_LOOPS
LUAI_FUNC unsigned luaJ_nativecallloop (LuaLoopFrame *);
#endif
#if LUA_PORTABLE_NATIVE_LOOPS || LUA_AARCH64_NATIVE_LOOPS
LUAI_FUNC int luaJ_readloopmethod (lua_State *L, StkId dst,
                                    const TValue *receiver, const TValue *key);
#endif

LUAI_FUNC int luaV_callrecordsite (const Proto *p, int pc);
LUAI_FUNC int luaV_loopclosure (lua_State *L, Proto *p, StkId dst);

struct LuaRecordFill;
LUAI_FUNC int luaJ_recordfill (const Proto *, const Instruction *, unsigned,
                               struct LuaRecordFill *);

typedef struct LuaLoopSite {
  union {
    int pc;  /* loop entry, unused by recursive bodies */
    unsigned fields;  /* recursive bodies only: atomic one-based slot hints */
  };
  unsigned words;
  unsigned hits;
#if LUA_PORTABLE_INTEGER_LOOPS
  uint32_t captureadds;  /* separate from concurrent cold entry counts */
#endif
  unsigned short flags;
  union {
    unsigned short fallback;  /* interpreter dispatch at the loop's entry */
    unsigned short init_masks;  /* entry and per-instruction register masks */
    unsigned short synced;  /* native callback synchronized before publication */
  };
  uintptr_t entry;  /* atomic: cold, compiling, unavailable, or executable */
  void *allocation;  /* executable bytes and padding, or an immutable loop plan */
  size_t allocsize;
  size_t codesize;  /* whole, protected pages within the allocation */
} LuaLoopSite;

l_sinline int luaJ_replayable (const LuaLoopSite *site) {
  return (site->flags & LUA_CALL_REPLAYABLE) != 0;
}

#if LUA_PORTABLE_FLOAT_PLAN
LUAI_FUNC int luaJ_bindnumeric (lua_State *L, Proto *p, LuaLoopSite *site);
#endif

/* If the kernel did not synchronize the executing carrier at publication,
** it needs its own context synchronization event after acquiring entry. */
l_sinline void luaJ_synccall (const LuaLoopSite *site) {
#if defined(__aarch64__) && defined(__linux__)
  if (!site->synced) __asm__ volatile ("isb" ::: "memory");
#elif LUA_ARM_JIT
  UNUSED(site);
  __asm__ volatile ("isb" ::: "memory");
#else
  UNUSED(site);
#endif
}

l_sinline unsigned luaJ_runcall (uintptr_t code, const LuaLoopSite *site,
                                  lua_State *L, StkId base, LClosure *closure) {
  lua_assert(site->flags != LUA_CALL_RECURSIVE);
  luaJ_synccall(site);
  return cast(LuaCallCode, code)(L, base, closure);
}

l_sinline size_t luaJ_callsitebytes (const LuaLoopSite *site) {
#if LUA_PORTABLE_CALLBACKS
  size_t bytes = sizeof(*site) + site->init_masks * sizeof(uint32_t);
#if LUA_PRIVATE_CALL_TRACE
  if (site->flags & LUA_CALL_PRIVATE_TRACE) bytes += sizeof(LuaCallTrace);
#endif
  return bytes;
#else
  return sizeof(*site);
#endif
}

#if LUA_PRIVATE_CALL_TRACE
l_sinline LuaCallTrace *luaJ_calltraceplan (LuaLoopSite *site) {
  return cast(LuaCallTrace *, cast(uint32_t *, site + 1) + site->init_masks);
}
#endif

l_sinline size_t luaJ_loopsitebytes (const Proto *p) {
#if LUA_PORTABLE_CALLBACKS
  if (p->sizeloops == 1 && p->loops->flags == LUA_CALL_RECURSIVE)
    return luaJ_callsitebytes(p->loops);
#endif
  return cast_sizet(p->sizeloops) * sizeof(LuaLoopSite);
}

l_sinline uint32_t luaJ_registermask (unsigned count) {
  return count == 32 ? UINT32_MAX : (UINT32_C(1) << count) - 1;
}

l_sinline const uint32_t *luaJ_initmasks (const LuaLoopSite *site) {
  return cast(const uint32_t *, site + 1);
}

l_sinline void luaJ_clearnils (StkId base, uint32_t mask) {
  while (mask != 0) {
    setnilvalue2s(base + __builtin_ctz(mask));
    mask &= mask - 1;
  }
}

l_sinline void luaJ_initcallslots (const Proto *p, const LuaLoopSite *site,
                                    StkId base, StkId top) {
  StkId slot;
#if LUA_PORTABLE_CALLBACKS
  if (site->init_masks != 0) {
    luaJ_clearnils(base, luaJ_initmasks(site)[0]);
    return;
  }
#else
  UNUSED(site);
#endif
  for (slot = base + p->numparams; slot < top; slot++) setnilvalue2s(slot);
}

l_sinline void luaJ_initsideexit (const Proto *p, const LuaLoopSite *site,
                                    StkId base, unsigned offset) {
#if LUA_PORTABLE_CALLBACKS
  if (site->init_masks != 0) {
    const uint32_t *masks = luaJ_initmasks(site);
    uint32_t present = masks[0] | masks[offset + 1];
    luaJ_clearnils(base, luaJ_registermask(p->maxstacksize) & ~present);
  }
#else
  UNUSED(p); UNUSED(site); UNUSED(base); UNUSED(offset);
#endif
}

LUAI_FUNC void luaJ_lower (lua_State *L, Proto *p);
LUAI_FUNC void luaJ_freeloops (lua_State *L, Proto *p, int retire);
LUAI_FUNC LuaLoopSite *luaJ_loopat (const Proto *p, int pc);
LUAI_FUNC uintptr_t luaJ_prepare (lua_State *L, Proto *p, LuaLoopSite *site);
LUAI_FUNC int luaV_loopnewtable (LuaLoopFrame *frame, unsigned offset);
LUAI_FUNC int luaV_trylooprecord (LuaLoopFrame *, const LuaRecordSite *, unsigned);
LUAI_FUNC int luaD_loopbinding (LuaLoopFrame *frame, Table *table, TString *key,
                                 TValue *dst, int method);
LUAI_FUNC int luaD_loopstorage (LuaLoopFrame *frame);
LUAI_FUNC int luaD_loopfieldmethod (LuaLoopFrame *frame, const TValue *object,
                                     const TValue *key, unsigned offset);
#if !defined(HARDSTACKTESTS)
LUAI_FUNC unsigned luaJ_countloop (LuaLoopFrame *frame);
LUAI_FUNC const Instruction *luaJ_countnumeric (lua_State *L, const Proto *p,
    StkId base, const Instruction *body, unsigned words);
LUAI_FUNC void luaJ_lowersequences (Proto *p);
LUAI_FUNC unsigned luaJ_runsequence (lua_State *L, CallInfo *ci,
                                     const Instruction *entry, int mask);
/* Offsets 0..3 name the next instruction. A completed tail read has
** already returned to the caller. */
enum { LUA_FIELD_RETURN = 4 };
LUAI_FUNC unsigned luaD_fieldsequence (lua_State *L, CallInfo *ci,
                                     const Instruction *entry, int mask);
LUAI_FUNC int luaD_countedcall (LuaLoopFrame *frame, StkId func, unsigned offset);
LUAI_FUNC void luaD_finishloopstack (LuaLoopFrame *frame, unsigned resume);
LUAI_FUNC int luaD_tryloopcall (LuaLoopFrame *frame, StkId function,
                               unsigned offset);
LUAI_FUNC int luaD_tryloopresults (LuaLoopFrame *frame, StkId function,
                                  unsigned offset);
LUAI_FUNC int luaD_tryloopopen (LuaLoopFrame *frame, StkId function,
                                unsigned offset);
LUAI_FUNC int luaD_tryloopvalue (LuaLoopFrame *frame, StkId function,
                                  unsigned offset);
LUAI_FUNC int luaD_tryloopactivation (LuaLoopFrame *frame, StkId function,
                                      unsigned offset);

/* Select the activation helper only at a possible constructor/consumer
** site. The live call targets and the intervening effects are checked
** when the helper actually runs. */
l_sinline int luaJ_activationconsumer (const Proto *p, const Instruction *at) {
  const Instruction *end = p->code + p->sizecode;
  unsigned slot = GETARG_A(*at);
  if (slot == 0) return 0;
  for (const Instruction *pc = at + 1;
       pc < end && pc - at <= LUA_NATIVE_CALL_WORDS; ++pc) {
    OpCode op = GET_OPCODE(*pc);
    if (op == OP_CALL)
      return cast_uint(GETARG_A(*pc)) == slot - 1 &&
             GETARG_B(*pc) >= 2 && GETARG_C(*pc) >= 3;
    if (op == OP_TAILCALL || op == OP_RETURN || op == OP_RETURN0 ||
        op == OP_RETURN1) return 0;
  }
  return 0;
}

l_sinline uintptr_t luaJ_calltarget (const Proto *p, const Instruction *at,
                                     unsigned flags, unsigned inputs, unsigned results) {
  if (inputs == 0 && (results == 1 || results == 2))
    return cast(uintptr_t, luaD_tryloopopen);
  if (inputs != 0 && results == 1) return cast(uintptr_t, luaD_tryloopcall);
#if !defined(HARDSTACKTESTS)
  if (inputs == 2 && results == 2 && luaJ_activationconsumer(p,at))
    return cast(uintptr_t, luaD_tryloopactivation);
#else
  UNUSED(p);
  UNUSED(at);
#endif
  /* Keep loops with table access on one result helper. Their working
  ** set already includes layout checks and storage admission. */
  if ((flags & LUA_LOOP_STACK_ONLY) && inputs != 0 && inputs <= 3 && results == 2)
    return cast(uintptr_t, luaD_tryloopvalue);
  return cast(uintptr_t, luaD_tryloopresults);
}
#endif
LUAI_FUNC int luaJ_integertrace (const Proto *p, int start, int end);
#if defined(__APPLE__) && LUA_ARM_JIT
#ifndef LUA_DARWIN_JIT_SLOTS
#define LUA_DARWIN_JIT_SLOTS 128
#endif
_Static_assert(LUA_DARWIN_JIT_SLOTS >= 0 && LUA_DARWIN_JIT_SLOTS <= 128,
               "Darwin JIT slot capacity must be between 0 and 128");
LUAI_FUNC uintptr_t luaJ_publishcode (const Proto *, LuaLoopSite *);
LUAI_FUNC void luaJ_releasecode (void *);
#endif
LUAI_FUNC int luaJ_emit (const Proto *p, const LuaLoopSite *site,
                        unsigned char *code, size_t capacity);
LUAI_FUNC int luaJ_emitcall (const Proto *p, unsigned char *code,
                            size_t capacity);
l_sinline int luaJ_emitcode (const Proto *p, const LuaLoopSite *site,
                            unsigned char *code, size_t codesize) {
  if (site == p->nativecall || site->flags == LUA_CALL_RECURSIVE)
    return luaJ_emitcall(p, code, codesize);
  return luaJ_emit(p, site, code, codesize);
}

LUAI_FUNC uint32_t luaJ_portableincrements (const Proto *p);
LUAI_FUNC unsigned luaJ_portablecall (lua_State *L, StkId base, LClosure *closure);
#if LUA_ARM_VARIANTS
LUAI_FUNC unsigned luaJ_portablecall_ordered (lua_State *L, StkId base, LClosure *closure);
#endif

#endif
