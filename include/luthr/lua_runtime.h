#ifndef LUTHR_LUA_RUNTIME_H
#define LUTHR_LUA_RUNTIME_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Owning Lua runtime handle for the strict C89 embedding facade.
 *
 * Borrow its main state through luthr_lua_runtime_state() for the full Lua API
 * in <luthr/lua.h> and the scheduler API in <luthr/tasks.h>.
 */
typedef struct luthr_lua_runtime luthr_lua_runtime;

/*
 * Receives one Lua warning fragment. `message` is borrowed until return.
 * A nonzero `to_continue` means the warning has another fragment.
 * The callback and context remain caller-owned. Return normally to Lua.
 */
typedef void (*luthr_lua_runtime_warning_fn)(void *context, const char *message,
                                             int to_continue);

/*
 * Snapshot of a Lua line event, borrowed only until the observer returns.
 * Copy any fields needed afterward. No Lua state or stack access is exposed.
 */
typedef struct luthr_lua_runtime_trace_event {
  /* Lua source identifier, such as @path, =name, or the source text itself. */
  const char *source;
  /* Source identifier length in bytes, excluding its trailing NUL. */
  size_t source_size;
  /* Positive, one-based source line about to execute. */
  int line;
} luthr_lua_runtime_trace_event;

/*
 * Observes a line event synchronously with caller-owned context.
 * The event and its source bytes are borrowed until return. The callback must
 * return normally. Distinct tasks may invoke their observers concurrently.
 */
typedef void (*luthr_lua_runtime_trace_fn)(
    void *context, const luthr_lua_runtime_trace_event *event);

/*
 * Status codes for the runtime facade, scheduler, and task API.
 */
typedef enum luthr_lua_runtime_status {
  /* Operation completed successfully. */
  LUTHR_LUA_RUNTIME_OK = 0,
  /* Invalid argument, missing required callback, or invalid handle. */
  LUTHR_LUA_RUNTIME_ERR_ARG = 1,
  /* Allocation failed, including a runtime-managed byte cap being reached. */
  LUTHR_LUA_RUNTIME_ERR_ALLOC = 2,
  /* Lua source failed to load or compile. */
  LUTHR_LUA_RUNTIME_ERR_LOAD = 3,
  /* Lua code loaded but failed while running. */
  LUTHR_LUA_RUNTIME_ERR_RUNTIME = 4,
  /* Configured Lua VM instruction limit was reached. */
  LUTHR_LUA_RUNTIME_ERR_LIMIT = 5,
  /* The task or scheduler still has work to retire. */
  LUTHR_LUA_RUNTIME_PENDING = 6,
  /* A cancellation request stopped the invocation. */
  LUTHR_LUA_RUNTIME_CANCELLED = 7,
  /* The handle is in a lifecycle state that disallows the operation. */
  LUTHR_LUA_RUNTIME_ERR_STATE = 8,
  /* The scheduler or callback registration has closed admission. */
  LUTHR_LUA_RUNTIME_ERR_CLOSED = 9,
  /* The resource is still in use or its admission capacity is exhausted. */
  LUTHR_LUA_RUNTIME_BUSY = 10
} luthr_lua_runtime_status;

/*
 * Execution flags for file and buffer runs.
 */
typedef enum luthr_lua_runtime_flags {
  /* Open all Lua standard libraries before executing the script. */
  LUTHR_LUA_RUNTIME_OPEN_LIBS = 1
} luthr_lua_runtime_flags;

/*
 * Bitmask for selecting Lua standard libraries.
 *
 * Use with `luthr_lua_runtime_open_libs()`. The package library is required
 * for `require`, package search paths, native module cpaths, and preload
 * modules.
 */
