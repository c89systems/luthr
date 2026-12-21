/* Inline private record access in recursive ARM bodies. See lua.h. */

_Static_assert(sizeof(Value) == 8, "indexed record slots");
#if defined(__aarch64__)
_Static_assert(LUA_RECORD_TAG_BASE == 8 && LUA_RECORD_TAG_WIDTH == 8 &&
               TAGREG == 9, "A64 byte tags");
#else
_Static_assert(LUA_RECORD_TAG_BASE == 2 && LUA_RECORD_TAG_WIDTH == 7 &&
               TAGREG == 12, "A32 packed tags");
#endif

/* x0/r0 holds the table. Use x1/r1 for acquire loads, keeping TAGREG
** live across the trace check on a numeric store. */
static void recordacquire (Emitter *e, unsigned base, unsigned offset) {
#if defined(__aarch64__)
  addoffset(e, 1, base, offset);
  loadacquire(e, 1, 1);
#else
  memory(e, 0xe5900000, 1, base, offset);
  emit(e, 0xf57ff05b);  /* dmb ish */
#endif
}

static void testtracing (Emitter *e, unsigned global) {
  unsigned offset = offsetof(global_State, world) + offsetof(LuaWorld, control);
  _Static_assert(LUA_MARK_ACTIVE == 512, "trace bit");
#if defined(__aarch64__)
  memory(e, 0xf9400000, global, THREAD, offsetof(lua_State, l_G), 8);
  recordacquire(e, global, offset);
  emit(e, 0xf277003f);  /* tst x1,#512 */
#else
  memory(e, 0xe5900000, global, THREAD, offsetof(lua_State, l_G));
  recordacquire(e, global, offset);
  emit(e, 0xe3110c02);  /* tst r1,#512 */
#endif
}

static unsigned tracingmiss (Emitter *e) {
  testtracing(e, 1);
  return jump(e, NE);
}

/* Read the live tag before touching the payload. On a miss even an
** aliased destination must still contain the original receiver. */
static void recordread (Emitter *e, unsigned a, unsigned b, unsigned k) {
  unsigned miss[6], empty, done, nil, i;
  unsigned layout = offsetof(LuaRecursiveFrame, layout) + k * sizeof(Node *);
  unsigned index = offsetof(LuaRecursiveFrame, index) + k;
  loadtag(e, b);
  compare(e, TAGREG, ctb(LUA_VTABLE));
  miss[0] = jump(e, NE);
  loadvalue(e, 0, b);
  recordacquire(e, 0, offsetof(Table, sharing));
#if defined(__aarch64__)
  comparex(e, 1, THREAD);
#else
  emit(e, 0xe1510000 | THREAD);  /* cmp r1,thread */
#endif
  miss[1] = jump(e, NE);
  miss[2] = tracingmiss(e);
#if defined(__aarch64__)
  memory(e, 0xf9400000, 1, CLOSURE, layout, 8);
  comparex(e, 1, 31);
  miss[3] = jump(e, EQ);
  memory(e, 0xf9400000, 2, 0, offsetof(Table, node), 8);
  comparex(e, 1, 2);
  miss[4] = jump(e, NE);
  memory(e, 0x39400000, 2, CLOSURE, index, 1);
  addoffset(e, 1, 0, offsetof(Table, arraydata) + 1);
  emit(e, 0x38626829);  /* ldrb w9,[x1,x2] */
  emit(e, 0x72000d3f);  /* tst w9,#15 */
  empty = jump(e, EQ);
  addoffset(e, 1, 0, sizeof(Table));
  emit(e, 0xf8627823);  /* ldr x3,[x1,x2,lsl #3] */
  storevalue(e, a, 3);
  storetag(e, a, TAGREG);
#else
  memory(e, 0xe5900000, 1, CLOSURE, layout);
  compare(e, 1, 0);
  miss[3] = jump(e, EQ);
  memory(e, 0xe5900000, 2, 0, offsetof(Table, node));
  emit(e, 0xe1510002);  /* cmp r1,r2 */
  miss[4] = jump(e, NE);
  memory(e, 0xe5d00000, 2, CLOSURE, index);
  memory(e, 0xe5900000, TAGREG, 0, offsetof(Table, arraydata));
  emit(e, 0xe0623182);  /* rsb r3,r2,r2,lsl #3: seven bits per slot */
  emit(e, 0xe1a0c33c);  /* lsr ip,ip,r3 */
  emit(e, 0xe7e6c15c);  /* ubfx ip,ip,#2,#7 */
  compare(e, TAGREG, LUA_RECORD_BUILTIN);
  emit(e, 0x03a0c000 | LUA_VBCF);  /* moveq ip,#LUA_VBCF */
  emit(e, 0xe31c000f);  /* tst ip,#15 */
  empty = jump(e, EQ);
  emit(e, 0xe0802182);  /* add r2,r0,r2,lsl #3 */
  memory(e, 0xe5900000, 0, 2, sizeof(Table));
  memory(e, 0xe5900000, 1, 2, sizeof(Table) + 4);
  storevalue(e, a);
  storetag(e, a);
#endif
  done = jump(e, ALWAYS);
  if (!linkbranch(e, empty, e->count)) return;
  recordacquire(e, 0, offsetof(Table, metatable));
#if defined(__aarch64__)
  comparex(e, 1, 31);
#else
  compare(e, 1, 0);
#endif
  miss[5] = jump(e, NE);
  tag(e, a, LUA_VNIL);
  nil = jump(e, ALWAYS);
  for (i = 0; i < sizeof(miss) / sizeof(*miss); i++)
    if (!linkbranch(e, miss[i], e->count)) return;
  move(e, 0, CLOSURE);
  addoffset(e, 1, BASE, slot(a));
  addoffset(e, 2, BASE, slot(b));
  immediate(e, 3, k);
  readcall(e, cast(uintptr_t, recordmiss));
  if (!linkbranch(e, done, e->count) || !linkbranch(e, nil, e->count))
    e->failed = 1;
}

