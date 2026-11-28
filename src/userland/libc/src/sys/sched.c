#include <sched.h>
#include <sys/syscall.h>
#include <errno.h>
#include <stddef.h>
int sched_yield(void) {
  long result = syscall1(SYS_NANOSLEEP, 0);
  if (result < 0) { errno = (int)-result; return -1; }
  return (int)result;
}

int sched_getcpu(void) {
  long result = syscall2(SYS_SCHED_CPU, 2, 0);
  if (result < 0) { errno = (int)-result; return -1; }
  return (int)result;
}

static int sched_check(pid_t pid, size_t size, const void *set) {
  if (set == NULL || size < sizeof(unsigned int)) return EINVAL;
  if (pid != 0) return ESRCH; /* autres threads/processus non supportes */
  return 0;
}

int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set) {
  int error = sched_check(pid, size, set);
  if (error == 0) {
    unsigned long mask = 0;
    const unsigned char *bytes = (const unsigned char *)set;
    for (size_t i = 0; i < size; i++) {
      if (i < 4) mask |= (unsigned long)bytes[i] << (8 * i);
      else if (bytes[i]) { /* CPU >= 32 : n'existent pas sur ALOS */ }
    }
    long result = syscall2(SYS_SCHED_CPU, 3, (long)mask);
    if (result >= 0) return 0;
    error = (int)-result;
  }
  errno = error;
  return -1;
}

int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set) {
  int error = sched_check(pid, size, set);
  if (error == 0) {
    long result = syscall2(SYS_SCHED_CPU, 4, 0);
    if (result >= 0) {
      unsigned char *bytes = (unsigned char *)set;
      for (size_t i = 0; i < size; i++)
        bytes[i] = i < 4 ? (unsigned char)((unsigned long)result >> (8 * i)) : 0;
      return 0;
    }
    error = (int)-result;
  }
  errno = error;
  return -1;
}

int __sched_cpucount(size_t size, const cpu_set_t *set) {
  int count = 0;
  const unsigned char *bytes = (const unsigned char *)set;
  for (size_t i = 0; i < size; i++)
    for (unsigned char b = bytes[i]; b; b &= (unsigned char)(b - 1)) count++;
  return count;
}