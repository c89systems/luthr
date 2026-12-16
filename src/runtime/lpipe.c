/* Bounded, task-aware pipes and value channels. See Copyright Notice in lua.h */
#define lpipe_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>
#include <limits.h>
#include "lapi.h"
#include "laccess.h"
#include "lauxlib.h"
#include "lbuiltin.h"
#include "ldo.h"
#include "lgc.h"
#include "lmem.h"
#include "lpipe.h"
#include "lroots.h"
#include "ltask.h"

static const char identity;
enum { WAIT_CHANGED, WAIT_STOPPED, WAIT_CANCELLED, WAIT_INTERRUPTED, WAIT_EOF,
       WAIT_DELIVERED };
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
  unsigned capacity, head, count, calls, sending, receiving;
  Delivery *pending;  /* sender's live stack record during a rendezvous */
  lu_byte ready, closed, finalizing, values, rendezvous;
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

static Pipe *enterlocked (lua_State *L, Access *access) {
  Udata *owner;
  if (L->top.p <= L->ci->func.p + 1 ||
      !ttisfulluserdata(s2v(L->ci->func.p + 1))) {
    lua_unlock(L);
    luaL_argerror(L, 1, "pipe or channel expected");
  }
  owner = uvalue(s2v(L->ci->func.p + 1));
  luaA_begin(L, obj2gco(owner), &access->object);
  access->owner = owner;
  access->pipe = checkedpipe(L, owner);
  access->roots = 0;
  if (access->pipe == NULL) {
    luaA_end(L, &access->object);
    lua_unlock(L);
    luaL_argerror(L, 1, "pipe or channel expected");
  }
  if (access->pipe->ready)
    luaX_checksync(pthread_mutex_lock(&access->pipe->mutex));
  return access->pipe;
}

static Pipe *enter (lua_State *L, Access *access) {
  lua_lock(L);
  return enterlocked(L, access);
}

static void releasewaitroots (lua_State *L, Access *access) {
  if (access->roots == 2) luaR_poproot(L, &access->value_root);
  if (access->roots != 0) luaR_poproot(L, &access->owner_root);
}

static void leave (lua_State *L, Access *access) {
  if (access->pipe->ready)
    luaX_checksync(pthread_mutex_unlock(&access->pipe->mutex));
  luaA_end(L, &access->object);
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
  if (pipe->calls == 0 && pipe->finalizing) {
    lua_assert(pipe->waiters == NULL && pipe->sending == 0 && pipe->receiving == 0);
    pipe->ready = 0;
    luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
    luaX_checksync(pthread_cond_destroy(&pipe->changed));
    luaX_checksync(pthread_mutex_destroy(&pipe->mutex));
  }
  leave(L, access);
}

