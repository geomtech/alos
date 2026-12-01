#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/alos_shm.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vminfo.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { \
  printf("msync-test: FAIL line=%d errno=%d\n", __LINE__, errno); return 1; \
} } while (0)

static int wait_status(pid_t child, int expected) {
  int status = -1;
  return child > 0 && waitpid(child, &status, 0) == child &&
         status == expected;
}

static int create_pattern(const char *path) {
  int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
  if (fd < 0) return -1;
  unsigned char page[4096];
  memset(page, 0x61, sizeof(page));
  if (write(fd, page, sizeof(page)) != sizeof(page)) {
    close(fd);
    return -1;
  }
  return fd;
}

/* Une copie MAP_PRIVATE part des donnees les plus recentes du cache partage
 * (ecriture mmap non synchronisee) puis reste privee dans les deux sens. */
static int private_copy_test(void) {
  const char *path = "/posix-test/msync-private-copy";
  int fd = create_pattern(path);
  CHECK(fd >= 0);
  unsigned char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(m != MAP_FAILED);
  m[10] = 0x53;
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    int ro = open(path, O_RDONLY);
    if (ro < 0) _exit(2);
    unsigned char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE,
                            ro, 0);
    if (p == MAP_FAILED) _exit(3);
    if (p[10] != 0x53 || p[0] != 0x61) _exit(4);
    p[10] = 0x50;
    if (m[10] != 0x53) _exit(5);
    m[11] = 0x54;
    if (p[11] != 0x61) _exit(6);
    _exit(0);
  }
  CHECK(wait_status(child, 0));
  unsigned char byte;
  CHECK(m[10] == 0x53 && m[11] == 0x54);
  CHECK(pread(fd, &byte, 1, 10) == 1 && byte == 0x53);
  CHECK(munmap(m, 4096) == 0 && close(fd) == 0 && unlink(path) == 0);
  return 0;
}

/* msync dans le parent et fsync doivent ecrire les pages salies par un autre
 * processus encore vivant. Ce detenteur orphelin garde ses PTE sales jusqu'a
 * l'arret de la VM : test-vm.ps1 -Fleet relit ensuite ces fichiers sur l'image
 * disque, hors de tout cache, donc seuls msync/fsync ont pu les ecrire. */
static int peer_persistence_test(void) {
  const char *msync_path = "/posix-test/msync-peer-disk";
  const char *fsync_path = "/posix-test/fsync-peer-disk";
  int msync_fd = create_pattern(msync_path);
  int fsync_fd = create_pattern(fsync_path);
  CHECK(msync_fd >= 0 && fsync_fd >= 0);
  unsigned char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
                          msync_fd, 0);
  CHECK(m != MAP_FAILED && m[100] == 0x61);
  int ready[2];
  CHECK(pipe(ready) == 0);
  pid_t holder = fork();
  CHECK(holder >= 0);
  if (!holder) {
    close(ready[0]);
    int a = open(msync_path, O_RDWR), b = open(fsync_path, O_RDWR);
    if (a < 0 || b < 0) _exit(2);
    unsigned char *x = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, a, 0);
    unsigned char *y = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, b, 0);
    if (x == MAP_FAILED || y == MAP_FAILED) _exit(3);
    x[100] = 0x4d;
    x[4000] = 0x6d;
    y[100] = 0x46;
    y[4000] = 0x66;
    if (write(ready[1], "r", 1) != 1) _exit(4);
    close(ready[1]);
    for (;;) sleep(3600);
  }
  CHECK(close(ready[1]) == 0);
  char token;
  CHECK(read(ready[0], &token, 1) == 1 && close(ready[0]) == 0);
  CHECK(m[100] == 0x4d && m[4000] == 0x6d);
  CHECK(msync(m, 4096, MS_SYNC) == 0);
  CHECK(fsync(fsync_fd) == 0);
  unsigned char byte;
  CHECK(pread(fsync_fd, &byte, 1, 100) == 1 && byte == 0x46);
  CHECK(munmap(m, 4096) == 0 && close(msync_fd) == 0 && close(fsync_fd) == 0);
  printf("msync-test: disk holder pid=%d keeps peer pages dirty until VM stop\n",
         (int)holder);
  return 0;
}

