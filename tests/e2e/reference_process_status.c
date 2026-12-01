#include <errno.h>

int __real_system(const char *command);
int __wrap_system(const char *command) {
  int status = __real_system(command);
  if (status >= 0)
    errno = 0;
  return status;
}