static int waitforchange (lua_State *L, Access *access, unsigned *waiting,
                          const Delivery *delivery) {
  Pipe *pipe = access->pipe;
  LuaWorldScope scope;
  int sending = waiting == &pipe->sending;
  int result = WAIT_CHANGED, retired = 0;
  (*waiting)++;
  luaA_end(L, &access->object);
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
  /* Withdrawal can reclaim and park. The active call and native root
  ** retain the transport while we release its mutex around that boundary. */
  luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
  scope = luaW_suspendapi();
  if (scope.api_region == NULL) lua_unlock(L);
  luaX_checksync(pthread_mutex_lock(&pipe->mutex));
  /* A peer can make progress before we register a waiter. Recheck the
  ** predicate under the same mutex so its wake cannot be lost. */
  if (!pipe->closed && (delivery != NULL ? !delivery->received :
      sending ? pipe->count == pipe->capacity : pipe->count == 0)) {
    if (G(L)->cli_interrupt != NULL && luaQ_current() == NULL &&
        !__atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE)) {
      if (luaQ_waitcli(L, &pipe->mutex, &pipe->changed, &pipe->waiters))
        result = WAIT_INTERRUPTED;
    }
    else {
      TValue *receiver = !sending && pipe->rendezvous
                         ? &access->value_root.value : NULL;
      int waited;
      if (receiver != NULL) setempty(receiver);
      waited = luaQ_waitchannel(L, &pipe->mutex, &pipe->changed,
                                &pipe->waiters, receiver);
      /* The transfer committed under the mutex before a subsequent close
      ** or cancellation. A nil message is distinct from an empty receipt. */
      if (receiver != NULL && !checktag(receiver, LUA_VEMPTY))
        result = WAIT_DELIVERED;
      else if (waited == LUA_CHANNEL_STOPPED) result = WAIT_STOPPED;
      /* Cleanup cancellation can race a peer's final delivery. */
      else if (waited == LUA_CHANNEL_CANCELLED &&
               (delivery != NULL ? !delivery->received :
                                   sending || pipe->count == 0))
        result = WAIT_CANCELLED;
    }
  }
  (*waiting)--;
  /* A delivered scalar already belongs to this receiver. Neither it nor a
  ** drained close needs another transport lookup. Only retire() may destroy
  ** the mutex of a finalizing pipe, under the object gate. */
  if (!pipe->finalizing && (result == WAIT_DELIVERED ||
      (result == WAIT_CHANGED && !sending && pipe->closed && pipe->count == 0))) {
    lua_assert(pipe->calls != 0);
    pipe->calls--;
    retired = 1;
    if (result == WAIT_CHANGED) result = WAIT_EOF;
  }
  luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
  luaW_restoreapi(scope);
  lua_lock(L);
  if (result == WAIT_DELIVERED) {
    setobj2s(L, L->top.p, &access->value_root.value);
    api_incr_top(L);
    setbtvalue(s2v(L->top.p));
    api_incr_top(L);
  }
  if (retired) {
    releasewaitroots(L, access);
    lua_unlock(L);
  }
  else {
    /* A metatable change affects new calls but cannot invalidate this lease. */
    luaA_begin(L, obj2gco(access->owner), &access->object);
    lua_assert(pipe->ready && pipe->calls != 0);
    luaX_checksync(pthread_mutex_lock(&pipe->mutex));
    if (result == WAIT_DELIVERED) retire(L, access);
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

/* A linked task owns its parked call's storage until it reacquires the
** transport mutex. Only noncollectable values can live there without a GC
** root. Contended waits keep the usual wake and selection protocol. */
static int handoff (lua_State *L, Pipe *pipe, const TValue *value) {
  LuaWaiter *peer = pipe->waiters;
  LuaTaskRoot *task;
  if (peer == NULL || peer->next != NULL || peer->receiver == NULL ||
      iscollectable(value)) return 0;
  task = __atomic_load_n(&peer->execution->task, __ATOMIC_ACQUIRE);
  if (__atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE)) return 0;
  setobj(L, peer->receiver, value);
  luaQ_takewaiter(peer);
  luaQ_wakewaiter(peer);
  return 1;
}

/* The caller's stack retains the arguments throughout this non-parking
** attempt. The object reservation protects admission and mutex lifetime.
** Leave all errors, waits and collectable value transfers to send(). */
int luaB_trysend (lua_State *L, StkId func) {
  Udata *owner;
  Pipe *pipe;
  int held, sent = 0;
  if (L->top.p - func < 3 || !ttisfulluserdata(s2v(func + 1)) ||
      iscollectable(s2v(func + 2))) return 0;
  owner = uvalue(s2v(func + 1));
  if (owner->nuvalue != 1 || owner->len != pipesize(1)) return 0;
  luaC_tracepointer(L, obj2gco(owner));
  held = luaA_tryscan(L, obj2gco(owner));
  if (!held) return 0;
  pipe = checkedpipe(L, owner);
  if (pipe != NULL && pipe->ready && pipe->values && pipe->rendezvous) {
    luaX_checksync(pthread_mutex_lock(&pipe->mutex));
    if (!pipe->closed && pipe->count == 0)
      sent = handoff(L, pipe, s2v(func + 2));
    luaX_checksync(pthread_mutex_unlock(&pipe->mutex));
  }
  luaA_endscan(L, obj2gco(owner), held);
  return sent;
}

