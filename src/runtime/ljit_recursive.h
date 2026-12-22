/* Nonparking operations for stackless self calls. See lua.h. */

#include "lworld.h"

_Static_assert(sizeof(unsigned) == 4 && LUA_CELL_WRITING == 1,
               "word-sized continuations and low-bit writer guard");

/* A bound batch owns both its private page and its layout root until
** the next safepoint. With no recycled slots the remaining limit fits
** in the virgin suffix. Leave the last slot to luaH_tryemptyrecord so
** only the helper can charge the batch and request a nursery poll.
** Both emitters mirror luaMP_taketaskslot and luaC_inittasktable. */
#define batchoffset(field) offsetof(LuaRecursiveFrame, batch.field)
#define RECORD_FIRST (LUA_ALLOC_PAGE_HEADER + sizeof(LuaAllocBlock))
#define RECORD_YOUNG (sizeof(LuaTaskPageBits) - offsetof(LuaTaskPageBits, young))

static unsigned recordstride (LuaRecordShape keys) {
  size_t size = sizeof(Table) + luaH_recordcount(keys) * sizeof(Value);
  _Static_assert(LUA_TABLE_FIRST_BYTES % sizeof(Value) != 0 &&
                 sizeof(Table) + LUA_RECORD_MAX_FIELDS * sizeof(Value) <= LUA_ALLOC_MAX,
                 "inline records always use a regular size class");
  return cast_uint(sizeof(LuaAllocBlock) + luaMP_binbytes(luaMP_sizeclass(size)));
}

static unsigned recordheader (LuaRecordShape keys) {
  unsigned bytes = cast_uint(luaH_recordcount(keys) * sizeof(Value));
  _Static_assert(offsetof(Table, marked) == offsetof(Table, tt) + 1 &&
                 offsetof(Table, flags) == offsetof(Table, tt) + 2 &&
                 offsetof(Table, inline_bytes) == offsetof(Table, tt) + 3 &&
                 LUA_RECORD_MAX_FIELDS * sizeof(Value) < LUA_TABLE_LARGE_INLINE,
                 "little-endian table header with zero constructor flags");
  return LUA_VTABLE | (LUA_TASK_PAGE_MARK << 8) | (bytes << 24);
}

/* Relative to the parent's base. Leave room for the incoming arguments
** and the complete child frame, even on a side exit into the interpreter. */
static unsigned childbytes (const Proto *p, unsigned a) {
  return slot(a + 1 + p->numparams + p->maxstacksize);
}

/* Only a CALL in this body can have pushed a child. Collect its real
** resume labels while lowering. The last label needs no comparison and
** a single call site needs no dispatch load at all. */
typedef struct SelfCalls {
  unsigned count, entry, resume;
  lu_byte pc[LUA_NATIVE_CALL_WORDS];
} SelfCalls;

