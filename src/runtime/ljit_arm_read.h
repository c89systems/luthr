/* Shared lowering for ARM read loops. See lua.h for license. */

/* No helper may park or invoke Lua while the hints are live. All guards
** precede the corresponding register update. The caller resumes the first
** uncharged instruction on a miss, including the CALL on a cold edge. */
static int startscan (LuaLoopFrame *frame, LuaScanCache *cache) {
  if (!nativecallready(frame)) return 0;
  memset(cache, 0, sizeof(*cache));
  return 1;
}

static int scanliteral (lua_State *L, TValue *dst, const TValue *receiver,
                        unsigned index, LuaScanArray *hint) {
  TValue key;
  setivalue(&key, index);
  return scanindex(L, dst, receiver, &key, hint);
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
  while (e->nbranches > guards) {
    unsigned at = e->branches[--e->nbranches].position;
    if (!linkbranch(e, at, e->count + 1)) e->failed = 1;
  }
  branch(e, ALWAYS, pc + 2 * t.count);
  return t.count;
}

static int emitread (const Proto *p, const LuaLoopSite *site,
                     unsigned char *code, size_t capacity) {
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  const Instruction *body = p->code + site->pc;
  unsigned pc, blockend = 0;
  LuaScanKeys keys = {0};
  if (site->flags != LUA_LOOP_READ || site->words > LUA_READ_MAX_WORDS)
    return 0;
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
        unsigned hint = scanslot(keys.captures, LUA_SCAN_CAPTURES, GETARG_C(ins));
        if (hint < LUA_SCAN_CAPTURES) {
          readhint(&e, offsetof(LuaScanCache, captures) +
                       hint * sizeof(LuaCapturedField));
          capture(&e, cast(uintptr_t, scanbinding), a, ins);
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
        if (hint < LUA_SCAN_FIELDS) done = scanrecord(&e, hint, b, a);
        move(&e, 0, THREAD);
        addoffset(&e, 1, BASE, slot(a));
        addoffset(&e, 2, BASE, slot(b));
        if (op == OP_GETFIELD) {
          immediate(&e, 3, cast(uintptr_t, p->k + c));
          if (hint < LUA_SCAN_FIELDS) {
            readhint(&e, hint * sizeof(LuaRecordBorrow));
            readcall(&e, cast(uintptr_t, scanfield));
            if (!linkbranch(&e, done, e.count)) return 0;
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
          readhint(&e, offsetof(LuaScanCache, dense));
          readcall(&e, op == OP_GETI ? cast(uintptr_t, scanliteral)
                                      : cast(uintptr_t, scanindex));
        }
        break;
      }
      case OP_BAND: case OP_BOR: case OP_BXOR: case OP_IDIV:
      case OP_BANDK: case OP_BORK: case OP_BXORK: case OP_IDIVK:
        integerarithmetic(&e, p, body + pc, 1, 0);
        pc++;  /* skip the metamethod instruction */
        break;
      case OP_EQ: case OP_EQI: case OP_LT: case OP_LE: {
        unsigned condition;
        guardtag(&e, a, LUA_VNUMINT);
        if (op == OP_EQI)
          condition = immediatecompare(&e, a, GETARG_sB(ins), op);
        else {
          guardtag(&e, GETARG_B(ins), LUA_VNUMINT);
          condition = readcompare(&e, a, GETARG_B(ins), op);
        }
        charge(&e);
        pc++;
        branch(&e, GETARG_k(ins) ? condition : condition ^ 1,
               cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc])));
        continue;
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
        addoffset(&e, 0, BASE, slot(a));
        readcall(&e, cast(uintptr_t, checkedassert));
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
