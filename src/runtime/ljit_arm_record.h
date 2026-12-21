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
static void recordread (Emitter *e, unsigned a, unsigned b, unsigned k,
                        int table) {
  unsigned miss[6], empty, done, nil, i;
  unsigned layout = offsetof(LuaRecursiveFrame, layout) + k * sizeof(Node *);
  unsigned index = offsetof(LuaRecursiveFrame, index) + k;
  if (!table) {
    loadtag(e, b);
    compare(e, TAGREG, ctb(LUA_VTABLE));
    miss[0] = jump(e, NE);
  }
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
  for (i = table ? 1 : 0; i < sizeof(miss) / sizeof(*miss); i++)
    if (!linkbranch(e, miss[i], e->count)) return;
  move(e, 0, CLOSURE);
  addoffset(e, 1, BASE, slot(a));
  addoffset(e, 2, BASE, slot(b));
  immediate(e, 3, k);
  readcall(e, cast(uintptr_t, recordmiss));
  if (!linkbranch(e, done, e->count) || !linkbranch(e, nil, e->count))
    e->failed = 1;
}

/* A link between two fresh records needs a bound task batch. All other
** register sources can still take the numeric path. */
static unsigned recordguard (Emitter *e, unsigned c, RecordSource source) {
  if (source == RECORD_LINK) {
#if defined(__aarch64__)
    memory(e, 0xf9400000, 1, CLOSURE, batchoffset(page), 8);
    comparex(e, 1, 31);
#else
    memory(e, 0xe5900000, 1, CLOSURE, batchoffset(page));
    compare(e, 1, 0);
#endif
    return jump(e, EQ);
  }
  if (source == RECORD_NUMBER) {
#if defined(__aarch64__)
    loadtag(e, c);  /* A32 reloads the tag after publishing the payload. */
#endif
    return 0;
  }
  loadtag(e, c);
#if defined(__aarch64__)
  emit(e, 0x12000d21);  /* and w1,w9,#15 */
#else
  emit(e, 0xe20c100f);  /* and r1,ip,#15 */
#endif
  compare(e, 1, LUA_TNUMBER);
  return jump(e, NE);
}

/* Mirror luaC_notetaskedges before publishing a young reference.
** The receiver is private, but its 64-bit state must remain atomic. */
static void recordedge (Emitter *e) {
  _Static_assert(NURSERY_TASK_EDGES == 32, "outgoing task edge bit");
#if defined(__aarch64__)
  addoffset(e, 1, 0, offsetof(Table, gcstate));
  loadacquire(e, 10, 1);
  emit(e, 0xb27b014a);  /* orr x10,x10,#32 */
  emit(e, 0xc89ffc2a);  /* stlr x10,[x1] */
#else
  addoffset(e, 12, 2, offsetof(Table, gcstate));
  unsigned retry = e->count;
  emit(e, 0xe1bc0f9f);  /* ldrexd r0,r1,[ip] */
  emit(e, 0xe3800020);  /* orr r0,r0,#32 */
  emit(e, 0xf57ff05b);  /* dmb ish */
  emit(e, 0xe1ac3f90);  /* strexd r3,r0,r1,[ip] */
  compare(e, 3, 0);
  if (!linkbranch(e, jump(e, NE), retry)) e->failed = 1;
#endif
}

