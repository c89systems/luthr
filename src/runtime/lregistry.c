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

l_sinline LuaRegistryField *registryhint (lua_State *L, const char *name) {
  LuaStringCache *cache = L->strcache;
  uintptr_t address = cast(uintptr_t, name);
  /* Short literals often share an aligned word. Keep the low address
  ** bits and use the VM's larger directory only for its exclusive borrower.
  ** A hint still requires the complete name and all three versions. */
  if (L->host_cache) {
    unsigned index = cast_uint(address ^ (address >> 8)) % LUA_HOST_REGISTRY_FIELDS;
    return &G(L)->host_registry[index];
  }
  unsigned set = cast_uint((address >> 3) ^ (address >> 13)) % LUA_REGISTRY_FIELDS;
  return cache != NULL ? &cache->registry[set] : NULL;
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
  *result = field->value;
  return 1;
}

l_sinline int cachedregistryfield (global_State *g, const LuaRegistryField *field,
                                   const char *name, uint64_t binding,
                                   TValue *result) {
  return field != NULL && field->snapshot.partition_version != NULL &&
         strcmp(field->name, name) == 0 &&
         cachedbinding(g, &field->snapshot, binding, result);
}

int luaA_cachedregistryfield (lua_State *L, const char *name, TValue *result) {
  global_State *g = G(L);
  uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
  return cachedregistryfield(g, registryhint(L, name), name, binding, result);
}

static int __attribute__((noinline)) registryfieldmiss (
    lua_State *L, const char *name, TValue *result, LuaRegistryField *field,
    uint64_t binding) {
  TValue registry;
  size_t len = 0;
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

int luaA_readregistryfield (lua_State *L, const char *name, TValue *result) {
  global_State *g = G(L);
  LuaRegistryField *field = registryhint(L, name);
  uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
  if (cachedregistryfield(g, field, name, binding, result)) return 1;
  return registryfieldmiss(L, name, result, field, binding);
}

/* A package name has one registry binding per VM. Copy the weak hint
** before following either pointer. Its sequence protects the copy, while
** the registry and partition versions protect the referenced objects. */
l_sinline int readpackage (const LuaPackageBinding *cache, uint64_t sequence,
                           LuaRegistryBinding *field) {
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
  __atomic_store(&dst->value.value_, &field->value.value_, __ATOMIC_RELEASE);
  __atomic_store_n(&dst->value.tt_, field->value.tt_, __ATOMIC_RELEASE);
  __atomic_store_n(&cache->sequence, sequence + 2, __ATOMIC_RELEASE);
}

luaAT_entry(, int, luaA_readpackageregistry,
            (lua_State *L, unsigned key, TValue *result), (L, key, result)) {
  global_State *g = G(L);
  LuaPackageBinding *cache = &g->package_registry[key];
  uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
  uint64_t sequence = __atomic_load_n(&cache->sequence, __ATOMIC_ACQUIRE);
  LuaRegistryBinding field;
  TValue registry;
  lua_assert(key < LUA_PACKAGE_REGISTRY_KEYS);
  if (readpackage(cache, sequence, &field) &&
      cachedbinding(g, &field, binding, result)) {
    luaC_tracevalue(L, result);
    return 1;
  }
  field.partition_version = NULL;
  field.binding = binding;
  if (!luaA_tryregistry(g, &registry) || !ttistable(&registry) ||
      !luaH_readregistrykey(L, hvalue(&registry),
                            __atomic_load_n(&g->package_keys[key], __ATOMIC_ACQUIRE),
                            result, &field)) return 0;
  if (field.partition_version != NULL) publishpackage(cache, sequence, &field);
  return 1;
}
