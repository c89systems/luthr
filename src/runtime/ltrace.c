/*
** Execution-owned root publication for concurrent tracing.
** See Copyright Notice in lua.h
*/
#define ltrace_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "lfunc.h"
#include "ldo.h"
#include "lgc.h"
#include "ltablestorage.h"
#include "lmem.h"
#include "lstate.h"
#include "ltable.h"
#include "lopcodes.h"
#include "lscheduler.h"

LuaGCFrame *luaC_gcframe (void) {
  return *luaX_gcslot(luaE_getnativestackcontext());
}

int luaC_ingc (lua_State *L) {
  LuaGCFrame *frame;
  for (frame = *luaX_gcslot(luaX_context(L));
       frame != NULL; frame = frame->previous)
    if (frame->global == G(L)) return 1;
  return 0;
}

void luaC_entergc (lua_State *L, LuaGCFrame *frame) {
  LuaGCFrame **slot = luaX_gcslot(luaE_getnativestackcontext());
  frame->previous = *slot;
  frame->global = G(L);
  frame->reclaimer = frame->previous != NULL &&
      frame->previous->global == G(L) ? frame->previous->reclaimer : L;
  frame->retired = frame->retired_tail = NULL;
  frame->retired_bytes = 0;
  frame->batch = 0;
  L->native_depth++;
  *slot = frame;
}

void luaC_leavegc (lua_State *L, LuaGCFrame *frame) {
  LuaGCFrame **slot = luaX_gcslot(luaE_getnativestackcontext());
  lua_assert(*slot == frame && L->native_depth != 0);
  lua_assert(frame->retired == NULL && frame->retired_bytes == 0 && !frame->batch);
  *slot = frame->previous;
  L->native_depth--;
}

l_sinline void traceviewarray (lua_State *L, const Value *array,
                                unsigned first, unsigned end) {
  unsigned i;
  for (i = first; i < end; i++) {
    if (*arraytag(array, i) & BIT_ISCOLLECTABLE)
      luaC_traceobject(L, arrayval(array, i)->gc);
  }
}

void luaC_traceview (lua_State *L, const Table *view) {
  unsigned p, parts;
  LuaRecordShape keys;
  if (!luaC_tracing(L)) return;
  keys = luaH_recordshape(view->node);
  if (keys != 0) {
    uintptr_t tags = luaH_recordtags(view->arraydata);
    luaC_traceobject(L, luaH_recordobject(keys));
    for (p = 0; p < luaH_recordcount(keys); p++) {
      lu_byte tag = luaH_recordtag(tags, p);
      if (tag == LUA_RECORD_WIDE || (tag & BIT_ISCOLLECTABLE)) {
        TValue value = {0};
        if (luaH_ownedrecordvalue(view, view->arraydata, p, tag, &value) &
            BIT_ISCOLLECTABLE)
          luaC_traceobject(L, gcvalue(&value));
      }
    }
    return;
  }
  if (view->asize < LUA_ARRAY_CARD_MIN)
    traceviewarray(L, luaH_array(view), 0, view->asize);
  else {
    const uint64_t *cards = luaH_arraycards(view);
    unsigned first;
    lu_mem claims = 0;
    for (first = 0; first < view->asize; first += LUA_ARRAY_CARD_SLOTS) {
      unsigned end = first + LUA_ARRAY_CARD_SLOTS;
      uint64_t stamp = __atomic_load_n(&cards[first / LUA_ARRAY_CARD_SLOTS],
                                        __ATOMIC_ACQUIRE);
      if (stamp == LUA_ARRAY_CARD_SCALAR) continue;
      if (end > view->asize) end = view->asize;
      if (luaH_cardhasrun(stamp)) {
        unsigned start = first + luaH_cardrunstart(stamp);
        unsigned count = luaH_cardruncount(stamp);
        if (start + count <= end && *getArrTag(view, start) == ctb(LUA_VTABLE) &&
            luaC_preserverowrun(L, getArrVal(view, start)->gc, count, &claims)) {
          traceviewarray(L, luaH_array(view), first, start);
          traceviewarray(L, luaH_array(view), start + count, end);
          continue;
        }
      }
      traceviewarray(L, luaH_array(view), first, end);
    }
    if (claims != 0) luaC_publishleafmarks(L, claims);
  }
  if (view->node == NULL) return;
  parts = luaH_hashparts(view);
  for (p = 0; p < parts; ++p) {
    Node *nodes = luaH_hashnodes(view, p), *end = nodes + luaH_nodesize(nodes);
    if (p != 0) {
      unsigned block;
      Value *array;
      LuaIntHash *root = luaH_partintegers(view, p);
      unsigned index, count = luaH_intleafcount(root);
      for (index = 0; index < count; ++index) {
        LuaIntHash *hash = luaH_intscanleaf(root, index);
        const TValue *values = luaH_intvalues(hash);
        unsigned i;
        if (values == NULL) continue;
        for (i = 0; i < hash->size; ++i) luaC_tracevalue(L, &values[i]);
      }
      for (block = 0; (array = luaH_nextarrayblock(view, p, &block)) != NULL;)
        traceviewarray(L, array, 0, luaH_arraycapacity(array));
    }
    for (; nodes < end; ++nodes) {
      if (!isempty(gval(nodes))) {
        if (keyiscollectable(nodes)) luaC_traceobject(L, gckey(nodes));
        luaC_tracevalue(L, gval(nodes));
      }
    }
  }
}