/* Release-store the payload, then publish the updated tag word. */
static unsigned recordinit (Emitter *e, unsigned a, unsigned c,
                            const RecordStore *store) {
  unsigned shift = luaH_recordtagshift(store->field);
  unsigned offset = sizeof(Table) + store->field * sizeof(Value);
  unsigned other = recordguard(e, c, store->source);
  unsigned trace = tracingmiss(e), done;
#if defined(__aarch64__)
  loadvalue(e, 0, a);
  if (store->source == RECORD_LINK) {
    recordedge(e);
    immediate(e, TAGREG, ctb(LUA_VTABLE));
  }
  loadvalue(e, 2, c);
  addoffset(e, 1, 0, offset);
  emit(e, 0xc89ffc22);  /* stlr x2,[x1] */
  addoffset(e, 1, 0, offsetof(Table, arraydata));
  memory(e, 0xf9400000, 2, 1, 0, 8);
  emit(e, 0xb3401d22 | ((64 - shift) << 16));  /* bfi x2,x9,#shift,#8 */
  emit(e, 0xc89ffc22);  /* stlr x2,[x1] */
#else
  memory(e, 0xe5900000, 2, BASE, slot(a));
  if (store->source == RECORD_LINK) recordedge(e);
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
  if ((other && !linkbranch(e, other, e->count)) ||
      !linkbranch(e, trace, e->count))
    e->failed = 1;
  return done;
}

/* Page and table fields mix pointers and 32-bit counters on A64. */
static void recordload (Emitter *e, unsigned dst, unsigned base,
                        unsigned offset, unsigned size) {
#if defined(__aarch64__)
  memory(e, size == 8 ? 0xf9400000 : 0xb9400000, dst, base, offset, size);
#else
  if (size != 4) { e->failed = 1; return; }
  memory(e, 0xe5900000, dst, base, offset);
#endif
}

static void recordput (Emitter *e, unsigned src, unsigned base,
                       unsigned offset, unsigned size) {
#if defined(__aarch64__)
  memory(e, size == 8 ? 0xf9000000 : 0xb9000000, src, base, offset, size);
#else
  if (size != 4) { e->failed = 1; return; }
  memory(e, 0xe5800000, src, base, offset);
#endif
}

/* The page is private. Index its two bitmaps in 32-bit units on both
** little-endian targets. x10/r10 addresses the word, x11/r11 is the mask. */
static void markslot (Emitter *e, unsigned offset) {
  recordload(e, 12, 10, offset, 4);
#if defined(__aarch64__)
  emit(e, 0x2a0b018c);  /* orr w12,w12,w11 */
#else
  emit(e, 0xe18cc00b);  /* orr ip,ip,r11 */
#endif
  recordput(e, 12, 10, offset, 4);
}

/* x0/r0 = page, x1/r1 = slot. Keep the shape and next batch count
** in registers 2 and 3. Return the table address in register 0. */
static void takevirgin (Emitter *e, LuaRecordShape keys) {
  recordload(e, 1, 0, offsetof(LuaAllocPage, virgin), 4);
  addoffset(e, 10, 1, 1);
  recordput(e, 10, 0, offsetof(LuaAllocPage, virgin), 4);
  immediate(e, 10, recordstride(keys));
#if defined(__aarch64__)
  emit(e, 0x9b0a002e);  /* madd x14,x1,x10,x0 */
#else
  emit(e, 0xe02e0a91);  /* mla lr,r1,r10,r0 */
#endif
  addoffset(e, 10, 0, LUA_BLOCK_COLLECTABLE);
  recordput(e, 10, 14, LUA_ALLOC_PAGE_HEADER, sizeof(uintptr_t));
  immediate(e, 11, 1);
#if defined(__aarch64__)
  emit(e, 0x1ac1216b);  /* lsl w11,w11,w1 */
  emit(e, 0x53057c21);  /* lsr w1,w1,#5 */
  emit(e, 0x8b21480a);  /* add x10,x0,w1,uxtw #2 */
#else
  emit(e, 0xe201a01f);  /* and r10,r1,#31 */
  emit(e, 0xe1a0ba1b);  /* lsl r11,r11,r10 */
  emit(e, 0xe1a012a1);  /* lsr r1,r1,#5 */
  emit(e, 0xe080a101);  /* add r10,r0,r1,lsl #2 */
#endif
  markslot(e, offsetof(LuaAllocPage, trace_slots));
  recordload(e, 1, 0, offsetof(LuaAllocPage, bytes), sizeof(size_t));
  immediate(e, 12, RECORD_YOUNG);
#if defined(__aarch64__)
  emit(e, 0x8b01014a);  /* add x10,x10,x1 */
  emit(e, 0xcb0c014a);  /* sub x10,x10,x12 */
#else
  emit(e, 0xe08aa001);  /* add r10,r10,r1 */
  emit(e, 0xe04aa00c);  /* sub r10,r10,ip */
#endif
  markslot(e, 0);
  addoffset(e, 0, 14, RECORD_FIRST);
}