static int send (lua_State *L, int values) {
  size_t size = 0;
  Access access;
  Udata *owner;
  Pipe *pipe;
  if (values) {
    lua_lock(L);
    if (L->top.p <= L->ci->func.p + 2) {
      lua_unlock(L);
      return luaL_argerror(L, 2, "value expected");
    }
    luaA_sharevalue(L, s2v(L->ci->func.p + 2));
    pipe = enterlocked(L, &access);
  }
  else {
    luaL_checklstring(L, 2, &size);
    luaL_argcheck(L, size <= LUA_PIPE_CHUNK_MAX, 2, "chunk exceeds 1024 bytes");
    pipe = enter(L, &access);
  }
  owner = access.owner;
  if (!pipe->ready || pipe->values != values) {
    int mismatch = pipe->values != values;
    leave(L, &access);
    return luaL_error(L, mismatch ? "wrong transport for send" : "send on closed pipe or channel");
  }
  pipe->calls++;
  for (;;) {
    if (pipe->closed) {
      retire(L, &access);
      return luaL_error(L, values ? "send on closed channel" : "pipe is closed");
    }
    if (pipe->count < pipe->capacity) {
      const TValue *chunk = access.roots == 2 ? &access.value_root.value :
                                               s2v(L->ci->func.p + 2);
      unsigned slot = (pipe->head + pipe->count) % pipe->capacity;
      Delivery delivery = {0};
      int waited = WAIT_CHANGED;
      lua_assert(values || (ttisstring(chunk) && tsslen(tsvalue(chunk)) == size));
      if (pipe->rendezvous && handoff(L, pipe, chunk)) {
        retire(L, &access);
        return 0;
      }
      luaC_prewrite(L, &owner->uv[slot].uv, chunk);
      luaA_store(L, &owner->uv[slot].uv, chunk);
      luaC_barrier(L, owner, chunk);
      pipe->count++;
      if (!values) {
        PipeStats *stats = pipe->stats;
        stats->bytes += size;
        if (stats->peak < stats->bytes) stats->peak = stats->bytes;
        stats->sent += size;
      }
      if (pipe->rendezvous) pipe->pending = &delivery;
      luaQ_wake(&pipe->changed, &pipe->waiters);
      while (pipe->rendezvous && !delivery.received && !pipe->closed) {
        waited = waitforchange(L, &access, &pipe->sending, &delivery);
        if (waited != WAIT_CHANGED) break;
      }
      /* Commit delivery or withdraw the offer under one transport lock.
      ** A peer may have taken the offer while the sender reacquired it. */
      if (delivery.received) waited = WAIT_CHANGED;
      if (pipe->pending == &delivery) {
        discard(L, &access);
        luaQ_wake(&pipe->changed, &pipe->waiters);
      }
      {
        int sent = !pipe->rendezvous || delivery.received;
        retire(L, &access);
        if (waited != WAIT_CHANGED) waitfailure(L, waited);
        if (!sent) return luaL_error(L, "send on closed channel");
      }
      if (values) return 0;
      lua_pushinteger(L, cast(lua_Integer, size));
      return 1;
    }
    int waited = waitforchange(L, &access, &pipe->sending, NULL);
    if (waited != WAIT_CHANGED) {
      retire(L, &access);
      waitfailure(L, waited);
    }
  }
}
static int sendchunk (lua_State *L) { return send(L, 0); }
int luaB_sendvalue (lua_State *L) { return send(L, 1); }

static int receivemethod (lua_State *L) {
  Access access;
  Pipe *pipe = enter(L, &access);
  int values = pipe->values;
  Udata *owner = access.owner;
  if (!pipe->ready) {
    leave(L, &access);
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
        discard(L, &access);
        pipe->closed = 1;
        luaQ_wake(&pipe->changed, &pipe->waiters);
        retire(L, &access);
        return luaL_error(L, "pipe storage was modified outside its operations");
      }
      /* Existing immutable chunk, transferred without allocating or copying the
      ** body. Preserve its root before retiring the slot. */
      setobj2s(L, L->top.p, chunk);
      api_incr_top(L);
      luaC_tracevalue(L, chunk);
      __atomic_store_n(&chunk->tt_, LUA_VNIL, __ATOMIC_RELEASE);
      pipe->head = (pipe->head + 1) % pipe->capacity;
      pipe->count--;
      if (!values) {
        pipe->stats->bytes -= size;
        pipe->stats->received += size;
      }
      if (pipe->pending != NULL) {
        pipe->pending->received = 1;
        pipe->pending = NULL;
      }
      luaQ_wake(&pipe->changed, &pipe->waiters);
      retire(L, &access);
      if (values) lua_pushboolean(L, 1);
      return 1 + values;
    }
    if (pipe->closed) {
      retire(L, &access);
      break;
    }
    int result = waitforchange(L, &access, &pipe->receiving, NULL);
    if (result == WAIT_EOF) break;
    if (result == WAIT_DELIVERED) return 2;
    if (result != WAIT_CHANGED) {
      retire(L, &access);
      waitfailure(L, result);
    }
  }
 eof:
  lua_pushnil(L);
  if (values) lua_pushboolean(L, 0);
  return 1 + values;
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
  luaQ_pushmanaged(L, receivemethod, 0); lua_setfield(L, -2, "recv");
  luaQ_pushmanaged(L, closemethod, 0); lua_setfield(L, -2, "close");
  if (!values) { luaQ_pushmanaged(L, stats, 0); lua_setfield(L, -2, "stats"); }
  luaQ_pushmanaged(L, finalize, 0); lua_setfield(L, -2, "__gc");
  lua_pushstring(L, values ? "luthr.channel" : "luthr.chunk_pipe");
  lua_setfield(L, -2, "__name");
  lua_pushboolean(L, 0); lua_setfield(L, -2, "__metatable");
  lua_lock(L);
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