/* The caller owns the builder's stack gate, or the prototype is frozen.
** This publishes referents, not shared mark-list mutations. */
luaAT_entry(, void, luaC_snapshotproto,
            (lua_State *L, Proto *proto), (L, proto)) {
  uint64_t epoch = luaC_traceepoch(G(L));
  int i;
  if (__atomic_load_n(&proto->trace_snapshot, __ATOMIC_ACQUIRE) == epoch)
    return;
  if (proto->source != NULL) luaC_traceobject(L, obj2gco(proto->source));
  for (i = 0; i < proto->sizerecords; i++)
    if (proto->records[i].keys != 0)
      luaC_traceobject(L, luaH_recordobject(proto->records[i].keys));
  for (i = 0; i < proto->sizek; i++) luaC_tracevalue(L, &proto->k[i]);
  for (i = 0; i < proto->sizeupvalues; i++)
    if (proto->upvalues[i].name != NULL)
      luaC_traceobject(L, obj2gco(proto->upvalues[i].name));
  for (i = 0; i < proto->sizep; i++)
    if (proto->p[i] != NULL) luaC_traceobject(L, obj2gco(proto->p[i]));
  for (i = 0; i < proto->sizelocvars; i++)
    if (proto->locvars[i].varname != NULL)
      luaC_traceobject(L, obj2gco(proto->locvars[i].varname));
  proto->trace_bytes = luaF_protosize(proto);
  __atomic_store_n(&proto->trace_snapshot, epoch, __ATOMIC_RELEASE);
}

/* An unpublished buffer belongs to its coroutine. Once queued, the trace
** retains it even if the coroutine replaces or drops the directory. Older
** and newborn buffers still have new payload to trace when already marked. */
static void __attribute__((noinline))
publishtaskroots (lua_State *L, lua_State *thread, uint64_t epoch) {
  global_State *g = G(L);
  LuaRootSnapshot *snapshot = cast(LuaRootSnapshot *, *luaC_taskrootallocation(thread));
  unsigned state;
  lu_byte marked;
  if (snapshot->epoch == epoch) return;
  state = luaC_markstate(g);
  lua_assert(state & LUA_MARK_ACTIVE);
  marked = getmarked(snapshot);
  lua_assert(!testbit(marked, QUEUEDBIT));
  snapshot->marked_bytes = luaC_unmarked(state, marked)
    ? luaC_rootsnapshotbytes(snapshot->capacity) : 0;
  snapshot->count = thread->task_root_count;
  lua_assert(snapshot->count <= snapshot->capacity);
  memcpy(snapshot + 1, thread->task_roots, snapshot->count * sizeof(uintptr_t));
  snapshot->next_root = 0;
  snapshot->epoch = epoch;
  setmarked(snapshot, cast_byte(luaC_stamp(state, marked) | bitmask(QUEUEDBIT)));
  luaC_publishbarrier(L, obj2gco(snapshot), 0);
}

