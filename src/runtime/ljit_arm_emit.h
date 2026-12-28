/* Fixed-width ARM instruction buffer and branch fixups. See lua.h. */
enum { EQ = 0, NE = 1, LO = 3, MI = 4, HI = 8, LS = 9, GE = 10, LT = 11,
       GT = 12, LE = 13, ALWAYS = 14 };
enum { EXIT_LABEL = LUA_READ_MAX_WORDS };

typedef struct Branch {
  uint16_t position;  /* instruction index, not a byte offset */
  uint16_t label;
} Branch;

typedef struct Emitter {
  unsigned char *code;
  unsigned capacity, count, nbranches;
  unsigned labels[EXIT_LABEL + 1];
  Branch branches[4 * LUA_LOOP_MAX_WORDS];
  int failed;
} Emitter;

static void emit (Emitter *e, uint32_t instruction) {
  if (e->count == e->capacity) {
    e->failed = 1;
    return;
  }
  memcpy(e->code + e->count * sizeof(instruction), &instruction,
         sizeof(instruction));
  e->count++;
}

static unsigned jump (Emitter *e, unsigned condition) {
  unsigned position = e->count;
#if defined(__aarch64__)
  emit(e, UINT32_C(0x54000000) | condition);  /* b.cond imm19 */
#else
  emit(e, (condition << 28) | UINT32_C(0x0a000000));  /* ARM B{cond} imm24 */
#endif
  return position;
}

static void branch (Emitter *e, unsigned condition, unsigned label) {
  if (e->nbranches == sizeof(e->branches) / sizeof(e->branches[0]) ||
      e->count > UINT16_MAX || label > EXIT_LABEL) {
    e->failed = 1;
    return;
  }
  e->branches[e->nbranches++] =
    (Branch){cast(uint16_t, jump(e, condition)), cast(uint16_t, label)};
}

/* A failed fixup invalidates the whole entry, just like a full buffer.
** Only finishbranches can authorize publication of the generated code. */
static void linkbranch (Emitter *e, unsigned position, unsigned label) {
  unsigned char *in;
  uint32_t instruction;
  int displacement = cast_int(label) - cast_int(position);
  if (e->failed) return;
  if (position >= e->count || displacement < -(1 << 18) ||
      displacement >= (1 << 18)) {
    e->failed = 1;
    return;
  }
  in = e->code + position * sizeof(uint32_t);
  memcpy(&instruction, in, sizeof(instruction));
#if defined(__aarch64__)
  instruction |= (cast_uint(displacement) & 0x7ffff) << 5;
#else
  instruction |= cast_uint(displacement - 2) & 0xffffff;  /* PC is two words ahead */
#endif
  memcpy(in, &instruction, sizeof(instruction));
}

static void linkhere (Emitter *e, unsigned position) {
  linkbranch(e, position, e->count);
}

/* An inline probe can redirect its own exits to a local fallback.
** Leave earlier guards in the pending list for the normal side exit. */
static void redirectguards (Emitter *e, unsigned first, unsigned fallback) {
  while (e->nbranches > first) {
    const Branch *guard = &e->branches[--e->nbranches];
    lua_assert(guard->label == EXIT_LABEL);
    linkbranch(e, guard->position, fallback);
  }
}

static int finishbranches (Emitter *e) {
  unsigned i;
  if (e->failed) return 0;
  for (i = 0; i < e->nbranches; i++) {
    const Branch *branch = &e->branches[i];
    if (e->labels[branch->label] == 0) return 0;
    linkbranch(e, branch->position, e->labels[branch->label]);
  }
  return !e->failed;
}
