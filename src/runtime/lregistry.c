/*
** Native access to named registry fields. See lua.h for license.
*/
#define lregistry_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "laccess.h"
#include "lstring.h"
#include "ltableaccess.h"

_Static_assert(LUA_PACKAGE_BINDING_HINTS == 0 || LUA_PACKAGE_BINDING_HINTS == 1,
               "package binding hints must be 0 or 1");

l_sinline LuaRegistryField *registryhint (lua_State *L, const char *name) {
  LuaStringCache *cache = L->strcache;
  uintptr_t address = cast(uintptr_t, name);
  /* Keep low bits for adjacent literals and fold in the next four
  ** bits to separate aligned names. Validate the name and all versions. */
  unsigned hash = cast_uint(address ^ (address >> 4));
  if (l_likely(L->host_cache)) {
#if LUA_HOST_REGISTRY_FIELDS
    return &G(L)->host_registry[hash & (LUA_HOST_REGISTRY_FIELDS - 1)];
#else
    return NULL;
#endif
  }
  if (cache == NULL) return NULL;
#if LUA_REGISTRY_FIELDS == 0 || LUA_HOST_REGISTRY_FIELDS == 0
  if (cache->registry_mask == UINT_MAX) return NULL;
#endif
  return luaE_registryfields(cache) + (hash & cache->registry_mask);
}

/* Check the binding before borrowing the directory. It lives with the table,
** and every named write advances the partition version. The stack claim
** retains both the registry and the validated result. */
l_sinline LUA_ARM_INLINE int cachedbinding (global_State *g, const LuaRegistryBinding *field,
                              uint64_t binding, TValue *result) {
  if (field->partition_version == NULL || field->binding != binding ||
      !luaH_samelayout(field->table, field->layout) ||
      __atomic_load_n(field->partition_version, __ATOMIC_ACQUIRE) != field->revision ||
      __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE) != binding) return 0;
  result->value_ = field->value.value_;
  result->tt_ = field->value.tt_;
  return 1;
}

static int __attribute__((noinline)) registryfieldmiss (
    lua_State *L, const char *name, TValue *result, LuaRegistryField *field,
    int collision, int refresh) {
  uint64_t binding = __atomic_load_n(&G(L)->registry_sequence, __ATOMIC_ACQUIRE);
  TValue registry;
  size_t len = 0;
  /* Probe a bounded cluster only when a different name occupies the
  ** primary hint. A stale binding for the requested name is refreshed
  ** in place. Each candidate requires the same versions as a direct hit. */
  if (collision) {
    LuaRegistryField *base = L->host_cache ? G(L)->host_registry
                                           : luaE_registryfields(L->strcache);
    unsigned mask = L->host_cache ? LUA_HOST_REGISTRY_FIELDS - 1u
                                  : L->strcache->registry_mask;
    unsigned index = cast_uint(field - base);
    enum { PROBES = 4 };
    unsigned probes = PROBES;
#if LUA_REGISTRY_FIELDS < 4 || LUA_HOST_REGISTRY_FIELDS < 4
    if (mask < PROBES - 1) probes = mask + 1;
#endif
    for (unsigned i = 1; i < probes; i++) {
      field = base + ((index + i) & mask);
      if (field->snapshot.partition_version == NULL) break;
      if (field->name[0] == name[0] && strcmp(field->name, name) == 0) {
        if (cachedbinding(G(L), &field->snapshot, binding, result)) return 1;
        break;
      }
    }
  }
  /* A carrier can validate a snapshot but cannot borrow new storage. */
  if (!refresh) return 0;
  if (!luaA_tryregistry(G(L), &registry) || !ttistable(&registry)) return 0;
  while (len <= LUAI_MAXSHORTLEN && name[len] != '\0') len++;
  if (len > LUAI_MAXSHORTLEN) return 0;
  if (field != NULL && len < sizeof(field->name)) {
    field->snapshot.partition_version = NULL;
    field->snapshot.binding = binding;
  }
  else field = NULL;
  return luaH_readsharedname(L, hvalue(&registry), name, len, result, field);
}

/* Search the same bounded cluster under either claim. Otherwise a
** displaced but valid binding forces every native call to reenter. */
l_sinline int readregistryfield (lua_State *L, const char *name, TValue *result,
                                 int refresh) {
  LuaRegistryField *field = registryhint(L, name);
  if (field != NULL && field->snapshot.partition_version != NULL) {
    if (strcmp(field->name, name) != 0)
      return registryfieldmiss(L, name, result, field, 1, refresh);
    /* A name match uses only the local copy. Start checking versions
    ** here, before following any cached registry or partition pointer. */
    global_State *g = G(L);
    uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
    if (cachedbinding(g, &field->snapshot, binding, result)) return 1;
  }
  return refresh && registryfieldmiss(L, name, result, field, 0, 1);
}

