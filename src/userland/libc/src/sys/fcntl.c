#include "internal/syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/file.h>
#include <sys/syscall.h>

/* Disposition partagee avec alos_flock_t du noyau. */
_Static_assert(sizeof(struct flock) == 32 && offsetof(struct flock, l_start) == 8 &&
               offsetof(struct flock, l_len) == 16 &&
               offsetof(struct flock, l_pid) == 24, "struct flock ABI");

int fcntl(int fd, int command, ...) {
  long argument = 0;
  va_list args;
  switch (command) {
  case F_DUPFD:
  case F_DUPFD_CLOEXEC:
  case F_SETFD:
  case F_SETFL:
    va_start(args, command);
    argument = va_arg(args, int);
    va_end(args);
    break;
  case F_GETFD:
  case F_GETFL:
    break;
  case F_SETLK:
  case F_GETLK:
  case F_SETLKW:
    va_start(args, command);
    argument = (long)va_arg(args, struct flock *);
    va_end(args);
    break;
  default:
    errno = EINVAL;
    return -1;
  }
  long result = syscall3(SYS_FCNTL, fd, command, argument);
  if (result < 0) {
    errno = (int)-result;
    return -1;
  }
  return (int)result;
}

int flock(int fd, int operation) {
  long result = syscall3(SYS_FCNTL, fd, ALOS_F_FLOCK, operation);
  if (result < 0) {
    errno = (int)-result;
    return -1;
  }
  return 0;
}
