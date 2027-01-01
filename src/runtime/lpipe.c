/* Bounded, task-aware pipes and value channels. See Copyright Notice in lua.h */
#define lpipe_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>
#include <limits.h>
#include "lapi.h"
#include "lcall.h"
#include "laccess.h"
#include "lauxlib.h"
#include "lbuiltin.h"
#include "ldo.h"
#include "lgc.h"
#include "lmem.h"
#include "lpipe.h"
#include "lroots.h"
#include "ltable.h"
#include "lscheduler.h"
#include "ltask.h"

static const char identity;
enum { WAIT_CHANGED, WAIT_STOPPED, WAIT_CANCELLED, WAIT_INTERRUPTED, WAIT_EOF,
       WAIT_DELIVERED, WAIT_SENT };
typedef struct Delivery {
  int received;
} Delivery;

typedef struct PipeStats {
  size_t bytes, peak;
  lua_Unsigned sent, received;
} PipeStats;

typedef struct Pipe {
  const void *identity;
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  LuaWaiter *waiters;
  LuaTaskRoot *direct;  /* object gate, sole offer until ordinary admission */
  LuaWaitQueue space;  /* scheduled channel senders without an offer */
  LuaWaitQueue data;  /* scheduled channel receivers */
  unsigned capacity, head, count, calls, sending, receiving;
  Delivery *pending;  /* sender's live stack record during a rendezvous */
  lu_byte ready, closed, finalizing, values, rendezvous;
  lu_byte leased;  /* under object access: a call may be outside the gate */
  PipeStats stats[];  /* chunk pipes alone track byte counts */
} Pipe;

static size_t pipesize (int values) {
  return sizeof(Pipe) + (values ? 0 : sizeof(PipeStats));
}

typedef struct Access {
  Udata *owner;
  Pipe *pipe;
  LuaObjectScope object;
  LuaNativeRoot owner_root, value_root;
  unsigned roots;
  int reservation;  /* nonblocking admission until the first wait */
} Access;

/* Object and metadata ownership precede the physical transport mutex. No Lua
** API, allocation or scheduler park runs while that mutex remains acquired. */
static Pipe *checkedpipe (lua_State *L, Udata *owner) {
  Table *channel = __atomic_load_n(&G(L)->channel_meta, __ATOMIC_ACQUIRE);
  Pipe *pipe;
  if (owner->metatable == NULL ||
      (owner->metatable != channel &&
       owner->metatable != __atomic_load_n(&G(L)->pipe_meta, __ATOMIC_ACQUIRE)) ||
      owner->nuvalue == 0 ||
      owner->len != pipesize(owner->metatable == channel)) return NULL;
  pipe = cast(Pipe *, getudatamem(owner));
  if (pipe->identity != &identity || pipe->capacity != owner->nuvalue ||
      pipe->values != (owner->metatable == channel)) return NULL;
  return pipe;
}

/* Once another call joins the transport, direct delivery is no longer
** exclusive. The FIFO record itself stays linked until claimed or woken. */
static void locktransport (Pipe *pipe) {
  pipe->direct = NULL;
  luaX_checksync(pthread_mutex_lock(&pipe->mutex));
}

static Pipe *enterlocked (lua_State *L, Access *access) {
  Udata *owner;
  if (L->top.p <= L->ci->func.p + 1 ||
      !ttisfulluserdata(s2v(L->ci->func.p + 1))) {
    lua_unlock(L);
    luaL_argerror(L, 1, "pipe or channel expected");
  }
  owner = uvalue(s2v(L->ci->func.p + 1));
  luaA_begin(L, obj2gco(owner), &access->object);
  access->reservation = 0;
  access->owner = owner;
  access->pipe = checkedpipe(L, owner);
  access->roots = 0;
  if (access->pipe == NULL) {
    luaA_end(L, &access->object);
    lua_unlock(L);
    luaL_argerror(L, 1, "pipe or channel expected");
  }
  if (access->pipe->ready) locktransport(access->pipe);
  return access->pipe;
}

static Pipe *enter (lua_State *L, Access *access) {
  lua_lock(L);
  return enterlocked(L, access);
}

static void endaccess (lua_State *L, Access *access) {
  if (access->reservation != 0) {
    luaA_enduserdata(L, access->owner, access->reservation);
    access->reservation = 0;
  }
  else luaA_end(L, &access->object);
}

static void releasewaitroots (lua_State *L, Access *access) {
  if (access->roots == 2) luaR_poproot(L, &access->value_root);
  if (access->roots != 0) luaR_poproot(L, &access->owner_root);
}

static void leave (lua_State *L, Access *access) {
  if (access->pipe->ready)
    luaX_checksync(pthread_mutex_unlock(&access->pipe->mutex));
  endaccess(L, access);
  releasewaitroots(L, access);
  lua_unlock(L);
}

static void discard (lua_State *L, Access *access) {
  unsigned i;
  for (i = 0; i < access->pipe->capacity; ++i) {
    luaC_tracevalue(L, &access->owner->uv[i].uv);
    __atomic_store_n(&access->owner->uv[i].uv.tt_, LUA_VNIL, __ATOMIC_RELEASE);
  }
  access->pipe->head = access->pipe->count = 0;
  if (!access->pipe->values) access->pipe->stats->bytes = 0;
  access->pipe->pending = NULL;
}

