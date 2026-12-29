/* Interpreter instantiation. See lua.h. */
/* A capture-aware instruction is generated from the same definitions as the
** register-only loop. Its single return boundary keeps ownership/cell paths
** out of ordinary dispatch and avoids replicating the fetch loop for them. */
LUA_VM_TARGET static unsigned LUA_VM_CAPTURED (lua_State *L, Instruction i,
                                 LuaInstructionFrame *frame) {
  LClosure *cl = frame->closure;
  TValue *k = frame->constants;
  CallInfo *ci = frame->call;
  StkId base = frame->base;
  const Instruction *pc = frame->pc, *ip = frame->ip;
  int trap = frame->trap;
  unsigned result;
#undef vmbreak
#define vmbreak storeinstructionresults(); goto captured_next
#define vmcase(op) case op:
#define VM_CAPTURE 1
#define vmreturn goto captured_done
#define vmsuspend goto captured_suspended
#define startfunc captured_start
#define returning captured_returning
#define ret captured_ret
#define l_tforcall captured_tforcall
#define l_tforloop captured_tforloop
  switch (GET_OPCODE(i)) {
#include "lvmexecute.h"
  }
 captured_next:
  result = VM_NEXT;
  goto complete;
 captured_start:
  result = VM_START;
  goto complete;
 captured_returning:
  result = VM_RETURNING;
  goto complete;
 captured_done:
  result = VM_DONE;
  goto complete;
 captured_suspended:
  result = VM_SUSPENDED;
 complete:
  frame->call = ci;
  frame->base = base;
  frame->pc = pc;
  frame->trap = trap;
  return result;
#undef l_tforloop
#undef l_tforcall
#undef ret
#undef returning
#undef startfunc
#undef vmreturn
#undef vmsuspend
#undef VM_CAPTURE
#undef vmcase
#undef vmbreak
}


/* The relative dispatch table requires its labels in the same section.
** Keep distinct dispatch sites to preserve each opcode's branch history. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((hot, noinline, noclone, optimize("no-gcse", "no-crossjumping", "no-reorder-blocks-and-partition")))
#else
__attribute__((hot, noinline))
#endif
LUA_VM_TARGET static const int32_t *LUA_VM_EXECUTE (lua_State *L, CallInfo *ci) {
  LClosure *cl;
  const Proto *p;
  TValue *k;
  StkId base;
  const Instruction *code, *pc, *ip;
  const LuaDispatchSlot *dispatch;
  int trap;
#include "ljumptab.h"
  if (ci == NULL) return disptab;
#if !defined(HARDSTACKTESTS)
  /* Host entry already had a chance to probe the function. Only try
  ** again when dispatch installs a new frame or replaces a tail frame. */
  cl = ci_func(ci);
  p = cl->p;
  goto enterframe;
#endif
 startfunc:
  cl = ci_func(ci);
  p = cl->p;
#if !defined(HARDSTACKTESTS)
 startclosure:
  /* Unhooked scalar calls have their own fast path. Only a count hook
  ** can still use a scalar read here. Other events require dispatch. */
  if (l_unlikely(p->read_ticks != 0) &&
      (!p->scalar_ticks || gethookmask(L) == LUA_MASKCOUNT) &&
      L->task_owner == NULL && luaD_tryreadframe(L, ci)) {
   readreturn:
    trap = gethookmask(L);
    goto fast_ret;
  }
 enterframe:
