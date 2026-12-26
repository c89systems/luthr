/*
** $Id: lobject.h $
** Type definitions for Lua objects
** See Copyright Notice in lua.h
*/


#ifndef lobject_h
#define lobject_h


#include <stdarg.h>


#include "llimits.h"
#include "lua.h"
#include "lgate.h"

typedef struct LuaObjectLock {
  uintptr_t word;  /* aligned logical owner and a wait-queue notification bit */
} LuaObjectLock;

#define LUA_OBJECT_WAITING cast(uintptr_t, 1)
#define luaA_initlock(lock) ((lock)->word = 0)

l_sinline void *luaA_lockowner (const LuaObjectLock *lock) {
  return cast(void *, __atomic_load_n(&lock->word, __ATOMIC_SEQ_CST) &
                      ~LUA_OBJECT_WAITING);
}

/*
** Extra types for collectable non-values
*/
#define LUA_TUPVAL	LUA_NUMTYPES  /* upvalues */
#define LUA_TPROTO	(LUA_NUMTYPES+1)  /* function prototypes */
#define LUA_TDEADKEY	(LUA_NUMTYPES+2)  /* removed keys in tables */
#define LUA_TDEADSTR	(LUA_NUMTYPES+3)  /* removed short key with its hash */



/*
** number of all possible types (including LUA_TNONE but excluding DEADKEY)
*/
#define LUA_TOTALTYPES		(LUA_TPROTO + 2)


/*
** tags for Tagged Values have the following use of bits:
** bits 0-3: actual tag (a LUA_T* constant)
** bits 4-5: variant bits
** bit 6: whether value is collectable
** bit 7: eligible for a direct call (managed light C functions only)
*/

/* add variant bits to a type */
#define makevariant(t,v)	((t) | ((v) << 4))



/*
** Union of all Lua values
*/
typedef union Value {
  struct GCObject *gc;    /* collectable objects */
  void *p;         /* light userdata */
  lua_CFunction f; /* light C functions */
  lua_Integer i;   /* integer numbers */
  uint64_t bits;   /* single-word storage for packed record values */
  lua_Number n;    /* float numbers */
  /* not used, but may avoid warnings for uninitialized value */
  lu_byte ub;
} Value;

/* Both supported compilers accept a mutable input to the generic builtin. */
l_sinline void luaO_storevalue (Value *target, Value value) {
  __atomic_store(target, &value, __ATOMIC_RELEASE);
}


/*
** Tagged Values. This is the basic representation of values in Lua:
** an actual value plus a tag with its type.
*/

#define TValuefields	Value value_; lu_byte tt_

typedef struct TValue {
  TValuefields;
} TValue;


#define val_(o)		((o)->value_)
#define valraw(o)	(val_(o))


/* raw type tag of a TValue */
#define rawtt(o)	((o)->tt_)

/* tag with no variants (bits 0-3) */
#define novariant(t)	((t) & 0x0F)

/* type tag of a TValue (bits 0-3 for tags + variant bits 4-5) */
#define withvariant(t)	((t) & 0x3F)
#define ttypetag(o)	withvariant(rawtt(o))

/* type of a TValue */
#define ttype(o)	(novariant(rawtt(o)))


/* Macros to test type */
#define checktag(o,t)		(rawtt(o) == (t))
#define checktype(o,t)		(ttype(o) == (t))


/* Macros for internal tests */

/* collectable object has the same tag as the original value */
#define righttt(obj)		(ttypetag(obj) == gcvalue(obj)->tt)

/*
** Any value being manipulated by the program either is non
** collectable, or the collectable object has the right tag
** and it is not dead. The option 'L == NULL' allows other
** macros using this one to be used where L is not available.
*/
#define checkliveness(L,obj) \
	((void)L, lua_longassert(!iscollectable(obj) || \
		(righttt(obj) && (L == NULL || !isdead(G(L),gcvalue(obj))))))


/* Macros to set values */

/* set a value's tag */
#define settt_(o,t)	((o)->tt_=(t))


/* main macro to copy values (from 'obj2' to 'obj1') */
#define setobj(L,obj1,obj2) \
	{ TValue *io1=(obj1); const TValue *io2=(obj2); \
          io1->value_ = io2->value_; settt_(io1, io2->tt_); \
	  checkliveness(L,io1); lua_assert(!isnonstrictnil(io1)); }

/*
** Different types of assignments, according to source and destination.
** (They are mostly equal now, but may be different in the future.)
*/

