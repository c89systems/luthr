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
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lapi.h"
#include "lmem.h"
#include "ltask.h"

/* Immediate exit and managed spawn serialize through registration. On Darwin
** the same mutex seals ordinary popen descriptors before managed launches. */
static pthread_mutex_t spawn_mutex = PTHREAD_MUTEX_INITIALIZER;
#if defined(__APPLE__)
#include <crt_externs.h>
#include <sys/acl.h>
#define processenvironment (*_NSGetEnviron())
#else
extern char **environ;
#define processenvironment environ
#endif

static LuaTaskRoot *currenttask (void) {
  LuaExecution *execution = luaQ_current();
  return execution == NULL ? NULL :
    __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
}

int luaPR_managedpipe (lua_State *L) {
  LuaTaskRoot *task = currenttask();
  return task != NULL && task->global == G(L) && task->detached && !task->linger;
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

void luaPR_stopowner (LuaTaskRoot *task) {
  LuaProcess *process;
  for (process = task->global->spawn_processes; process != NULL;
       process = process->next)
    if (process->waiter_task == task) stop(process);
}

void luaPR_exit (lua_State *L, int status) {
  global_State *g = G(L);
  luaX_checksync(pthread_mutex_lock(&spawn_mutex));
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  g->task_admission_closed = 1;
  luaPR_stop(g);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaX_checksync(pthread_mutex_unlock(&spawn_mutex));
  exit(status);
}

/* Caller holds spawn_mutex. */
static int launch (pid_t *pid, const char *command,
                   posix_spawn_file_actions_t *actions,
                   posix_spawnattr_t *attributes) {
  char *args[] = {"sh", "-c", cast(char *, command), NULL};
  return posix_spawn(pid, "/bin/sh", actions, attributes, args,
                     processenvironment);
}

/* Caller holds world.mutex. */
static int stopped (global_State *g, LuaProcess *process) {
  LuaTaskRoot *waiter = process->waiter_task;
  if (waiter != NULL && waiter->phase == LUA_TASK_FINISHING) {
    /* A shell wait here could occupy the permit a peer needs to unwind. */
    waiter->cleanup_cancelled |= LUA_TASK_CLEANUP_WAIT_CANCELLED;
    return 1;
  }
  return g->task_admission_closed ||
         (waiter != NULL &&
          (waiter->cleanup_cancelled & LUA_TASK_CLEANUP_REQUESTED));
}

static int start (lua_State *L, LuaProcess *process, const char *command,
                  posix_spawn_file_actions_t *actions) {
  global_State *g = G(L);
  posix_spawnattr_t attributes;
  struct sigaction disposition;
  int failure;
  process->terminal_blocked = 0;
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
    luaX_checksync(pthread_mutex_lock(&spawn_mutex));
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    if (stopped(g, process)) failure = ECANCELED;
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
    if (failure == 0)
      failure = launch(&process->pid, command, actions, &attributes);
    if (failure == 0) {
      luaX_checksync(pthread_mutex_lock(&g->world.mutex));
      process->next = g->spawn_processes;
      process->link = &g->spawn_processes;
      if (process->next != NULL) process->next->link = &process->next;
      g->spawn_processes = process;
      if (stopped(g, process)) stop(process);
      luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
    }
    luaX_checksync(pthread_mutex_unlock(&spawn_mutex));
  }
  posix_spawnattr_destroy(&attributes);
  return failure;
}

static int childnotice (LuaProcess *process, siginfo_t *info, int options) {
  int observed;
  info->si_pid = 0;
  do {
    observed = waitid(P_PID, cast(id_t, process->pid), info, options);
  } while (observed < 0 && errno == EINTR);
  return observed;
}

