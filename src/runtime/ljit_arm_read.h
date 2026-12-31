/* Shared lowering for ARM read loops. See lua.h for license. */

/* No helper may park or invoke Lua while the hints are live. All guards
** precede the corresponding register update. The caller resumes the first
** uncharged instruction on a miss, including the CALL on a cold edge. */
static int startscan (LuaLoopFrame *frame, LuaScanCache *cache) {
  if (!nativecallready(frame)) return 0;
  if (LUA_SCAN_FRAME_BYTES(8) != 0) memset(cache, 0, sizeof(*cache));
  return 1;
}

static int scanliteral (lua_State *L, TValue *dst, const TValue *receiver,
                        unsigned index, LuaScanArray *hint) {
  TValue key;
  setivalue(&key, index);
  return scanindex(L, dst, receiver, &key, hint);
}

static int scanuncachedliteral (lua_State *L, TValue *dst,
                                const TValue *receiver, unsigned index) {
  return scanliteral(L, dst, receiver, index, NULL);
}

static unsigned readblock (Emitter *e, const Proto *p, const Instruction *body,
                           unsigned pc) {
  IntegerTrace t = {0};
  unsigned guards = e->nbranches;
  if (planblock(p, body + pc, &t) < 2) return 0;
  for (unsigned i = 0; i < p->maxstacksize; i++) {
    if (!t.input[i]) continue;
    guardtag(e, i, LUA_VNUMINT);
    if (t.reg[i]) {
      blockload(e, i, 0);
      blocksave(e, t.reg[i]);
    }
  }
  for (unsigned i = 0; i < t.count; ++i) {
    Instruction ins = body[pc + 2 * i];
    unsigned b = GETARG_B(ins);
    blockload(e, b, t.reg[b]);
    integerstep(e, p, ins, GET_OPCODE(ins), 1, t.reg);
    blocksave(e, t.reg[GETARG_A(ins)]);
  }
  for (unsigned i = 0; i < t.slots; ++i) {
    unsigned a = t.dest[i];
    blockload(e, a, t.reg[a]);
    integerresult(e, a);
  }
  chargesteps(e, t.count);
  /* A failed entry guard skips the final branch to reach scalar code. */
  redirectguards(e, guards, e->count + 1);
  branch(e, ALWAYS, pc + 2 * t.count);
  return t.count;
}

static __attribute__((noinline)) int emitread (const Proto *p,
    const LuaLoopSite *site, unsigned char *code, size_t capacity) {
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  const Instruction *body = p->code + site->pc;
  unsigned pc, blockend = 0;
  LuaScanKeys keys = {0};
  if (site->flags != LUA_LOOP_READ || site->words > LUA_READ_MAX_WORDS)
    return 0;
  _Static_assert(LUA_RECORD_TAG == 2 && LUA_TABLE_SPLIT_VALUES == 2 &&
                 offsetof(Node, u.value_) == 0 && novariant(255) == 15 &&
                 LUA_TNIL == 0, "capture guards and node layout");
  readframe(&e);  /* r0/x0 = frame, r1/x1 = stack-local cache */
  immediate(&e, EXIT_PC, 0);
  readcall(&e, cast(uintptr_t, startscan));
  for (pc = 0; pc < site->words; pc++) {
    Instruction ins = body[pc];
    OpCode op = GET_OPCODE(ins);
    unsigned a = GETARG_A(ins);
    e.labels[pc] = e.count;
    immediate(&e, EXIT_PC, pc);
    if (pc == 0) {
      checkhooks(&e);
      compare(&e, BUDGET, site->words);
      branch(&e, LS, EXIT_LABEL);
    }
    if (blockcandidate(op, pc, blockend, site->words))
      blockend = pc + 2 * readblock(&e, p, body, pc);
    switch (op) {
      case OP_GETTABUP: {
        unsigned hint = captureslot(&keys, ins);
        if (scancapturesite(hint)) {
          unsigned offset = offsetof(LuaScanCache, captures) +
                            hint * sizeof(LuaCapturedField);
          unsigned done = scancapture(&e, offset, GETARG_B(ins), a);
#if defined(__arm__)
          readhint(&e, offset);  /* fifth helper argument on a miss */
#endif
          capture(&e, cast(uintptr_t, scanbinding), a, ins);
          linkhere(&e, done);
        }
        else capture(&e, cast(uintptr_t, readcapturedfield), a, ins);
        break;
      }
      case OP_GETFIELD: case OP_GETTABLE: case OP_GETI: {
        unsigned b = GETARG_B(ins), c = GETARG_C(ins);
        unsigned hint = op == OP_GETFIELD
          ? scanslot(keys.fields, LUA_SCAN_FIELDS, c) : LUA_SCAN_FIELDS;
        unsigned done = 0;
        /* An admission excludes trace startup. A miss reaches the original
        ** helper before either input register has been overwritten. */
        _Static_assert(LUA_TABLE_SPLIT_VALUES == 2 && sizeof(Value) == 8 &&
                       LUA_RECORD_FROZEN == UINT64_MAX && LUA_VNUMINT != 255,
                       "record layout, payload stride and packed tag");
        if (scanfieldsite(hint)) done = scanrecord(&e, hint, b, a);
        move(&e, 0, THREAD);
        addoffset(&e, 1, BASE, slot(a));
        addoffset(&e, 2, BASE, slot(b));
        if (op == OP_GETFIELD) {
          immediate(&e, 3, cast(uintptr_t, p->k + c));
          if (scanfieldsite(hint)) {
            readhint(&e, hint * sizeof(LuaRecordBorrow));
            readcall(&e, cast(uintptr_t, scanfield));
            linkhere(&e, done);
          }
          else readcall(&e, cast(uintptr_t, getfield));
        }
        else {
          if (op == OP_GETI) immediate(&e, 3, c);
          else addoffset(&e, 3, BASE, slot(c));
          if (op == OP_GETTABLE && dependentindex(ins, body[pc + 1])) {
            readpairargs(&e, body[pc + 1]);
            readcall(&e, cast(uintptr_t, luaJ_scanpair));
            charge(&e);
            immediate(&e, EXIT_PC, pc + 1);
            compare(&e, 0, 2);
            branch(&e, NE, EXIT_LABEL);
            charge(&e);
            branch(&e, ALWAYS, pc + 2);
            continue;
          }
          if (LUA_SCAN_ARRAY_HINT) {
            readhint(&e, offsetof(LuaScanCache, dense));
            readcall(&e, op == OP_GETI ? cast(uintptr_t, scanliteral)
                                       : cast(uintptr_t, scanindex));
          }
          else readcall(&e, op == OP_GETI ? cast(uintptr_t, scanuncachedliteral)
                                          : cast(uintptr_t, scanuncachedindex));
        }
        break;
      }
      case OP_FORLOOP:
        loopedge(&e, a, site->words);
        continue;
      case OP_CALL:
        if (GETARG_B(ins) != 2 || GETARG_C(ins) != 1) {
          branch(&e, ALWAYS, EXIT_LABEL);
          continue;
        }
        checkhooks(&e);
        guardassert(&e, a);
        break;
      default:
        if (!basic(&e, p, body, &pc)) return 0;
        continue;
    }
    charge(&e);
  }
  e.labels[EXIT_LABEL] = e.count;
  readexit(&e);
  return finishbranches(&e);
}