__attribute__((hot)) int luaA_cachedregistryfield (
    lua_State *L, const char *name, TValue *result) {
  return readregistryfield(L, name, result, 0);
}

int luaA_readregistryfield (lua_State *L, const char *name, TValue *result) {
  return readregistryfield(L, name, result, 1);
}

#if LUA_PACKAGE_BINDING_HINTS
/* A package name has one registry binding per VM. Copy the weak hint
** before following either pointer. Its sequence protects the copy, while
** the registry and partition versions protect the referenced objects. */
l_sinline LUA_ARM_INLINE int readpackage (const LuaPackageBinding *cache,
                                         uint64_t sequence, LuaRegistryBinding *field) {
  const LuaRegistryBinding *src = &cache->snapshot;
  if (sequence & 1) return 0;
  field->partition_version = __atomic_load_n(&src->partition_version,
                                              __ATOMIC_ACQUIRE);
  field->table = __atomic_load_n(&src->table, __ATOMIC_ACQUIRE);
  field->binding = __atomic_load_n(&src->binding, __ATOMIC_ACQUIRE);
  field->layout = __atomic_load_n(&src->layout, __ATOMIC_ACQUIRE);
  field->revision = __atomic_load_n(&src->revision, __ATOMIC_ACQUIRE);
  __atomic_load(&src->value.value_, &field->value.value_, __ATOMIC_ACQUIRE);
  field->value.tt_ = __atomic_load_n(&src->value.tt_, __ATOMIC_ACQUIRE);
  return __atomic_load_n(&cache->sequence, __ATOMIC_ACQUIRE) == sequence;
}

/* A competing refresh can win. Never wait for it or overwrite a newer
** hint with an older observation. */
static void publishpackage (LuaPackageBinding *cache, uint64_t sequence,
                            const LuaRegistryBinding *field) {
  LuaRegistryBinding *dst = &cache->snapshot;
  Value payload = field->value.value_;
  if ((sequence & 1) ||
      !__atomic_compare_exchange_n(&cache->sequence, &sequence, sequence + 1,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;
  __atomic_store_n(&dst->partition_version, field->partition_version,
                   __ATOMIC_RELEASE);
  __atomic_store_n(&dst->table, field->table, __ATOMIC_RELEASE);
  __atomic_store_n(&dst->binding, field->binding, __ATOMIC_RELEASE);
  __atomic_store_n(&dst->layout, field->layout, __ATOMIC_RELEASE);
  __atomic_store_n(&dst->revision, field->revision, __ATOMIC_RELEASE);
  __atomic_store(&dst->value.value_, &payload, __ATOMIC_RELEASE);
  __atomic_store_n(&dst->value.tt_, field->value.tt_, __ATOMIC_RELEASE);
  __atomic_store_n(&cache->sequence, sequence + 2, __ATOMIC_RELEASE);
}

/* Keep the addressable snapshot used to refresh the hint off the hit path. */
static int __attribute__((noinline)) refreshpackage (
    lua_State *L, unsigned key, TValue *result, uint64_t binding, uint64_t sequence) {
  global_State *g = G(L);
  LuaRegistryBinding field;
  TValue registry;
  field.partition_version = NULL;
  field.binding = binding;
  if (!luaA_tryregistry(g, &registry) || !ttistable(&registry) ||
      !luaH_readregistrykey(L, hvalue(&registry),
                            __atomic_load_n(&g->package_keys[key], __ATOMIC_ACQUIRE),
                            result, &field)) return 0;
  if (field.partition_version != NULL)
    publishpackage(&g->package_registry[key], sequence, &field);
  return 1;
}
#endif

luaAT_entry(, int, luaA_readpackageregistry,
            (lua_State *L, unsigned key, TValue *result), (L, key, result)) {
  global_State *g = G(L);
  lua_assert(key < LUA_PACKAGE_REGISTRY_KEYS);
#if LUA_PACKAGE_BINDING_HINTS
  LuaPackageBinding *cache = &g->package_registry[key];
  uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
  uint64_t sequence = __atomic_load_n(&cache->sequence, __ATOMIC_ACQUIRE);
  LuaRegistryBinding field;
  if (readpackage(cache, sequence, &field) &&
      cachedbinding(g, &field, binding, result)) {
    luaC_tracevalue(L, result);
    return 1;
  }
  return refreshpackage(L, key, result, binding, sequence);
#else
  TValue registry;
  return luaA_tryregistry(g, &registry) && ttistable(&registry) &&
    luaH_readregistrykey(L, hvalue(&registry),
                         __atomic_load_n(&g->package_keys[key], __ATOMIC_ACQUIRE),
                         result, NULL);
#endif
}