/* A self call or return checks the budget before consuming its own tick.
** Reserve that tick and the longest path up to the next such check. The
** shared return stub must cover every possible continuation. The verifier
** admits only forward branches, so one reverse pass suffices. */
static JIT_ANALYSIS void selfbudgets (const Proto *p, SelfCalls *calls) {
  unsigned cost[LUA_NATIVE_CALL_WORDS + 1] = {0};
  int pc;
  for (pc = p->sizecode - 1; pc >= 0; --pc) {
    Instruction ins = p->code[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned next = cost[pc + 1];
    if (op == OP_CALL) {
      if (next > calls->resume) calls->resume = next;
      continue;
    }
    if (op == OP_RETURN1 || op == OP_RETURN0) continue;
    if (testTMode(op)) {
      unsigned taken = cost[pc + 2 + GETARG_sJ(p->code[pc + 1])];
      next = cost[pc + 2];
      if (taken > next) next = taken;
    }
    else if (op == OP_JMP) next = cost[pc + 1 + GETARG_sJ(ins)];
    else if (op == OP_LFALSESKIP) next = cost[pc + 2];
    else if (op == OP_EXTRAARG || testMMMode(op)) {
      cost[pc] = next;  /* consumed by its predecessor without a tick */
      continue;
    }
    cost[pc] = next + 1;
  }
  calls->entry = cost[0] + 1;
  calls->resume++;
}

/* A native read missed its private layout guard. Remember only the slot,
** never the tag or payload. No hint outlives the nonparking activation. */
static int recordmiss (LuaRecursiveFrame *frame, TValue *dst,
                       const TValue *receiver, unsigned k) {
  lua_State *L = frame->thread;
  Table *table;
  if (!ttistable(receiver)) return 0;
  table = hvalue(receiver);
  if (luaA_localtable(L, table)) {
    Node *layout = table->node;
    LuaRecordShape keys = luaH_recordshape(layout);
    unsigned index;
    lu_byte tag;
    if (!keys) goto general;
    index = luaH_recordindex(keys, tsvalue(frame->closure->p->k + k));
    if (index >= luaH_recordcount(keys))
      return !luaV_needsindex(luaH_privatevalue(L, table, dst, LUA_VABSTKEY));
    frame->layout[k] = layout;
    frame->index[k] = cast_byte(index);
    tag = luaH_recordtag(table->arraydata, index);
    luaH_recordlocalvalue(luaH_inlinerecordvalues(table) + index, tag, dst);
    return !luaV_needsindex(luaH_privatevalue(L, table, dst, tag));
  }
 general:
  return getfield(L, dst, receiver, frame->closure->p->k + k);
}

/* The prototype keeps this interned key alive. Pack its predicted slot
** into the alignment bits so even A32 can pass the whole store in four
** registers. The live table must still confirm the key at that slot. */
enum { RECORD_SLOT_MASK = LUA_RECORD_MAX_FIELDS - 1 };
_Static_assert(LUA_RECORD_MAX_FIELDS == 4 && _Alignof(TString) >= 4,
               "two low bits available in a record name");

static uintptr_t recordoperand (const Proto *p, int pc) {
  unsigned field = cast_uint(luaV_recordfield(p, pc));
  TString *key = tsvalue(p->k + GETARG_B(p->code[pc]));
  lua_assert(field <= RECORD_SLOT_MASK);
  return cast(uintptr_t, key) | field;
}

static int storelocalfield (LuaRecursiveFrame *frame, TValue *receiver,
                            uintptr_t operand, TValue *value) {
  lua_State *L = frame->thread;
  TString *key = cast(TString *, operand & ~cast(uintptr_t, RECORD_SLOT_MASK));
  /* A general barrier may publish the task heap. */
  if (frame->batch.page) luaC_endtablebatch(L, &frame->batch);
  if (!ttistable(receiver)) return 0;
  return luaH_trysetrecord(L, hvalue(receiver), key, operand & RECORD_SLOT_MASK,
                           value);
}

typedef struct RegisterFacts {
  int origin;  /* unique defining instruction or -1 */
  int table;  /* a prior successful read or constructor proves the tag */
} RegisterFacts;

/* Find a single definition that must execute on every path to use.
** Branches past the use cannot reach it again in a forward-only body.
** A self call clobbers all registers above its function slot. Forget
** even lower tag proofs at a call: its continuation can be entered
** from an interpreted caller that used a metamethod. */
static JIT_ANALYSIS RegisterFacts registerfacts (const Proto *p, int use,
                                                int reg) {
  RegisterFacts facts = {-1, 0};
  int skip = 0, pc;
  for (pc = 0; pc < use; pc++) {
    Instruction i = p->code[pc];
    OpCode op = GET_OPCODE(i);
    if (op == OP_JMP || op == OP_LFALSESKIP) {
      int target = op == OP_JMP ? pc + 1 + GETARG_sJ(i) : pc + 2;
      if (target <= use && target > skip) skip = target;
    }
    if (op == OP_CALL) facts.table = 0;
    if (op == OP_GETFIELD && GETARG_B(i) == reg && pc >= skip)
      facts.table = 1;
    if (testAMode(op)) {
      int a = GETARG_A(i);
      if (a == reg) {
        facts.origin = pc >= skip ? pc : -1;
        facts.table = pc >= skip && op == OP_NEWTABLE;
      }
      else if (a < reg && (op == OP_CALL ||
               (op == OP_LOADNIL && a + GETARG_B(i) >= reg))) {
        facts.origin = -1;
        facts.table = 0;
      }
    }
  }
  return facts;
}

/* Keep an arithmetic result in a machine register while the next
** operation rewrites that same slot with an integer constant operand.
** Only the first operation can fail a guard. Both numeric paths keep
** their type, and no jump may enter after the guards. The call budget
** already covers every step, excluding the skipped metamethod words. */
static JIT_ANALYSIS unsigned arithcount (const Proto *p, unsigned pc) {
  unsigned count = 1;
  int reg = GETARG_A(p->code[pc]);
  while (pc + 2 < cast_uint(p->sizecode)) {
    Instruction ins = p->code[pc + 2];
    OpCode op = GET_OPCODE(ins);
    if (op != OP_ADDI && !((op == OP_ADDK || op == OP_SUBK || op == OP_MULK) &&
                           ttisinteger(&p->k[GETARG_C(ins)]))) break;
    if (GETARG_A(ins) != reg || GETARG_B(ins) != reg ||
        registerfacts(p, cast_int(pc + 2), reg).origin != cast_int(pc)) break;
    pc += 2;
    ++count;
  }
  return count;
}

typedef enum RecordSource {
  RECORD_DYNAMIC, RECORD_NUMBER, RECORD_LINK
} RecordSource;

/* Numeric operations exit before invoking a metamethod. A constructor
** never resumes midway through its native body, so the register still
** holds a number on every native path from that definition to the store.
** Only RETURN1 can resume a compiled caller, and every native call
** checks closure identity. Require a local constructor at every such
** return. In particular a parameter or a captured table is insufficient. */
static JIT_ANALYSIS RecordSource recordsource (const Proto *p, int store) {
  int pc, returned = 0;
  int source = registerfacts(p, store, GETARG_C(p->code[store])).origin;
  if (source < 0) return RECORD_DYNAMIC;
  switch (GET_OPCODE(p->code[source])) {
    case OP_ADD: case OP_ADDI: case OP_ADDK: case OP_SUBK: case OP_MULK:
    case OP_LOADI: case OP_LOADF:
      return RECORD_NUMBER;
    case OP_NEWTABLE: return RECORD_LINK;
    case OP_CALL: break;
    default: return RECORD_DYNAMIC;
  }
  for (pc = 0; pc < p->sizecode; ++pc) {
    if (GET_OPCODE(p->code[pc]) == OP_RETURN1) {
      int origin = registerfacts(p, pc, GETARG_A(p->code[pc])).origin;
      if (origin < 0 || GET_OPCODE(p->code[origin]) != OP_NEWTABLE)
        return RECORD_DYNAMIC;
      returned = 1;
    }
  }
  return returned ? RECORD_LINK : RECORD_DYNAMIC;
}

static JIT_ANALYSIS int freshrecord (const Proto *p, int store) {
  Instruction ins = p->code[store];
  int origin = registerfacts(p, store, GETARG_A(ins)).origin;
  if (origin >= 0 && GET_OPCODE(p->code[origin]) == OP_NEWTABLE) {
    LuaRecordShape keys = luaF_recordsite(p, origin)->keys;
    unsigned slot = cast_uint(luaV_recordfield(p, store));
    return slot < luaH_recordcount(keys) &&
           luaH_recordname(keys, slot) == tsvalue(p->k + GETARG_B(ins));
  }
  return 0;
}

/* Within a nonparking activation a newly allocated receiver cannot age,
** gain a metatable or change layout. A young task-to-task edge needs the
** outgoing-edge bit, but no remembered set entry. A scan or a failed
** attempt to retain an external root requires the full barrier. */
static int initlocalfield (LuaRecursiveFrame *frame, TValue *receiver,
                           uintptr_t operand, TValue *value) {
  lua_State *L = frame->thread;
  Table *table = hvalue(receiver);
  unsigned slot = operand & RECORD_SLOT_MASK;
  lua_assert(luaA_localtable(L, table) && !table->metatable);
  lua_assert(luaH_recordname(luaH_recordshape(table->node), slot) ==
             cast(TString *, operand & ~cast(uintptr_t, RECORD_SLOT_MASK)));
  if (luaC_tracing(L) || ttisnil(value) ||
      (iscollectable(value) && !luaC_tryyounglink(L, table, value)))
    return storelocalfield(frame, receiver, operand, value);
  luaO_storevalue(luaH_inlinerecordvalues(table) + slot, val_(value));
  luaH_setrecordtag(&table->arraydata, slot, rawtt(value));
  return 1;
}

/* A bound batch proves that these constructors ran on a task with
** no nursery scan. A publishing barrier closes the batch and a sealed
** nursery cannot bind another page before the VM regains control. */
typedef struct RecordStore {
  uintptr_t operand, helper;
  unsigned field;  /* inline slot, or NO_REG */
  RecordSource source;
} RecordStore;

static RecordStore recordstore (const Proto *p, int pc) {
  RecordStore store = {recordoperand(p, pc), cast(uintptr_t, storelocalfield),
                       NO_REG, RECORD_DYNAMIC};
  if (freshrecord(p, pc)) {
    store.helper = cast(uintptr_t, initlocalfield);
    if (!TESTARG_k(p->code[pc])) {
      store.field = store.operand & RECORD_SLOT_MASK;
      store.source = recordsource(p, pc);
    }
  }
  return store;
}