#endif
  if (l_unlikely(luaTK_hasstops(L))) luaTK_deliverstop(L);
  trap = gethookmask(L);
  goto loadframe;
 returning:  /* trap already set */
  cl = ci_func(ci);
  p = cl->p;
 loadframe:
  k = p->k;
  code = p->code;
  dispatch = p->dispatch;
  pc = ci->u.l.savedpc;
  if (l_unlikely(trap))
    trap = luaG_tracecall(L);
  base = ci->func.p + 1;
  /* main loop of interpreter */
  for (;;) {
    Instruction i;  /* instruction being executed */
    if (l_unlikely(--L->poll_remaining == 0)) {
     vm_poll:
      ip = NULL;
      ptrdiff_t top = savestack(L, L->top.p);
      savepc(ci);
      if (L->top.p < ci->top.p) L->top.p = ci->top.p;
      L->poll_remaining = 1024;
      luaX_poll(L);
      if (L->task_nursery_pending && L->native_depth == 0) luaC_taskstep(L);
      updatebase(ci);
      L->top.p = restorestack(L, top);
      updatetrap(ci);
    }
    if (l_unlikely(trap)) {  /* stack reallocation or hooks? */
      ci->u.l.rootpc = NULL;
      trap = traceinstruction(L, ci, pc, gethookmask(L));
      updatebase(ci);  /* correct stack */
    }
    ip = pc;
    i = *pc++;
    lua_assert(base == ci->func.p + 1);
    lua_assert(base <= L->top.p && L->top.p <= L->stack_last.p);
    /* for tests, invalidate top for instructions not expecting it */
    lua_assert(luaP_isIT(i) || (cast_void(L->top.p = base), 1));
    {
      vmjump();
#define VM_CAPTURE 0
#define vmreturn return NULL
#define vmsuspend return &suspended
#define vmcase(op) L_fast_##op:
#define directdispatch(op) goto L_fast_##op
#define ret fast_ret
#define l_tforcall fast_tforcall
#define l_tforloop fast_tforloop
#include "lvmexecute.h"
  vmcase(LUA_STRING_RANGE_CALL) {
    unsigned crossed = GET_OPCODE(pc[1]) == OP_MOVE ? 3u : 2u;
    if (l_unlikely(trap || L->poll_remaining <= crossed || gethookmask(L)) ||
        !trystringrangecall(L, vRB(i), tsvalue(KC(i)), vRB(pc[0]), RA(i), crossed)) {
      directdispatch(OP_SELF);
    }
    L->poll_remaining -= crossed;
    pc += crossed;
    ip = pc - 1;
    if (l_unlikely(luaTK_pendingstop(L) != NULL ||
                   (L->policy != NULL && luaCP_exhausted(L)))) {
      savepc(ci);
      luaTK_checkstop(L);
      luaCP_checklimit(L);
    }
    updatetrap(ci);
    vmbreak;
  }
  vmcase(LUA_PROJECT_TABLE) {
    const LuaRecordSite *site = luaF_recordsite(p, cast_int(ip - code));
    lua_assert(site != NULL && site->projection != 0);
    if (l_unlikely(trap || ci->u.l.captures != 0 ||
                   L->poll_remaining <= site->projection || gethookmask(L))) {
      directdispatch(OP_NEWTABLE);
    }
    projecttable(L, p, ci, RA(i), pc + 1, site);
    pc += 1 + site->projection;  /* extra argument and projected operations */
    updatetrap(ci);
    vmbreak;
  }
#define RECORDSTORE(field) \
  vmcase(LUA_SETRECORD_##field) { \
    TValue *receiver = s2v(RA(i)); \
    if (l_unlikely(!ttistable(receiver) || \
        !luaH_trysetrecord(L, hvalue(receiver), tsvalue(KB(i)), field, RKC(i)))) { \
      directdispatch(OP_SETFIELD); \
    } \
    vmbreak; \
  }
  RECORDSTORE(0)
  RECORDSTORE(1)
  RECORDSTORE(2)
  RECORDSTORE(3)
#undef RECORDSTORE
/* A non-nil direct store gives the adjacent reload its value at the
** store's publication point. Nil and unresolved writes can run methods.
** Keep both original instructions at hooks and scheduling boundaries. */
#define STORELOAD(op, store, write, index) \
  vmcase(op) { \
    TValue *receiver = s2v(RA(i)); \
    TValue *value = RKC(i); \
    if (l_unlikely(trap || L->poll_remaining == 1 || \
        !ttistable(receiver) || ttisnil(value) || \
        !write(L, hvalue(receiver), index, value, 0))) { \
      directdispatch(store); \
    } \
    setobj2s(L, RA(*pc), value); \
    L->poll_remaining--; \
    pc++; \
    vmbreak; \
  }
  STORELOAD(LUA_RELOAD_FIELD, OP_SETFIELD, luaH_trysetfield, KB(i))
  STORELOAD(LUA_RELOAD_KEY, OP_SETTABLE, luaH_tryset, vRB(i))
  vmcase(LUA_RELOAD_INDEX) {
    TValue *receiver = s2v(RA(i));
    TValue *value = RKC(i);
    TValue key;
    setivalue(&key, GETARG_B(i));
    if (l_unlikely(trap || L->poll_remaining == 1 ||
        !ttistable(receiver) || ttisnil(value) ||
        !luaH_tryset(L, hvalue(receiver), &key, value, 0))) {
      directdispatch(OP_SETI);
    }
    setobj2s(L, RA(*pc), value);
    L->poll_remaining--;
    pc++;
    vmbreak;
  }
#undef STORELOAD
  vmcase(LUA_ADD_FIELD) {
    Instruction add = *pc;
    TValue *receiver = vRB(i);
    lua_Integer delta;
    if (l_unlikely(trap || L->poll_remaining <= 2 || gethookmask(L) ||
                   !ttistable(receiver))) {
      directdispatch(OP_GETFIELD);
    }
    if (GET_OPCODE(add) == OP_ADDI)
      delta = GETARG_sC(add);
    else {
      TValue *operand = vRC(add);
      if (l_unlikely(!ttisinteger(operand))) { directdispatch(OP_GETFIELD); }
      delta = ivalue(operand);
    }
    if (l_unlikely(!luaH_tryaddfield(L, hvalue(receiver), tsvalue(KC(i)),
                                    delta, s2v(RA(i))))) {
      directdispatch(OP_GETFIELD);
    }
    pc += 3;  /* integer addition skips its metamethod instruction */
    L->poll_remaining -= 2;
    continue;  /* reuse the main instruction fetch */
  }
/* The first operation cannot suspend. A hook or poll due at the second
** instruction uses the ordinary fetch so the VM observes the same boundary.
** Enter the second handler with its original PCs before it can raise or park. */
#define VM_PAIR_RUN(first,second) \
    if (l_unlikely(trap || L->poll_remaining == 1)) { directdispatch(first); } \
    execute_##first(i); \
    --L->poll_remaining; \
    ip = pc; \
    i = *pc++; \
    if ((second) == OP_MOVE) { execute_OP_MOVE(i); vmbreak; } \
    directdispatch(second);
#define VM_PAIR(first,second) \
  vmcase(LUA_PAIR_##first##_##second) { \
    VM_PAIR_RUN(first,second) \
  }
#include "loppairs.h"
#undef VM_PAIR
  vmcase(LUA_NATIVE_RESULT_LOOP) {
    if (GET_OPCODE(*pc) == OP_CALL) {
      if (checktag(vRB(i), LUA_VLCF)) directdispatch(LUA_NATIVE_LOOP);
      directdispatch(LUA_PAIR_OP_MOVE_OP_CALL);
    }
    if (l_unlikely(ttislcf(vRB(i)))) directdispatch(LUA_NATIVE_LOOP);
    VM_PAIR_RUN(OP_MOVE,OP_MOVE)
  }
#undef VM_PAIR_RUN
  vmcase(LUA_NATIVE_BODY) {
    LuaLoopSite *callback = p->nativecall;
    LuaLoopSite *site = callback != NULL ? callback : p->loops;
    uintptr_t address;
    unsigned resume;
    StkId slot;
    if (trap || gethookmask(L) || L->policy != NULL || luaTK_hasstops(L) ||
        L->poll_remaining <= site->words || luaC_tracing(L))
      goto ordinarybody;
    address = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
    if (address == LUA_LOOP_COLD) {
      ptrdiff_t top = savestack(L, L->top.p);
      ci->u.l.savedpc = ip;
      ci->u.l.rootpc = NULL;
      L->top.p = base + p->numparams;
      address = luaJ_prepare(L, cl->p, site);
      updatebase(ci);
      L->top.p = restorestack(L, top);
      updatetrap(ci);
      if (trap || gethookmask(L) || luaTK_hasstops(L) || luaC_tracing(L) ||
          L->poll_remaining <= site->words)
        goto ordinarybody;
    }
    if (address <= LUA_LOOP_UNAVAILABLE) goto ordinarybody;
#if !defined(HARDSTACKTESTS)
    /* Managed execution also prepares the body for the next detached entry. */
    if (callback != NULL && !isLua(ci->previous))
      luaX_boundcontext(L)->compiled_reentry = 1;
#endif
    L->top.p = ci->top.p;
    ++L->poll_remaining;  /* the body charges its own instructions */
    if (site->flags == LUA_CALL_RECURSIVE) {
      /* Generated entry initializes every frame, including the first.
      ** A guard can leave us in a materialized descendant. */
      luaJ_synccall(site);
      resume = luaJ_runrecursive(address, L, base, cl);
      ci = L->ci;
      updatebase(ci);
      L->top.p = ci->top.p;
    }
    else {
      for (slot = base + p->numparams; slot < ci->top.p; slot++)
        setnilvalue2s(slot);
      resume = luaJ_runcall(address, site, L, base, cl);
    }
    updatetrap(ci);
    if (resume == 0 && L->poll_remaining > 1 && !trap && !gethookmask(L)) {
      --L->poll_remaining;
      goto ordinarybody;
    }
    pc = ip + resume;
    vmbreak;
   ordinarybody:
    goto *(&&L_cells + disptab[GET_OPCODE(i)]);
  }
  vmcase(LUA_NATIVE_LOOP) {
    LuaLoopSite *site = luaJ_loopat(p, cast_int(ip - code));
    LuaLoopCode native;
    uintptr_t address;
    unsigned resume, control;
    if (l_unlikely(trap || gethookmask(L))) {
#if !defined(HARDSTACKTESTS)
      /* Fetch already charged the leading move. A count event or a
      ** change of hooks returns to the VM at the next uncharged word. */
      if (trap && (site->flags & LUA_LOOP_STACK_ONLY) &&
          GET_OPCODE(i) == OP_MOVE && checktag(vRB(i), LUA_VLCF) &&
          gethookmask(L) == LUA_MASKCOUNT && L->hookcount > 1) {
        native = luaJ_countloop;
        goto runloop;
      }
      if (trap && L->hookcount >= 8 && L->poll_remaining >= 8 &&
          gethookmask(L) == LUA_MASKCOUNT && !ci->u.l.captures &&
          GET_OPCODE(ip[site->words - 1]) == OP_FORLOOP) {
        const Instruction *next = luaJ_countnumeric(L, p, base, ip, site->words);
        if (next != NULL) {
          pc = next;
          vmbreak;
        }
      }
#endif
      goto ordinaryloop;
    }
    if (site->flags & LUA_LOOP_METHOD) {
      const TValue *receiver = s2v(base + (site->flags >> LUA_LOOP_METHOD_SHIFT));
      if (!ttistable(receiver) && !ttisfulluserdata(receiver)) goto ordinaryloop;
    }
    if (site->flags & (LUA_LOOP_CAPTURE | LUA_LOOP_FILL_TABLES |
                        LUA_LOOP_FILL_INTS | LUA_LOOP_FILL_RECORDS)) {
      int retry = (site->flags & LUA_LOOP_FILL_INTS) != 0;
      if (ci->u.l.captures == 0) {
        const Instruction *resume = trybatchloop(L, p, base, ip, site->words,
                                                 site->flags, &retry);
        if (resume != NULL) {
          pc = resume;
          updatetrap(ci);
          vmbreak;
        }
      }
      /* An ordinary iteration can refill the allocator or restore the
      ** scratch slots after a capture batch. */
      if (retry) goto ordinaryloop;
    }
    if (site->flags != LUA_LOOP_WHILE) {
      control = GETARG_A(ip[site->words - 1]);
      if (!ttisinteger(s2v(base + control + 1))) goto ordinaryloop;
    }
    address = __atomic_load_n(&site->entry, __ATOMIC_ACQUIRE);
    if (l_likely(address > LUA_LOOP_UNAVAILABLE)) native = cast(LuaLoopCode, address);
    else if (address == LUA_LOOP_COLD) {
      ptrdiff_t top = savestack(L, L->top.p);
      ci->u.l.rootpc = NULL;
      ci->u.l.savedpc = ip;
      if (L->top.p < ci->top.p) L->top.p = ci->top.p;
      native = cast(LuaLoopCode, luaJ_prepare(L, cl->p, site));
      updatebase(ci);
      L->top.p = restorestack(L, top);
      updatetrap(ci);
      if (native == NULL || trap || gethookmask(L)) goto ordinaryloop;
    }
    else goto ordinaryloop;
#if !defined(HARDSTACKTESTS)
   runloop:
#endif
    resume = runnativeloop(L, ci, ip, native, site->flags);
#if !defined(HARDSTACKTESTS)
    if (l_unlikely(L->ci != ci)) {
      if (L->status == LUA_YIELD) vmsuspend;
      ci = L->ci;
      goto startfunc;
    }
#endif
    updatebase(ci);
    updatetrap(ci);
    if (resume == 0 && L->poll_remaining > 1 && !trap && !gethookmask(L)) {
      --L->poll_remaining;
      goto ordinaryloop;
    }
    pc = ip + resume;
    vmbreak;
   ordinaryloop:
    goto *(&&L_cells + disptab[site->fallback]);
  }
  vmcase(LUA_NATIVE_SEQUENCE) {
#if !defined(HARDSTACKTESTS)
    int mask = gethookmask(L);
    if (checktag(s2v(RA(i)), LUA_VLCF) &&
        ((!mask && !trap) || (mask == LUA_MASKCOUNT && trap))) {
      unsigned resume = luaJ_runsequence(L, ci, ip, mask);
      if (resume != 0) {
        pc = ip + resume;
        updatebase(ci);
        updatetrap(ci);
        continue;
      }
    }
#endif
    directdispatch(OP_CALL);
  }
  vmcase(LUA_NATIVE_FIELD) {
#if !defined(HARDSTACKTESTS)
    int mask = gethookmask(L);
    if ((!mask && !trap) || (mask == LUA_MASKCOUNT && trap)) {
      unsigned resume = luaD_fieldsequence(L, ci, ip, mask);
      if (resume == LUA_FIELD_RETURN) goto readreturn;
      if (resume != 0) {
        pc = ip + resume;
        updatebase(ci);
        updatetrap(ci);
        continue;
      }
    }
#endif
    directdispatch(OP_GETFIELD);
  }
  vmcase(LUA_CALL_FUNCTION_FIELD) {
#if !defined(HARDSTACKTESTS)
    if (!trap && luaB_tryfunctionfield(L, RA(i), pc)) {
      ++pc;
      vmbreak;
    }
#endif
    directdispatch(OP_CALL);
  }
#if LUA_DATE_PROJECTION
  vmcase(LUA_CALL_DATE_FIELD) {
    if (!trap) {
      int completed = luaB_trydatefield(L, RA(i),
                        tsvalue(k + GETARG_C(*pc)), pc);
      if (completed) {
        if (completed == LUA_DATE_RETURNED_FIELD) ++pc;
        updatebase(ci);
        updatetrap(ci);
        vmbreak;
      }
    }
    directdispatch(OP_CALL);
  }
#endif
#undef directdispatch
#undef l_tforloop
#undef l_tforcall
#undef ret
#undef vmcase
#undef vmreturn
#undef vmsuspend
#undef VM_CAPTURE
    }
    continue;
   L_cells: {
      LuaInstructionFrame frame;
      unsigned result;
      frame.closure = cl;
      frame.constants = k;
      frame.call = ci;
      frame.base = base;
      frame.pc = pc;
      frame.ip = ip;
      frame.trap = trap;
      result = LUA_VM_CAPTURED(L, i, &frame);
      ci = frame.call;
      if (result == VM_DONE) return NULL;
      if (result == VM_SUSPENDED) return &suspended;
      if (result == VM_START) goto startfunc;
      if (result == VM_RETURNING) {
        trap = frame.trap;
        goto returning;
      }
      base = frame.base;
      pc = frame.pc;
      trap = frame.trap;
    }
  }
}
#undef vmjump
#undef vmbreak