/* from stack to stack */
#define setobjs2s(L,o1,o2)	setobj(L,s2v(o1),s2v(o2))
/* to stack (not from same stack) */
#define setobj2s(L,o1,o2)	setobj(L,s2v(o1),o2)
/* from table to same table */
#define setobjt2t	setobj2t
/* to new object */
#define setobj2n	setobj
/* to table */
#define setobj2t(L,obj1,obj2) \
  { TValue *io1=(obj1); const TValue *io2=(obj2); \
    luaO_storevalue(&io1->value_, io2->value_); \
    __atomic_store_n(&io1->tt_, io2->tt_, __ATOMIC_RELEASE); \
    checkliveness(L,io1); lua_assert(!isnonstrictnil(io1)); }


/*
** Entries in a Lua stack. Field 'tbclist' forms a list of all
** to-be-closed variables active in this stack. Dummy entries are
** used when the distance between two tbc variables does not fit
** in an unsigned short. They are represented by delta==0, and
** their real delta is always the maximum value that fits in
** that field.
*/
typedef union StackValue {
  TValue val;
  struct {
    TValuefields;
    unsigned short delta;
  } tbclist;
} StackValue;


/* index to stack elements */
typedef StackValue *StkId;


typedef struct {
  StkId p;
} StackPointer;


/* convert a 'StackValue' to a 'TValue' */
#define s2v(o)	(&(o)->val)



/*
** {==================================================================
** Nil
** ===================================================================
*/

/* Standard nil */
#define LUA_VNIL	makevariant(LUA_TNIL, 0)

/* Empty slot (which might be different from a slot containing nil) */
#define LUA_VEMPTY	makevariant(LUA_TNIL, 1)

/* Value returned for a key not found in a table (absent key) */
#define LUA_VABSTKEY	makevariant(LUA_TNIL, 2)

/* macro to test for (any kind of) nil */
#define ttisnil(v)		checktype((v), LUA_TNIL)

/*
** Macro to test the result of a table access. Formally, it should
** distinguish between LUA_VEMPTY/LUA_VABSTKEY and
** other tags. As currently nil is equivalent to LUA_VEMPTY, it is
** simpler to just test whether the value is nil.
*/
#define tagisempty(tag)		(novariant(tag) == LUA_TNIL)


/* macro to test for a standard nil */
#define ttisstrictnil(o)	checktag((o), LUA_VNIL)


#define setnilvalue(obj)	settt_(obj, LUA_VNIL)
#define setnilvalue2s(stk)	setnilvalue(s2v(stk))


#define isabstkey(v)		checktag((v), LUA_VABSTKEY)


/*
** macro to detect non-standard nils (used only in assertions)
*/
#define isnonstrictnil(v)	(ttisnil(v) && !ttisstrictnil(v))


/*
** By default, entries with any kind of nil are considered empty.
** (In any definition, values associated with absent keys must also
** be accepted as empty.)
*/
#define isempty(v)		ttisnil(v)


/* macro defining a value corresponding to an absent key */
#define ABSTKEYCONSTANT		{NULL}, LUA_VABSTKEY


/* mark an entry as empty */
#define setempty(v) __atomic_store_n(&(v)->tt_, LUA_VEMPTY, __ATOMIC_RELEASE)



/* }================================================================== */


/*
** {==================================================================
** Booleans
** ===================================================================
*/


#define LUA_VFALSE	makevariant(LUA_TBOOLEAN, 0)
#define LUA_VTRUE	makevariant(LUA_TBOOLEAN, 1)

#define ttisboolean(o)		checktype((o), LUA_TBOOLEAN)
#define ttisfalse(o)		checktag((o), LUA_VFALSE)
#define ttistrue(o)		checktag((o), LUA_VTRUE)


#define l_isfalse(o)	(ttisfalse(o) || ttisnil(o))
l_sinline int tagisfalse (lu_byte tag) {
  return tag == LUA_VFALSE || novariant(tag) == LUA_TNIL;
}



#define setbfvalue(obj)		settt_(obj, LUA_VFALSE)
#define setbtvalue(obj)		settt_(obj, LUA_VTRUE)

/* }================================================================== */


/*
** {==================================================================
** Threads
** ===================================================================
*/

#define LUA_VTHREAD		makevariant(LUA_TTHREAD, 0)

#define ttisthread(o)		checktag((o), ctb(LUA_VTHREAD))

#define thvalue(o)	check_exp(ttisthread(o), gco2th(val_(o).gc))

#define setthvalue(L,obj,x) \
  { TValue *io = (obj); lua_State *x_ = (x); \
    val_(io).gc = obj2gco(x_); settt_(io, ctb(LUA_VTHREAD)); \
    checkliveness(L,io); }

#define setthvalue2s(L,o,t)	setthvalue(L,s2v(o),t)

/* }================================================================== */


