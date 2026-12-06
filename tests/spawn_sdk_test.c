#include <luthr/tasks.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(luthr_lua_runtime_status status) {
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "%s\n", luthr_lua_runtime_status_string(status));
    exit(EXIT_FAILURE);
  }
}

static void run(luthr_lua_runtime *runtime, const char *path,
                const char *const *args) {
  luthr_lua_runtime_status status =
      luthr_lua_runtime_run_file(runtime, path, 2, args, 0);
  if (status != LUTHR_LUA_RUNTIME_OK)
    fprintf(stderr, "%s\n", luthr_lua_runtime_error(runtime));
  check(status);
}

int main(int argc, char **argv) {
  luthr_lua_runtime *runtime;
  luthr_lua_scheduler *scheduler = NULL;
  const char *args[2];
  if (argc != 4 && argc != 5)
    return EXIT_FAILURE;
  check(luthr_lua_runtime_new(&runtime));
  check(luthr_lua_runtime_openlibs(runtime));
  if (argc == 5 && strcmp(argv[4], "automatic") != 0) {
    luthr_lua_scheduler_config config = {0};
    config.parallelism = 1;
    config.native_limit = strcmp(argv[4], "growth") == 0 ? 3 : 1;
    check(luthr_lua_scheduler_new(luthr_lua_runtime_state(runtime), &config,
                                  &scheduler));
  }
  args[0] = argv[2];
  args[1] = argv[3];
  run(runtime, argv[1], args);
  if (strcmp(args[0], "start") == 0) {
    args[0] = "continue";
    run(runtime, argv[1], args);
  }
  if (scheduler != NULL) {
    luthr_lua_runtime_status status = luthr_lua_scheduler_shutdown(scheduler);
    if (status != LUTHR_LUA_RUNTIME_PENDING)
      check(status);
    check(luthr_lua_scheduler_free(scheduler));
  }
  luthr_lua_runtime_free(runtime);
  return EXIT_SUCCESS;
}
