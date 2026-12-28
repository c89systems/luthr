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

/* Zero fields select automatic sizing. The carrier ceiling must cover
 * parallelism plus native_limit. Workers start as needed, within the shared
 * process worker budget. Provider callback threads are host-owned;
 * callback_limit separately bounds their admitted entries. */
typedef struct luthr_lua_scheduler_config {
  /* Managed slots. Zero uses visible logical CPUs and the CPU quota. */
  unsigned parallelism;
  /* Carrier ceiling. Zero uses the process limit or, with an explicit
   * native_limit, parallelism plus native_limit. */
  unsigned carrier_limit;
  /* Concurrent native calls. Zero uses the carrier ceiling minus parallelism.
   */
  unsigned native_limit;
  /* Concurrent outer entries from provider threads. Zero uses twice the
   * selected parallelism. Native callbacks can overlap even with one slot. */
  unsigned callback_limit;
  /* Scheduling slice rounded up to 1024-instruction polling intervals.
   * Zero uses elapsed time. Use instruction_limit for a hard budget. */
  unsigned quantum_instructions;
} luthr_lua_scheduler_config;

/* NULL options snapshot the owning facade's defaults, or unrestricted defaults
 * for a raw Lua VM. Replacing the facade observer revokes inherited tracing.
 * A supplied record is copied: zero disables instruction
 * limits, NULL disables tracing. Contexts remain caller-owned until completion.
 * The budget follows nested coroutines/callbacks and never resets on a yield.
 */
typedef struct luthr_lua_task_options {
  /* Invocation-local VM instruction budget. Zero disables the limit. */
  unsigned long instruction_limit;
  /* Borrowed context returned by luthr_lua_task_context(). */
  void *context;
  /* Optional line observer. */
  luthr_lua_runtime_trace_fn trace;
  /* Borrowed context passed to the line observer. */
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
  /* Selected number of slots for managed Lua execution. */
  unsigned parallelism;
  /* Current ceiling on scheduler workers, including native calls. */
  unsigned carrier_limit;
  /* Native call limit after reserving the managed slots. */
  unsigned native_limit;
  /* Maximum concurrent outer entries from provider threads. */
  unsigned callback_limit;
  /* Work ready to run on a managed slot. */
  unsigned runnable;
  /* Managed slots with a current owner. */
  unsigned running;
  /* Native permits in use, including cached grants. */
  unsigned native_active;
  /* Admitted outer provider calls, including those outside Lua. */
  unsigned callbacks_active;
  /* Host task handles, joined tasks and tracked Lua spawns. */
  unsigned tasks;
  /* Completed tasks with retained outcomes. */
  unsigned finished;
  /* Logical CPUs visible when the scheduler was configured. */
  unsigned affinity_cpus;
  /* Effective CPU capacity in thousandths of a CPU. Zero means unknown. */
  unsigned long quota_milli_cpus;
} luthr_lua_scheduler_stats;

/* Acquire the scheduler for the supplied state's VM. A compatible runtime-owned
 * scheduler transfers to the host. Otherwise NULL config selects automatic
 * defaults for a new scheduler. A VM can have one scheduler at a time.
 *
 * Call from the host, outside Lua execution. Serialize scheduler creation,
 * stack preparation, and collection on the same receiver. Poll, wait, and
 * cancel may run on other host threads. The VM outlives the scheduler, and
 * the scheduler outlives its tasks, callback registrations, and entered calls.
 */
luthr_lua_runtime_status
luthr_lua_scheduler_new(luthr_lua_state *state,
                        const luthr_lua_scheduler_config *config,
                        luthr_lua_scheduler **out);

/* Free a quiescent scheduler and close its completion descriptor. BUSY
 * leaves the scheduler live while host handles, registrations, or detached
 * work remain. Retry after the work retires. */
luthr_lua_runtime_status
luthr_lua_scheduler_free(luthr_lua_scheduler *scheduler);

/* Relinquish this scheduler to its VM. Host handles and registrations must
 * already be retired. Detached Lua work keeps running until VM shutdown.
 * Success invalidates the borrowed host pointer. */