/*
** {==================================================================
** Collectable Objects
** ===================================================================
*/

/*
** Common Header for all collectable objects (in macro form, to be
** included in other objects)
*/
#define CommonHeader	struct GCObject *next; lu_byte tt; lu_byte marked


/* Common type for all collectable objects */
typedef struct GCObject {
  CommonHeader;
} GCObject;

#define LUA_OBJECT_SHARED cast(uintptr_t, 1)


/* Bit mark for collectable types */
#define BIT_ISCOLLECTABLE	(1 << 6)

#define iscollectable(o)	(rawtt(o) & BIT_ISCOLLECTABLE)

/* mark a tag as collectable */
#define ctb(t)			((t) | BIT_ISCOLLECTABLE)

#define gcvalue(o)	check_exp(iscollectable(o), val_(o).gc)

#define gcvalueraw(v)	((v).gc)

#define setgcovalue(L,obj,x) \
  { TValue *io = (obj); GCObject *i_g=(x); \
    val_(io).gc = i_g; settt_(io, ctb(i_g->tt)); }

/* }================================================================== */


/*
** {==================================================================
** Numbers
** ===================================================================
*/

/* Variant tags for numbers */
#define LUA_VNUMINT	makevariant(LUA_TNUMBER, 0)  /* integer numbers */
#define LUA_VNUMFLT	makevariant(LUA_TNUMBER, 1)  /* float numbers */

#define ttisnumber(o)		checktype((o), LUA_TNUMBER)
#define ttisfloat(o)		checktag((o), LUA_VNUMFLT)
#define ttisinteger(o)		checktag((o), LUA_VNUMINT)

#define nvalue(o)	check_exp(ttisnumber(o), \
	(ttisinteger(o) ? cast_num(ivalue(o)) : fltvalue(o)))
#define fltvalue(o)	check_exp(ttisfloat(o), val_(o).n)
#define ivalue(o)	check_exp(ttisinteger(o), val_(o).i)

#define fltvalueraw(v)	((v).n)
#define ivalueraw(v)	((v).i)

#define setfltvalue(obj,x) \
  { TValue *io=(obj); val_(io).n=(x); settt_(io, LUA_VNUMFLT); }

#define chgfltvalue(obj,x) \
  { TValue *io=(obj); lua_assert(ttisfloat(io)); val_(io).n=(x); }

#define setivalue(obj,x) \
  { TValue *io=(obj); val_(io).i=(x); settt_(io, LUA_VNUMINT); }

#define chgivalue(obj,x) \
  { TValue *io=(obj); lua_assert(ttisinteger(io)); val_(io).i=(x); }

/* }================================================================== */


/*
** {==================================================================
** Strings
** ===================================================================
*/

/* Variant tags for strings */
#define LUA_VSHRSTR	makevariant(LUA_TSTRING, 0)  /* short strings */
#define LUA_VLNGSTR	makevariant(LUA_TSTRING, 1)  /* long strings */

#define ttisstring(o)		checktype((o), LUA_TSTRING)
#define ttisshrstring(o)	checktag((o), ctb(LUA_VSHRSTR))
#define ttislngstring(o)	checktag((o), ctb(LUA_VLNGSTR))

#define tsvalueraw(v)	(gco2ts((v).gc))

#define tsvalue(o)	check_exp(ttisstring(o), gco2ts(val_(o).gc))

#define setsvalue(L,obj,x) \
  { TValue *io = (obj); TString *x_ = (x); \
    val_(io).gc = obj2gco(x_); settt_(io, ctb(x_->tt)); \
    checkliveness(L,io); }

/* set a string to the stack */
#define setsvalue2s(L,o,s)	setsvalue(L,s2v(o),s)

/* set a string to a new object */
#define setsvalue2n	setsvalue


/* Kinds of long strings (stored in 'shrlen') */
#define LSTRREG		-1  /* regular long string */
#define LSTRFIX		-2  /* fixed external long string */
#define LSTRMEM		-3  /* external long string with deallocation */

/* Flags in 'extra' for long strings. Short strings use it for tokens. */
enum { LSTR_ZEROHASH = 1, LSTR_TASK = 2, LSTR_TASKLIVE = 4,
       LSTR_TASKOLD = 8, LSTR_TASKPAGE = 16, LSTR_RECYCLE = 32 };

/*
** Header for a string value.
*/
typedef struct __attribute__((aligned(8))) TString {
  CommonHeader;
  lu_byte extra;  /* fixed short-string classification or long-string flags */
  ls_byte shrlen;  /* inline length, or a negative layout kind */
  unsigned int hash;
  union {
    size_t lnglen;
    struct TString *hnext;  /* next short string in the intern bucket */
  } u;
  char *contents;  /* pointer to content in long strings */
#if UINTPTR_MAX == UINT32_MAX
  unsigned int seed;  /* name the last word so it cannot be padding */
#endif
} TString;