/* Preserve the leader until collection, including when a background
** process group is stopped by an attempt to use the controlling terminal. */
static int waitshell (LuaProcess *process, siginfo_t *info, int options) {
  for (;;) {
    int observed = childnotice(process, info, options | WEXITED | WNOWAIT |
      (process->terminal_blocked ? 0 : WSTOPPED));
    if (observed < 0 || info->si_pid == 0 || info->si_code != CLD_STOPPED)
      return observed;
    if (info->si_status != SIGTTIN && info->si_status != SIGTTOU) {
      /* Consume ordinary stop notices so a paused job can later resume. */
      if (childnotice(process, info, WSTOPPED | WNOHANG) < 0) return -1;
      if (info->si_pid == 0 ||
          (info->si_status != SIGTTIN && info->si_status != SIGTTOU)) continue;
    }
    process->terminal_blocked = 1;
    stop(process);
  }
}

static int waitprocess (lua_State *L, LuaProcess *process) {
  LuaWorld *world = &G(L)->world;
  siginfo_t info;
  int observed, failure, status;
  pid_t waited;
  observed = waitshell(process, &info, 0);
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
  if (waited < 0) return -1;
  if (process->terminal_blocked) { errno = EIO; return -1; }
  return status;
}

static int closeprocess (lua_State *L, LuaProcess *process) {
  int failure = fclose(process->stream) == 0 ? 0 : errno;
  int status = waitprocess(L, process);
  if (status == -1) return -1;
  errno = failure;
  return failure == 0 ? status : -1;
}

int luaPR_close (lua_State *L, LuaProcess *process) {
  int status = closeprocess(L, process);
  int failure = errno;
  lua_lock(L);
  luaM_free(L, process);
  lua_unlock(L);
  errno = failure;
  return status;
}

void luaPR_closeall (lua_State *L) {
  LuaProcess *process;
  /* The scheduler has retired and Lua has run its finalizers. Surviving
  ** pipe records own their streams even if a finalizer never closed them. */
  while ((process = G(L)->spawn_processes) != NULL) {
    lua_assert(process->stream != NULL);
    closeprocess(L, process);
    luaM_free(L, process);
  }
}

int luaPR_execute (lua_State *L, const char *command, int *status) {
  LuaProcess process;
  LuaTaskRoot *task = currenttask();
  int failure;
  if (task == NULL || task->global != G(L) || task->linger ||
      (!task->detached && !task->cli_group)) return 0;
  process.stream = NULL;
  process.waiter_task = task->cli_group ? task : NULL;
  failure = start(L, &process, command, NULL);
  if (failure == 0) *status = waitprocess(L, &process);
  else { errno = failure; *status = -1; }
  return 1;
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
#endif

enum { PIPE_CHECK_MS = 50 };

/* Preserve the process-group reservation until close collects the status. */
static int checkshell (LuaProcess *process) {
  siginfo_t info;
  int observed;
  if (process->shell_exited) return 1;
  observed = waitshell(process, &info, WNOHANG);
  if (observed < 0) return -1;
  if (process->terminal_blocked) { errno = EIO; return -1; }
  if (info.si_pid == 0) return 0;
  stop(process);
  process->shell_exited = 1;
  return 1;
}

static int waitpipe (LuaProcess *process, short events) {
  struct pollfd pipe = {process->descriptor, events, 0};
  for (;;) {
    int observed = checkshell(process);
    if (observed != 0) return observed;
    observed = poll(&pipe, 1, PIPE_CHECK_MS);
    if (observed > 0) return 0;
    if (observed < 0 && errno != EINTR) return -1;
  }
}

static int wouldblock (void) {
  return errno == EAGAIN || errno == EWOULDBLOCK;
}

/* Observe completion even if descendants keep I/O continuously ready.
** Bound waitid calls during bulk reads and writes. */
static int checkpipe (LuaProcess *process) {
  struct timespec time;
  uint64_t now;
  if (process->terminal_blocked) { errno = EIO; return -1; }
  if (process->shell_exited) return 1;
  if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) return checkshell(process);
  now = cast(uint64_t, time.tv_sec) * UINT64_C(1000000000) +
        cast(uint64_t, time.tv_nsec);
  if (now < process->check_at) return 0;
  process->check_at = now + UINT64_C(1000000) * PIPE_CHECK_MS;
  return checkshell(process);
}