luthr_lua_runtime_status
luthr_lua_scheduler_release_to_vm(luthr_lua_scheduler *scheduler);

/* Permanently close task admission for the VM and request cancellation.
 * PENDING means work must still retire. The host can wait and collect before
 * trying shutdown again. Creating another scheduler for this VM returns
 * ERR_STATE after shutdown. */
luthr_lua_runtime_status
luthr_lua_scheduler_shutdown(luthr_lua_scheduler *scheduler);

/* Sample limits and activity. Counts can change between reads. Use
 * luthr_lua_task_poll() to check a particular task for completion. */
luthr_lua_runtime_status
luthr_lua_scheduler_snapshot(luthr_lua_scheduler *scheduler,
                             luthr_lua_scheduler_stats *out);

/* Read the process budget for Luthr-owned workers. The default is 10000.
 * The main application thread and foreign callback threads are host-owned. */
unsigned luthr_lua_process_thread_limit(void);

/* Set the process worker budget to a value from 2 through INT_MAX.
 * Returns BUSY if existing reservations exceed the requested limit. */
luthr_lua_runtime_status luthr_lua_process_set_thread_limit(unsigned limit);

/* Set an engine's worker limit within its configured ceiling, reserving at
 * least one worker beyond its Lua slots. Lowering the limit retires surplus
 * workers as they become idle. Native frames and pins keep their workers. */
luthr_lua_runtime_status
luthr_lua_scheduler_set_thread_limit(luthr_lua_scheduler *scheduler,
                                     unsigned limit);

/* Borrow the nonblocking completion descriptor for readability polling.
 * Returns -1 for a NULL scheduler. The scheduler owns and closes it. */
int luthr_lua_scheduler_fd(const luthr_lua_scheduler *scheduler);

/* Drain and rearm without consuming outcomes. After each drain, poll every
 * outstanding task before waiting on the descriptor again. A completion
 * during drain can share the wakeup just consumed. A wakeup can also have
 * no remaining task result. Use this function instead of reading the fd. */
luthr_lua_runtime_status
luthr_lua_scheduler_drain(luthr_lua_scheduler *scheduler);

/* Adopt a child with nargs arguments on its stack. A fresh child needs a
 * function at index 1 followed by exactly nargs arguments. A yielded child
 * resumes with the top nargs values. An invalid argument count returns
 * ERR_ARG and leaves the child available for correction and retry.
 * The host keeps its Lua root until admission succeeds, then stops accessing
 * that coroutine. Final outcomes are retained until collection; ordinary Lua
 * yields become scheduling handoffs and their yielded values are discarded. */
luthr_lua_runtime_status
luthr_lua_task_submit(luthr_lua_scheduler *scheduler, luthr_lua_state *thread,
                      int nargs, const luthr_lua_task_options *options,
                      luthr_lua_task **out);
/* Load a source or compatible bytecode buffer and submit it with zero
 * arguments. Source and name storage are borrowed for this call. NULL name
 * uses "=task". The shared `arg` table stays unchanged.
 *
 * A protected preparation failure leaves a Lua error on the scheduler's host
 * stack. Failure to reserve preparation stack space leaves the stack intact.
 */
luthr_lua_runtime_status luthr_lua_task_submit_buffer(
    luthr_lua_scheduler *scheduler, const unsigned char *source, size_t size,
    const char *name, const luthr_lua_task_options *options,
    luthr_lua_task **out);

/* Read an uncollected outcome. OK fills the result record, including the
 * task's own status. PENDING leaves the record intact. */
luthr_lua_runtime_status luthr_lua_task_poll(luthr_lua_task *task,
                                             luthr_lua_task_result *out);
/* Wait from the host for an uncollected outcome. A zero timeout polls, a
 * negative timeout waits indefinitely, and a positive timeout is in
 * milliseconds. OK fills the result record. PENDING reports unfinished work and
 * leaves it intact.
 */
luthr_lua_runtime_status luthr_lua_task_wait(luthr_lua_task *task,
                                             long timeout_ms,
                                             luthr_lua_task_result *out);

/* Request task cancellation at a runtime boundary. Wait for the outcome
 * before collecting or freeing the task. */