typedef enum luthr_lua_runtime_libs {
  /* Lua base library. */
  LUTHR_LUA_RUNTIME_LIB_BASE = 1,
  /* Lua package library. */
  LUTHR_LUA_RUNTIME_LIB_PACKAGE = 2,
  /* Lua coroutine library. */
  LUTHR_LUA_RUNTIME_LIB_COROUTINE = 4,
  /* Lua table library. */
  LUTHR_LUA_RUNTIME_LIB_TABLE = 8,
  /* Lua I/O library. */
  LUTHR_LUA_RUNTIME_LIB_IO = 16,
  /* Lua OS library. */
  LUTHR_LUA_RUNTIME_LIB_OS = 32,
  /* Lua string library. */
  LUTHR_LUA_RUNTIME_LIB_STRING = 64,
  /* Lua UTF-8 library. */
  LUTHR_LUA_RUNTIME_LIB_UTF8 = 128,
  /* Lua math library. */
  LUTHR_LUA_RUNTIME_LIB_MATH = 256,
  /* Lua debug library. `debug.sethook` is disabled by this strict facade. */
  LUTHR_LUA_RUNTIME_LIB_DEBUG = 512,
  /* All standard libraries supported by this facade. */
  LUTHR_LUA_RUNTIME_LIB_ALL = 1023
} luthr_lua_runtime_libs;

/*
 * C module opener callback used by `luthr_lua_runtime_register_c_module()`.
 *
 * The pointer is the upstream Lua VM state as an opaque `void *` so this public
 * header remains C89-compatible and does not include Lua headers. C89 callbacks
 * may include <luthr/lua.h> and cast the borrowed pointer to
 * luthr_lua_state *. Callbacks using upstream Lua headers require a
 * C99-or-newer translation unit. The borrowed state stores facade policy in Lua
 * extra space; module openers must leave that embedder-owned storage intact.
 */
typedef int (*luthr_lua_runtime_c_module_open_fn)(void *lua_state);

/*
 * Allocates a new block from a runtime allocator.
 *
 * Return NULL on allocation failure. The facade never calls this callback with
 * `size == 0`.
 */
typedef void *(*luthr_lua_runtime_alloc_fn)(void *user, size_t size);

/*
 * Resizes a block from a runtime allocator.
 *
 * This callback is optional. If omitted, the facade allocates a new block,
 * copies `min(old_size, new_size)` bytes, and frees the old block through the
 * same allocator. Return NULL on allocation failure.
 */
typedef void *(*luthr_lua_runtime_realloc_fn)(void *user, void *ptr,
                                              size_t old_size, size_t new_size);

/*
 * Frees a block from a runtime allocator.
 *
 * `size` is the facade's best-known allocation size for the block. The callback
 * must tolerate `ptr == NULL` only if the allocator itself chooses to support
 * that convention; the facade does not intentionally free NULL blocks.
 */
typedef void (*luthr_lua_runtime_free_fn)(void *user, void *ptr, size_t size);

/*
 * Allocator configuration for `luthr_lua_runtime_new_with_allocator()`.
 *
 * If `alloc_fn` and `free_fn` are both NULL, the facade uses the default heap
 * allocator and `realloc_fn` must also be NULL. If either `alloc_fn` or
 * `free_fn` is provided, both must be provided; `realloc_fn` is then optional.
 * `max_bytes == 0` means no facade-enforced byte cap.
 */
typedef struct luthr_lua_runtime_allocator_config {
  /* Opaque pointer passed to all allocator callbacks. */
  void *user;
  /* Required allocation callback when using a custom allocator. */
  luthr_lua_runtime_alloc_fn alloc_fn;
  /* Optional resize callback. */
  luthr_lua_runtime_realloc_fn realloc_fn;
  /* Required free callback when using a custom allocator. */
  luthr_lua_runtime_free_fn free_fn;
  /* Maximum runtime-managed bytes, or 0 for unrestricted. */
  size_t max_bytes;
} luthr_lua_runtime_allocator_config;

/*
 * Returns a static Lua major/minor version string, such as "Lua 5.5".
 * The patch version is recorded in the source provenance guide.
 */
const char *luthr_lua_runtime_lua_version(void);

/*
 * Returns the static facade API revision string, currently "1".
 * The release version and shared-library ABI major are versioned separately.
 */
const char *luthr_lua_runtime_facade_version(void);

