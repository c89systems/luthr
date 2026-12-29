#define LUA_CORE

#include "lprefix.h"

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include "lauxlib.h"
#include "lopcodes.h"
#include "lstate.h"
#include "serial_read.h"
#include "serial_stack.h"

/* SysV x86-64: rdi points to arguments, rsi points to one result. These
 * leaf functions never call out. The red zone holds integer temporaries. */
enum { CODE_SIZE = 768, MAX_FIXUPS = 16 };

_Static_assert(sizeof(lua_Integer) == 8,
               "the emitter requires 64-bit integers");
_Static_assert(offsetof(TValue, value_) == 0,
               "the emitter stores the payload first");

typedef struct Code {
  unsigned char bytes[CODE_SIZE];
  unsigned used;
  unsigned guards[MAX_FIXUPS];
  unsigned guard_count;
  unsigned checked;
  unsigned written;
  int too_large;
} Code;

static void emitbytes(Code *code, const void *data, size_t count) {
  if (count > sizeof(code->bytes) - code->used) {
    code->too_large = 1;
    return;
  }
  memcpy(code->bytes + code->used, data, count);
  code->used += count;
}

#define emit(code, ...)                                                        \
  emitbytes(code, (const unsigned char[]){__VA_ARGS__},                        \
            sizeof((const unsigned char[]){__VA_ARGS__}))

static void word(Code *code, int32_t n) { emitbytes(code, &n, sizeof(n)); }

static void immediate(Code *code, int target, lua_Integer value) {
  emit(code, 0x48, 0xb8 + target); /* movabs */
  emitbytes(code, &value, sizeof(value));
}

static unsigned tempoffset(unsigned reg) { return 256 - 8 * (reg + 1); }

static void load(Code *code, unsigned reg, unsigned target) {
  unsigned bit = 1u << reg;
  if (code->written & bit) {
    emit(code, 0x48, 0x8b, 0x44 + 8 * target, 0x24, tempoffset(reg));
    return;
  }
  unsigned offset = reg * sizeof(StackValue);
  if (!(code->checked & bit)) {
    emit(code, 0x80, 0xbf); /* cmp byte [rdi + displacement], integer tag */
    word(code, offset + offsetof(TValue, tt_));
    emit(code, LUA_VNUMINT, 0x0f, 0x85); /* jne fallback */
    code->guards[code->guard_count++] = code->used;
    word(code, 0);
    code->checked |= bit;
  }
  emit(code, 0x48, 0x8b, 0x87 + 8 * target); /* mov reg, [rdi + offset] */
  word(code, offset);
}

static void store(Code *code, unsigned reg) {
  emit(code, 0x48, 0x89, 0x44, 0x24, tempoffset(reg));
  code->written |= 1u << reg;
}

static int arithmetic(Code *code, const Proto *p, Instruction i) {
  OpCode op = GET_OPCODE(i);
  switch (op) {
  case OP_ADDI:
    load(code, GETARG_B(i), 0);
    emit(code, 0x48, 0x05); /* add rax, imm32 */
    word(code, GETARG_sC(i));
    return 1;
  case OP_ADDK:
  case OP_SUBK:
  case OP_MULK:
  case OP_BANDK:
  case OP_BORK:
  case OP_BXORK: {
    const TValue *constant = p->k + GETARG_C(i);
    if (!ttisinteger(constant))
      return 0;
    immediate(code, 1, ivalue(constant));
    op = cast(OpCode, OP_ADD + op - OP_ADDK);
    break;
  }
  case OP_ADD:
  case OP_SUB:
  case OP_MUL:
  case OP_BAND:
  case OP_BOR:
  case OP_BXOR:
    load(code, GETARG_C(i), 1);
    break;
  default:
    return 0;
  }
  load(code, GETARG_B(i), 0);
  switch (op) {
  case OP_ADD:
    emit(code, 0x48, 0x01, 0xc8);
    break;
  case OP_SUB:
    emit(code, 0x48, 0x29, 0xc8);
    break;
  case OP_MUL:
    emit(code, 0x48, 0x0f, 0xaf, 0xc1);
    break;
  case OP_BAND:
    emit(code, 0x48, 0x21, 0xc8);
    break;
  case OP_BOR:
    emit(code, 0x48, 0x09, 0xc8);
    break;
  case OP_BXOR:
    emit(code, 0x48, 0x31, 0xc8);
    break;
  default:
    return 0;
  }
  return 1;
}