luthr_lua_runtime_status luthr_lua_task_cancel(luthr_lua_task *task);
/* Transfer once to a same-VM receiver, or discard results without using a host
 * stack when receiver is NULL. Receiver stack-growth failure preserves the
 * outcome for retry. Free requires a collected outcome and no concurrent
 * calls on this handle. */
luthr_lua_runtime_status luthr_lua_task_collect(luthr_lua_task *task,
                                                luthr_lua_state *receiver,
                                                luthr_lua_task_result *out);

/* Free a collected task handle after all concurrent observers have retired. */
luthr_lua_runtime_status luthr_lua_task_free(luthr_lua_task *task);
/* Borrow an error string until collection. Returns an empty string if no
 * failed outcome is available. Non-string errors have a static description.
 * Collection preserves the Lua value. Serialize with collection. */
const char *luthr_lua_task_error(luthr_lua_task *task);
/* Invocation context for either a raw-VM task or an owning facade task. */
void *luthr_lua_task_context(luthr_lua_state *state);

/* Push a bounded chunk pipe with send(string), recv(), close(), and stats().
 * Chunks are at most 1024 bytes. Zero capacity selects one slot.
 * Call inside a protected Lua boundary, as for lua_newuserdata. */
void luthr_lua_pipe_new(luthr_lua_state *state, unsigned capacity);

/* Invoke receives the function on top and marshals/calls through the Lua
 * API inside a protected boundary. Return normally to the provider. */
typedef void (*luthr_lua_callback_invoke_fn)(luthr_lua_state *state,
                                             void *context);

/* Register the function on top and leave it on the stack. Foreign calls use
 * the copied options, or snapshot the owning runtime's defaults on entry if
 * options is NULL. A raw VM with NULL options uses unrestricted defaults.
 * Same-carrier nested calls share the current invocation policy.
 * An entry_limit of zero or one retains one coroutine. Larger limits allow
 * concurrent outer calls on reusable stacks sharing the closure and heap.
 * The stack can change between calls. Nested owner calls reuse their stack
 * and admission. Synchronize shared host data and clear borrowed pointers. */
luthr_lua_runtime_status
luthr_lua_callback_new(luthr_lua_scheduler *scheduler, luthr_lua_state *state,
                       unsigned entry_limit,
                       const luthr_lua_task_options *options,
                       luthr_lua_callback **out);

/* Run invoke with context in a registered callback scope. lua_status is
 * optional. Pass NULL and zero to omit the error buffer. BUSY means entry
 * capacity was exhausted. ERR_CLOSED means call admission is closed. */
luthr_lua_runtime_status
luthr_lua_callback_call(luthr_lua_callback *callback,
                        luthr_lua_callback_invoke_fn invoke, void *context,
                        int *lua_status, char *error, size_t error_size);

/* Prevent new callback admission while previously entered calls retire. */
luthr_lua_runtime_status
luthr_lua_callback_revoke(luthr_lua_callback *callback);

/* Free a revoked registration after the provider acknowledges that no
 * further caller can start using it. BUSY leaves it live while a call is
 * attempting admission, running or cleaning up. Retry after it returns. */
luthr_lua_runtime_status luthr_lua_callback_free(luthr_lua_callback *callback);

/* Binding-author resource scopes. Create the pin before the native resource,
 * then create/use/close it on that owner. Install protected cleanup before
 * entering the resource. Unpin only after closing, including Lua errors/stop;
 * success frees the pin record. No arbitrary finalizer is adapted by pinning.
 */
luthr_lua_runtime_status luthr_lua_carrier_pin_new(luthr_lua_state *state,
                                                   luthr_lua_carrier_pin **out);

/* Return true when the current carrier owns the pinned resource. */
int luthr_lua_carrier_pin_owner(const luthr_lua_carrier_pin *pin);

/* Release and free a pin on its owning carrier after closing the resource. */
luthr_lua_runtime_status luthr_lua_carrier_unpin(luthr_lua_state *state,
                                                 luthr_lua_carrier_pin *pin);

#ifdef __cplusplus
}
#endif
#endif
