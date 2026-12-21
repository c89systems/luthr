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
  unsigned count;
  lu_byte pc[LUA_NATIVE_CALL_WORDS];
} SelfCalls;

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

/* Only forward branches can reach a store. A constructor is sufficient
** when no earlier branch can skip it and no later instruction can replace
** its register. A self call uses every slot above its function slot. */
static int freshrecord (const Proto *p, int store) {
  Instruction ins = p->code[store];
  int reg = GETARG_A(ins), origin = -1, skip = 0, pc;
  for (pc = 0; pc < store; pc++) {
    Instruction i = p->code[pc];
    OpCode op = GET_OPCODE(i);
    if (op == OP_JMP || op == OP_LFALSESKIP) {
      int target = op == OP_JMP ? pc + 1 + GETARG_sJ(i) : pc + 2;
      if (target > skip) skip = target;
    }
    if (testAMode(op)) {
      int a = GETARG_A(i);
      if (a == reg)
        origin = op == OP_NEWTABLE && pc >= skip ? pc : -1;
      else if (a < reg && (op == OP_CALL ||
               (op == OP_LOADNIL && a + GETARG_B(i) >= reg)))
        origin = -1;
    }
  }
  if (origin >= 0) {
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

/* Only register sources need a dynamic number guard. Constant operands
** and stores without a dominating constructor use the helper directly. */
typedef struct RecordStore {
  uintptr_t operand, helper;
  unsigned number;  /* inline slot, or NO_REG */
} RecordStore;

static RecordStore recordstore (const Proto *p, int pc) {
  RecordStore store = {recordoperand(p, pc), cast(uintptr_t, storelocalfield),
                       NO_REG};
  if (freshrecord(p, pc)) {
    store.helper = cast(uintptr_t, initlocalfield);
    if (!TESTARG_k(p->code[pc])) store.number = store.operand & RECORD_SLOT_MASK;
  }
  return store;
}