static int shared_file_test(void) {
  const char *path = "/posix-test/msync-shared";
  int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(fd >= 0);
  unsigned char page[4096];
  memset(page, 0x41, sizeof(page));
  CHECK(write(fd, page, sizeof(page)) == sizeof(page) &&
        write(fd, page, 100) == 100);
  unsigned char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(m != MAP_FAILED);
  CHECK(m[0] == 0x41 && m[4195] == 0x41 && m[4196] == 0 && m[8191] == 0);
  m[2] = 0x55;

  /* Un second open/mmap independant voit les memes pages que le parent. */
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    int other = open(path, O_RDWR);
    if (other < 0) _exit(2);
    unsigned char *n = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED,
                            other, 0);
    if (n == MAP_FAILED || n[2] != 0x55 || n == m) _exit(3);
    n[1] = 0x77;
    n[4100] = 0x78;
    m[3] = 0x79;
    if (munmap(n, 8192) || close(other)) _exit(4);
    _exit(0);
  }
  CHECK(wait_status(child, 0));
  CHECK(m[1] == 0x77 && m[4100] == 0x78 && m[3] == 0x79);
  unsigned char byte = 0;
  CHECK(pread(fd, &byte, 1, 1) == 1 && byte == 0x77);
  m[5000] = 0x11;
  CHECK(msync(m, 8192, MS_SYNC) == 0);
  CHECK(msync(m, 4096, MS_ASYNC | MS_INVALIDATE) == 0);
  CHECK(pread(fd, &byte, 1, 4100) == 1 && byte == 0x78);
  struct stat metadata;
  CHECK(fstat(fd, &metadata) == 0 && metadata.st_size == 4196);
  CHECK(pwrite(fd, "Z", 1, 5) == 1 && m[5] == 'Z');

  unsigned char resident[2] = {0, 0};
  m[20] = 0x42;
  CHECK(madvise(m, 4096, MADV_DONTNEED) == 0);
  CHECK(mincore(m, 8192, resident) == 0 && resident[0] == 1);
  CHECK(m[20] == 0x42 && m[2] == 0x55);

  child = fork();
  CHECK(child >= 0);
  if (!child) { m[6] = 0x66; _exit(0); }
  CHECK(wait_status(child, 0) && m[6] == 0x66);
  unsigned char *beyond = mmap(NULL, 12288, PROT_READ, MAP_SHARED, fd, 0);
  CHECK(beyond != MAP_FAILED && beyond[6] == 0x66);
  child = fork();
  CHECK(child >= 0);
  if (!child) _exit(*(volatile unsigned char *)(beyond + 8192));
  CHECK(wait_status(child, 135));
  CHECK(munmap(beyond, 12288) == 0);
  /* Derniere reference sans msync : munmap ecrit les pages sales. */
  m[7] = 0x67;
  CHECK(munmap(m, 8192) == 0 && close(fd) == 0);

  fd = open(path, O_RDONLY);
  CHECK(fd >= 0);
  unsigned char check[8];
  CHECK(read(fd, check, sizeof(check)) == sizeof(check));
  CHECK(check[0] == 0x41 && check[1] == 0x77 && check[2] == 0x55 &&
        check[3] == 0x79 && check[5] == 'Z' && check[6] == 0x66 &&
        check[7] == 0x67);
  CHECK(pread(fd, &byte, 1, 20) == 1 && byte == 0x42);
  CHECK(fstat(fd, &metadata) == 0 && metadata.st_size == 4196);
  CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) ==
        MAP_FAILED && errno == EACCES);
  m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
  CHECK(m != MAP_FAILED && m[1] == 0x77);
  CHECK(mprotect(m, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
  CHECK(munmap(m, 4096) == 0 && close(fd) == 0 && unlink(path) == 0);
  return 0;
}

int main(void) {
  uintptr_t text_page = (uintptr_t)main & ~(uintptr_t)4095;
  CHECK(msync((void *)text_page, 4096, MS_SYNC) == -1 && errno == ENOTSUP);
  unsigned char *private = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(private != MAP_FAILED);
  vm_info_t before, after;
  CHECK(vminfo(&before) == 0);
  CHECK(msync(private, 8192, MS_SYNC) == 0 && vminfo(&after) == 0 &&
        after.physical_free == before.physical_free &&
        after.resident_size == before.resident_size);
  private[0] = 0x5a;
  CHECK(msync(private, 1, MS_ASYNC | MS_INVALIDATE) == 0 && private[0] == 0x5a);
  CHECK(msync(private + 1, 1, MS_SYNC) == -1 && errno == EINVAL);
  CHECK(msync(private, 1, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL);
  CHECK(msync(private, 1, 0x80000000U) == -1 && errno == EINVAL);
  CHECK(msync(private, 1, 0) == -1 && errno == EINVAL);
  CHECK(msync(private, 0, MS_SYNC) == 0);
  CHECK(munmap(private + 4096, 4096) == 0);
  CHECK(msync(private, 8192, MS_SYNC) == -1 && errno == ENOMEM);
  CHECK(msync(private, SIZE_MAX, MS_SYNC) == -1 && errno == ENOMEM);
  CHECK(private[0] == 0x5a && munmap(private, 4096) == 0);

  int fd = alos_shm_create(4096);
  int ro = alos_shm_readonly(fd);
  CHECK(fd >= 0 && ro >= 0);
  unsigned char *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  unsigned char *b = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, 0);
  CHECK(a != MAP_FAILED && b != MAP_FAILED);
  a[0] = 73;
  CHECK(msync(a, 4096, MS_SYNC | MS_INVALIDATE) == 0 &&
        msync(b, 4096, MS_ASYNC) == 0 && b[0] == 73);
  CHECK(mprotect(b, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
  CHECK(close(fd) == 0 && close(ro) == 0);
  CHECK(munmap(a, 4096) == 0 && munmap(b, 4096) == 0);

  fd = open("/posix-test/msync-private", O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(fd >= 0);
  unsigned char page[4096];
  memset(page, 0x31, sizeof(page));
  CHECK(write(fd, page, sizeof(page)) == sizeof(page));
  a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  CHECK(a != MAP_FAILED);
  a[0] = 0x99;
  CHECK(msync(a, 4096, MS_SYNC) == 0);
  unsigned char byte;
  CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 0x31);
  CHECK(msync(a, 4096, MS_SYNC | MS_INVALIDATE) == -1 && errno == ENOTSUP);
  CHECK(munmap(a, 4096) == 0 && close(fd) == 0 &&
        unlink("/posix-test/msync-private") == 0);
  if (shared_file_test()) return 1;
  if (private_copy_test()) return 1;
  if (peer_persistence_test()) return 1;
  puts("msync-test: PASS (coherent memory; shared-file writeback)");
  return 0;
}