/*
 * Creates an unrestricted runtime with the default heap allocator.
 *
 * The bundled VM bounds native recursion to the current thread's available
 * stack and reports exhaustion as a Lua error.
 *
 * On success, writes a new handle to `*out`. The caller owns the handle and
 * must free it with `luthr_lua_runtime_free()`.
 */
luthr_lua_runtime_status luthr_lua_runtime_new(luthr_lua_runtime **out);

/*
 * Creates a runtime with a byte cap for runtime-managed allocations.
 *
 * A max_bytes value of 0 means unrestricted. A cap-induced allocation failure
 * returns LUTHR_LUA_RUNTIME_ERR_ALLOC, including during construction.
 */
luthr_lua_runtime_status
luthr_lua_runtime_new_with_limit(luthr_lua_runtime **out, size_t max_bytes);

/*
 * Creates a runtime with caller-provided allocation callbacks.
 *
 * If alloc_fn and free_fn are NULL, the default heap allocator is used and
 * realloc_fn must also be NULL. If either alloc_fn or free_fn is provided, both
 * must be provided; realloc_fn is optional. The allocator is used for
 * facade-owned memory and as the Lua state allocation hook.
 */
luthr_lua_runtime_status luthr_lua_runtime_new_with_allocator(
    luthr_lua_runtime **out,
    const luthr_lua_runtime_allocator_config *allocator);

/*
 * Frees a runtime.
 *
 * Passing NULL is allowed. Any stored error string, registered preload chunks,
 * and Lua-state memory are released through the runtime allocator.
 * Runtime-owned spawned work is cancelled and retired during close. Release
 * explicitly created schedulers and their task/callback handles first. An
 * explicit scheduler or entered host invocation keeps the runtime owned;
 * free then does nothing.
 */
void luthr_lua_runtime_free(luthr_lua_runtime *runtime);

/* Borrow the runtime's main Lua state. Release the owning runtime with
 * luthr_lua_runtime_free(). Serialize host stack sequences. Task workers
 * access their own admitted coroutines. The runtime outlives schedulers,
 * callback registrations, task handles, and entered calls.
 */
void *luthr_lua_runtime_state(luthr_lua_runtime *runtime);

/*
 * Stores an embedder-owned context pointer.
 *
 * The facade never dereferences or frees this pointer.
 */
void luthr_lua_runtime_set_context(luthr_lua_runtime *runtime, void *context);

/*
 * Replaces the warning sink for this runtime. NULL suppresses warnings.
 * Lua emits fragments; this facade passes each fragment through unchanged.
 * The fragments of a Lua-generated warning stay together across concurrent
 * tasks. Replacement during a warning takes effect on the next fragment. The
 * callback can run during script execution and runtime destruction.
 */
void luthr_lua_runtime_set_warning_callback(
    luthr_lua_runtime *runtime, luthr_lua_runtime_warning_fn callback,
    void *context);

/*
 * Replaces the optional line observer. NULL removes it and ignores context.
 *
 * Observes main-thread and coroutine execution, including Lua finalizers during
 * collection and destruction. Keep callback/context alive until a host setter
 * replaces or removes the observer, or runtime destruction completes. A host
 * setter revokes inherited observers and waits for their in-flight events.
 * Source identifiers retain Lua's @/= prefixes;
 * use source_size rather than assuming source text has no embedded NUL bytes.
 * Native C execution and chunks without line information emit no line events.
 *
 * Observation coexists with instruction limits and cannot alter the budget.
 * Install or remove the observer between host operations. Changes from warning
 * callbacks or C module openers during execution/destruction return ERR_ARG.
 * Within a trace callback, this setter and read-only operations are allowed;
 * replacement/removal takes effect on the next event without joining callbacks.
 * Reclaim retired observer storage after a setter outside trace callbacks or
 * after destruction. Other operations on this runtime return ERR_ARG, or do
 * nothing for void functions, without changing its error. Do not access its
 * Lua state through another API from the callback.
 * Serialize facade host operations on its main state. Task policies snapshot
 * defaults independently; trace observers in distinct tasks can overlap.
 * Callback failures must be recorded in caller-owned context and handled after
 * the host call; the callback has no error return or cancellation channel.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_trace_callback(luthr_lua_runtime *runtime,
                                     luthr_lua_runtime_trace_fn callback,
                                     void *context);

/*
 * Returns the embedder-owned context pointer currently stored on the runtime.
 */