/* The object lock prevents new admission between the last lease and mutex
** destruction, including when __gc is explicitly called while tasks wait. */
static void retire (lua_State *L, Access *access) {
  Pipe *pipe = access->pipe;
  lua_assert(pipe->ready && pipe->calls != 0);
  pipe->calls--;
  if (pipe->calls == 0) pipe->leased = 0;
  if (pipe->calls == 0 && pipe->finalizing) {
    lua_assert(pipe->waiters == NULL && pipe->space.head == NULL && pipe->data.head == NULL &&
               pipe->sending == 0 && pipe->receiving == 0);
    pipe->ready = 0;
    luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
    luaX_checksync(pthread_cond_destroy(&pipe->changed));
    luaX_checksync(pthread_mutex_destroy(&pipe->mutex));
  }
  leave(L, access);
}

l_sinline void rootarguments (lua_State *L, Access *access, int sending) {
  if (access->roots == 0) {
    StkId args = L->ci->func.p + 1;
    /* A parked call owns its validated arguments across any stack edits. */
    luaR_pushroot(L, &access->owner_root);
    luaR_copyroot(L, &access->owner_root, s2v(args));
    if (sending) {
      luaR_pushroot(L, &access->value_root);
      luaR_copyroot(L, &access->value_root, s2v(args + 1));
    }
    access->roots = 1 + sending;
  }
}

static int waitforchange (lua_State *L, Access *access, unsigned *waiting,
                          const Delivery *delivery) {
  Pipe *pipe = access->pipe;
  LuaWorldScope scope;
  LuaExecution *execution = luaX_execution(L);
  int sending = waiting == &pipe->sending;
  int result = WAIT_CHANGED, retired = 0;
  (*waiting)++;
  /* Publish before dropping object access. A waiter may retire under the
  ** mutex alone, so only a holder of both locks can clear this hint. */
  pipe->leased = 1;
  endaccess(L, access);
  rootarguments(L, access, sending);
  /* Pending reclamation or nested calls can park during withdrawal.
  ** Keep the lease but release the predicate across that boundary. */
  if (luaX_canwithdraw(L)) luaX_withdraw(L, &scope);
  else {
    luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
    scope = luaW_suspendapi();
    if (scope.api_region == NULL) lua_unlock(L);
    luaX_checksync(pthread_mutex_lock(&pipe->mutex));
  }
  /* A peer can make progress before we register a waiter. Recheck the
  ** predicate under the same mutex so its wake cannot be lost. */
  if (!pipe->closed && (delivery != NULL ? !delivery->received :
      sending ? pipe->count == pipe->capacity : pipe->count == 0)) {
    if (G(L)->cli_interrupt != NULL && execution == NULL &&
        !__atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE)) {
      if (luaQ_waitcli(L, &pipe->mutex, &pipe->changed, &pipe->waiters))
        result = WAIT_INTERRUPTED;
    }
    else {
      int waited;
      if (pipe->values && delivery == NULL && execution != NULL &&
          execution->wait != NULL && execution->wake != NULL) {
        TValue *slot = &access->value_root.value;
        /* Only a buffered scalar can refill a slot on behalf of a sender.
        ** A rendezvous sender waiting for space must publish its own offer. */
        if (sending && (pipe->rendezvous || iscollectable(slot))) slot = NULL;
        waited = luaQ_waittransfer(L, &pipe->mutex,
                                    sending ? &pipe->space : &pipe->data, slot);
      }
      else
        waited = luaQ_waitchannel(L, &pipe->mutex, &pipe->changed, &pipe->waiters);
      /* The transfer committed under the mutex before a subsequent close
      ** or cancellation. A nil message is distinct from an empty receipt. */
      if (waited == LUA_CHANNEL_DELIVERED) {
        retired = 1;
        result = sending ? WAIT_SENT : WAIT_DELIVERED;
        goto resume;
      }
      else if (waited == LUA_CHANNEL_STOPPED) result = WAIT_STOPPED;
      /* Cleanup cancellation can race a peer's final delivery. */
      else if (waited == LUA_CHANNEL_CANCELLED &&
               (delivery != NULL ? !delivery->received :
                                   sending || pipe->count == 0))
        result = WAIT_CANCELLED;
    }
  }
  (*waiting)--;
  /* A completed offer and a drained close need no further transport
  ** lookup. Finalization still retires the mutex under the object gate. */
  if (!pipe->finalizing && ((delivery != NULL && delivery->received) ||
      (result == WAIT_CHANGED && !sending && pipe->closed && pipe->count == 0))) {
    lua_assert(pipe->calls != 0);
    pipe->calls--;
    retired = 1;
    result = sending ? WAIT_SENT : WAIT_EOF;
  }
  luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
 resume:
  luaW_restoreapi(scope);
  if (scope.api_region == NULL) lua_lock(L);
  if (result == WAIT_DELIVERED) {
    setobj2s(L, L->top.p, &access->value_root.value);
    api_incr_top(L);
    setbtvalue(s2v(L->top.p));
    api_incr_top(L);
  }
  if (retired) {
    releasewaitroots(L, access);
    if (scope.api_region == NULL) lua_unlock(L);
  }
  else {
    /* A metatable change affects new calls but cannot invalidate this lease. */
    luaA_begin(L, obj2gco(access->owner), &access->object);
    lua_assert(pipe->ready);
    luaX_checksync(pthread_mutex_lock(&pipe->mutex));
    lua_assert(pipe->calls != 0);
  }
  return result;
}