/* Only LSTRMEM carries the owner's release callback. In particular,
** the VM's array of single-byte strings needs just the common header. */
typedef struct LuaOwnedString {
  TString string;
  lua_Alloc falloc;
  void *ud;
} LuaOwnedString;


#define strisshr(ts)	((ts)->shrlen >= 0)
#define strisinterned(ts)	((ts)->tt == LUA_VSHRSTR)


/*
** Get the actual string (array of bytes) from a 'TString'. (Generic
** version and specialized versions for long and short strings.)
*/
#define rawgetshrstr(ts)  (cast_charp(&(ts)->contents))
#define getshrstr(ts)	check_exp(strisshr(ts), rawgetshrstr(ts))
#define getlngstr(ts)	check_exp(!strisshr(ts), (ts)->contents)
#define getstr(ts) 	(strisshr(ts) ? rawgetshrstr(ts) : (ts)->contents)


/* get string length from 'TString *ts' */
#define tsslen(ts)  \
	(strisshr(ts) ? cast_sizet((ts)->shrlen) : (ts)->u.lnglen)

/*
** Get string and length */
#define getlstr(ts, len)  \
	(strisshr(ts) \
	? (cast_void((len) = cast_sizet((ts)->shrlen)), rawgetshrstr(ts)) \
	: (cast_void((len) = (ts)->u.lnglen), (ts)->contents))

/* }================================================================== */


/*
** {==================================================================
** Userdata
** ===================================================================
*/


/*
** Light userdata should be a variant of userdata, but for compatibility
** reasons they are also different types.
*/
#define LUA_VLIGHTUSERDATA	makevariant(LUA_TLIGHTUSERDATA, 0)

#define LUA_VUSERDATA		makevariant(LUA_TUSERDATA, 0)

#define ttislightuserdata(o)	checktag((o), LUA_VLIGHTUSERDATA)
#define ttisfulluserdata(o)	checktag((o), ctb(LUA_VUSERDATA))

#define pvalue(o)	check_exp(ttislightuserdata(o), val_(o).p)
#define uvalue(o)	check_exp(ttisfulluserdata(o), gco2u(val_(o).gc))

#define pvalueraw(v)	((v).p)

#define setpvalue(obj,x) \
  { TValue *io=(obj); val_(io).p=(x); settt_(io, LUA_VLIGHTUSERDATA); }

#define setuvalue(L,obj,x) \
  { TValue *io = (obj); Udata *x_ = (x); \
    val_(io).gc = obj2gco(x_); settt_(io, ctb(LUA_VUSERDATA)); \
    checkliveness(L,io); }


/* Ensures that addresses after this type are always fully aligned. */
typedef union UValue {
  TValue uv;
  LUAI_MAXALIGN;  /* ensures maximum alignment for udata bytes */
} UValue;


/*
** Header for userdata with user values;
** memory area follows the end of this structure.
*/
typedef struct Udata {
  CommonHeader;
  unsigned short nuvalue;  /* number of user values */
  uint32_t metatable_version;  /* separate from the split user values */
  lu_byte task_flags;
  unsigned file_users;  /* stream lease count and probe/close flags */
  size_t len;  /* number of bytes */
  uint64_t finalizer_order;
  LuaObjectLock access;
  LuaObjectLock payload_access;  /* opaque native bytes, not collector edges */
  struct Table *metatable;
  GCObject *gclist;
  uintptr_t sharing;
  uint64_t sequence;  /* split user values only; absent when nuvalue is zero */
  UValue uv[1];  /* user values */
} Udata;


/*
** Header for userdata with no user values. Both forms have the same
** prefix through 'sharing'. The sole managed field is an atomic metatable
** pointer, so this form needs no sequence for split user values.
** This structure here is used only to compute the correct size for
** this representation. (The 'bindata' field in its end ensures correct
** alignment for binary data following this header.)
*/
typedef struct Udata0 {
  CommonHeader;
  unsigned short nuvalue;  /* number of user values */
  uint32_t metatable_version;
  lu_byte task_flags;
  unsigned file_users;
  size_t len;  /* number of bytes */
  uint64_t finalizer_order;
  LuaObjectLock access;
  LuaObjectLock payload_access;
  struct Table *metatable;
  GCObject *gclist;
  uintptr_t sharing;
  union {LUAI_MAXALIGN;} bindata;
} Udata0;