/* Release-store the numeric payload, then publish the updated tag word.
** Return the branch over the helper and its poll-budget synchronization. */
static unsigned recordnumber (Emitter *e, unsigned a, unsigned c, unsigned field) {
  unsigned other, trace, done, shift = luaH_recordtagshift(field);
  unsigned offset = sizeof(Table) + field * sizeof(Value);
  loadtag(e, c);
#if defined(__aarch64__)
  emit(e, 0x12000d21);  /* and w1,w9,#15 */
#else
  emit(e, 0xe20c100f);  /* and r1,ip,#15 */
#endif
  compare(e, 1, LUA_TNUMBER);
  other = jump(e, NE);
  trace = tracingmiss(e);
#if defined(__aarch64__)
  loadvalue(e, 0, a);
  loadvalue(e, 2, c);
  addoffset(e, 1, 0, offset);
  emit(e, 0xc89ffc22);  /* stlr x2,[x1] */
  addoffset(e, 1, 0, offsetof(Table, arraydata));
  memory(e, 0xf9400000, 2, 1, 0, 8);
  emit(e, 0xb3401d22 | ((64 - shift) << 16));  /* bfi x2,x9,#shift,#8 */
  emit(e, 0xc89ffc22);  /* stlr x2,[x1] */
#else
  memory(e, 0xe5900000, 2, BASE, slot(a));
  addoffset(e, 12, 2, offset);
  loadvalue(e, 0, c);
  emit(e, 0xf57ff05b);  /* dmb ish */
  emit(e, 0xe1bc2f9f);  /* ldrexd r2,r3,[ip] */
  emit(e, 0xe1ac2f90);  /* strexd r2,r0,r1,[ip] */
  compare(e, 2, 0);
  emit(e, 0x1afffffb);  /* bne retry */
  memory(e, 0xe5900000, 0, BASE, slot(a));
  loadtag(e, c);
  memory(e, 0xe5900000, 1, 0, offsetof(Table, arraydata));
  emit(e, 0xe7c0101c | ((shift + 6) << 16) | (shift << 7));  /* bfi r1,ip */
  emit(e, 0xf57ff05b);  /* dmb ish */
  memory(e, 0xe5800000, 1, 0, offsetof(Table, arraydata));
#endif
  done = jump(e, ALWAYS);
  if (!linkbranch(e, other, e->count) || !linkbranch(e, trace, e->count))
    e->failed = 1;
  return done;
}