static unsigned recordallocation (Emitter *e, unsigned a, LuaRecordShape keys) {
  unsigned miss[5], done, i;
  const unsigned ptr = sizeof(uintptr_t);
  immediate(e, 2, keys);
  recordload(e, 0, CLOSURE, batchoffset(page), ptr);
#if defined(__aarch64__)
  comparex(e, 0, 31);
#else
  compare(e, 0, 0);
#endif
  miss[0] = jump(e, EQ);
  recordload(e, 1, CLOSURE, batchoffset(retained), ptr);
#if defined(__aarch64__)
  comparex(e, 1, 2);
#else
  emit(e, 0xe1510002);  /* cmp r1,r2 */
#endif
  miss[1] = jump(e, NE);
  recordload(e, 3, CLOSURE, batchoffset(count), 4);
  recordload(e, 1, CLOSURE, batchoffset(limit), 4);
  addoffset(e, 3, 3, 1);
#if defined(__aarch64__)
  emit(e, 0x6b01007f);  /* cmp w3,w1 */
#else
  emit(e, 0xe1530001);  /* cmp r3,r1 */
#endif
  miss[2] = jump(e, LO ^ 1);
  recordload(e, 1, 0, offsetof(LuaAllocPage, local), ptr);
#if defined(__aarch64__)
  comparex(e, 1, 31);
#else
  compare(e, 1, 0);
#endif
  miss[3] = jump(e, NE);
  checkhooks(e);
  recordload(e, 1, THREAD, offsetof(lua_State, l_G), ptr);
  immediate(e, 10, offsetof(global_State, gcstp));
#if defined(__aarch64__)
  emit(e, 0x386a6821);  /* ldrb w1,[x1,x10] */
#else
  emit(e, 0xe7d1100a);  /* ldrb r1,[r1,r10] */
#endif
  compare(e, 1, 0);
  miss[4] = jump(e, NE);

  takevirgin(e, keys);
  immediate(e, 1, 0);
  immediate(e, 10, recordheader(keys));
  immediate(e, 11, luaH_emptyrecordtags());
  immediate(e, 12, LUA_TASK_PAGE_STATE);
  recordput(e, 1, 0, offsetof(Table, next), ptr);
  recordput(e, 10, 0, offsetof(Table, tt), 4);
  recordput(e, 1, 0, offsetof(Table, asize), 4);
  recordput(e, THREAD, 0, offsetof(Table, sharing), ptr);
  recordput(e, 1, 0, offsetof(Table, sequence), ptr);
  recordput(e, 1, 0, offsetof(Table, access), ptr);
  recordput(e, 11, 0, offsetof(Table, arraydata), ptr);
  recordput(e, 2, 0, offsetof(Table, node), ptr);
  recordput(e, 1, 0, offsetof(Table, metatable), ptr);
  recordput(e, 12, 0, offsetof(Table, gcstate), ptr);
#if !defined(__aarch64__)
  recordput(e, 1, 0, offsetof(Table, sequence) + 4, 4);
  recordput(e, 1, 0, offsetof(Table, gcstate) + 4, 4);
#endif
  recordput(e, 3, CLOSURE, batchoffset(count), 4);
  recordput(e, 0, BASE, slot(a), ptr);
  tag(e, a, ctb(LUA_VTABLE));
  done = jump(e, ALWAYS);
  for (i = 0; i < 5; i++)
    if (!linkbranch(e, miss[i], e->count)) e->failed = 1;
  return done;
}