/* compute the offset of the memory area of a userdata */
#define udatamemoffset(nuv) \
       ((nuv) == 0 ? offsetof(Udata0, bindata)  \
		   : offsetof(Udata, uv) + (sizeof(UValue) * (nuv)))

/* get the address of the memory block inside 'Udata' */
#define getudatamem(u)	(cast_charp(u) + udatamemoffset((u)->nuvalue))

/* compute the size of a userdata */
#define sizeudata(nuv,nb)	(udatamemoffset(nuv) + (nb))

/* }================================================================== */


/*
** {==================================================================
** Prototypes
** ===================================================================
*/

#define LUA_VPROTO	makevariant(LUA_TPROTO, 0)
#define LUA_VROOTSNAPSHOT makevariant(LUA_TPROTO, 1)  /* internal, never a TValue */


typedef l_uint32 Instruction;


/*
** Description of an upvalue for function prototypes
*/
typedef struct Upvaldesc {
  TString *name;  /* upvalue name (for debug information) */
  lu_byte instack;  /* whether it is in stack (register) */
  lu_byte idx;  /* index of upvalue (in stack or in outer function's list) */
  lu_byte kind;  /* kind of corresponding variable */
} Upvaldesc;


/*
** Description of a local variable for function prototypes
** (used for debug information)
*/
typedef struct LocVar {
  TString *varname;
  int startpc;  /* first point where variable is active */
  int endpc;    /* first point where variable is dead */
} LocVar;


/*
** Associates the absolute line source for a given instruction ('pc').
** The array 'lineinfo' gives, for each instruction, the difference in
** lines from the previous instruction. When that difference does not
** fit into a byte, Lua saves the absolute line for that instruction.
** (Lua also saves the absolute line periodically, to speed up the
** computation of a line number: we can use binary search in the
** absolute-line array, but we must traverse the 'lineinfo' array
** linearly to compute a line.)
*/
typedef struct AbsLineInfo {
  int pc;
  int line;
} AbsLineInfo;


/*
** Flags in Prototypes
*/
#define PF_VAHID	1  /* function has hidden vararg arguments */
#define PF_VATAB	2  /* function has vararg table */
#define PF_FIXED	4  /* prototype has parts in fixed memory */
#define PF_INLINE_CODE 8  /* code and dispatch are part of the prototype */

/* a vararg function either has hidden args. or a vararg table */
#define isvararg(p)	((p)->flag & (PF_VAHID | PF_VATAB))

/*
** mark that a function needs a vararg table. (The flag PF_VAHID will
** be cleared later.)
*/
#define needvatab(p)	((p)->flag |= PF_VATAB)

typedef uintptr_t LuaRecordShape;

typedef struct LuaRecordSite {
  LuaRecordShape keys;  /* immutable shape: an interned name or an array of names */
  int pc;             /* constructor instruction in the portable code */
  lu_byte projection;  /* instructions through a consuming field read */
  lu_byte operand;  /* projected source, or publication receiver (NO_REG if none) */
  lu_byte source;  /* register, constant or implicit nil */
  lu_byte moves;  /* array constructor register writes to preserve */
} LuaRecordSite;

enum { LUA_PROJECT_NIL, LUA_PROJECT_REGISTER, LUA_PROJECT_CONSTANT,
       LUA_PROJECT_FIELD, LUA_PROJECT_INDEX };

/* Lowering writes opcode indices. Linking replaces them with jump targets
** relative to the interpreter before the prototype can be executed or shared. */
typedef union LuaDispatchSlot {
  unsigned opcode;
  int32_t offset;
} LuaDispatchSlot;

enum { LUA_CODE_SLOT_BYTES = sizeof(Instruction) + sizeof(LuaDispatchSlot) +
                             sizeof(ls_byte) };