/* Input is a verified leaf span. A rejected operation falls back to the
 * interpreter. The generated code writes only its result on success. */
static int generate(Code *code, const Proto *p, int length) {
  if (length < 3 || GET_OPCODE(p->code[length - 1]) != OP_RETURN1)
    return 0;
  emit(code, 0xf3, 0x0f, 0x1e, 0xfa); /* endbr64 */
  for (int pc = 0; pc < length - 1; ++pc) {
    Instruction i = p->code[pc];
    switch (GET_OPCODE(i)) {
    case OP_LOADI:
      immediate(code, 0, GETARG_sBx(i));
      break;
    case OP_LOADK: {
      const TValue *k = p->k + GETARG_Bx(i);
      if (!ttisinteger(k))
        return 0;
      immediate(code, 0, ivalue(k));
      break;
    }
    case OP_MOVE:
      load(code, GETARG_B(i), 0);
      break;
    case OP_UNM:
      load(code, GETARG_B(i), 0);
      emit(code, 0x48, 0xf7, 0xd8); /* neg rax */
      break;
    case OP_BNOT:
      load(code, GETARG_B(i), 0);
      emit(code, 0x48, 0xf7, 0xd0); /* not rax */
      break;
    default:
      if (!arithmetic(code, p, i))
        return 0;
      ++pc; /* skip the metamethod instruction */
      break;
    }
    unsigned reg = GETARG_A(i);
    if (pc == length - 2 && reg == GETARG_A(p->code[length - 1]))
      goto result; /* the last value is already in rax */
    store(code, reg);
  }
  load(code, GETARG_A(p->code[length - 1]), 0);
result:
  emit(code, 0x48, 0x89, 0x06); /* store result payload */
  emit(code, 0xc6, 0x46, offsetof(TValue, tt_), LUA_VNUMINT);
  emit(code, 0xb8, 1, 0, 0, 0, 0xc3); /* return success */
  unsigned failure = code->used;
  emit(code, 0x31, 0xc0, 0xc3); /* return fallback */
  if (code->too_large)
    return 0;
  for (unsigned j = 0; j < code->guard_count; ++j) {
    unsigned branch = code->guards[j];
    int32_t displacement = (int32_t)failure - (int32_t)(branch + 4);
    memcpy(code->bytes + branch, &displacement, sizeof(displacement));
  }
  return 1;
}

SerialNative serialcompile(lua_State *L, const Proto *p, int length) {
  SerialGlobal *g = cast(SerialGlobal *, G(L));
  /* Embedders with their own allocator retain control of the storage budget. */
  if (g->base.frealloc != luaL_alloc || g->native_pages >= SERIAL_NATIVE_PAGES)
    return NULL;
  Code code = {0};
  if (!generate(&code, p, length))
    return NULL;
  void *page = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page == MAP_FAILED)
    return NULL;
  memcpy(page, code.bytes, code.used);
  if (mprotect(page, CODE_SIZE, PROT_READ | PROT_EXEC) != 0) {
    munmap(page, CODE_SIZE);
    return NULL;
  }
  ++g->native_pages;
  return cast(SerialNative, page);
}

void serialfreecode(lua_State *L, SerialNative native) {
  if (native != NULL) {
    SerialGlobal *g = cast(SerialGlobal *, G(L));
    munmap(cast(void *, native), CODE_SIZE);
    --g->native_pages;
  }
}
