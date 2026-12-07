/* POSIX shell processes owned by the VM. See Copyright Notice in lua.h */
#define _GNU_SOURCE
#define lprocess_c
#define LUA_CORE
#include "lprefix.h"

#include "lua.h"
#include "lprocess.h"

#if defined(LUA_USE_POSIX)
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ltask.h"

#if defined(__APPLE__)
#include <crt_externs.h>
#define processenvironment (*_NSGetEnviron())
/* A managed spawn must not see a pipe between creation and FD_CLOEXEC. */
static pthread_mutex_t spawn_mutex = PTHREAD_MUTEX_INITIALIZER;
#else
extern char **environ;
#define processenvironment environ
#endif

int luaPR_managed (void) {
  LuaExecution *execution = luaQ_current();
  LuaTaskRoot *task = execution == NULL ? NULL :
    __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  return task != NULL && task->detached;
}

/* Ordinary and managed streams share a process. Seal ordinary descriptors
** before a later managed spawn can inherit them. */
FILE *luaPR_popen (const char *command, const char *mode) {
#if defined(__linux__)
  return popen(command, mode[0] == 'r' ? "re" : "we");
#elif defined(__APPLE__)
  FILE *stream;
  int failure = 0;
  luaX_checksync(pthread_mutex_lock(&spawn_mutex));
  stream = popen(command, mode);
  if (stream == NULL) failure = errno;
  else if (fcntl(fileno(stream), F_SETFD, FD_CLOEXEC) < 0) failure = errno;
  luaX_checksync(pthread_mutex_unlock(&spawn_mutex));
  if (failure != 0) {
    if (stream != NULL) pclose(stream);
    errno = failure;
    return NULL;
  }
  return stream;
#else
  return popen(command, mode);
#endif
}

static void stop (LuaProcess *process) {
  /* The unreaped leader reserves the group ID until it is unregistered. */
  kill(-process->pid, SIGKILL);
}

void luaPR_stop (global_State *g) {
  LuaProcess *process;
  for (process = g->spawn_processes; process != NULL; process = process->next)
    stop(process);
}

static int start (lua_State *L, LuaProcess *process, const char *command,
                  posix_spawn_file_actions_t *actions) {
  global_State *g = G(L);
  posix_spawnattr_t attributes;
  struct sigaction disposition;
  char *args[] = {"sh", "-c", cast(char *, command), NULL};
  int failure;
  /* Group identity is reserved by a waitable child until we reap it. */
  if (sigaction(SIGCHLD, NULL, &disposition) < 0) return errno;
  if (disposition.sa_handler == SIG_IGN ||
      (disposition.sa_flags & SA_NOCLDWAIT)) return ECHILD;
  failure = posix_spawnattr_init(&attributes);
  if (failure != 0) return failure;
  failure = posix_spawnattr_setpgroup(&attributes, 0);
  if (failure == 0)
    failure = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  if (failure == 0) {
#if defined(__APPLE__)
    luaX_checksync(pthread_mutex_lock(&spawn_mutex));
#endif
    failure = posix_spawn(&process->pid, "/bin/sh", actions, &attributes,
                          args, processenvironment);
#if defined(__APPLE__)
    luaX_checksync(pthread_mutex_unlock(&spawn_mutex));
#endif
  }
  posix_spawnattr_destroy(&attributes);
  if (failure != 0) return failure;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  process->next = g->spawn_processes;
  process->link = &g->spawn_processes;
  if (process->next != NULL) process->next->link = &process->next;
  g->spawn_processes = process;
  if (g->task_admission_closed) stop(process);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  return 0;
}

int luaPR_wait (lua_State *L, LuaProcess *process) {
  LuaWorld *world = &G(L)->world;
  siginfo_t info;
  int observed, failure, status;
  pid_t waited;
  do {
    observed = waitid(P_PID, cast(id_t, process->pid), &info, WEXITED | WNOWAIT);
  } while (observed < 0 && errno == EINTR);
  failure = errno;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  /* The shell may have returned with background jobs still in its group.
  ** End the group while the unreaped leader still reserves its identity. */
  if (observed == 0) stop(process);
  *process->link = process->next;
  if (process->next != NULL) process->next->link = process->link;
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  if (observed < 0) { errno = failure; return -1; }
  do { waited = waitpid(process->pid, &status, 0); }
  while (waited < 0 && errno == EINTR);
  return waited < 0 ? -1 : status;
}

int luaPR_execute (lua_State *L, const char *command) {
  LuaProcess process;
  int failure = start(L, &process, command, NULL);
  if (failure != 0) { errno = failure; return -1; }
  return luaPR_wait(L, &process);
}

#if defined(__linux__)
typedef struct LuaPipeSignal {
  sigset_t previous;
  int restore, pending;
} LuaPipeSignal;