static l_noret waitfailure (lua_State *L, int result) {
  if (result == WAIT_INTERRUPTED) luaQ_cliinterrupt(L);
  if (result == WAIT_CANCELLED) {
    luaTK_cancelledwait(L);
    luaL_error(L, "channel wait cancelled");
  }
  lua_lock(L);
  luaTK_throwstop(L);
}

/* Only uncollectable values fit in an unrooted receipt. Retire the
** claimed wait and lease before publishing the continuation. A subsequent
** close cannot revoke the transfer or force the recipient to reenter. */
static void committransfer (lua_State *L, Pipe *pipe, LuaWaiter *peer,
                            unsigned *waiting) {
  lua_assert(!pipe->finalizing && *waiting != 0 && pipe->calls != 0);
  (*waiting)--;
  pipe->calls--;
  peer->transfer->committed = 1;
  lua_assert(peer->link == NULL);
  luaSC_wakechannel(L, peer);
}

static int handoff (lua_State *L, Pipe *pipe, const TValue *value) {
  LuaWaiter *peer = pipe->data.head;
  if (peer == NULL || peer->transfer == NULL || pipe->waiters != NULL ||
      iscollectable(value) || !luaQ_claimtransfer(L, peer)) return 0;
  setobj(L, peer->transfer->slot, value);
  committransfer(L, pipe, peer, &pipe->receiving);
  return 1;
}

static void wakedata (lua_State *L, Pipe *pipe) {
  LuaWaiter *peer = pipe->data.head;
  if (peer != NULL && pipe->count != 0) {
    luaQ_takewaiter(peer);
    luaSC_wakechannel(L, peer);
  }
}

static void wakepeer (lua_State *L, Pipe *pipe) {
  LuaWaiter *peer = pipe->waiters;
  if (peer == NULL) return;
  if (peer->next == NULL && peer->execution != NULL) {
    luaQ_takewaiter(peer);
    luaSC_wakechannel(L, peer);
  }
  else luaQ_wake(&pipe->changed, &pipe->waiters);
}

/* A free slot permits one more offer. If the selected sender cancels
** or matches a receiver directly, pass the opportunity along. */
static void wakespace (lua_State *L, Pipe *pipe) {
  LuaWaiter *sender = pipe->space.head;
  if (sender != NULL && !pipe->closed && pipe->count < pipe->capacity) {
    luaQ_takewaiter(sender);
    luaSC_wakechannel(L, sender);
  }
}

static void consume (lua_State *L, Pipe *pipe, TValue *chunk) {
  LuaWaiter *sender = pipe->space.head;
  luaC_tracevalue(L, chunk);
  if (++pipe->head == pipe->capacity) pipe->head = 0;
  /* At capacity the retiring head is also the new tail. A parked
  ** scalar sender can fill it before either side leaves the lock. */
  if (sender != NULL && sender->transfer != NULL && !pipe->closed &&
      pipe->count == pipe->capacity && luaQ_claimtransfer(L, sender)) {
    lua_assert(!pipe->rendezvous && !iscollectable(sender->transfer->slot));
    luaA_store(L, chunk, sender->transfer->slot);
    committransfer(L, pipe, sender, &pipe->sending);
    wakedata(L, pipe);
    wakepeer(L, pipe);
    return;
  }
  __atomic_store_n(&chunk->tt_, LUA_VNIL, __ATOMIC_RELEASE);
  pipe->count--;
  if (pipe->pending != NULL) {
    pipe->pending->received = 1;
    pipe->pending = NULL;
  }
  wakepeer(L, pipe);
  wakespace(L, pipe);
}

static TValue *tailslot (Udata *owner, Pipe *pipe) {
  /* Both terms are below capacity, which is bounded by SHRT_MAX. */
  unsigned slot = pipe->head + pipe->count;
  if (slot >= pipe->capacity) slot -= pipe->capacity;
  return &owner->uv[slot].uv;
}

static void storechunk (lua_State *L, Udata *owner, Pipe *pipe,
                        const TValue *chunk) {
  TValue *slot = tailslot(owner, pipe);
  luaC_prewrite(L, slot, chunk);
  luaA_store(L, slot, chunk);
  luaC_barrier(L, owner, chunk);
  pipe->count++;
  wakedata(L, pipe);
}

/* A receiver can accept the offer while the sender is reacquiring the
** transport. Delivery wins over a concurrent close or interruption. */
static int finishdelivery (lua_State *L, Access *access, Delivery *delivery,
                           int waited) {
  Pipe *pipe = access->pipe;
  if (pipe->pending == delivery) {
    discard(L, access);
    wakespace(L, pipe);
    luaQ_wake(&pipe->changed, &pipe->waiters);
  }
  retire(L, access);
  if (!delivery->received) {
    if (waited != WAIT_CHANGED) waitfailure(L, waited);
    return luaL_error(L, "send on closed channel");
  }
  return 0;
}