/*
** Function Prototypes
*/
typedef struct Proto {
  CommonHeader;
  lu_byte numparams;  /* number of fixed (named) parameters */
  lu_byte flag;
  lu_byte maxstacksize;  /* number of registers needed by this function */
  lu_byte scalar_ticks;  /* longest successful bounded scalar path */
  int16_t scalar_scale;  /* optional single-integer-argument transform */
  uint16_t scalar_mask;  /* side-effect-free instructions in that body */
  lu_byte read_ticks;  /* verified straight-line read body, including return */
  lu_byte field_entry;  /* leading capture reads plus a native field access */
  int sizeupvalues;  /* size of 'upvalues' */
  int sizek;  /* size of 'k' */
  int sizecode;
  int sizelineinfo;
  int sizep;  /* size of 'p' */
  int sizelocvars;
  int sizeabslineinfo;  /* size of 'abslineinfo' */
  int linedefined;  /* debug information  */
  int lastlinedefined;  /* debug information  */
  union {
    int32_t bias;  /* affine body when scalar_scale is nonzero */
    uint32_t mod_test;  /* otherwise an optional modulo guard */
  } scalar;
  TValue *k;  /* constants used by the function */
  Instruction *code;  /* opcodes */
  LuaDispatchSlot *dispatch;  /* immutable jump targets after linking */
  LuaRecordSite *records;  /* sorted by constructor instruction */
  int sizerecords;
  int code_capacity;  /* nonzero for the shared code, dispatch and lines block */
  struct LuaLoopSite *loops;  /* native sites sorted by loop entry */
  struct LuaLoopSite *nativecall;  /* optional bounded function entry */
  int sizeloops;
  size_t loopbytes;  /* atomic, backing bytes retained by the native sites */
  struct Proto **p;  /* functions defined inside the function */
  Upvaldesc *upvalues;  /* upvalue information */
  ls_byte *lineinfo;  /* information about source lines (debug information) */
  AbsLineInfo *abslineinfo;  /* idem */
  LocVar *locvars;  /* information about local variables (debug information) */
  TString  *source;  /* used for debug information */
  GCObject *gclist;
  lua_State *builder;  /* atomic; NULL after construction freezes */
  struct Proto *build_next;
  uint64_t trace_snapshot;
  lu_mem trace_bytes;
  struct LClosure *closure_cache;  /* weak, zero-capture closure for this cohort */
  uint64_t closure_epoch;
} Proto;

/* }================================================================== */


/*
** {==================================================================
** Functions
** ===================================================================
*/

#define LUA_VUPVAL	makevariant(LUA_TUPVAL, 0)


/* Variant tags for functions */
#define LUA_VLCL	makevariant(LUA_TFUNCTION, 0)  /* Lua closure */
#define LUA_VLCF	makevariant(LUA_TFUNCTION, 1)  /* light C function */
#define LUA_VCCL	makevariant(LUA_TFUNCTION, 2)  /* C closure */
#define LUA_VMCF	makevariant(LUA_TFUNCTION, 3)  /* managed light C function */
#define LUA_VBCF	(LUA_VMCF | (1 << 7))  /* managed builtin with a leaf call */

LUAI_DDEC(lua_CFunction const luaB_leafentry[];)

l_sinline lua_CFunction luaO_cfunction (lu_byte tag, Value value) {
  return tag == LUA_VBCF ? luaB_leafentry[value.i] : value.f;
}

#define ttisfunction(o)		checktype(o, LUA_TFUNCTION)
#define ttisLclosure(o)		checktag((o), ctb(LUA_VLCL))
#define tagislcf(t)		((t) == LUA_VLCF || (t) == LUA_VMCF || (t) == LUA_VBCF)
#define ttislcf(o)		tagislcf(rawtt(o))
#define ttisCclosure(o)		checktag((o), ctb(LUA_VCCL))
#define ttisclosure(o)         (ttisLclosure(o) || ttisCclosure(o))


#define isLfunction(o)	ttisLclosure(o)

#define clvalue(o)	check_exp(ttisclosure(o), gco2cl(val_(o).gc))
#define clLvalue(o)	check_exp(ttisLclosure(o), gco2lcl(val_(o).gc))
#define fvalue(o)	check_exp(ttislcf(o), luaO_cfunction(rawtt(o), val_(o)))
#define bcfindex(o)	check_exp(checktag(o, LUA_VBCF), cast_uint(val_(o).i))
#define clCvalue(o)	check_exp(ttisCclosure(o), gco2ccl(val_(o).gc))

#define setclLvalue(L,obj,x) \
  { TValue *io = (obj); LClosure *x_ = (x); \
    val_(io).gc = obj2gco(x_); settt_(io, ctb(LUA_VLCL)); \
    checkliveness(L,io); }

#define setclLvalue2s(L,o,cl)	setclLvalue(L,s2v(o),cl)

#define setfvalue(obj,x) \
  { TValue *io=(obj); val_(io).f=(x); settt_(io, LUA_VLCF); }

#define setmcfvalue(obj,x) \
  { TValue *io=(obj); val_(io).f=(x); settt_(io, LUA_VMCF); }

#define setbcfvalue(obj,index) \
  { TValue *io=(obj); val_(io).i=(index); settt_(io, LUA_VBCF); }

#define setclCvalue(L,obj,x) \
  { TValue *io = (obj); CClosure *x_ = (x); \
    val_(io).gc = obj2gco(x_); settt_(io, ctb(LUA_VCCL)); \
    checkliveness(L,io); }


