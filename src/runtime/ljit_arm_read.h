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

static void readcall (Emitter *e, uintptr_t target) {
  call(e, target);
  compare(e, 0, 0);
  branch(e, EQ, EXIT_LABEL);
}

__attribute__((cold)) int luaJ_emitread (const Proto *p, const LuaLoopSite *site,
                                        unsigned char *code, size_t capacity) {
  Emitter e = { .code = code, .capacity = cast_uint(capacity / 4) };
  const Instruction *body = p->code + site->pc;
  unsigned fields = 0, pc;
  if (site->flags != LUA_LOOP_READ || site->words > LUA_LOOP_MAX_WORDS)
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
    switch (op) {
      case OP_MOVE: case OP_LOADI: case OP_LOADF: case OP_LOADK:
        moveorload(&e, p, ins, op);
        break;
      case OP_LOADFALSE: case OP_LOADTRUE:
        tag(&e, a, op == OP_LOADFALSE ? LUA_VFALSE : LUA_VTRUE);
        break;
      case OP_GETUPVAL:
        captureload(&e, a, GETARG_B(ins));
        break;
      case OP_GETTABUP:
        capture(&e, cast(uintptr_t, readcapturedfield), a, ins);
        break;
      case OP_GETFIELD: case OP_GETTABLE: case OP_GETI: {
        unsigned b = GETARG_B(ins), c = GETARG_C(ins);
        move(&e, 0, THREAD);
        addoffset(&e, 1, BASE, slot(a));
        addoffset(&e, 2, BASE, slot(b));
        if (op == OP_GETFIELD) {
          immediate(&e, 3, cast(uintptr_t, p->k + c));
          readhint(&e, (fields++ % LUA_SCAN_FIELDS) * sizeof(LuaRecordBorrow));
          readcall(&e, cast(uintptr_t, scanfield));
        }
        else {
          if (op == OP_GETI) immediate(&e, 3, c);
          else addoffset(&e, 3, BASE, slot(c));
          readhint(&e, offsetof(LuaScanCache, dense));
          readcall(&e, op == OP_GETI ? cast(uintptr_t, scanliteral)
                                      : cast(uintptr_t, scanindex));
        }
        break;
      }
      case OP_ADD: case OP_ADDI: case OP_SUB: case OP_MUL:
      case OP_ADDK: case OP_SUBK: case OP_MULK:
      case OP_BAND: case OP_BOR: case OP_BXOR: case OP_IDIV:
      case OP_BANDK: case OP_BORK: case OP_BXORK: case OP_IDIVK:
        integerarithmetic(&e, p, ins, op);
        pc++;  /* skip the metamethod instruction */
        break;
      case OP_EQ: case OP_LT: case OP_LE: {
        unsigned condition;
        guardtag(&e, a, LUA_VNUMINT);
        guardtag(&e, GETARG_B(ins), LUA_VNUMINT);
        charge(&e);
        condition = readcompare(&e, a, GETARG_B(ins), op);
        pc++;
        branch(&e, GETARG_k(ins) ? condition : condition ^ 1,
               cast_uint(cast_int(pc) + 1 + GETARG_sJ(body[pc])));
        continue;
      }
      case OP_JMP:
        charge(&e);
        branch(&e, ALWAYS, cast_uint(cast_int(pc) + 1 + GETARG_sJ(ins)));
        continue;
      case OP_FORLOOP:
        loopedge(&e, a, site->words);
        continue;
      default:
        /* An unsupported instruction can be on a skipped forward edge. */
        branch(&e, ALWAYS, EXIT_LABEL);
        continue;
    }
    charge(&e);
  }
  e.labels[EXIT_LABEL] = e.count;
  readexit(&e);
  return finishbranches(&e);
}