static int sendlocked (lua_State *L, Access *access, int values, size_t size) {
  Pipe *pipe = access->pipe;
  Udata *owner = access->owner;
  if (!pipe->ready || pipe->values != values) {
    int mismatch = pipe->values != values;
    leave(L, access);
    return luaL_error(L, mismatch ? "wrong transport for send" : "send on closed pipe or channel");
  }
  pipe->calls++;
  for (;;) {
    if (pipe->closed) {
      retire(L, access);
      return luaL_error(L, values ? "send on closed channel" : "pipe is closed");
    }
    if (pipe->count < pipe->capacity) {
      const TValue *chunk = access->roots == 2 ? &access->value_root.value :
                                               s2v(L->ci->func.p + 2);
      Delivery delivery = {0};
      int waited = WAIT_CHANGED;
      lua_assert(values || (ttisstring(chunk) && tsslen(tsvalue(chunk)) == size));
      if (values && pipe->count == 0 && handoff(L, pipe, chunk)) {
        wakespace(L, pipe);
        retire(L, access);
        return 0;
      }
      storechunk(L, owner, pipe, chunk);
      if (!values) {
        PipeStats *stats = pipe->stats;
        stats->bytes += size;
        if (stats->peak < stats->bytes) stats->peak = stats->bytes;
        stats->sent += size;
      }
      if (pipe->rendezvous) pipe->pending = &delivery;
      wakepeer(L, pipe);
      while (pipe->rendezvous && !delivery.received && !pipe->closed) {
        waited = waitforchange(L, access, &pipe->sending, &delivery);
        if (waited == WAIT_SENT) return 0;
        if (waited != WAIT_CHANGED) break;
      }
      if (pipe->rendezvous) return finishdelivery(L, access, &delivery, waited);
      retire(L, access);
      if (values) return 0;
      lua_pushinteger(L, cast(lua_Integer, size));
      return 1;
    }
    int waited = waitforchange(L, access, &pipe->sending, NULL);
    if (waited == WAIT_SENT) return 0;
    if (waited != WAIT_CHANGED) {
      wakespace(L, pipe);
      retire(L, access);
      waitfailure(L, waited);
    }
  }
}

static int send (lua_State *L, int values) {
  size_t size = 0;
  Access access;
  if (values) {
    lua_lock(L);
    if (L->top.p <= L->ci->func.p + 2) {
      lua_unlock(L);
      return luaL_argerror(L, 2, "value expected");
    }
    luaA_sharevalue(L, s2v(L->ci->func.p + 2));
    enterlocked(L, &access);
  }
  else {
    luaL_checklstring(L, 2, &size);
    luaL_argcheck(L, size <= LUA_PIPE_CHUNK_MAX, 2, "chunk exceeds 1024 bytes");
    enter(L, &access);
  }
  return sendlocked(L, &access, values, size);
}

static int sendchunk (lua_State *L) { return send(L, 0); }
int luaB_sendvalue (lua_State *L) { return send(L, 1); }

static int receivelocked (lua_State *L, Access *access) {
  Pipe *pipe = access->pipe;
  int values = pipe->values;
  Udata *owner = access->owner;
  if (!pipe->ready) {
    leave(L, access);
    goto eof;
  }
  pipe->calls++;
  for (;;) {
    if (pipe->count != 0) {
      TValue *chunk = &owner->uv[pipe->head].uv;
      size_t size = 0;
      if (!values && (!ttisstring(chunk) ||
          (size = tsslen(tsvalue(chunk))) > LUA_PIPE_CHUNK_MAX ||
          size > pipe->stats->bytes)) {
        discard(L, access);
        pipe->closed = 1;
        luaQ_wake(&pipe->changed, &pipe->waiters);
        retire(L, access);
        return luaL_error(L, "pipe storage was modified outside its operations");
      }
      /* Existing immutable chunk, transferred without allocating or copying the
      ** body. Preserve its root before retiring the slot. */
      setobj2s(L, L->top.p, chunk);
      api_incr_top(L);
      if (!values) {
        pipe->stats->bytes -= size;
        pipe->stats->received += size;
      }
      consume(L, pipe, chunk);
      retire(L, access);
      if (values) lua_pushboolean(L, 1);
      return 1 + values;
    }
    if (pipe->closed) {
      retire(L, access);
      break;
    }
    int result = waitforchange(L, access, &pipe->receiving, NULL);
    if (result == WAIT_EOF) break;
    if (result == WAIT_DELIVERED) return 2;
    if (result != WAIT_CHANGED) {
      wakedata(L, pipe);
      retire(L, access);
      waitfailure(L, result);
    }
  }
 eof:
  lua_pushnil(L);
  if (values) lua_pushboolean(L, 0);
  return 1 + values;
}

int luaB_receivemethod (lua_State *L) {
  Access access;
  enter(L, &access);
  return receivelocked(L, &access);
}