/* Shared captures are traced through their cells. Only the instruction
** in flight needs its register shadows. The descending scan starts below
** the live top, so open operand ranges need no additional upper bound.
** A C frame can borrow any caller slot in its live range. */
static int shadowroot (CallInfo **frame, StkId slot) {
  CallInfo *ci = *frame;
  while (ci != NULL && slot < ci->func.p) ci = ci->previous;
  *frame = ci;
  if (ci == NULL || !isLua(ci) || slot == ci->func.p) return 1;
  return ci->u.l.rootpc != NULL &&
         luaP_shadowroot(ci->u.l.rootpc, cast_int(slot - (ci->func.p + 1)));
}

/* The thread's execution owns all stack/native-root descriptors. No mutable
** referent is inspected here: capture cells and objects are separate work.
** The epoch publication makes both the snapshot and its barrier queues visible
** before a scanner can finish this root. Stacks stay black with the hybrid
** heap barrier; they do not need a second, globally paused traversal. */
unsigned luaC_snapshot (lua_State *L, lua_State *thread) {
  uint64_t epoch = luaC_traceepoch(G(L));
  StkId slot;
  LuaNativeRoot *root;
  LuaSharingRoots *sharing;
  UpVal *upvalue;
  Proto *proto;
  if (__atomic_load_n(&thread->trace_snapshot, __ATOMIC_ACQUIRE) == epoch)
    return 0;
  luaC_traceobject(L, obj2gco(thread));
  if (l_unlikely(thread->task_root_capacity > LUA_TASK_DIRECT_ROOTS))
    publishtaskroots(L, thread, epoch);
  else if (luaC_hastaskheap(thread)) {
    unsigned i;
    for (i = 0; i < thread->task_root_count; i++)
      luaC_traceobject(L, luaC_taskrootat(thread, i));
  }
  if (thread->stack.p != NULL) {
    /* Open private bindings live on the stack. For shared bindings, a
    ** register shadow is a root only while an operation can still use it.
    ** Stack slots, open bindings, and the frame search descend together. */
    CallInfo *frame = thread->ci;
    upvalue = thread->openupval;
    for (slot = thread->top.p; slot > thread->stack.p;) {
      ptrdiff_t level = savestack(thread, --slot);
      while (upvalue != NULL && upvalue->level > level)
        upvalue = upvalue->open.next;
      if (upvalue == NULL || upvalue->level != level ||
          luaF_localupval(thread, upvalue) ||
          shadowroot(&frame, slot))
        luaC_tracevalue(L, s2v(slot));
    }
  }
  for (root = thread->native_roots; root != NULL; root = root->previous) {
    luaC_tracevalue(L, &root->value);
    if (root->table_view != NULL) luaC_traceview(L, root->table_view);
  }
  /* A weak edge can disappear while a promoter waits for object ownership.
  ** Shading once only covers the current cohort. Keep the whole private work
  ** list rooted in every later epoch while its gate owner remains parked.
  ** The header links are traced as ordinary edges, keeping root work bounded. */
  for (sharing = thread->sharing_roots; sharing != NULL;
       sharing = sharing->previous) {
    if (sharing->current != NULL) luaC_traceobject(L, sharing->current);
    if (sharing->pending != NULL) luaC_traceobject(L, sharing->pending);
  }
  for (upvalue = thread->openupval; upvalue != NULL; upvalue = upvalue->open.next) {
    lua_assert(!luaF_localupval(thread, upvalue) || uplevel(upvalue) < thread->top.p);
    luaC_traceobject(L, obj2gco(upvalue));
  }
  for (proto = thread->building_protos; proto != NULL; proto = proto->build_next) {
    luaC_traceobject(L, obj2gco(proto));
    luaC_snapshotproto(L, proto);
  }
  if (thread->stack.p != NULL) {
    /* Obsolete slots must not retain dangling payloads after this cycle.
    ** Registers live across a safepoint were published through top first. */
    for (slot = thread->top.p; slot < thread->stack_last.p + EXTRA_STACK; slot++)
      setnilvalue2s(slot);
  }
  else thread->trace_trimmed = epoch;  /* no value stack to trim */
  thread->trace_bytes = luaE_threadsize(thread);
  __atomic_store_n(&thread->trace_snapshot, epoch, __ATOMIC_SEQ_CST);
  if (luaC_waitingstacks(G(L)))
    luaC_readystack(G(L), cast(uintptr_t, thread));
  return 1;
}

