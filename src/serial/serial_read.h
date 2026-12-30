#ifndef serial_read_h
#define serial_read_h
#include "lstate.h"

enum {
  SERIAL_REGISTERS = 16,
  SERIAL_INSTRUCTIONS = 24,
  SERIAL_EFFECT_REGISTERS = 8,
  SERIAL_EFFECT_CAPTURES = 4,
  SERIAL_CAPTURE_SPAN = 3,
  SERIAL_LOOKUP_REGISTERS = 8,
  SERIAL_VECTOR_WIDTH = 8,
  SERIAL_WRITES_CAPTURES = -2
};

typedef int (*SerialNative)(StkId args, TValue *result);
typedef int (*SerialLookup)(lua_State *L, const LClosure *closure, StkId func,
                            int mask, int wanted);
typedef int (*SerialEffects)(StkId args, TValue *pending,
                             const LClosure *closure);
typedef int (*SerialLoop)(lua_State *L, CallInfo *ci, StkId base);
typedef struct SerialCallback SerialCallback;

typedef struct SerialProto {
  Proto base;
  union {
    SerialNative native;
    SerialCallback *callback;
  };
  ls_byte read_length;
  lu_byte hook_steps;
  lu_byte result_register;
  lu_byte native_lookup;
  unsigned short loop_body;
  unsigned short arithmetic_body;
  unsigned guarded_reads;
  unsigned short callback_size;
  unsigned short record_body;
} SerialProto;

/* Classify the immutable code after compilation or binary loading. */
LUAI_FUNC void serialreadprepare(lua_State *L, Proto *p);
LUAI_FUNC SerialNative serialcompile(lua_State *L, const Proto *p, int length,
                                     unsigned reachable);
LUAI_FUNC SerialNative serialcompilelookup(lua_State *L, const Proto *p,
                                           int length);
LUAI_FUNC int seriallookupresults(lua_State *L, StkId func, int mask,
                                 int wanted, unsigned count_and_steps,
                                 const TValue *values);
LUAI_FUNC SerialNative serialcompileloop(lua_State *L, const Proto *p,
                                         unsigned short *body);
LUAI_FUNC void serialfreecompiled(lua_State *L, SerialProto *proto);
LUAI_FUNC SerialCallback *serialcallbackprepare(lua_State *L, const Proto *p);
LUAI_FUNC size_t serialcallbacksize(const SerialCallback *plan);
LUAI_FUNC void serialcallbackfree(lua_State *L, SerialCallback *plan);
LUAI_FUNC int serialcallbackrun(lua_State *L, LClosure *closure, StkId func,
                                int nargs, int wanted);
LUAI_FUNC void serialitercall(lua_State *L, StkId func, int nresults);
LUAI_FUNC StkId serialloopcall(lua_State *L, CallInfo *ci,
                               const Instruction *pc, StkId func, unsigned args,
                               unsigned results);
LUAI_FUNC unsigned short serialarithmeticprepare(const Proto *p,
                                                  unsigned short *record_body);
LUAI_FUNC const Instruction *serialarithmeticloop(lua_State *L, CallInfo *ci,
                                               const Proto *p, StkId base,
                                               const Instruction *first);
LUAI_FUNC const Instruction *serialmodularloop(lua_State *L, CallInfo *ci,
                                              const Proto *p, StkId base,
                                              const Instruction *first);
LUAI_FUNC const Instruction *serialcaptureloop(lua_State *L, CallInfo *ci,
                                               const Proto *p, StkId base,
                                               const Instruction *first);
LUAI_FUNC int serialvectorcandidate(const Proto *p, const Instruction *first);
LUAI_FUNC const Instruction *serialvectorloop(lua_State *L, CallInfo *ci,
                                              const Proto *p, StkId base,
                                              const Instruction *first);
LUAI_FUNC int serialfieldcandidate(const Proto *p, const Instruction *first);
LUAI_FUNC const Instruction *serialfieldloop(lua_State *L, CallInfo *ci,
                                             const Proto *p, StkId base,
                                             const Instruction *first);
LUAI_FUNC int serialrecordcandidate(const Proto *p, const Instruction *first);
LUAI_FUNC const Instruction *serialrecordfill(lua_State *L, CallInfo *ci,
                                             const Proto *p,
                                             const Instruction *first);

/* Evaluate a verified straight-line call and commit its results on success.
** A failed guard leaves the Lua stack, hooks, and upvalues untouched. */
LUAI_FUNC int serialread(lua_State *L, LClosure *closure, StkId func, int nargs,
                         int wanted);

LUAI_FUNC int serialwrite(lua_State *L, LClosure *closure, StkId func,
                          int nargs, int wanted);
LUAI_FUNC int luaB_pcall(lua_State *L);
LUAI_FUNC int luaB_assert(lua_State *L);
LUAI_FUNC int luaB_yield(lua_State *L);
LUAI_FUNC int serialyield(lua_State *L, CallInfo *caller, StkId func, int wanted);
LUAI_FUNC int serialprotected(lua_State *L, StkId callee, StkId dest,
                              int wanted);

l_sinline int serialtryclosure(lua_State *L, LClosure *closure, StkId func,
                               int nargs, int wanted) {
  int length = cast(const SerialProto *, closure->p)->read_length;
  if (length > 0)
    return serialread(L, closure, func, nargs, wanted);
  return length == SERIAL_WRITES_CAPTURES &&
         serialwrite(L, closure, func, nargs, wanted);
}

l_sinline int serialtrycall(lua_State *L, StkId func, int nargs, int wanted) {
  if (!ttisLclosure(s2v(func)))
    return 0;
  return serialtryclosure(L, clLvalue(s2v(func)), func, nargs, wanted);
}

#endif
