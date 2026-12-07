#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <luthr/tasks.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#if defined(__APPLE__)
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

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

#if defined(__APPLE__)
struct system_call {
  const char *ready;
  int result;
};

static void *native_system(void *data) {
  struct system_call *call = data;
  const struct timespec interval = {0, 1000000};
  unsigned attempt;
  for (attempt = 0; attempt < 4000; attempt++) {
    if (access(call->ready, F_OK) == 0) {
      call->result = system("sleep 0.5");
      break;
    }
    nanosleep(&interval, NULL);
  }
  return NULL;
}

static void signal_handler(int signal) { (void)signal; }

static void run_system_signals(luthr_lua_runtime *runtime, const char *path,
                               const char *const *args) {
  struct sigaction action = {0}, previous[2], current;
  struct system_call call;
  const int signals[] = {SIGINT, SIGQUIT};
  unsigned i;
  pthread_t thread;
  call.ready = args[1];
  call.result = -1;
  unlink(call.ready);
  action.sa_handler = signal_handler;
  sigemptyset(&action.sa_mask);
  for (i = 0; i < 2; i++)
    if (sigaction(signals[i], &action, &previous[i]) != 0)
      exit(EXIT_FAILURE);
  if (pthread_create(&thread, NULL, native_system, &call) != 0)
    exit(EXIT_FAILURE);
  run(runtime, path, args);
  if (pthread_join(thread, NULL) != 0 || call.result != 0)
    exit(EXIT_FAILURE);
  unlink(call.ready);
  for (i = 0; i < 2; i++) {
    if (sigaction(signals[i], NULL, &current) != 0 ||
        current.sa_handler != signal_handler ||
        sigaction(signals[i], &previous[i], NULL) != 0) {
      fprintf(stderr, "system changed the disposition of signal %d\n",
              signals[i]);
      exit(EXIT_FAILURE);
    }
  }
}

static void run_pipe_tmpdir(luthr_lua_runtime *runtime, const char *path,
                            char *directory) {
  const char *args[] = {"pipe_tmpdir", "allowed"};
  if (mkdtemp(directory) == NULL || setenv("TMPDIR", directory, 1) != 0)
    exit(EXIT_FAILURE);
  run(runtime, path, args);
  if (chmod(directory, 0777) != 0)
    exit(EXIT_FAILURE);
  args[1] = "denied";
  run(runtime, path, args);
  if (chmod(directory, S_ISVTX | 0777) != 0)
    exit(EXIT_FAILURE);
  args[1] = "allowed";
  run(runtime, path, args);
  if (rmdir(directory) != 0)
    exit(EXIT_FAILURE);
}
#endif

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
#if defined(__APPLE__)
  if (strcmp(args[0], "system_signals") == 0)
    run_system_signals(runtime, argv[1], args);
  else if (strcmp(args[0], "pipe_tmpdir") == 0)
    run_pipe_tmpdir(runtime, argv[1], argv[3]);
  else if (strcmp(args[0], "pipe_umask") == 0) {
    mode_t previous = umask(S_IRWXU);
    run(runtime, argv[1], args);
    umask(previous);
  } else
#endif
    run(runtime, argv[1], args);
  if (strcmp(args[0], "start") == 0) {
    args[0] = "continue";
    run(runtime, argv[1], args);
  }
  if (scheduler != NULL) {
    check(luthr_lua_scheduler_release_to_vm(scheduler));
  }
  luthr_lua_runtime_free(runtime);
  if (strcmp(args[0], "abandoned_pipe") == 0) {
    FILE *pidfile = fopen(args[1], "r");
    long pid;
    int fields;
    if (pidfile == NULL)
      return EXIT_FAILURE;
    fields = fscanf(pidfile, "%ld", &pid);
    if (fclose(pidfile) != 0 || fields != 1 || pid <= 0 || (pid_t)pid != pid)
      return EXIT_FAILURE;
    if (waitpid((pid_t)pid, NULL, WNOHANG) != -1 || errno != ECHILD) {
      fprintf(stderr, "managed pipe shell remained waitable after VM close\n");
      return EXIT_FAILURE;
    }
  }
  if (autoreap && sigaction(SIGCHLD, &original, NULL) != 0)
    return EXIT_FAILURE;
  return EXIT_SUCCESS;
}
