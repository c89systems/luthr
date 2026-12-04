#ifndef LUTHR_TASKS_H
#define LUTHR_TASKS_H

#include <luthr/lua.h>
#include <luthr/lua_runtime.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Host-owned scheduler for one shared Lua VM. */
typedef struct luthr_lua_scheduler luthr_lua_scheduler;
/* Submitted coroutine and its retained outcome. */
typedef struct luthr_lua_task luthr_lua_task;
/* Revocable registration for a Lua function called by a native provider. */
typedef struct luthr_lua_callback luthr_lua_callback;
/* Carrier affinity for a native resource or activation. */
typedef struct luthr_lua_carrier_pin luthr_lua_carrier_pin;

/* Zero fields select automatic sizing. Explicit carrier limits must cover
 * parallelism plus native_limit. Provider callback threads are host-owned;
 * callback_limit separately bounds their admitted entries. */
typedef struct luthr_lua_scheduler_config {
  /* Managed execution slots. Zero uses detected CPU capacity, capped at eight.
   */
  unsigned parallelism;
  /* Total carriers. Zero uses parallelism plus native_limit. */
  unsigned carrier_limit;
  /* Concurrent native calls. Zero uses the selected parallelism. */
  unsigned native_limit;
  /* Concurrent outer entries from provider threads. Zero uses parallelism. */
  unsigned callback_limit;
  /* Instructions per scheduling slice. Zero uses an elapsed-time slice. */
  unsigned quantum_instructions;
} luthr_lua_scheduler_config;

/* NULL options snapshot the owning facade's defaults, or unrestricted defaults
 * for a raw Lua VM. A supplied record is copied: zero disables instruction
 * limits, NULL disables tracing. Contexts remain caller-owned until completion.
 * The budget follows nested coroutines/callbacks and never resets on a yield.
 */
typedef struct luthr_lua_task_options {
  /* Invocation-local VM instruction budget. Zero disables the limit. */
  unsigned long instruction_limit;
  /* Borrowed context returned by luthr_lua_task_context(). */
  void *context;
  /* Optional line observer and its borrowed context. */
  luthr_lua_runtime_trace_fn trace;
  void *trace_context;
} luthr_lua_task_options;

/* Outcome filled by a successful poll, wait, or collect operation. */
typedef struct luthr_lua_task_result {
  /* Task outcome, independent of the status returned by poll/wait/collect. */
  luthr_lua_runtime_status status;
  /* Raw Lua status for the completed coroutine. */
  int lua_status;
  /* Number of Lua values available for collection. */
  int result_count;
} luthr_lua_task_result;

/* Selected scheduler limits and sampled activity counters. */
typedef struct luthr_lua_scheduler_stats {
  unsigned parallelism, carrier_limit, native_limit, callback_limit;
  unsigned runnable, running, native_active, callbacks_active;
  unsigned tasks, finished;
  unsigned affinity_cpus;
  /* Effective CPU capacity in thousandths of a CPU. Zero means unknown. */
  unsigned long quota_milli_cpus;
} luthr_lua_scheduler_stats;

/* Host operations, outside Lua execution/state gates. The VM and scheduler
 * outlive every task handle and entered call. One scheduler may own a VM.
 * Creation/stack preparation/collection on the same receiver are serialized
 * by the host; poll, wait and cancel may run from other host threads. */
luthr_lua_runtime_status
luthr_lua_scheduler_new(luthr_lua_state *, const luthr_lua_scheduler_config *,
                        luthr_lua_scheduler **);

/* Free a quiescent scheduler and close its completion descriptor. BUSY
 * leaves it live while task handles, registrations, or active work remain. */
luthr_lua_runtime_status luthr_lua_scheduler_free(luthr_lua_scheduler *);

/* Permanently close task admission for the VM and request cancellation.
 * PENDING means work must still retire. The host can wait and collect before
 * trying shutdown again. Creating another scheduler for this VM returns
 * ERR_STATE after shutdown. */
luthr_lua_runtime_status luthr_lua_scheduler_shutdown(luthr_lua_scheduler *);

/* Read selected limits and counters into the output record. */
luthr_lua_runtime_status
luthr_lua_scheduler_snapshot(luthr_lua_scheduler *,
                             luthr_lua_scheduler_stats *);

/* Borrow the nonblocking completion descriptor until scheduler free. */
int luthr_lua_scheduler_fd(const luthr_lua_scheduler *);

/* Acknowledge pending completion notifications. Outcomes remain available
 * for polling and collection. */
luthr_lua_runtime_status luthr_lua_scheduler_drain(luthr_lua_scheduler *);

/* Adopt a fresh/yielded child with its function and nargs already on its stack.
 * The host keeps its Lua root until admission succeeds, then stops accessing
 * that coroutine. Final outcomes are retained until collection; ordinary Lua
 * yields become scheduling handoffs and their yielded values are discarded. */