/* A host that just released a group of workers can let them fill a
** buffer before registering a wait. Retain the validated owner
** across stack edits, without a lease or mutex. An explicit finalizer
** can retire the transport before we reacquire object access. */
static void __attribute__((noinline)) yieldreceiver (lua_State *L, Access *access) {
  Pipe *pipe = access->pipe;
  endaccess(L, access);
  rootarguments(L, access, 0);
  luaSC_yieldbatch(L);
  luaA_begin(L, obj2gco(access->owner), &access->object);
  if (pipe->ready) locktransport(pipe);
}

static void pushreceipt (lua_State *L, const TValue *chunk) {
  setobj2s(L, L->top.p, chunk);
  L->top.p++;
  setbtvalue(s2v(L->top.p));
  L->top.p++;
}

/* Install one interruptible waiter before opening the userdata gate.
** A rendezvous sender publishes its ordinary user value so a debug edit
** or a competing call sees the same offer as on the locked path. */
static int firstwait (lua_State *L, Access *access, LuaExecution *execution,
                      int sending) {
  Pipe *pipe = access->pipe;
  LuaWorldScope scope;
  LuaStopWait wait;
  Delivery delivery = {0};
  LuaChannelTransfer transfer = {sending ? &access->owner->uv[0].uv
                                        : &access->value_root.value, 0};
  unsigned *waiting = sending ? &pipe->sending : &pipe->receiving;
  int result;
  lua_assert(pipe->calls == 0 && pipe->count == 0 && pipe->data.head == NULL);
  /* A debug write can leave an object in an empty channel. Overwriting
  ** it requires the ordinary barrier path before withdrawal. */
  if (sending && iscollectable(transfer.slot)) return -1;
  wait.mutex = &pipe->mutex;
  wait.waiter.link = sending ? &pipe->waiters : &pipe->data.head;
  wait.waiter.queue = sending ? NULL : &pipe->data;
  wait.waiter.transfer = &transfer;
  pipe->direct = luaSC_offerchannel(L, execution, &wait);
  if (pipe->direct == NULL) return -1;
  if (sending) {
    lua_assert(pipe->rendezvous && pipe->capacity == 1 && pipe->head == 0);
    luaA_store(L, transfer.slot, s2v(L->ci->func.p + 2));
    pipe->count = 1;
    pipe->pending = &delivery;
  }
  pipe->calls = *waiting = pipe->leased = 1;
  rootarguments(L, access, 0);
  endaccess(L, access);
  luaX_withdraw(L, &scope);
  luaSC_parkoffer(execution);
  if (transfer.committed) {
    luaW_restoreapi(scope);
    if (!sending) {
      pushreceipt(L, transfer.slot);
      api_check(L, L->top.p <= L->ci->top.p, "stack overflow");
    }
    releasewaitroots(L, access);
    return sending ? 0 : 2;
  }
  /* Join any stop observers before reacquiring the gate. The wait record
  ** stays live until locktransport clears the direct reference. */
  luaX_checksync(pthread_mutex_lock(&pipe->mutex));
  result = luaQ_retireoffer(L, &wait);
  (*waiting)--;
  luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
  luaW_restoreapi(scope);
  luaA_begin(L, obj2gco(access->owner), &access->object);
  locktransport(pipe);
  if (sending) {
    int waited = result == LUA_CHANNEL_STOPPED ? WAIT_STOPPED :
                 result == LUA_CHANNEL_CANCELLED ? WAIT_CANCELLED : WAIT_CHANGED;
    return finishdelivery(L, access, &delivery, waited);
  }
  if (result == LUA_CHANNEL_STOPPED ||
      (result == LUA_CHANNEL_CANCELLED && pipe->count == 0)) {
    wakedata(L, pipe);
    retire(L, access);
    waitfailure(L, result == LUA_CHANNEL_STOPPED ? WAIT_STOPPED : WAIT_CANCELLED);
  }
  pipe->calls--;
  return receivelocked(L, access);
}

enum { CHANNEL_FRESH, CHANNEL_LOCKED, CHANNEL_BATCH };

/* The VM has reserved stack space and a spare CallInfo. Install a real
** managed frame before a call can suspend, raise or expose its stack. */
static int __attribute__((noinline)) channelbody (lua_State *L, StkId func,
                 unsigned status, int sending, Udata *owner, Pipe *pipe,
                 int held, int mode) {
  LuaCallScope scope;
  Access access;
  int n;
  access.owner = owner;
  access.pipe = pipe;
  access.reservation = held;
  access.roots = 0;
  luaQ_begincall(L, 1, &scope);
  luaD_initframe(L, L->ci->next, func, status | CIST_C, L->top.p + LUA_MINSTACK);
  luaQ_entercall(L, &scope);
  if (mode == CHANNEL_BATCH) yieldreceiver(L, &access);
  else if (mode == CHANNEL_FRESH) {
    LuaExecution *e = scope.context->execution;
    if ((!sending || pipe->rendezvous) && !pipe->closed &&
        held == ACCESS_OWNED && e != NULL && e->scheduler != NULL &&
        (n = firstwait(L, &access, e, sending)) >= 0) {
      luaQ_leavecall(L, &scope);
      return n;
    }
    if (!sending && L->wake_count > 1 && held == ACCESS_OWNED &&
        pipe->capacity > 1 && !pipe->closed)
      yieldreceiver(L, &access);
    else luaX_checksync(pthread_mutex_lock(&pipe->mutex));
  }
  n = sending ? sendlocked(L, &access, 1, 0) : receivelocked(L, &access);
  luaQ_leavecall(L, &scope);
  return n;
}

