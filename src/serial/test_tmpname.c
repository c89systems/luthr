#include <stdio.h>
#include <string.h>
#include <unistd.h>

int __real_mkstemp(char *pattern);
int __real_mkstemp64(char *pattern);

static void local_pattern(char *pattern) {
  /* The official suite runs in an owned directory. Its temporary files
   * belong there too. The standalone library keeps Lua's normal behavior. */
  if (strcmp(pattern, "/tmp/lua_XXXXXX") == 0)
    strcpy(pattern, "lua_XXXXXX");
}

int __wrap_mkstemp(char *pattern) {
  local_pattern(pattern);
  return __real_mkstemp(pattern);
}

int __wrap_mkstemp64(char *pattern) {
  local_pattern(pattern);
  return __real_mkstemp64(pattern);
}

FILE *__wrap_tmpfile(void) {
  char pattern[] = "lua_XXXXXX";
  int fd = __real_mkstemp(pattern);
  if (fd < 0)
    return NULL;
  FILE *file = NULL;
  if (unlink(pattern) == 0)
    file = fdopen(fd, "w+b");
  if (!file)
    close(fd);
  return file;
}

FILE *__wrap_tmpfile64(void) { return __wrap_tmpfile(); }