/*
** Upvalues for Lua closures
*/
typedef struct UpVal {
  CommonHeader;
  lu_byte reg;  /* register in the binding frame, while open */
  uintptr_t sharing;
  uint64_t sequence;
  lua_Unsigned integer;  /* shared integer, encoded with zero as the empty word */
  GCObject *gclist;
  TValue value;  /* binding, or the owner thread while private and open */
  ptrdiff_t level;  /* byte offset in owner's stack, never a borrowed pointer */
  struct {
    struct UpVal *next;
    struct UpVal **previous;
  } open;
  lua_State *owner;
} UpVal;



#define ClosureHeader \
	CommonHeader; lu_byte nupvalues; lu_byte managed; GCObject *gclist; \
        uintptr_t sharing; LuaObjectLock access

typedef struct CClosure {
  ClosureHeader;
  lua_CFunction f;
  uint64_t sequence;  /* split upvalues */
  TValue upvalue[1];  /* list of upvalues */
} CClosure;


typedef struct LClosure {
  ClosureHeader;
  struct Proto *p;
  UpVal *upvals[1];  /* list of upvalues */
} LClosure;


typedef union Closure {
  CClosure c;
  LClosure l;
} Closure;


#define getproto(o)	(clLvalue(o)->p)

/* }================================================================== */


/*
** {==================================================================
** Tables
** ===================================================================
*/

#define LUA_VTABLE	makevariant(LUA_TTABLE, 0)

#define ttistable(o)		checktag((o), ctb(LUA_VTABLE))

#define hvalue(o)	check_exp(ttistable(o), gco2t(val_(o).gc))

#define sethvalue(L,obj,x) \
  { TValue *io = (obj); Table *x_ = (x); \
    val_(io).gc = obj2gco(x_); settt_(io, ctb(LUA_VTABLE)); \
    checkliveness(L,io); }

#define sethvalue2s(L,o,h)	sethvalue(L,s2v(o),h)


/*
** Nodes for Hash tables: A pack of two TValue's (key-value pairs)
** plus a 'next' field to link colliding entries. The distribution
** of the key's fields ('key_tt' and 'key_val') not forming a proper
** 'TValue' allows for a smaller size for 'Node' both in 4-byte
** and 8-byte alignments.
*/
typedef union Node {
  struct NodeKey {
    TValuefields;  /* fields for value */
    lu_byte key_tt;  /* key type */
    /* Immutable backing metadata at slot zero. Other slots use these
    ** two bytes for the low 16 hash bits of a live short string key. */
    lu_byte lsize;  /* log2 of capacity */
    lu_byte hashflags;
    int next;  /* for chaining */
    Value key_val;  /* key value */
  } u;
  TValue i_val;  /* direct access to node's value as a proper 'TValue' */
} Node;


/* copy a value into a key */
#define setnodekey(node,obj) \
	{ Node *n_=(node); const TValue *io_=(obj); \
	  luaO_storevalue(&n_->u.key_val, io_->value_); \
          __atomic_store_n(&n_->u.key_tt, io_->tt_, __ATOMIC_RELEASE); }


/* copy a value from a key */
#define getnodekey(L,obj,node) \
	{ TValue *io_=(obj); const Node *n_=(node); \
	  io_->value_ = n_->u.key_val; io_->tt_ = n_->u.key_tt; \
	  checkliveness(L,io_); }



/* Layout owners close admission with the low bit. Element writers announce
** their row group for this layout. Split publication announces readers
** must check the slot's representation. */
enum {
  LUA_TABLE_SPLIT_VALUES = 2,
  LUA_TABLE_INTEGER_ARRAY = 4,
  LUA_TABLE_WRITER_GROUP_SHIFT = 3,
  LUA_TABLE_WRITER_GROUPS = 16,
  LUA_TABLE_VERSION_STEP = 1 << (LUA_TABLE_WRITER_GROUP_SHIFT +
                                LUA_TABLE_WRITER_GROUPS),
  LUA_TABLE_WRITER_GROUP_MASK = LUA_TABLE_VERSION_STEP -
                               (1 << LUA_TABLE_WRITER_GROUP_SHIFT),
  LUA_TABLE_WRITER_FLAGS = LUA_TABLE_WRITER_GROUP_MASK | LUA_TABLE_SPLIT_VALUES
};

/* Retire direct string or channel lookup before changing this metatable. */
#define LUA_TABLE_DIRECT_INDEX (1u << 7)
/* The string library's byte and sub bindings can be used directly. */
#define LUA_TABLE_STRING_RANGES (1u << 6)