static ssize_t readpipe (void *cookie, char *buffer, size_t length) {
  LuaProcess *process = cookie;
  int draining = checkpipe(process);
  if (draining < 0) return -1;
  for (;;) {
    ssize_t result = read(process->descriptor, buffer, length);
    if (result >= 0) return result;
    if (errno == EINTR) continue;
    if (!wouldblock()) return -1;
    /* Bytes already queued remain readable after the group is stopped.
    ** A descriptor held elsewhere should no longer delay end of input. */
    if (draining) return 0;
    draining = waitpipe(process, POLLIN);
    if (draining < 0) return -1;
  }
}

/* Protect the actual pipe write so libc's implicit and process-wide
** flushes use the same signal handling as explicit Lua operations. */
static ssize_t writepipe (void *cookie, const char *buffer, size_t length) {
  LuaProcess *process = cookie;
#if defined(__linux__)
  LuaPipeSignal signal;
#endif
  size_t written = 0;
  ssize_t result = 0;
  if (length == 0) return 0;
#if defined(__linux__)
  blockpipe(&signal);
#endif
  while (written < length) {
    int observed = checkpipe(process);
    if (observed != 0) {
      if (observed > 0) errno = EPIPE;
      result = -1;
      break;
    }
    result = write(process->descriptor, buffer + written, length - written);
    if (result > 0) {
      written += cast(size_t, result);
      continue;
    }
    if (result == 0) break;
    if (errno == EINTR) continue;
    if (wouldblock()) {
      int waited = waitpipe(process, POLLOUT);
      if (waited == 0) continue;
      if (waited > 0) errno = EPIPE;
    }
    break;
  }
#if defined(__linux__)
  restorepipe(&signal, result < 0);
#endif
#if !defined(__GLIBC__)
  /* Musl and Darwin use a negative result to mark a stream error. */
  if (result < 0) return -1;
#endif
  return cast(ssize_t, written);
}

static int closepipe (void *cookie) {
  return close(cast(LuaProcess *, cookie)->descriptor);
}

#if defined(__linux__)
static int seekpipe (void *cookie, off_t *offset, int whence) {
  UNUSED(cookie);
  UNUSED(offset);
  UNUSED(whence);
  errno = ESPIPE;
  return -1;
}

static FILE *openstream (LuaProcess *process, const char *mode) {
  cookie_io_functions_t callbacks = {NULL, NULL, seekpipe, closepipe};
  if (mode[0] == 'r') callbacks.read = readpipe;
  else callbacks.write = writepipe;
  return fopencookie(process, mode, callbacks);
}
#else
static int readcookie (void *cookie, char *buffer, int length) {
  return cast_int(readpipe(cookie, buffer, cast_sizet(length)));
}

static int writecookie (void *cookie, const char *buffer, int length) {
  return cast_int(writepipe(cookie, buffer, cast_sizet(length)));
}

static fpos_t seekpipe (void *cookie, fpos_t offset, int whence) {
  UNUSED(cookie);
  UNUSED(offset);
  UNUSED(whence);
  errno = ESPIPE;
  return cast(fpos_t, -1);
}

static FILE *openstream (LuaProcess *process, const char *mode) {
  if (mode[0] == 'r') return funopen(process, readcookie, NULL, seekpipe, closepipe);
  /* Darwin's descriptor flag protects other threads too. */
  if (fcntl(process->descriptor, F_SETNOSIGPIPE, 1) < 0) return NULL;
  return funopen(process, NULL, writecookie, seekpipe, closepipe);
}
#endif

#if defined(__APPLE__)
static int pipedirectory (int directory) {
  struct stat info;
  acl_t acl;
  acl_entry_t entry;
  acl_tag_t tag;
  int result;
  if (fstat(directory, &info) < 0) return errno;
  if ((info.st_uid != geteuid() && info.st_uid != 0) ||
      ((info.st_mode & (S_IWGRP | S_IWOTH)) && !(info.st_mode & S_ISVTX)))
    return EACCES;
  /* Extended grants can override the protection inferred from mode bits. */
  acl = acl_get_fd_np(directory, ACL_TYPE_EXTENDED);
  if (acl == NULL) return errno == ENOENT ? 0 : errno;
  result = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry);
  while (result == 0 &&
         acl_get_tag_type(entry, &tag) == 0 && tag == ACL_EXTENDED_DENY)
    result = acl_get_entry(acl, ACL_NEXT_ENTRY, &entry);
  result = result < 0 && errno == EINVAL ? 0 : EACCES;
  acl_free(acl);
  return result;
}
#endif