void *luthr_lua_runtime_context(const luthr_lua_runtime *runtime);

/*
 * Retrieves the embedder context from a C module opener callback state.
 */
void *luthr_lua_runtime_context_from_state(void *lua_state);

/*
 * Opens all standard libraries supported by this facade.
 *
 * If the debug library is opened, `debug.sethook` is replaced with a facade
 * error function so Lua code cannot clear or replace instruction-limit hooks.
 */
luthr_lua_runtime_status luthr_lua_runtime_openlibs(luthr_lua_runtime *runtime);

/*
 * Opens the selected standard-library bitmask.
 *
 * If the debug library is selected, `debug.sethook` is replaced with a facade
 * error function so Lua code cannot clear or replace instruction-limit hooks.
 */
luthr_lua_runtime_status luthr_lua_runtime_open_libs(luthr_lua_runtime *runtime,
                                                     int libs);

/*
 * Enables or disables traceback text in runtime errors.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_traceback(luthr_lua_runtime *runtime, int enabled);

/*
 * Sets the default VM instruction budget for future synchronous runs and
 * tasks that inherit runtime defaults. Exhaustion reports ERR_LIMIT.
 *
 * instruction_count must be positive; use
 * luthr_lua_runtime_clear_instruction_limit() to disable it. This is not a
 * wall-clock timeout and cannot interrupt a blocking C call. Exhaustion is
 * terminal for the host run: Lua pcall/xpcall cannot suppress the limit.
 * Ordinary protected-call results and coroutine yields retain native behavior.
 * This embedding policy does not make unrestricted Lua a security sandbox.
 *
 * The budget is shared across coroutines within one host invocation or task.
 * Yielding or resuming does not replenish it. New invocations/tasks snapshot
 * these defaults with a fresh budget. While enabled, instruction accounting
 * runs a count hook for every VM instruction.
 * Lua finalizers participate in the budget. Destruction uses a fresh budget
 * for finalizers when the limit remains enabled; finalizer failures reach the
 * configured warning callback. After exhaustion, xpcall skips the Lua error
 * handler so it cannot run with instruction accounting suspended.
 * coroutine.close applies the current budget to its target before executing
 * Lua close handlers, including coroutines created before the limit changed.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_instruction_limit(luthr_lua_runtime *runtime,
                                        int instruction_count);

/*
 * Removes any configured instruction limit.
 */
luthr_lua_runtime_status
luthr_lua_runtime_clear_instruction_limit(luthr_lua_runtime *runtime);

/*
 * Replaces the runtime Lua module search path.
 *
 * Requires the package library to be open before use.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_package_path(luthr_lua_runtime *runtime,
                                   const char *path);

/*
 * Prepends an entry to the runtime Lua module search path.
 *
 * Requires the package library to be open before use.
 */
luthr_lua_runtime_status
luthr_lua_runtime_prepend_package_path(luthr_lua_runtime *runtime,
                                       const char *path);

/*
 * Replaces the runtime native-module search path.
 *
 * Requires the package library to be open before use.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_package_cpath(luthr_lua_runtime *runtime,
                                    const char *path);

/*
 * Prepends an entry to the runtime native-module search path.
 *
 * Requires the package library to be open before use.
 */
luthr_lua_runtime_status
luthr_lua_runtime_prepend_package_cpath(luthr_lua_runtime *runtime,
                                        const char *path);