/* A direct writer must finish without waiting or touching collector edges.
** The transport is private to the writer only while no wait lease exists.
** An unsuccessful probe leaves both the channel and Lua stack unchanged. */
static int trybuffer (lua_State *L, StkId func, Udata *owner, Pipe *pipe,
                      int sending) {
  if (pipe->ready && !pipe->leased && pipe->values && !pipe->rendezvous) {
    lua_assert(pipe->calls == 0);
    if (sending && !pipe->closed && pipe->count < pipe->capacity) {
      TValue *slot = tailslot(owner, pipe);
      if (!iscollectable(slot)) {
        luaA_store(L, slot, s2v(func + 2));
        pipe->count++;
        return 0;
      }
    }
    else if (!sending && pipe->count != 0) {
      TValue *chunk = &owner->uv[pipe->head].uv;
      if (!iscollectable(chunk)) {
        pushreceipt(L, chunk);
        __atomic_store_n(&chunk->tt_, LUA_VNIL, __ATOMIC_RELEASE);
        if (++pipe->head == pipe->capacity) pipe->head = 0;
        pipe->count--;
        return 2;
      }
    }
  }
  return -1;
}

/* Use the caller's admission for scalar sends and channel reads. A miss
** before admission returns -1. After admission the call runs exactly once,
** transferring the reservation to channelbody if it needs to wait. */
int luaB_trychannel (lua_State *L, StkId func, unsigned status, int sending) {
  Udata *owner;
  Pipe *pipe;
  int held, n = -1, burst = 0;
  unsigned delay = 1;
  if (L->top.p - func < 2 + sending || !ttisfulluserdata(s2v(func + 1)) ||
      (sending && iscollectable(s2v(func + 2)))) return -1;
  owner = uvalue(s2v(func + 1));
  if (owner->nuvalue == 0 || owner->len != pipesize(1)) return -1;
  luaC_tracepointer(L, obj2gco(owner));
  if (owner->nuvalue > 1) {
    uint64_t before;
    if (!sending && l_unlikely(L->wake_burst != 0)) {
      /* Count the entire burst, including groups published at polls.
      ** Reserve once so an active writer gets the usual bounded retry. */
      burst = L->wake_burst >= LUA_SC_WAKE_BATCH && luaX_execution(L) == NULL;
      L->wake_burst = 0;
      if (burst) goto reserve;
    }
    /* Keep short scalar transfers on their sequence instead of closing
    ** admission to every other writer. Report contention even when a
    ** retry succeeds so repeated conflicts still guide placement. */
    for (;;) {
      before = __atomic_load_n(&owner->sequence, __ATOMIC_RELAXED);
      if (!(before & 1) &&
          !__atomic_load_n(&owner->access.word, __ATOMIC_ACQUIRE) &&
          __atomic_compare_exchange_n(&owner->sequence, &before, before + 1,
                                      0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        break;
      if (delay > 128 || (delay == 1 &&
          __atomic_load_n(&G(L)->scheduler_slots, __ATOMIC_RELAXED) <= 2))
        goto reserve;
      if (delay == 1) luaSC_writeconflict(L, owner);
      for (unsigned i = 0; i < delay; i++) lua_spinpause();
      delay *= 2;
    }
    pipe = checkedpipe(L, owner);
    if (pipe == NULL) {
      __atomic_store_n(&owner->sequence, before + 2, __ATOMIC_RELEASE);
      return -1;
    }
    n = trybuffer(L, func, owner, pipe, sending);
    if (n < 0) {
      /* Never wait here. A competing gate owner may be waiting for
      ** us to publish the next even version. */
      held = luaA_tryownership(&owner->access, cast(uintptr_t, luaX_token(L)));
      if (held == ACCESS_OWNED) goto admitted;
    }
    __atomic_store_n(&owner->sequence, before + 2, __ATOMIC_RELEASE);
    if (n >= 0) return n;
  }
 reserve:
  /* Give a peer finishing withdrawal a bounded chance to release the gate. */
  for (unsigned retry = 0; ; ++retry) {
    held = luaA_tryuserdata(L, owner);
    if (held) break;
    if (retry == 32) return -1;
    if (retry == 0 && delay == 1) luaSC_writeconflict(L, owner);
    lua_spinpause();
  }
  pipe = checkedpipe(L, owner);
 admitted:
  if (pipe != NULL && pipe->ready && pipe->values) {
    /* The object reservation serializes new entrants. Only a call that
    ** dropped it to wait can touch the transport independently. */
    int locked = pipe->leased;
    lua_assert(locked || !pipe->rendezvous ||
               (pipe->count == 0 && pipe->pending == NULL));
    if (locked) {
      LuaWaiter *direct;
      /* A pending offer identifies a sender. The gate pins the record,
      ** but only a successful claim excludes an interrupt editing links
      ** under the mutex. */
      if (pipe->direct != NULL && sending == (pipe->pending == NULL) &&
          (direct = luaQ_claimoffer(L, pipe->direct)) != NULL) {
        lua_assert(pipe->calls == 1);
        pipe->direct = NULL;
        if (sending) {
          lua_assert(pipe->data.head == NULL && direct->queue == &pipe->data);
          setobj(L, direct->transfer->slot, s2v(func + 2));
          committransfer(L, pipe, direct, &pipe->receiving);
        }
        else {
          TValue *chunk = direct->transfer->slot;
          lua_assert(pipe->waiters == NULL && pipe->count == 1);
          /* A debug writer may have replaced the published scalar. */
          pushreceipt(L, chunk);
          luaC_tracevalue(L, chunk);
          __atomic_store_n(&chunk->tt_, LUA_VNIL, __ATOMIC_RELEASE);
          pipe->count = 0;
          pipe->pending = NULL;
          committransfer(L, pipe, direct, &pipe->sending);
        }
        pipe->leased = 0;
        luaA_enduserdata(L, owner, held);
        return sending ? 0 : 2;
      }
      locktransport(pipe);
    }
    lua_assert(locked || pipe->calls == 0);
    if (locked && sending && !pipe->closed && pipe->count == 0 &&
        handoff(L, pipe, s2v(func + 2)))
      n = 0;
    else if (burst && !locked && held == ACCESS_OWNED &&
             !pipe->closed && pipe->count * 2 < pipe->capacity)
      return channelbody(L, func, status, 0, owner, pipe, held, CHANNEL_BATCH);
    else if (!sending && pipe->count != 0) {
      TValue *chunk = &owner->uv[pipe->head].uv;
      pushreceipt(L, chunk);
      consume(L, pipe, chunk);
      n = 2;
    }
    else if (sending && !pipe->rendezvous && !pipe->closed &&
             pipe->count < pipe->capacity) {
      storechunk(L, owner, pipe, s2v(func + 2));
      wakepeer(L, pipe);
      n = 0;
    }
    else {
      /* The last sender can retire under the mutex alone. With both
      ** protections held, clear its lease before the next wait. */
      if (locked && pipe->calls == 0) {
        locked = pipe->leased = 0;
        luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
      }
      return channelbody(L, func, status, sending, owner, pipe, held,
                         locked ? CHANNEL_LOCKED : CHANNEL_FRESH);
    }
    if (locked) {
      if (pipe->calls == 0) pipe->leased = 0;
      luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
    }
  }
  luaA_enduserdata(L, owner, held);
  return n;
}

static int closepipe (lua_State *L, int finalizing) {
  Access access;
  Pipe *pipe = enter(L, &access);
  if (pipe->ready) {
    if (!finalizing && pipe->closed && pipe->values) {
      leave(L, &access);
      return luaL_error(L, "close of closed channel");
    }
    pipe->closed = 1;
    if (finalizing) {
      pipe->finalizing = 1;
      discard(L, &access);
    }
    else if (pipe->rendezvous) discard(L, &access);
    luaQ_wakeclosed(&pipe->changed, &pipe->waiters);
    pipe->space.tail = NULL;
    luaQ_wakeclosed(&pipe->changed, &pipe->space.head);
    pipe->data.tail = NULL;
    luaQ_wakeclosed(&pipe->changed, &pipe->data.head);
    /* Reuse retirement so explicit finalization and real GC obey one path. */
    pipe->calls++;
    retire(L, &access);
  }
  else leave(L, &access);
  lua_pushboolean(L, 1);
  return 1;
}
static int closemethod (lua_State *L) { return closepipe(L, 0); }
static int finalize (lua_State *L) { return closepipe(L, 1); }

static int stats (lua_State *L) {
  Access access;
  Pipe *pipe = enter(L, &access);
  unsigned capacity = pipe->capacity, sending = pipe->sending, receiving = pipe->receiving;
  /* Lua can call the pipe method with a channel as its receiver. */
  PipeStats measured = pipe->values ? (PipeStats){0} : *pipe->stats;
  int closed = pipe->closed, ready = pipe->ready;
  leave(L, &access);
  lua_createtable(L, 0, 9);
#define FIELD(name, value) \
  lua_pushinteger(L, cast(lua_Integer, (value))); lua_setfield(L, -2, (name))
  FIELD("capacity", capacity);
  FIELD("buffered_bytes", measured.bytes);
  FIELD("peak_bytes", measured.peak);
  FIELD("sent_bytes", measured.sent);
  FIELD("received_bytes", measured.received);
  FIELD("waiting_senders", sending);
  FIELD("waiting_receivers", receiving);
#undef FIELD
  lua_pushboolean(L, closed); lua_setfield(L, -2, "closed");
  lua_pushboolean(L, ready); lua_setfield(L, -2, "ready");
  return 1;
}

static int originalmethod (Table *mt, TValue *key, const char *name,
                           lua_CFunction method) {
  TValue value;
  return ttisshrstring(key) && tsvalue(key)->shrlen == 4 &&
         memcmp(getstr(tsvalue(key)), name, 4) == 0 &&
         luaH_getshortowned(mt, tsvalue(key), &value) == LUA_VMCF &&
         checktag(&value, LUA_VMCF) && fvalue(&value) == method;
}

static void metatable (lua_State *L, int values) {
  Table *shared;
  Table **cache = values ? &G(L)->channel_meta : &G(L)->pipe_meta;
  lua_lock(L);
  shared = __atomic_load_n(cache, __ATOMIC_ACQUIRE);
  if (shared != NULL) {
    sethvalue2s(L, L->top.p, shared);
    api_incr_top(L);
    lua_unlock(L);
    return;
  }
  lua_unlock(L);
  lua_newtable(L);
  lua_pushvalue(L, -1); lua_setfield(L, -2, "__index");
  luaQ_pushmanaged(L, values ? luaB_sendvalue : sendchunk, 0); lua_setfield(L, -2, "send");
  luaQ_pushmanaged(L, luaB_receivemethod, 0); lua_setfield(L, -2, "recv");
  luaQ_pushmanaged(L, closemethod, 0); lua_setfield(L, -2, "close");
  if (!values) { luaQ_pushmanaged(L, stats, 0); lua_setfield(L, -2, "stats"); }
  luaQ_pushmanaged(L, finalize, 0); lua_setfield(L, -2, "__gc");
  lua_pushstring(L, values ? "luthr.channel" : "luthr.chunk_pipe");
  lua_setfield(L, -2, "__name");
  lua_pushboolean(L, 0); lua_setfield(L, -2, "__metatable");
  /* Prove the original bindings while the table is private. All writers
  ** invalidate the direct index before modifying a published binding. */
  if (LUA_CHANNEL_METHOD_HINT && values) {
    lua_pushliteral(L, "send");
    lua_pushliteral(L, "recv");
  }
  lua_lock(L);
  if (LUA_CHANNEL_METHOD_HINT && values) {
    Table *mt = hvalue(s2v(L->top.p - 3));
    TValue index;
    if (luaA_localtable(L, mt) && mt->metatable == NULL &&
        luaH_getshortowned(mt, G(L)->tmname[TM_INDEX], &index) == LUA_VTABLE &&
        hvalue(&index) == mt &&
        originalmethod(mt, s2v(L->top.p - 2), "send", luaB_sendvalue) &&
        originalmethod(mt, s2v(L->top.p - 1), "recv", luaB_receivemethod))
      __atomic_fetch_or(&mt->flags, LUA_TABLE_DIRECT_INDEX, __ATOMIC_RELEASE);
    L->top.p -= 2;
  }
  luaA_share(L, obj2gco(hvalue(s2v(L->top.p - 1))));
  shared = NULL;
  if (!__atomic_compare_exchange_n(cache, &shared,
        hvalue(s2v(L->top.p - 1)), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    sethvalue2s(L, L->top.p - 1, shared);
  lua_unlock(L);
}

static void newpipe (lua_State *L, unsigned slots, int values, int rendezvous) {
  size_t size = pipesize(values);
  Pipe *pipe;
  Udata *owner;
  Table *mt;
  TValue value;
  if (!lua_checkstack(L, 8)) {
    lua_lock(L);
    luaM_error(L);
  }
  metatable(L, values);
  mt = cast(Table *, lua_topointer(L, -1));
  pipe = cast(Pipe *, lua_newuserdatauv(L, size, slots));
  memset(pipe, 0, size);
  pipe->identity = &identity;
  pipe->capacity = slots;
  pipe->values = values;
  pipe->rendezvous = rendezvous;
  if (pthread_mutex_init(&pipe->mutex, NULL) != 0) {
    lua_lock(L); luaM_error(L);
  }
  if (luaQ_initmonotoniccond(&pipe->changed) != 0) {
    luaX_checksync(pthread_mutex_destroy(&pipe->mutex));
    lua_lock(L); luaM_error(L);
  }
  pipe->ready = 1;
  owner = cast(Udata *, cast_charp(pipe) - udatamemoffset(slots));
  lua_lock(L);
  setuvalue(L, &value, owner);
  if (!luaA_bindprivateuserdata(L, owner, mt))
    luaA_setmetatable(L, &value, mt);
  setobjs2s(L, L->top.p - 2, L->top.p - 1);
  L->top.p--;
  lua_unlock(L);
}

void luaP_newpipe (lua_State *L, unsigned slots) {
  if (slots > LUA_PIPE_SLOTS_MAX)
    luaL_error(L, "pipe capacity exceeds 64 chunks");
  newpipe(L, slots != 0 ? slots : 1, 0, 0);
}

int luaP_newchannel (lua_State *L) {
  lua_Integer capacity = luaL_optinteger(L, 1, 0);
  luaL_argcheck(L, capacity >= 0 && capacity < SHRT_MAX, 1,
                "channel capacity out of range");
  newpipe(L, capacity != 0 ? cast_uint(capacity) : 1, 1, capacity == 0);
  return 1;
}
