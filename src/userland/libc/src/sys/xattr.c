/* Attributs etendus : enveloppes de SYS_NATIVE_PATH / ALOS_PATH_XATTR. */
#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include "../../../../include/path_abi.h"

static long xattr_request(int dirfd, const char *path, unsigned flags, unsigned op,
                          const char *name, void *value, size_t size, unsigned set_flags) {
  alos_xattr_request_t request = {name, value, size, op, set_flags};
  long result = syscall6(SYS_NATIVE_PATH, ALOS_PATH_XATTR, dirfd, (long)path, flags,
                         (long)&request, 0);
  if (result < 0) { errno = (int)-result; return -1; }
  return result;
}

ssize_t getxattr(const char *path, const char *name, void *value, size_t size) {
  return xattr_request(AT_FDCWD, path, 0, ALOS_XATTR_GET, name, value, size, 0);
}
ssize_t lgetxattr(const char *path, const char *name, void *value, size_t size) {
  return xattr_request(AT_FDCWD, path, ALOS_XATTR_NOFOLLOW, ALOS_XATTR_GET, name, value, size, 0);
}
ssize_t fgetxattr(int fd, const char *name, void *value, size_t size) {
  return xattr_request(fd, "", ALOS_XATTR_FD, ALOS_XATTR_GET, name, value, size, 0);
}
int setxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
  return (int)xattr_request(AT_FDCWD, path, 0, ALOS_XATTR_SET, name, (void *)value, size,
                            (unsigned)flags);
}
int lsetxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
  return (int)xattr_request(AT_FDCWD, path, ALOS_XATTR_NOFOLLOW, ALOS_XATTR_SET, name,
                            (void *)value, size, (unsigned)flags);
}
int fsetxattr(int fd, const char *name, const void *value, size_t size, int flags) {
  return (int)xattr_request(fd, "", ALOS_XATTR_FD, ALOS_XATTR_SET, name, (void *)value, size,
                            (unsigned)flags);
}
ssize_t listxattr(const char *path, char *list, size_t size) {
  return xattr_request(AT_FDCWD, path, 0, ALOS_XATTR_LIST, NULL, list, size, 0);
}
ssize_t llistxattr(const char *path, char *list, size_t size) {
  return xattr_request(AT_FDCWD, path, ALOS_XATTR_NOFOLLOW, ALOS_XATTR_LIST, NULL, list, size, 0);
}
ssize_t flistxattr(int fd, char *list, size_t size) {
  return xattr_request(fd, "", ALOS_XATTR_FD, ALOS_XATTR_LIST, NULL, list, size, 0);
}
int removexattr(const char *path, const char *name) {
  return (int)xattr_request(AT_FDCWD, path, 0, ALOS_XATTR_REMOVE, name, NULL, 0, 0);
}
int lremovexattr(const char *path, const char *name) {
  return (int)xattr_request(AT_FDCWD, path, ALOS_XATTR_NOFOLLOW, ALOS_XATTR_REMOVE, name, NULL, 0, 0);
}
int fremovexattr(int fd, const char *name) {
  return (int)xattr_request(fd, "", ALOS_XATTR_FD, ALOS_XATTR_REMOVE, name, NULL, 0, 0);
}
