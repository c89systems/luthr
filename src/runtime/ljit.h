/* Native execution of bounded bytecode loops. See lua.h for license. */
#ifndef ljit_h
#define ljit_h

#include "ldo.h"

typedef struct LuaLoopFrame {
  lua_State *thread;
  CallInfo *call;
  StkId base;
  LClosure *closure;
  const Instruction *entry;
  NativeStackContext *detached;
  unsigned bounded;
  unsigned stack_only, stack_ticket;
  unsigned index_hint;
} LuaLoopFrame;

typedef unsigned (*LuaLoopCode)(LuaLoopFrame *frame);
typedef unsigned (*LuaCallCode)(lua_State *L, StkId base, LClosure *closure);

/* The publishing carrier cleans and invalidates the code pages. The calling
** carrier still needs an instruction synchronization event after acquisition. */
l_sinline unsigned luaJ_runcall (uintptr_t code, lua_State *L, StkId base,
                                  LClosure *closure) {
#if defined(__aarch64__) && defined(__linux__)
  __asm__ volatile ("isb" ::: "memory");
#endif
  return cast(LuaCallCode, code)(L, base, closure);
}

enum { LUA_LOOP_COLD, LUA_LOOP_BUILDING, LUA_LOOP_UNAVAILABLE };
enum { LUA_LOOP_MAX_WORDS = 64 };
enum { LUA_NATIVE_CALL_WORDS = 32 };
/* Managed call bodies can be replayed because they only read shared state. */
enum {
  LUA_LOOP_BOUNDED = 1, LUA_CALL_READS_STORAGE = 2, LUA_CALL_MANAGED = 4,
  LUA_LOOP_STACK_ONLY = 8, LUA_LOOP_FILL_TABLES = 16, LUA_LOOP_FILL_INTS = 32,
  LUA_LOOP_METHOD = 64, LUA_LOOP_FILL_RECORDS = 128,
  LUA_LOOP_METHOD_SHIFT = 8  /* receiver register */
};

struct LuaRecordFill;
LUAI_FUNC int luaJ_recordfill (const Proto *, const Instruction *, unsigned,
                               struct LuaRecordFill *);

typedef struct LuaLoopSite {
  int pc;
  unsigned words;
  union {
    unsigned hits;
    uint32_t captureadds;  /* start PCs of portable callback increments */
  };
  unsigned short flags;
  unsigned short fallback;  /* interpreter dispatch at the loop's entry */
  uintptr_t entry;  /* atomic: cold, compiling, unavailable, or executable */
  void *allocation;  /* owns the executable bytes and their alignment pad */
  size_t allocsize;
  size_t codesize;  /* whole, protected pages within the allocation */
} LuaLoopSite;

LUAI_FUNC void luaJ_lower (lua_State *L, Proto *p);
LUAI_FUNC void luaJ_freeloops (lua_State *L, Proto *p, int retire);
LUAI_FUNC LuaLoopSite *luaJ_loopat (const Proto *p, int pc);
LUAI_FUNC uintptr_t luaJ_prepare (lua_State *L, Proto *p, LuaLoopSite *site);
LUAI_FUNC int luaV_loopnewtable (LuaLoopFrame *frame, unsigned offset);
LUAI_FUNC int luaV_trylooprecord (LuaLoopFrame *, const LuaRecordSite *, unsigned);
LUAI_FUNC int luaD_loopfieldmethod (LuaLoopFrame *frame, const TValue *object,
                                     const TValue *key, unsigned offset,
                                     uintptr_t field);
#if !defined(HARDSTACKTESTS)
LUAI_FUNC void luaD_leaveloopstack (LuaLoopFrame *frame);
LUAI_FUNC int luaD_tryloopcall (LuaLoopFrame *frame, StkId function,
                               unsigned offset, LuaArgumentPublisher publish);
LUAI_FUNC int luaD_tryloopresults (LuaLoopFrame *frame, StkId function,
                                  unsigned offset, LuaArgumentPublisher publish);
#endif
LUAI_FUNC int luaJ_emit (const Proto *p, const LuaLoopSite *site,
                        unsigned char *code, size_t capacity);
LUAI_FUNC int luaJ_emitcall (const Proto *p, unsigned char *code,
                            size_t capacity);
LUAI_FUNC uint32_t luaJ_portableincrements (const Proto *p);
LUAI_FUNC unsigned luaJ_portablecall (lua_State *L, StkId base, LClosure *closure);

#endif