typedef struct Table {
  CommonHeader;
  lu_byte flags;  /* 1<<p means tagmethod(p) is not present */
  lu_byte inline_bytes;  /* encoded extent retained across resize */
  unsigned int asize;  /* number of slots in 'array' array */
  uintptr_t sharing;
  uint64_t sequence;
  LuaObjectLock access;
  uintptr_t arraydata;  /* array pointer, inline record tags, or record backing */
  Node *node;
  struct Table *metatable;
  GCObject *gclist;
  uint64_t gcstate;  /* unpublished nursery stamp or frozen weak mode */
} Table;


/*
** Macros to manipulate keys inserted in nodes
*/
#define keytt(node)		((node)->u.key_tt)
#define keyval(node)		((node)->u.key_val)

#define keyisnil(node)		(keytt(node) == LUA_TNIL)
#define keyisinteger(node)	(keytt(node) == LUA_VNUMINT)
#define keyival(node)		(keyval(node).i)
#define keyisshrstr(node)	(keytt(node) == ctb(LUA_VSHRSTR))
#define keystrval(node)		(gco2ts(keyval(node).gc))

#define setnilkey(node) __atomic_store_n(&(node)->u.key_tt, LUA_TNIL, __ATOMIC_RELEASE)

#define keyiscollectable(n)	(keytt(n) & BIT_ISCOLLECTABLE)

#define gckey(n)	(keyval(n).gc)
#define gckeyN(n)	(keyiscollectable(n) ? gckey(n) : NULL)


/*
** Dead keys keep their original pointer bits without retaining the object.
** This distinguishes them from regular keys but allows them to
** be found when searched in a special way. ('next' needs that to find
** keys removed from a table during a traversal.)
*/
#define setdeadkey(node) __atomic_store_n(&(node)->u.key_tt, LUA_TDEADKEY, __ATOMIC_RELEASE)
l_sinline int keytagisdead (lu_byte tag) {
  return tag == LUA_TDEADKEY || tag == LUA_TDEADSTR;
}
#define keyisdead(node)		keytagisdead(keytt(node))

/* }================================================================== */



/*
** 'module' operation for hashing (size is always a power of 2)
*/
#define lmod(s,size) \
	(check_exp((size&(size-1))==0, (cast_uint(s) & cast_uint((size)-1))))


#define twoto(x)	(1u<<(x))
#define sizenode(t)	(twoto((t)->node->u.lsize))


/* size of buffer for 'luaO_utf8esc' function */
#define UTF8BUFFSZ	8


/* macro to call 'luaO_pushvfstring' correctly */
#define pushvfstring(L, argp, fmt, msg)	\
  { va_start(argp, fmt); \
  msg = luaO_pushvfstring(L, fmt, argp); \
  va_end(argp); \
  if (msg == NULL) luaD_throw(L, LUA_ERRMEM);  /* only after 'va_end' */ }


LUAI_FUNC int luaO_utf8esc (char *buff, l_uint32 x);
/* ceil(log2(x)) is the bit width of x - 1. Unsigned subtraction
** keeps the overflow result for zero. Never count zeros in a zero word. */
l_sinline lu_byte luaO_ceillog2 (unsigned int x) {
  return x == 1 ? 0 : cast_byte(l_numbits(unsigned) - __builtin_clz(x - 1));
}
LUAI_FUNC lu_byte luaO_codeparam (unsigned int p);
LUAI_FUNC l_mem luaO_applyparam (lu_byte p, l_mem x);

LUAI_FUNC int luaO_rawarith (lua_State *L, int op, const TValue *p1,
                             const TValue *p2, TValue *res);
LUAI_FUNC void luaO_arith (lua_State *L, int op, const TValue *p1,
                           const TValue *p2, StkId res);
LUAI_FUNC size_t luaO_str2num (const char *s, TValue *o);
LUAI_FUNC unsigned luaO_tostringbuff (const TValue *obj, char *buff);
LUAI_FUNC TString *luaO_tryshortconcat (lua_State *L, int total);
LUAI_FUNC unsigned luaO_todecimal (char *buff, lua_Unsigned n, int negative);
LUAI_FUNC lu_byte luaO_hexavalue (int c);
LUAI_FUNC void luaO_tostring (lua_State *L, TValue *obj);
typedef lua_Integer (*LuaFormatInteger) (va_list *arguments);
LUAI_FUNC const char *luaO_pushformat (lua_State *L, const char *fmt,
                                      va_list source, LuaFormatInteger integer);
LUAI_FUNC const char *luaO_pushvfstring (lua_State *L, const char *fmt,
                                                       va_list argp);
LUAI_FUNC const char *luaO_pushfstring (lua_State *L, const char *fmt, ...);
LUAI_FUNC void luaO_chunkid (char *out, const char *source, size_t srclen);


#endif

