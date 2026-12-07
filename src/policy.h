#ifndef LUTHR_PRIVATE_POLICY_H
#define LUTHR_PRIVATE_POLICY_H
#include <lpolicy.h>
#include <luthr/tasks.h>
#include <pthread.h>
#include <stdint.h>

typedef struct TraceBorrow TraceBorrow;
typedef struct LuthrTraceDefaults {
  pthread_mutex_t *mutex;
  pthread_cond_t changed;
  TraceBorrow *active;
  uint64_t revision;
  luthr_lua_runtime_trace_fn callback;
  void *context;
} LuthrTraceDefaults;

LuaPolicy *luthr_policy_new(lua_State *, const luthr_lua_task_options *,
                            void *);
void luthr_policy_reset(LuaPolicy *, const luthr_lua_task_options *);
void luthr_policy_context(LuaPolicy *, void *);
void *luthr_policy_get_context(LuaPolicy *);
void luthr_policy_bind_trace(LuaPolicy *, LuthrTraceDefaults *, uint64_t);
uint64_t luthr_policy_replace_trace(LuthrTraceDefaults *,
                                    luthr_lua_runtime_trace_fn, void *);
void luthr_policy_trace(LuaPolicy *, luthr_lua_runtime_trace_fn, uint64_t);
int luthr_policy_tracing(void *owner);
LuaPolicy *luthr_policy_current(void *owner);
LuaPolicy *luthr_policy_from_state(lua_State *);
void luthr_policy_set_factory(lua_State *, LuaPolicyFactory, void *);
#endif
