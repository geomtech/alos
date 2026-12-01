/* Tests du fork copy-on-write : isolation, protections, partages et fuites. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/alos_shm.h>
#include <sys/mman.h>
#include <sys/vminfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define CHECK(test) do { \
  if (!(test)) { \
    printf("cow-test: FAIL line=%d errno=%d\n", __LINE__, errno); \
    return 1; \
  } \
} while (0)
/* Dans un enfant : un statut non nul identifie la ligne en echec. */
#define CHILD_CHECK(test) do { \
  if (!(test)) { \
    printf("cow-test: child FAIL line=%d errno=%d\n", __LINE__, errno); \
    exit(1); \
  } \
} while (0)

static volatile int data_value = 1;
static volatile int bss_value;

static int wait_status(pid_t child, int expected) {
  int status = -1;
  return child > 0 && waitpid(child, &status, 0) == child &&
         status == expected;
}

static void *anonymous(size_t length, int prot, int kind) {
  return mmap(NULL, length, prot, kind | MAP_ANONYMOUS, -1, 0);
}

static int create_file(const char *path, char fill, size_t size) {
  int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
  if (fd < 0) return -1;
  char block[256];
  memset(block, fill, sizeof(block));
  for (size_t done = 0; done < size; done += sizeof(block))
    if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) return -1;
  return fd;
}

static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* L'horloge noyau compte des ticks PIT pouvant etre perdus quand un syscall
 * long masque les interruptions : le fork est mesure au TSC, calibre en
 * Ring 3 (interruptions actives) contre CLOCK_MONOTONIC. */
static uint64_t rdtsc(void) {
  uint32_t low, high;
  __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
  return ((uint64_t)high << 32) | low;
}

static uint64_t tsc_per_ms(void) {
  uint64_t start_us = now_us(), start = rdtsc();
  usleep(200000);
  uint64_t elapsed_us = now_us() - start_us, cycles = rdtsc() - start;
  return elapsed_us ? cycles * 1000 / elapsed_us : 1;
}

static void signal_byte(int fd) {
  char byte = 'x';
  if (write(fd, &byte, 1) != 1) exit(3);
}

static void wait_byte(int fd) {
  char byte;
  if (read(fd, &byte, 1) != 1) exit(4);
}

/* Ordre force : l'enfant ecrit d'abord (rupture COW cote enfant), puis le
 * parent ecrit (rupture cote parent, refcount deja retombe a 1). */
static int private_isolation_test(void) {
  int to_parent[2], to_child[2];
  CHECK(pipe(to_parent) == 0 && pipe(to_child) == 0);
  volatile int stack_value = 1;
  volatile int *heap = malloc(64 * 1024);
  CHECK(heap != NULL);
  volatile unsigned char *anon = anonymous(4 * PAGE, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE);
  CHECK(anon != MAP_FAILED);
  const char *path = "/posix-test/cow-private";
  int fd = create_file(path, 'f', 2 * PAGE);
  CHECK(fd >= 0);
  volatile char *file = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE, fd, 0);
  CHECK(file != MAP_FAILED);
  data_value = 1;
  bss_value = 1;
  heap[0] = 1;
  heap[8192] = 1;
  anon[0] = 1;
  anon[3 * PAGE] = 1;
  file[0] = 'p';               /* page fichier privee deja copiee */
  CHECK(file[PAGE] == 'f');    /* page fichier privee lue seulement */

  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    CHILD_CHECK(data_value == 1 && bss_value == 1 && stack_value == 1 &&
                heap[0] == 1 && heap[8192] == 1 && anon[0] == 1 &&
                anon[3 * PAGE] == 1 && file[0] == 'p' && file[PAGE] == 'f');
    data_value = 2;
    bss_value = 2;
    stack_value = 2;
    heap[0] = 2;
    heap[8192] = 2;
    anon[0] = 2;
    anon[3 * PAGE] = 2;
    file[0] = 'c';
    file[PAGE] = 'c';
    anon[PAGE] = 2;            /* page non residente au fork */
    signal_byte(to_parent[1]);
    wait_byte(to_child[0]);
    CHILD_CHECK(data_value == 2 && bss_value == 2 && stack_value == 2 &&
                heap[0] == 2 && heap[8192] == 2 && anon[0] == 2 &&
                anon[3 * PAGE] == 2 && anon[PAGE] == 2 &&
                file[0] == 'c' && file[PAGE] == 'c');
    exit(0);
  }
  wait_byte(to_parent[0]);
  CHECK(data_value == 1 && bss_value == 1 && stack_value == 1 &&
        heap[0] == 1 && heap[8192] == 1 && anon[0] == 1 &&
        anon[3 * PAGE] == 1 && anon[PAGE] == 0 &&
        file[0] == 'p' && file[PAGE] == 'f');
  data_value = 3;
  bss_value = 3;
  stack_value = 3;
  heap[0] = 3;
  heap[8192] = 3;
  anon[0] = 3;
  anon[3 * PAGE] = 3;
  file[0] = 'q';
  file[PAGE] = 'q';
  signal_byte(to_child[1]);
  CHECK(wait_status(child, 0));
  CHECK(data_value == 3 && bss_value == 3 && stack_value == 3 &&
        heap[0] == 3 && heap[8192] == 3 && anon[0] == 3 &&
        anon[3 * PAGE] == 3 && anon[PAGE] == 0 &&
        file[0] == 'q' && file[PAGE] == 'q');
  /* Les ecritures privees ne doivent jamais atteindre le fichier. */
  char disk[2];
  CHECK(pread(fd, &disk[0], 1, 0) == 1 && pread(fd, &disk[1], 1, PAGE) == 1);
  CHECK(disk[0] == 'f' && disk[1] == 'f');

  /* Ordre inverse : le parent ecrit avant que l'enfant ne lise. */
  data_value = 4;
  anon[0] = 4;
  child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    wait_byte(to_child[0]);
    CHILD_CHECK(data_value == 4 && anon[0] == 4);
    exit(0);
  }
  data_value = 5;
  anon[0] = 5;
  signal_byte(to_child[1]);
  CHECK(wait_status(child, 0));
  CHECK(data_value == 5 && anon[0] == 5);

  CHECK(munmap((void *)file, 2 * PAGE) == 0 && close(fd) == 0 &&
        unlink(path) == 0);
  CHECK(munmap((void *)anon, 4 * PAGE) == 0);
  free((void *)heap);
  close(to_parent[0]); close(to_parent[1]);
  close(to_child[0]); close(to_child[1]);
  puts("cow-test: private isolation PASS");
  return 0;
}

