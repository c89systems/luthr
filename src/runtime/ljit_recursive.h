/* Nonparking operations for stackless self calls. See lua.h. */

#include "lworld.h"

/* Each GETUPVAL must observe the live cell, even for the self reference. */
static int selfcapture (lua_State *L, LuaRecursiveFrame *frame, TValue *dst,
                        unsigned index) {
  return readcapture(L, frame->closure, dst, index);
}

/* Reserve space without publishing a partial frame. All helpers in this
** body are nonparking. A miss leaves the original CALL for the VM. */
static int pushself (lua_State *L, StkId func, LuaRecursiveFrame *frame,
                     unsigned continuation) {
  CallInfo *child = frame->cursor->next;
  if (!ttisLclosure(s2v(func)) || clLvalue(s2v(func)) != frame->closure ||
      child == NULL || L->stack_last.p - func <= frame->reserve ||
      gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L))
    return 0;
  child->u.continuation = continuation;
  frame->cursor = child;
  return 1;
}

static unsigned popself (lua_State *L, StkId base, LuaRecursiveFrame *frame,
                         StkId result) {
  CallInfo *child = frame->cursor;
  if (child == L->ci || gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L))
    return 0;
  setobjs2s(L, base - 1, result);
  frame->cursor = child->previous;
  return child->u.continuation;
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