unsigned luaC_checksnapshot (lua_State *L) {
  if (luaC_scanready(G(L))) {
    /* Paired operations own two gates but share the first participation word.
    ** An allocation wait on either stack must publish both root sets. */
    unsigned peer = L->stack_peer != NULL ? luaC_snapshot(L, L->stack_peer) : 0;
    return peer + luaC_snapshot(L, L);
  }
  return 0;
}

int luaC_snapshotparked (lua_State *L, lua_State *thread) {
  LuaWorld *world = &G(L)->world;
  int parked;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  parked = __atomic_load_n(&thread->root_waiting, __ATOMIC_RELAXED) != 0;
  if (parked) luaC_snapshot(L, thread);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  return parked;
}

void luaC_trimstack (lua_State *L) {
  if (L->trace_trimmed != L->trace_snapshot && L->world_depth == 0 &&
      L->object_scopes == NULL && !L->reclaiming && luaW_scope(L).heap == 0) {
    L->trace_trimmed = L->trace_snapshot;
    if (!luaD_cantrimstack(L)) return;
    L->reclaiming = 1;
    luaD_shrinkstack(L, L);
    luaM_flushdebt(L);
    L->reclaiming = 0;
  }
}

lu_mem luaC_tracebatch (lua_State *L, unsigned limit) {
  global_State *g = G(L);
  LuaTraceWork work = {0};
  unsigned previous;
  int notify;
  if (!luaC_scanready(g) || limit == 0) return 0;
  if (limit > LUA_TRACE_BATCH) limit = LUA_TRACE_BATCH;
  luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
  previous = __atomic_load_n(&g->trace_workers, __ATOMIC_RELAXED);
  luaC_claimtrace(L, &work, limit);
  notify = !previous && luaC_workerready(g);
  if (work.count == 0) luaP_work(G(L), work.scanned);
  luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
  if (notify) luaSC_notifygc(g);
  if (work.count == 0) return work.scanned;
  luaHS_scanbegin(L);
  luaC_scantrace(L, &work, limit);
  luaHS_scanend(L);
  luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
  previous = __atomic_load_n(&g->trace_workers, __ATOMIC_RELAXED);
  luaC_publishtrace(L, &work);
  notify = !previous && luaC_workerready(g);
  luaP_work(G(L), cast(lu_mem, work.marked) + work.scanned);
  /* Even an empty last batch lets an assist advance the phase. */
  if (luaC_markready(g) || __atomic_load_n(&g->trace_busy, __ATOMIC_RELAXED) == 0)
    luaQ_wake(&g->trace_changed, &g->trace_waiters);
  luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
  if (notify) luaSC_notifygc(g);
  return cast(lu_mem, work.marked) + work.scanned;
}

static int weakdead (lua_State *L, GCObject *object) {
  if (object == NULL) return 0;
  if (novariant(object->tt) == LUA_TSTRING) {
    /* Lua strings behave as values in weak tables, including external ones. */
    luaC_traceobject(L, object);
    return 0;
  }
  return iswhite(G(L), object);
}