static int protection_test(void) {
  volatile unsigned char *ro = anonymous(PAGE, PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE);
  volatile unsigned char *none = anonymous(PAGE, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE);
  CHECK(ro != MAP_FAILED && none != MAP_FAILED);
  ro[0] = 7;
  none[0] = 9;
  CHECK(mprotect((void *)ro, PAGE, PROT_READ) == 0);
  CHECK(mprotect((void *)none, PAGE, PROT_NONE) == 0);

  /* Une page en lecture seule reste non inscriptible dans les deux espaces. */
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) { ro[0] = 8; exit(0); }
  CHECK(wait_status(child, 139));
  child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    pid_t grandchild = fork();
    if (grandchild == 0) { ro[0] = 8; exit(0); }
    exit(wait_status(grandchild, 139) && ro[0] == 7 ? 0 : 1);
  }
  CHECK(wait_status(child, 0));
  child = fork();
  CHECK(child >= 0);
  if (child == 0) { CHILD_CHECK(none[0] == 0); exit(0); }
  CHECK(wait_status(child, 139));
  CHECK(ro[0] == 7);

  /* mprotect RW apres fork : la page reste privee (rupture a l'ecriture). */
  child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    CHILD_CHECK(mprotect((void *)ro, PAGE, PROT_READ | PROT_WRITE) == 0);
    CHILD_CHECK(mprotect((void *)none, PAGE, PROT_READ | PROT_WRITE) == 0);
    CHILD_CHECK(ro[0] == 7 && none[0] == 9);
    ro[0] = 70;
    none[0] = 90;
    CHILD_CHECK(ro[0] == 70 && none[0] == 90);
    exit(0);
  }
  CHECK(wait_status(child, 0));
  CHECK(mprotect((void *)none, PAGE, PROT_READ) == 0);
  CHECK(ro[0] == 7 && none[0] == 9);
  CHECK(mprotect((void *)ro, PAGE, PROT_READ | PROT_WRITE) == 0);
  ro[0] = 11;
  CHECK(ro[0] == 11);
  CHECK(munmap((void *)ro, PAGE) == 0 && munmap((void *)none, PAGE) == 0);
  puts("cow-test: protections PASS");
  return 0;
}