luthr_lua_runtime_status luthr_lua_task_submit(luthr_lua_scheduler *,
                                               luthr_lua_state *, int nargs,
                                               const luthr_lua_task_options *,
                                               luthr_lua_task **);
/* Compile before returning; source/name storage can be released afterward.
 * Protected preparation failures leave a Lua error on the host state.
 * If setup cannot reserve stack space, it leaves the host stack intact.
 * Unlike synchronous facade runs, submission does not replace shared arg. */
luthr_lua_runtime_status
luthr_lua_task_submit_buffer(luthr_lua_scheduler *, const unsigned char *,
                             size_t, const char *,
                             const luthr_lua_task_options *, luthr_lua_task **);

/* Read a completed outcome. PENDING leaves the output record intact. */
luthr_lua_runtime_status luthr_lua_task_poll(luthr_lua_task *,
                                             luthr_lua_task_result *);
/* Zero timeout polls; negative waits without a deadline. A positive timeout
 * uses milliseconds. PENDING leaves outputs intact and does not stop native C.
 */
luthr_lua_runtime_status luthr_lua_task_wait(luthr_lua_task *, long timeout_ms,
                                             luthr_lua_task_result *);

/* Request task cancellation at a runtime boundary. Wait for the outcome
 * before collecting or freeing the task. */
luthr_lua_runtime_status luthr_lua_task_cancel(luthr_lua_task *);
/* Transfer once to a same-VM receiver, or discard results without using a host
 * stack when receiver is NULL. Receiver stack-growth failure preserves the
 * outcome for retry. Free requires a collected outcome and no concurrent
 * calls on this handle. */
luthr_lua_runtime_status luthr_lua_task_collect(luthr_lua_task *,
                                                luthr_lua_state *receiver,
                                                luthr_lua_task_result *);

/* Free a collected task handle after all concurrent observers have retired. */
luthr_lua_runtime_status luthr_lua_task_free(luthr_lua_task *);
/* Borrow a string error until collection/free. Non-string errors have a static
 * description; collect preserves the original Lua value. Serialize with
 * collect. */
const char *luthr_lua_task_error(luthr_lua_task *);
/* Invocation context for either a raw-VM task or an owning facade task. */
void *luthr_lua_task_context(luthr_lua_state *);

/* Push a bounded chunk pipe with send(string), recv(), close(), and stats().
 * Chunks are at most 1024 bytes. Zero capacity selects one slot.
 * Call inside a protected Lua boundary, as for lua_newuserdata. */
void luthr_lua_pipe_new(luthr_lua_state *, unsigned capacity);

/* Invoke receives the function on top and marshals/calls through the Lua
 * API inside a protected boundary. Return normally to the provider. */
typedef void (*luthr_lua_callback_invoke_fn)(luthr_lua_state *, void *);

/* Register the function on top without consuming it. Foreign calls use their
 * own invocation policy; same-carrier nested calls share their task's policy.
 * Zero entry_limit admits one outer entry. Nested owner calls reuse it. */
luthr_lua_runtime_status luthr_lua_callback_new(luthr_lua_scheduler *,
                                                luthr_lua_state *,
                                                unsigned entry_limit,
                                                const luthr_lua_task_options *,
                                                luthr_lua_callback **);

/* Run the invoke function in a registered callback scope. lua_status and
 * error text are optional outputs. BUSY means entry capacity was exhausted. */
luthr_lua_runtime_status luthr_lua_callback_call(luthr_lua_callback *,
                                                 luthr_lua_callback_invoke_fn,
                                                 void *, int *lua_status,
                                                 char *error,
                                                 size_t error_size);

/* Prevent new callback admission while previously entered calls retire. */
luthr_lua_runtime_status luthr_lua_callback_revoke(luthr_lua_callback *);

/* Free a revoked registration after the provider acknowledges revocation.
 * BUSY leaves the registration live until entered calls retire. */
luthr_lua_runtime_status luthr_lua_callback_free(luthr_lua_callback *);

/* Binding-author resource scopes. Create the pin before the native resource,
 * then create/use/close it on that owner. Install protected cleanup before
 * entering the resource. Unpin only after closing, including Lua errors/stop;
 * success frees the pin record. No arbitrary finalizer is adapted by pinning.
 */
luthr_lua_runtime_status luthr_lua_carrier_pin_new(luthr_lua_state *,
                                                   luthr_lua_carrier_pin **);

/* Return true when the current carrier owns the pinned resource. */
int luthr_lua_carrier_pin_owner(const luthr_lua_carrier_pin *);

/* Release and free a pin on its owning carrier after closing the resource. */
luthr_lua_runtime_status luthr_lua_carrier_unpin(luthr_lua_state *,
                                                 luthr_lua_carrier_pin *);

#ifdef __cplusplus
}
#endif
#endif