/* Weak reads first resolve the same decision as the collector, while holding
** the table's ownership. This prevents promoting an entry which a concurrent
** clearer has already classified as absent. Resolve each cutoff only once:
** every later insertion shades both referents before publishing its entry. */
void luaC_prepareweak (lua_State *L, Table *table) {
  unsigned cutoff = __atomic_load_n(&G(L)->trace_weakcutoff, __ATOMIC_ACQUIRE);
  unsigned pending, i, p, parts;
  uint64_t state;
  LuaRecordShape keys;
  if (cutoff == 0) return;
  state = luaC_tablestate(table);
  if (!luaC_weakvalid(G(L), state)) return;
  /* Tables discovered through finalization have not participated in the first
  ** weak-value decision. Their values must wait for resurrection's strong
  ** closure, which precedes the later key/value cutoff. */
  if (cutoff == 1 && (state & LUA_WEAK_VALUES_LATE)) return;
  pending = (cutoff & luaC_weakmode(state)) &
            ~cast_uint(state >> LUA_WEAK_CLEARED_SHIFT);
  if (pending == 0) return;
  keys = luaH_recordshape(table->node);
  if (keys != 0) {
    /* The descriptor owns interned names and has no weak key edges. */
    LuaRecordStorage *backing = luaH_recordbacking(table->arraydata);
    uintptr_t *tags = backing != NULL ? &backing->tags : &table->arraydata;
    if (pending & 1) {
      for (i = 0; i < luaH_recordcount(keys); i++) {
        lu_byte tag = luaH_recordtag(*tags, i);
        if (tag == LUA_RECORD_WIDE || (tag & BIT_ISCOLLECTABLE)) {
          TValue value = {0};
          lu_byte found = luaH_ownedrecordvalue(table, table->arraydata, i,
                                                  tag, &value);
          if ((found & BIT_ISCOLLECTABLE) && weakdead(L, gcvalue(&value))) {
            if (tag == LUA_RECORD_WIDE)
              luaH_exchangewide(&backing->fields[i], LUA_VEMPTY, 0);
            else luaH_setrecordtag(tags, i, LUA_VEMPTY);
          }
        }
      }
    }
  }
  parts = luaH_hashparts(table);
  for (p = 0; p < parts; ++p) {
    Node *node = luaH_hashnodes(table, p), *end = node + luaH_nodesize(node);
    if (keys == 0 && (pending & 1)) {
      unsigned block;
      Value *array;
      LuaIntHash *root = luaH_partintegers(table, p);
      unsigned index, count = luaH_intleafcount(root);
      for (index = 0; index < count; ++index) {
        LuaIntHash *hash = luaH_intscanleaf(root, index);
        TValue *values = luaH_intvalues(hash);
        if (values == NULL) continue;
        for (i = 0; i < hash->size; ++i) {
          if (iscollectable(&values[i]) && weakdead(L, gcvalue(&values[i]))) {
            uint64_t word = __atomic_load_n(&hash->slots[i], __ATOMIC_ACQUIRE);
            __atomic_store_n(&values[i].tt_, LUA_VNIL, __ATOMIC_RELEASE);
            __atomic_store_n(&hash->slots[i], LUA_IHASH_DEAD | LUA_IHASH_SEAL |
                             cast(uint32_t, word), __ATOMIC_RELEASE);
          }
        }
      }
      for (block = 0; (array = luaH_nextarrayblock(table, p, &block)) != NULL;) {
        unsigned size = luaH_arraycapacity(array);
        for (i = 0; i < size; i++) {
          lu_byte *tag = arraytag(array, i);
          if ((*tag & BIT_ISCOLLECTABLE) && weakdead(L, arrayval(array, i)->gc)) {
            if (p == 0) luaH_invalidaterowrun(table, i, *tag);
            __atomic_store_n(tag, LUA_VEMPTY, __ATOMIC_RELEASE);
            if (p != 0)
              __atomic_fetch_sub(luaH_partcount(array, i), 1, __ATOMIC_RELAXED);
          }
        }
      }
    }
    for (; node < end; ++node) {
      if (isempty(gval(node))) continue;
      if (((pending & 1) && iscollectable(gval(node)) &&
           weakdead(L, gcvalue(gval(node)))) ||
          ((pending & 2) && keyiscollectable(node) &&
           weakdead(L, gckey(node)))) {
        setempty(gval(node));
        if (keyiscollectable(node)) setdeadkey(node);
      }
    }
  }
  luaC_settablestate(table, state | (cast(uint64_t, pending) << LUA_WEAK_CLEARED_SHIFT));
}