/*
 * Sets a Lua global string value.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_global_string(luthr_lua_runtime *runtime,
                                    const char *name, const char *value);

/*
 * Sets a Lua global boolean value.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_global_boolean(luthr_lua_runtime *runtime,
                                     const char *name, int value);

/*
 * Sets a Lua global number value.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_global_number(luthr_lua_runtime *runtime,
                                    const char *name, double value);

/*
 * Sets a Lua global integer from a C89 long. The accepted range is the host
 * long range; use luthr_lua_pushinteger() in the full Lua facade for exact
 * two-word 64-bit values on hosts where long is narrower.
 */
luthr_lua_runtime_status
luthr_lua_runtime_set_global_integer(luthr_lua_runtime *runtime,
                                     const char *name, long value);

/*
 * Registers a named C module opener in the runtime preload table.
 *
 * Requires the package library to be open before use. Writes directly to
 * package.preload, bypassing its __newindex metamethod. The runtime retains
 * opener records until destruction, including replaced registrations. Failed
 * registration releases its new record. Loader upvalues are validated against
 * runtime-owned records; foreign or wrong-kind values raise a Lua error.
 */
luthr_lua_runtime_status
luthr_lua_runtime_register_c_module(luthr_lua_runtime *runtime,
                                    const char *module_name,
                                    luthr_lua_runtime_c_module_open_fn opener);

/*
 * Copies and registers a named Lua source chunk in the runtime preload table.
 * The runtime owns the copy until it is freed; caller storage can be released
 * after this call. Registration writes directly to package.preload, bypassing
 * its __newindex metamethod. A failed registration releases the new copy.
 * The chunk receives all loader arguments, including the module name and
 * loader data supplied by require. Source compilation occurs on first load.
 * The loader validates its upvalue against retained runtime-owned chunks;
 * foreign or wrong-kind values raise a Lua error.
 *
 * Requires the package library to be open before use.
 */
luthr_lua_runtime_status luthr_lua_runtime_register_lua_module(
    luthr_lua_runtime *runtime, const char *module_name,
    const unsigned char *source, size_t source_size, const char *chunk_name);

/*
 * Loads a module for side effects and discards the returned module value.
 */
luthr_lua_runtime_status luthr_lua_runtime_require(luthr_lua_runtime *runtime,
                                                   const char *module_name);

/*
 * Runs Lua source or compatible bytecode from a file synchronously and
 * replaces the global `arg` table.
 *
 * arg[0] is path; arg[1] through arg[argc] copy argv[0] through argv[argc-1].
 * argc must be non-negative; argv may be NULL only when argc is zero. NULL
 * entries become empty strings. LUTHR_LUA_RUNTIME_OPEN_LIBS opens the
 * standard libraries before execution. Script return values are discarded;
 * globals and loaded modules remain in this runtime for subsequent calls.
 */
luthr_lua_runtime_status luthr_lua_runtime_run_file(luthr_lua_runtime *runtime,
                                                    const char *path, int argc,
                                                    const char *const *argv,
                                                    int flags);

/*
 * Runs source or compatible bytecode from a sized buffer synchronously.
 * The buffer may contain embedded NUL bytes.
 *
 * source must be non-NULL even for an empty chunk and is borrowed for this
 * call. arg[0] is chunk_name, or an empty string when NULL. Remaining
 * arguments, flags, discarded return values, and persistent state follow
 * luthr_lua_runtime_run_file().
 */
luthr_lua_runtime_status luthr_lua_runtime_run_buffer(
    luthr_lua_runtime *runtime, const unsigned char *source, size_t source_size,
    const char *chunk_name, int argc, const char *const *argv, int flags);

/*
 * Returns the last facade-owned error message, or an empty string when clear.
 *
 * The returned string is owned by the runtime handle and remains valid until
 * the next facade operation that changes the error state or until the runtime
 * is freed. Task outcomes have their own error state.
 */
const char *luthr_lua_runtime_error(const luthr_lua_runtime *runtime);

/*
 * Clears the last facade-owned error message.
 */
void luthr_lua_runtime_clear_error(luthr_lua_runtime *runtime);

/*
 * Returns a static status description.
 */
const char *luthr_lua_runtime_status_string(luthr_lua_runtime_status status);

#ifdef __cplusplus
}
#endif

#endif