static int shared_test(void) {
  volatile int *anon = anonymous(PAGE, PROT_READ | PROT_WRITE, MAP_SHARED);
  CHECK(anon != MAP_FAILED);
  int shm = alos_shm_create(2 * PAGE);
  CHECK(shm >= 0);
  volatile int *object = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
                              MAP_SHARED, shm, 0);
  CHECK(object != MAP_FAILED);
  const char *path = "/posix-test/cow-shared";
  int fd = create_file(path, 's', PAGE);
  CHECK(fd >= 0);
  volatile char *file = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED,
                             fd, 0);
  CHECK(file != MAP_FAILED);
  anon[0] = 1;
  object[0] = 1;
  file[0] = 'a';
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    CHILD_CHECK(anon[0] == 1 && object[0] == 1 && file[0] == 'a');
    anon[0] = 2;
    object[0] = 2;
    object[PAGE / sizeof(int)] = 2; /* page jamais touchee avant le fork */
    file[0] = 'b';
    exit(0);
  }
  CHECK(wait_status(child, 0));
  CHECK(anon[0] == 2 && object[0] == 2 && object[PAGE / sizeof(int)] == 2 &&
        file[0] == 'b');
  CHECK(munmap((void *)file, PAGE) == 0);
  char disk = 0;
  CHECK(pread(fd, &disk, 1, 0) == 1 && disk == 'b');
  CHECK(close(fd) == 0 && unlink(path) == 0);
  CHECK(munmap((void *)object, 2 * PAGE) == 0 && close(shm) == 0);
  CHECK(munmap((void *)anon, PAGE) == 0);
  puts("cow-test: shared regions PASS");
  return 0;
}

/* Le noyau ecrit (copy_to_user) dans une page COW : rupture cote noyau. */
static int uaccess_test(void) {
  int channel[2];
  CHECK(pipe(channel) == 0);
  static char data_buffer[64] = "parent-data";
  char *heap = malloc(3 * PAGE);
  CHECK(heap != NULL);
  memset(heap, 'h', 3 * PAGE);
  unsigned char *anon = anonymous(2 * PAGE, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE);
  CHECK(anon != MAP_FAILED);
  memset(anon, 'm', 2 * PAGE);
  CHECK(write(channel[1], "kernel-write", 12) == 12);
  CHECK(write(channel[1], "straddle", 8) == 8);
  CHECK(write(channel[1], "anon", 4) == 4);
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    CHILD_CHECK(read(channel[0], data_buffer, 12) == 12);
    CHILD_CHECK(memcmp(data_buffer, "kernel-write", 12) == 0);
    /* Copie a cheval sur deux pages COW. */
    CHILD_CHECK(read(channel[0], heap + PAGE - 4, 8) == 8);
    CHILD_CHECK(memcmp(heap + PAGE - 4, "straddle", 8) == 0);
    CHILD_CHECK(read(channel[0], anon + PAGE, 4) == 4);
    CHILD_CHECK(memcmp(anon + PAGE, "anon", 4) == 0 && anon[0] == 'm');
    exit(0);
  }
  CHECK(wait_status(child, 0));
  CHECK(strcmp(data_buffer, "parent-data") == 0);
  for (size_t i = 0; i < 3 * PAGE; ++i) CHECK(heap[i] == 'h');
  for (size_t i = 0; i < 2 * PAGE; ++i) CHECK(anon[i] == 'm');
  /* Et dans l'autre sens : le parent recoit via read() apres le fork. */
  CHECK(write(channel[1], "after", 5) == 5);
  child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    usleep(20000);
    CHILD_CHECK(anon[PAGE] == 'm' && heap[0] == 'h');
    exit(0);
  }
  CHECK(read(channel[0], anon + PAGE, 5) == 5 && read(channel[0], heap, 0) == 0);
  CHECK(memcmp(anon + PAGE, "after", 5) == 0);
  CHECK(wait_status(child, 0));
  CHECK(munmap(anon, 2 * PAGE) == 0);
  free(heap);
  close(channel[0]);
  close(channel[1]);
  puts("cow-test: uaccess PASS");
  return 0;
}

/* munmap/madvise d'une page partagee COW ne doit pas affecter l'autre espace. */
static int lifecycle_test(void) {
  unsigned char *p = anonymous(4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  CHECK(p != MAP_FAILED);
  memset(p, 'L', 4 * PAGE);
  int to_child[2];
  CHECK(pipe(to_child) == 0);
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    wait_byte(to_child[0]);
    for (size_t i = 0; i < 4 * PAGE; ++i) CHILD_CHECK(p[i] == 'L');
    unsigned char vector[4];
    CHILD_CHECK(mincore(p, 4 * PAGE, vector) == 0);
    CHILD_CHECK(vector[0] && vector[1] && vector[2] && vector[3]);
    CHILD_CHECK(madvise(p, PAGE, MADV_DONTNEED) == 0 && p[0] == 0);
    p[PAGE] = 'C';
    CHILD_CHECK(munmap(p + 2 * PAGE, PAGE) == 0);
    exit(0);
  }
  CHECK(madvise(p + 3 * PAGE, PAGE, MADV_DONTNEED) == 0);
  CHECK(munmap(p + PAGE, PAGE) == 0);
  signal_byte(to_child[1]);
  CHECK(wait_status(child, 0));
  CHECK(p[0] == 'L' && p[2 * PAGE] == 'L' && p[3 * PAGE] == 0);
  p[0] = 'P';
  p[2 * PAGE] = 'P';
  CHECK(munmap(p, PAGE) == 0 && munmap(p + 2 * PAGE, 2 * PAGE) == 0);
  close(to_child[0]);
  close(to_child[1]);
  puts("cow-test: munmap/madvise PASS");
  return 0;
}

