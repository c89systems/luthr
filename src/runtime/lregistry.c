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

luaAT_entry(, int, luaA_readpackageregistry,
            (lua_State *L, unsigned key, TValue *result), (L, key, result)) {
  global_State *g = G(L);
  LuaRegistryBinding *field = &L->package_registry[key];
  uint64_t binding = __atomic_load_n(&g->registry_sequence, __ATOMIC_ACQUIRE);
  TValue registry;
  lua_assert(key < LUA_PACKAGE_REGISTRY_KEYS);
  if (cachedbinding(g, field, binding, result)) {
    luaC_tracevalue(L, result);
    return 1;
  }
  field->partition_version = NULL;
  field->binding = binding;
  return luaA_tryregistry(g, &registry) && ttistable(&registry) &&
         luaH_readregistrykey(L, hvalue(&registry),
                              __atomic_load_n(&g->package_keys[key],
                                               __ATOMIC_ACQUIRE),
                              result, field);
}