static void blockpipe (LuaPipeSignal *signal) {
  sigset_t set, pending;
  int saved = errno;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  luaX_checksync(pthread_sigmask(SIG_BLOCK, &set, &signal->previous));
  signal->restore = !sigismember(&signal->previous, SIGPIPE);
  if (sigpending(&pending) < 0) abort();
  signal->pending = sigismember(&pending, SIGPIPE);
  errno = saved;
}

static void restorepipe (const LuaPipeSignal *signal, int broken) {
  int saved = errno;
  if (signal->restore) {
    sigset_t pending;
    if (broken && saved == EPIPE && !signal->pending) {
      if (sigpending(&pending) < 0) abort();
      if (sigismember(&pending, SIGPIPE)) {
        sigset_t set;
        int caught;
        sigemptyset(&set);
        sigaddset(&set, SIGPIPE);
        luaX_checksync(sigwait(&set, &caught));
      }
    }
    luaX_checksync(pthread_sigmask(SIG_SETMASK, &signal->previous, NULL));
  }
  errno = saved;
}

/* Protect the actual pipe write so libc's implicit and process-wide
** flushes use the same signal handling as explicit Lua operations. */
static ssize_t writepipe (void *cookie, const char *buffer, size_t length) {
  LuaPipeSignal signal;
  int descriptor = *cast(int *, cookie);
  size_t written = 0;
  ssize_t result = 0;
  if (length == 0) return 0;
  blockpipe(&signal);
  while (written < length) {
    result = write(descriptor, buffer + written, length - written);
    if (result > 0) written += cast(size_t, result);
    else if (result == 0 || errno != EINTR) break;
  }
  restorepipe(&signal, result < 0);
#if !defined(__GLIBC__)
  /* Musl uses a negative result to set the stream's error indicator. */
  if (result < 0) return -1;
#endif
  return cast(ssize_t, written);
}

static int seekpipe (void *cookie, off_t *offset, int whence) {
  UNUSED(cookie);
  UNUSED(offset);
  UNUSED(whence);
  errno = ESPIPE;
  return -1;
}

static int closepipe (void *cookie) {
  return close(*cast(int *, cookie));
}
#endif

static int openpipe (int descriptors[2]) {
#if defined(__linux__)
  return pipe2(descriptors, O_CLOEXEC) < 0 ? errno : 0;
#else
  int failure = 0;
  luaX_checksync(pthread_mutex_lock(&spawn_mutex));
  if (pipe(descriptors) < 0) failure = errno;
  else if (fcntl(descriptors[0], F_SETFD, FD_CLOEXEC) < 0 ||
           fcntl(descriptors[1], F_SETFD, FD_CLOEXEC) < 0) {
    failure = errno;
    close(descriptors[0]);
    close(descriptors[1]);
  }
  luaX_checksync(pthread_mutex_unlock(&spawn_mutex));
  return failure;
#endif
}

FILE *luaPR_open (lua_State *L, LuaProcess *process, const char *command,
                 const char *mode) {
  posix_spawn_file_actions_t actions;
  int descriptors[2], parent, child, target, failure;
  FILE *stream;
  failure = openpipe(descriptors);
  if (failure != 0) { errno = failure; return NULL; }
  parent = descriptors[mode[0] == 'w'];
  child = descriptors[mode[0] == 'r'];
  target = mode[0] == 'r' ? STDOUT_FILENO : STDIN_FILENO;
#if defined(__APPLE__)
  /* Darwin sends SIGPIPE to the process, so a thread mask cannot protect
  ** other threads when a managed write pipe loses its reader. */
  if (mode[0] == 'w' && fcntl(parent, F_SETNOSIGPIPE, 1) < 0) {
    failure = errno;
    close(parent);
    close(child);
    errno = failure;
    return NULL;
  }
#endif
#if defined(__linux__)
  if (mode[0] == 'w') {
    static const cookie_io_functions_t callbacks = {
      NULL, writepipe, seekpipe, closepipe
    };
    process->writer = parent;
    stream = fopencookie(&process->writer, mode, callbacks);
  }
  else
#endif
    stream = fdopen(parent, mode);
  if (stream == NULL) {
    failure = errno;
    close(parent);
  }
  else {
    failure = posix_spawn_file_actions_init(&actions);
    if (failure == 0) {
      failure = posix_spawn_file_actions_adddup2(&actions, child, target);
      if (failure == 0 && child != target)
        failure = posix_spawn_file_actions_addclose(&actions, child);
      if (failure == 0 && parent != target)
        failure = posix_spawn_file_actions_addclose(&actions, parent);
      if (failure == 0) failure = start(L, process, command, &actions);
      posix_spawn_file_actions_destroy(&actions);
    }
    if (failure != 0) { fclose(stream); stream = NULL; }
  }
  close(child);
  errno = failure;
  return stream;
}
#endif