static int exec_test(void) {
  unsigned char *p = anonymous(PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  CHECK(p != MAP_FAILED);
  p[0] = 'E';
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    char *argv[] = {"echo", "cow-test: exec child", NULL};
    execve("/bin/echo", argv, NULL);
    exit(5);
  }
  int status = -1;
  CHECK(waitpid(child, &status, 0) == child && status == 0);
  CHECK(p[0] == 'E');
  p[0] = 'F';
  CHECK(p[0] == 'F');
  CHECK(munmap(p, PAGE) == 0);
  printf("cow-test: exec status=%d PASS\n", status);
  return 0;
}

static int pipe_fd[2];
static void *blocked_thread(void *argument) {
  (void)argument;
  char byte;
  return read(pipe_fd[0], &byte, 1) == 1 ? argument : NULL;
}

/* Seul le thread appelant existe dans l'enfant (comme POSIX). */
static int threaded_fork_test(void) {
  CHECK(pipe(pipe_fd) == 0);
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, blocked_thread, &pipe_fd) == 0);
  usleep(10000);
  data_value = 40;
  pid_t child = fork();
  if (child < 0) {
    signal_byte(pipe_fd[1]);
    pthread_join(thread, NULL);
    printf("cow-test: multithreaded fork refused errno=%d\n", errno);
    return 1;
  }
  if (child == 0) {
    CHILD_CHECK(data_value == 40);
    data_value = 41;
    exit(0);
  }
  CHECK(wait_status(child, 0));
  CHECK(data_value == 40);
  signal_byte(pipe_fd[1]);
  void *result = NULL;
  CHECK(pthread_join(thread, &result) == 0 && result == &pipe_fd);
  close(pipe_fd[0]);
  close(pipe_fd[1]);
  puts("cow-test: multithreaded fork PASS");
  return 0;
}

static int leak_test(void) {
  unsigned char *p = anonymous(16 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  CHECK(p != MAP_FAILED);
  memset(p, 1, 16 * PAGE);
  /* Rodage : le tas noyau peut grossir une premiere fois. */
  for (int i = 0; i < 10; ++i) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) { p[0] = 2; exit(0); }
    CHECK(wait_status(child, 0));
  }
  vm_info_t before, after;
  CHECK(vminfo(&before) == 0);
  for (int i = 0; i < 200; ++i) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
      p[(i % 16) * PAGE] = 3;
      if (i & 1) munmap(p + 8 * PAGE, 4 * PAGE);
      exit(0);
    }
    if (i % 3 == 0) p[((i + 5) % 16) * PAGE] = 4;
    CHECK(wait_status(child, 0));
  }
  CHECK(vminfo(&after) == 0);
  int64_t delta = (int64_t)before.physical_free - (int64_t)after.physical_free;
  printf("cow-test: 200 fork/exit free-before=%llu free-after=%llu leaked-pages=%lld\n",
         (unsigned long long)(before.physical_free / PAGE),
         (unsigned long long)(after.physical_free / PAGE),
         (long long)(delta / (int64_t)PAGE));
  CHECK(delta < 32 * (int64_t)PAGE);
  CHECK(munmap(p, 16 * PAGE) == 0);
  puts("cow-test: fork/exit leak PASS");
  return 0;
}

static int timing_test(void) {
  size_t size = 32UL * 1024 * 1024;
  unsigned char *heap = malloc(size);
  CHECK(heap != NULL);
  for (size_t i = 0; i < size; i += PAGE) heap[i] = (unsigned char)(i >> 12);
  uint64_t per_ms = tsc_per_ms();
  uint64_t total = 0, best = UINT64_MAX;
  const int runs = 5;
  for (int i = 0; i < runs; ++i) {
    uint64_t start = rdtsc();
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) exit(heap[5 * PAGE] == 5 ? 0 : 1);
    uint64_t elapsed = rdtsc() - start;
    CHECK(wait_status(child, 0));
    total += elapsed;
    if (elapsed < best) best = elapsed;
  }
  printf("cow-test: fork-time heap=32MiB avg_us=%llu best_us=%llu tsc_per_ms=%llu\n",
         (unsigned long long)(total / runs * 1000 / per_ms),
         (unsigned long long)(best * 1000 / per_ms),
         (unsigned long long)per_ms);
  free(heap);
  return 0;
}
int main(void) {
  if (timing_test() || private_isolation_test() || protection_test() ||
      shared_test() || uaccess_test() || lifecycle_test() || exec_test() ||
      threaded_fork_test() || leak_test()) return 1;
  puts("cow-test: ALL PASS");
  return 0;
}
