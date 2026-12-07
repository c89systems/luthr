#define _POSIX_C_SOURCE 200809L
#include <luthr/tasks.h>
#include <signal.h>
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
  struct sigaction action, original;
  int autoreap;
  if (argc != 4 && argc != 5)
    return EXIT_FAILURE;
  autoreap = argc == 5 && (strcmp(argv[4], "ignored-chld") == 0 ||
                           strcmp(argv[4], "no-child-wait") == 0);
  if (autoreap) {
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    if (strcmp(argv[4], "ignored-chld") == 0)
      action.sa_handler = SIG_IGN;
    else {
      action.sa_handler = SIG_DFL;
      action.sa_flags = SA_NOCLDWAIT;
    }
    if (sigaction(SIGCHLD, &action, &original) != 0)
      return EXIT_FAILURE;
  }
  check(luthr_lua_runtime_new(&runtime));
  check(luthr_lua_runtime_openlibs(runtime));
  if (argc == 5 && !autoreap && strcmp(argv[4], "automatic") != 0) {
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
    check(luthr_lua_scheduler_release_to_vm(scheduler));
  }
  luthr_lua_runtime_free(runtime);
  if (autoreap && sigaction(SIGCHLD, &original, NULL) != 0)
    return EXIT_FAILURE;
  return EXIT_SUCCESS;
}