static int openpipe (int descriptors[2]) {
#if defined(__linux__)
  return pipe2(descriptors, O_CLOEXEC) < 0 ? errno : 0;
#else
  const char *temporary = getenv("TMPDIR");
  char name[sizeof("luthr-pipe-0123456789abcdef")];
  int directory, attempt;
  int failure = 0;
  const int flags = O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
  if (temporary == NULL || *temporary == '\0') temporary = "/tmp";
  directory = open(temporary, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory < 0) return errno;
  failure = pipedirectory(directory);
  if (failure != 0) {
    close(directory);
    return failure;
  }
  /* Open both endpoints with close-on-exec before allowing a shell to see
  ** them. Restore the owner's bits without changing the process umask. */
  for (attempt = 0; ; attempt++) {
    snprintf(name, sizeof(name), "luthr-pipe-%08x%08x",
             cast_uint(arc4random()), cast_uint(arc4random()));
    if (mkfifoat(directory, name, S_IRUSR | S_IWUSR) == 0) break;
    if (errno != EEXIST || attempt == 7) {
      failure = errno;
      close(directory);
      return failure;
    }
  }
  descriptors[0] = -1;
  descriptors[1] = -1;
  if (fchmodat(directory, name, S_IRUSR | S_IWUSR, AT_SYMLINK_NOFOLLOW) < 0)
    failure = errno;
  else {
    descriptors[0] = openat(directory, name, O_RDONLY | flags);
    if (descriptors[0] >= 0)
      descriptors[1] = openat(directory, name, O_WRONLY | flags);
    if (descriptors[0] < 0 || descriptors[1] < 0) failure = errno;
  }
  if (unlinkat(directory, name, 0) < 0 && failure == 0) failure = errno;
  close(directory);
  if (failure != 0) {
    if (descriptors[0] >= 0) close(descriptors[0]);
    if (descriptors[1] >= 0) close(descriptors[1]);
  }
  return failure;
#endif
}

static FILE *openprocess (lua_State *L, LuaProcess *process,
                          const char *command, const char *mode) {
  posix_spawn_file_actions_t actions;
  int descriptors[2], parent, child, target, failure;
  failure = openpipe(descriptors);
  if (failure != 0) { errno = failure; return NULL; }
  parent = descriptors[mode[0] == 'w'];
  child = descriptors[mode[0] == 'r'];
  target = mode[0] == 'r' ? STDOUT_FILENO : STDIN_FILENO;
#if defined(__APPLE__)
  /* FIFO opening uses nonblocking mode to connect the two endpoints. */
  if (fcntl(child, F_SETFL, 0) < 0) {
    failure = errno;
    close(parent);
    close(child);
    errno = failure;
    return NULL;
  }
#endif
  process->waiter_task = NULL;
  process->descriptor = parent;
  process->shell_exited = 0;
  process->check_at = 0;
  process->stream = fcntl(parent, F_SETFL, O_NONBLOCK) < 0 ? NULL :
                      openstream(process, mode);
  if (process->stream == NULL) {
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
    if (failure != 0) fclose(process->stream);
  }
  close(child);
  errno = failure;
  return failure == 0 ? process->stream : NULL;
}

LuaProcess *luaPR_open (lua_State *L, const char *command, const char *mode) {
  LuaProcess *process;
  int failure;
  lua_lock(L);
  process = luaM_realloc_(L, NULL, 0, sizeof(*process));
  lua_unlock(L);
  if (process == NULL) { errno = ENOMEM; return NULL; }
  if (openprocess(L, process, command, mode) != NULL) return process;
  failure = errno;
  lua_lock(L);
  luaM_free(L, process);
  lua_unlock(L);
  errno = failure;
  return NULL;
}
#endif
