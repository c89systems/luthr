/* Armv8-A versions of complete synchronization paths. See lua.h. */
#ifndef larmvariant_h
#define larmvariant_h

#include "llimits.h"

/* GCC 14 added the leading barrier on Armv7 sequentially consistent
** loads. Mixed Armv7 and Armv8 code needs it after an Armv8 store-release. */
#if defined(__linux__) && defined(__arm__) && __ARM_ARCH == 7 && \
    defined(__GNUC__) && __GNUC__ >= 14 && !defined(__clang__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && !defined(__SANITIZE_THREAD__)
#define LUA_ARM_VARIANTS 1
#else
#define LUA_ARM_VARIANTS 0
#endif

/* Only generic AArch64 builds need runtime selection of RCpc loads. */
#if defined(__linux__) && defined(__aarch64__) && !defined(__ARM_FEATURE_RCPC) && \
    defined(__GNUC__) && __GNUC__ >= 13 && !defined(__clang__) && \
    !defined(__SANITIZE_THREAD__)
#define LUA_AARCH64_RCPC 1
#define LUA_AARCH64_RCPC_TARGET \
  __attribute__((target("+rcpc"), noinline))
LUAI_DDEC(unsigned luaAT_rcpc);
#else
#define LUA_AARCH64_RCPC 0
#endif

#if LUA_ARM_VARIANTS
LUAI_DDEC(unsigned luaAT_v8);
#define LUA_ARM_INLINE __attribute__((always_inline))
#define LUA_ARM_FORCE_INLINE inline LUA_ARM_INLINE
#define LUA_ARM_ORDERED __attribute__((target("arch=armv8-a,fpu=vfpv3-d16"), noinline))

/* Compile the same operation for each ISA. Check the process capability
** once at entry so the compiler emits ordinary atomics throughout the body. */
#define luaAT_define(ordered_linkage, linkage, result, name, parameters, arguments) \
  l_sinline LUA_ARM_INLINE result name##_body parameters; \
  ordered_linkage LUA_ARM_ORDERED result name##_ordered parameters { \
    return name##_body arguments; \
  } \
  linkage result name parameters { \
    if (__atomic_load_n(&luaAT_v8, __ATOMIC_RELAXED)) \
      return name##_ordered arguments; \
    return name##_body arguments; \
  } \
  l_sinline LUA_ARM_INLINE result name##_body parameters
#define luaAT_entry(linkage, result, name, parameters, arguments) \
  luaAT_define(static, linkage, result, name, parameters, arguments)
/* A backend that already selected Armv8 can call this variant directly. */
#define luaAT_sharedentry(result, name, parameters, arguments) \
  luaAT_define(LUAI_FUNC, , result, name, parameters, arguments)
#else
#define LUA_ARM_INLINE
#define LUA_ARM_FORCE_INLINE
#define luaAT_entry(linkage, result, name, parameters, arguments) \
  linkage result name parameters
#define luaAT_sharedentry(result, name, parameters, arguments) \
  result name parameters
#endif

#endif
