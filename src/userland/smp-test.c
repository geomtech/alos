/* smp-test : exécution concurrente de threads utilisateur sur plusieurs CPU */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/vminfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      printf("smp-test: FAIL %s\n", msg);                                      \
      failures++;                                                              \
    }                                                                          \
  } while (0)

#define PAGE 4096UL

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

static int pin_to(int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  return sched_setaffinity(0, sizeof(set), &set);
}

static void unpin(void) {
  cpu_set_t all;
  CPU_ZERO(&all);
  for (int i = 0; i < 32; i++) CPU_SET(i, &all);
  sched_setaffinity(0, sizeof(all), &all);
}

static long cpu_stat(int cpu, int which) {
  return syscall2(SYS_SCHED_CPU, 5 + which, cpu);
}

/* CPU ordonnançables, énumérés depuis le masque (un AP peut manquer). */
static int aps[32];
static int ap_count;

/* --- Macros CPU_* : indices invalides et évaluation unique --- */
static void cpu_set_macros_test(void) {
  struct {
    unsigned long before;
    cpu_set_t set;
    unsigned long after;
  } guard;
  memset(&guard, 0, sizeof(guard));
  guard.before = 0xA5A5A5A5UL;
  guard.after = 0x5A5A5A5AUL;
  int negative = -1;
  long very_negative = -(long)CPU_SETSIZE - 64;
  CPU_SET(negative, &guard.set);
  CPU_SET(very_negative, &guard.set);
  CPU_SET(CPU_SETSIZE, &guard.set);
  CPU_SET(CPU_SETSIZE + 64, &guard.set);
  CPU_CLR(negative, &guard.set);
  CHECK(guard.before == 0xA5A5A5A5UL && guard.after == 0x5A5A5A5AUL,
        "CPU_SET out of range must not write outside the set");
  CHECK(CPU_COUNT(&guard.set) == 0, "CPU_SET out of range ignored");
  CHECK(!CPU_ISSET(negative, &guard.set) && !CPU_ISSET(CPU_SETSIZE, &guard.set),
        "CPU_ISSET out of range is false");
  int k = 3;
  CPU_SET(k++, &guard.set);
  CHECK(k == 4 && CPU_ISSET(3, &guard.set) && CPU_COUNT(&guard.set) == 1,
        "CPU_SET evaluates cpu once");
  CHECK(!CPU_ISSET(k--, &guard.set) && k == 3, "CPU_ISSET evaluates cpu once");
  CPU_CLR(k++, &guard.set);
  CHECK(k == 4 && CPU_COUNT(&guard.set) == 0, "CPU_CLR evaluates cpu once");
  cpu_set_t sets[2];
  memset(sets, 0, sizeof(sets));
  int si = 0;
  CPU_SET(CPU_SETSIZE - 1, &sets[si++]);
  CHECK(si == 1 && CPU_ISSET(CPU_SETSIZE - 1, &sets[0]) &&
            CPU_COUNT(&sets[1]) == 0,
        "CPU_SET evaluates set once");
}

/* --- Affinité : chaque AP doit être le CPU d'entrée du thread épinglé --- */
static volatile int pinned_seen[32];

static void *pinned_worker(void *arg) {
  int cpu = (int)(intptr_t)arg;
  if (pin_to(cpu) != 0) return (void *)1;
  /* Le premier appel peut encore venir du BSP (migration au retour). */
  for (int i = 0; i < 20; i++) {
    int c = sched_getcpu();
    if (c == cpu) {
      pinned_seen[cpu] = 1;
      break;
    }
    for (volatile int spin = 0; spin < 20000; spin++) {
    }
  }
  return NULL;
}

/* --- SYS_PS_INFO : un thread en cours sur chaque AP doit être listé RUNNING,
 * même si les index d'AP en ligne sont clairsemés (AP abandonné). --- */
static volatile int ps_stop;
static volatile int ps_tid[32];

static void *ps_spinner(void *arg) {
  int cpu = (int)(intptr_t)arg;
  if (pin_to(cpu) != 0) return (void *)1;
  ps_tid[cpu] = gettid();
  while (!ps_stop) {
  }
  return NULL;
}

static void ps_info_test(void) {
  pthread_t th[32];
  for (int i = 0; i < ap_count; i++) {
    ps_tid[aps[i]] = 0;
    pthread_create(&th[i], NULL, ps_spinner, (void *)(intptr_t)aps[i]);
  }
  for (int i = 0; i < ap_count; i++)
    for (int w = 0; w < 500 && !ps_tid[aps[i]]; w++) sleep_ms(2);
  static proc_info_t table[256];
  int seen[32] = {0};
  const int samples = 20;
  for (int s = 0; s < samples; s++) {
    long n = syscall2(SYS_PS_INFO, (long)table, 256);
    for (long k = 0; k < n; k++)
      for (int i = 0; i < ap_count; i++)
        if (ps_tid[aps[i]] && table[k].tid == (uint32_t)ps_tid[aps[i]] &&
            table[k].state == 1)
          seen[aps[i]]++;
    sleep_ms(5);
  }
  ps_stop = 1;
  for (int i = 0; i < ap_count; i++) pthread_join(th[i], NULL);
  for (int i = 0; i < ap_count; i++) {
    int c = aps[i];
    printf("smp-test: ps_info cpu%d tid=%d running-samples=%d/%d\n", c,
           ps_tid[c], seen[c], samples);
    if (!ps_tid[c] || seen[c] < samples / 2) {
      printf("smp-test: FAIL SYS_PS_INFO misses thread running on cpu %d\n", c);
      failures++;
    }
  }
}

/* --- Ping-pong sans appel système : impossible rapidement sans parallélisme --- */
#define PINGPONG_ROUNDS 200000
static volatile uint32_t pp_turn;
static volatile int pp_abort;

static void *pong_worker(void *arg) {
  int cpu = (int)(intptr_t)arg;
  if (pin_to(cpu) != 0) return (void *)1;
  for (uint32_t i = 0; i < PINGPONG_ROUNDS && !pp_abort; i++) {
    while (__atomic_load_n(&pp_turn, __ATOMIC_ACQUIRE) != 2 * i + 1) {
      if (pp_abort) return NULL;
      __asm__ volatile("pause");
    }
    __atomic_store_n(&pp_turn, 2 * i + 2, __ATOMIC_RELEASE);
  }
  return NULL;
}

static int pingpong(int cpu_a, int cpu_b, uint64_t *elapsed) {
  pthread_t th;
  pp_turn = 0;
  pp_abort = 0;
  if (pthread_create(&th, NULL, pong_worker, (void *)(intptr_t)cpu_b) != 0)
    return -1;
  pin_to(cpu_a);
  uint64_t start = now_ms();
  uint32_t done = 0;
  for (uint32_t i = 0; i < PINGPONG_ROUNDS; i++) {
    __atomic_store_n(&pp_turn, 2 * i + 1, __ATOMIC_RELEASE);
    uint32_t spins = 0;
    while (__atomic_load_n(&pp_turn, __ATOMIC_ACQUIRE) != 2 * i + 2) {
      __asm__ volatile("pause");
      /* Vérifie le temps de loin en loin seulement (appel système). */
      if (++spins == 1u << 20) {
        spins = 0;
        if (now_ms() - start > 20000) goto out;
      }
    }
    done++;
  }
out:
  *elapsed = now_ms() - start;
  pp_abort = 1;
  pthread_join(th, NULL);
  unpin();
  return (int)done;
}

/* --- Atomiques, mutex, futex --- */
#define ATOMIC_ITERS 1000000
#define MUTEX_ITERS 20000
static volatile uint64_t atomic_counter;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t mutex_counter;

static void *counter_worker(void *arg) {
  (void)arg;
  for (int i = 0; i < ATOMIC_ITERS; i++)
    __atomic_fetch_add(&atomic_counter, 1, __ATOMIC_RELAXED);
  for (int i = 0; i < MUTEX_ITERS; i++) {
    pthread_mutex_lock(&mutex);
    uint64_t v = mutex_counter;
    __asm__ volatile("" ::: "memory");
    mutex_counter = v + 1;
    pthread_mutex_unlock(&mutex);
  }
  return NULL;
}

#define QUEUE_ITEMS 5000
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
static int q_count;
static uint64_t q_sum;

static void *producer(void *arg) {
  (void)arg;
  for (int i = 1; i <= QUEUE_ITEMS; i++) {
    pthread_mutex_lock(&q_lock);
    while (q_count >= 4) pthread_cond_wait(&q_cond, &q_lock);
    q_count++;
    q_sum += (uint64_t)i;
    pthread_cond_broadcast(&q_cond);
    pthread_mutex_unlock(&q_lock);
  }
  return NULL;
}

static void *consumer(void *arg) {
  (void)arg;
  for (int i = 0; i < QUEUE_ITEMS; i++) {
    pthread_mutex_lock(&q_lock);
    while (q_count == 0) pthread_cond_wait(&q_cond, &q_lock);
    q_count--;
    pthread_cond_broadcast(&q_cond);
    pthread_mutex_unlock(&q_lock);
  }
  return NULL;
}

/* --- fork COW pendant que des AP écrivent dans le tampon du parent --- */
#define COW_PAGES 16
#define COW_WORDS (COW_PAGES * PAGE / 8)
#define COW_FORKS 60
#define INIT_TAG 0x4900000000000000ULL
#define W_TAG 0x5700000000000000ULL
#define C_TAG 0x4300000000000000ULL
#define TAG_MASK 0xFF00000000000000ULL
static volatile uint64_t cow_buf[COW_WORDS] __attribute__((aligned(4096)));
static uint64_t cow_snap[COW_WORDS] __attribute__((aligned(4096)));
static volatile int cow_stop;
static volatile uint64_t cow_seq[2];
static volatile uint64_t cow_lost[2];

static void *cow_writer(void *arg) {
  int idx = (int)(intptr_t)arg & 1;
  int cpu = (int)(intptr_t)arg >> 1;
  if (pin_to(cpu) != 0) return (void *)1;
  uint64_t seq = 0;
  while (!__atomic_load_n(&cow_stop, __ATOMIC_ACQUIRE)) {
    seq++;
    uint64_t value = W_TAG | (seq << 1) | (uint64_t)idx;
    for (int w = idx; w < (int)COW_WORDS; w += 2) cow_buf[w] = value;
    /* Une écriture partie dans le frame de l'enfant (TLB périmé) est perdue
     * pour le parent : la relecture la détecte. */
    for (int w = idx; w < (int)COW_WORDS; w += 2)
      if (cow_buf[w] != value) cow_lost[idx]++;
    __atomic_store_n(&cow_seq[idx], seq, __ATOMIC_RELEASE);
  }
  return NULL;
}

static int cow_child(void) {
  for (int w = 0; w < (int)COW_WORDS; w++) {
    uint64_t v = cow_buf[w];
    cow_snap[w] = v;
    if (v != (INIT_TAG | (uint64_t)w) &&
        ((v & TAG_MASK) != W_TAG || (v & 1) != ((uint64_t)w & 1)))
      return 2;
  }
  /* Aucun writer dans l'enfant : toute variation viendrait d'un AP. */
  for (int round = 0; round < 3; round++) {
    sched_yield();
    for (volatile int spin = 0; spin < 200000; spin++) {
    }
    for (int w = 0; w < (int)COW_WORDS; w++)
      if (cow_buf[w] != cow_snap[w]) return 3;
  }
  for (int w = 0; w < (int)COW_WORDS; w++) cow_buf[w] = C_TAG | (uint64_t)w;
  for (int w = 0; w < (int)COW_WORDS; w++)
    if (cow_buf[w] != (C_TAG | (uint64_t)w)) return 4;
  return 0;
}

static int wait_vm_equal(const vm_info_t *before, vm_info_t *after) {
  for (int i = 0; i < 100; i++) {
    if (vminfo(after) != 0) return 0;
    if (after->physical_free == before->physical_free) return 1;
    sleep_ms(20);
  }
  return 0;
}

static void cow_fork_test(void) {
  for (int w = 0; w < (int)COW_WORDS; w++) cow_buf[w] = INIT_TAG | (uint64_t)w;
  memset(cow_snap, 0, sizeof(cow_snap));
  pin_to(0);
  /* Echauffement : piles, tas noyau et tables déjà alloués avant la mesure. */
  pid_t warm = fork();
  if (warm == 0) _exit(cow_child());
  int status = -1;
  CHECK(warm > 0 && waitpid(warm, &status, 0) == warm && status == 0,
        "cow warm-up child");
  for (int w = 0; w < (int)COW_WORDS; w++) cow_buf[w] = INIT_TAG | (uint64_t)w;

  pthread_t th[2];
  cow_stop = 0;
  for (int i = 0; i < 2; i++) {
    int cpu = aps[i % ap_count];
    pthread_create(&th[i], NULL, cow_writer, (void *)(intptr_t)(cpu << 1 | i));
  }
  uint64_t wait_start = now_ms();
  while ((cow_seq[0] == 0 || cow_seq[1] == 0) && now_ms() - wait_start < 5000)
    sleep_ms(1);
  vm_info_t before, after;
  CHECK(vminfo(&before) == 0, "cow vminfo");

  int concurrent = 0, bad = 0;
  for (int i = 0; i < COW_FORKS; i++) {
    uint64_t s0 = cow_seq[0] + cow_seq[1];
    pid_t child = fork();
    if (child == 0) _exit(cow_child());
    status = -1;
    if (child < 0 || waitpid(child, &status, 0) != child || status != 0) {
      printf("smp-test: FAIL cow child %d status=%d\n", i, status);
      bad++;
    }
    if (cow_seq[0] + cow_seq[1] > s0) concurrent++;
  }
  int leak_ok = wait_vm_equal(&before, &after);
  __atomic_store_n(&cow_stop, 1, __ATOMIC_RELEASE);
  pthread_join(th[0], NULL);
  pthread_join(th[1], NULL);
  unpin();
  int foreign = 0;
  for (int w = 0; w < (int)COW_WORDS; w++) {
    uint64_t v = cow_buf[w];
    if ((v & TAG_MASK) != W_TAG || (v & 1) != ((uint64_t)w & 1)) foreign++;
  }
  printf("smp-test: cow-fork forks=%d concurrent=%d writer-seq=%llu/%llu "
         "lost=%llu/%llu foreign=%d phys-delta=%lld\n",
         COW_FORKS, concurrent, (unsigned long long)cow_seq[0],
         (unsigned long long)cow_seq[1], (unsigned long long)cow_lost[0],
         (unsigned long long)cow_lost[1], foreign,
         (long long)after.physical_free - (long long)before.physical_free);
  CHECK(bad == 0, "cow children isolated and consistent");
  CHECK(cow_lost[0] == 0 && cow_lost[1] == 0, "cow parent writes never lost");
  CHECK(foreign == 0, "cow parent buffer free of child writes");
  CHECK(concurrent >= COW_FORKS / 2, "cow forks concurrent with AP writers");
  CHECK(leak_ok, "cow fork physical pages returned");
}

/* --- Invalidation d'une page partagée pendant qu'un AP y écrit --- */
#define SHARED_ROUNDS 10
struct shared_ctl {
  volatile uint64_t progress;
  volatile uint32_t remapped;
  volatile uint32_t stop;
};
static volatile uint64_t *shared_counter;
static struct shared_ctl *shared_ctl;

static void *shared_writer(void *arg) {
  if (pin_to((int)(intptr_t)arg) != 0) return (void *)1;
  while (!shared_ctl->stop) {
    (*shared_counter)++;
    shared_ctl->progress++;
  }
  return NULL;
}

static void shared_invalidation_test(void) {
  char *base = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(base != MAP_FAILED, "shared mmap");
  if (base == MAP_FAILED) return;
  shared_counter = (volatile uint64_t *)base;
  shared_ctl = (struct shared_ctl *)(base + PAGE);
  int stale = 0, idle = 0, bad = 0;
  for (int round = 0; round < SHARED_ROUNDS; round++) {
    memset(base, 0, 2 * PAGE);
    pid_t child = fork();
    if (child == 0) {
      pthread_t th;
      int cpu = aps[round % ap_count];
      if (pthread_create(&th, NULL, shared_writer, (void *)(intptr_t)cpu) != 0)
        _exit(2);
      uint64_t start = now_ms();
      while (shared_ctl->progress < 1000)
        if (now_ms() - start > 5000) _exit(3);
      /* Remplace la page partagée pendant que l'AP l'écrit encore. */
      if (mmap(base, PAGE, PROT_READ | PROT_WRITE,
               MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != base)
        _exit(4);
      shared_ctl->remapped = 1;
      pthread_join(th, NULL);
      _exit(0);
    }
    if (child < 0) {
      bad++;
      break;
    }
    uint64_t start = now_ms();
    while (!shared_ctl->remapped && now_ms() - start < 10000) sleep_ms(1);
    uint64_t c1 = *shared_counter, p1 = shared_ctl->progress;
    sleep_ms(50);
    uint64_t c2 = *shared_counter, p2 = shared_ctl->progress;
    if (!shared_ctl->remapped || c2 != c1) stale++;
    if (p2 <= p1) idle++;
    shared_ctl->stop = 1;
    int status = -1;
    if (waitpid(child, &status, 0) != child || status != 0) {
      printf("smp-test: FAIL shared child round %d status=%d\n", round,
             status);
      bad++;
    }
  }
  printf("smp-test: shared-invalidation rounds=%d stale=%d idle=%d\n",
         SHARED_ROUNDS, stale, idle);
  CHECK(bad == 0, "shared invalidation children");
  CHECK(stale == 0, "no write through a stale TLB after remap");
  CHECK(idle == 0, "AP writer kept running during the check");
  munmap(base, 2 * PAGE);
}

/* --- int3 depuis l'anneau 3 sur un AP : faute vers le BSP, pas de réentrance --- */
#define INT3_CHILDREN 32
static void int3_test(void) {
  int killed = 0;
  for (int i = 0; i < INT3_CHILDREN; i++) {
    pid_t child = fork();
    if (child == 0) {
      int cpu = aps[i % ap_count];
      if (pin_to(cpu) != 0) _exit(0);
      for (int k = 0; k < 20 && sched_getcpu() != cpu; k++) {
      }
      __asm__ volatile("int3");
      _exit(0);
    }
    int status = -1;
    if (child > 0 && waitpid(child, &status, 0) == child && status != 0)
      killed++;
  }
  printf("smp-test: int3 children=%d faulted=%d\n", INT3_CHILDREN, killed);
  CHECK(killed == INT3_CHILDREN, "user int3 on AP terminates the child");
}

/* --- mprotect/msync répétés pendant qu'un AP écrit une page fichier --- */
#define DBIT_PAGES 4
static volatile int dbit_stop;
static volatile uint64_t dbit_rounds;

static void *dbit_writer(void *arg) {
  volatile uint64_t *map = (volatile uint64_t *)((uintptr_t *)arg)[0];
  if (pin_to((int)((uintptr_t *)arg)[1]) != 0) return (void *)1;
  uint64_t r = 0;
  while (!dbit_stop) {
    r++;
    for (int p = 0; p < DBIT_PAGES; p++)
      map[p * (PAGE / 8) + (r % (PAGE / 8))] = r;
    dbit_rounds = r;
  }
  return NULL;
}

static void dbit_test(void) {
  const char *path = "/posix-test/smp-dbit";
  unlink(path);
  int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0) {
    printf("smp-test: dbit skipped (no /posix-test)\n");
    return;
  }
  CHECK(ftruncate(fd, DBIT_PAGES * PAGE) == 0, "dbit ftruncate");
  char *map = mmap(NULL, DBIT_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd, 0);
  CHECK(map != MAP_FAILED, "dbit mmap");
  if (map == MAP_FAILED) {
    close(fd);
    return;
  }
  uintptr_t args[2] = {(uintptr_t)map, (uintptr_t)aps[0]};
  pthread_t th;
  dbit_stop = 0;
  pthread_create(&th, NULL, dbit_writer, args);
  int errors = 0, loops = 0;
  uint64_t start = now_ms();
  while (now_ms() - start < 1500) {
    if (mprotect(map, DBIT_PAGES * PAGE, PROT_READ | PROT_WRITE) != 0) errors++;
    if (msync(map, DBIT_PAGES * PAGE, MS_SYNC) != 0) errors++;
    loops++;
  }
  dbit_stop = 1;
  pthread_join(th, NULL);
  CHECK(msync(map, DBIT_PAGES * PAGE, MS_SYNC) == 0, "dbit final msync");
  static char check[DBIT_PAGES * PAGE];
  CHECK(pread(fd, check, sizeof(check), 0) == (ssize_t)sizeof(check) &&
            memcmp(check, map, sizeof(check)) == 0,
        "dbit file matches mapping");
  printf("smp-test: dbit loops=%d writer-rounds=%llu errors=%d\n", loops,
         (unsigned long long)dbit_rounds, errors);
  CHECK(errors == 0 && dbit_rounds > 0, "dbit mprotect/msync under AP writes");
  munmap(map, DBIT_PAGES * PAGE);
  close(fd);
  unlink(path);
}

/* --- AP-direct syscalls et #PF anonymes --- */
static void *ap_direct_worker(void *arg) {
  int cpu = (int)(intptr_t)arg;
  if (pin_to(cpu) != 0) return (void *)1;
  for (int i = 0; i < 20 && sched_getcpu() != cpu; i++) {
    for (volatile int spin = 0; spin < 20000; spin++) {}
  }
  pid_t p = getpid();
  int tid = gettid();
  if (p <= 0 || tid <= 0) return (void *)2;
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return (void *)3;
  char *buf = mmap(NULL, 8 * PAGE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (buf == MAP_FAILED) return (void *)4;
  for (int i = 0; i < 8; i++) {
    buf[i * PAGE] = (char)(0x40 + i);
  }
  for (int i = 0; i < 8; i++) {
    if (buf[i * PAGE] != (char)(0x40 + i)) {
      munmap(buf, 8 * PAGE);
      return (void *)5;
    }
  }
  munmap(buf, 8 * PAGE);
  return NULL;
}

static void ap_direct_test(void) {
  long sys_before = 0, pf_before = 0;
  for (int i = 0; i < ap_count; i++) {
    sys_before += cpu_stat(aps[i], 4);
    pf_before += cpu_stat(aps[i], 5);
  }
  pthread_t th[32];
  for (int i = 0; i < ap_count; i++) {
    pthread_create(&th[i], NULL, ap_direct_worker, (void *)(intptr_t)aps[i]);
  }
  for (int i = 0; i < ap_count; i++) {
    void *ret = NULL;
    pthread_join(th[i], &ret);
    CHECK(ret == NULL, "ap_direct_worker succeeded");
  }
  long sys_after = 0, pf_after = 0;
  for (int i = 0; i < ap_count; i++) {
    sys_after += cpu_stat(aps[i], 4);
    pf_after += cpu_stat(aps[i], 5);
  }
  printf("smp-test: ap-direct delta syscalls=%ld faults=%ld\n",
         sys_after - sys_before, pf_after - pf_before);
  CHECK(sys_after > sys_before, "AP executed direct syscalls");
  CHECK(pf_after > pf_before, "AP handled direct anonymous page faults");
}

/* --- Mesure : travail CPU pur --- */
#define WORK_ITERS 60000000ULL
static volatile uint64_t work_sink;

static void *work_worker(void *arg) {
  (void)arg;
  uint64_t x = 88172645463325252ULL;
  for (uint64_t i = 0; i < WORK_ITERS; i++) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  __atomic_fetch_add(&work_sink, x, __ATOMIC_RELAXED);
  return NULL;
}

static uint64_t run_work(int threads) {
  pthread_t th[8];
  uint64_t start = now_ms();
  for (int i = 0; i < threads; i++)
    pthread_create(&th[i], NULL, work_worker, NULL);
  for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
  return now_ms() - start;
}

int main(void) {
  long online = sysconf(_SC_NPROCESSORS_ONLN);
  long conf = sysconf(_SC_NPROCESSORS_CONF);
  cpu_set_t mask;
  CHECK(sched_getaffinity(0, sizeof(mask), &mask) == 0, "getaffinity");
  int mask_count = CPU_COUNT(&mask);
  int offline = -1;
  for (int c = 0; c < 32; c++) {
    if (!CPU_ISSET(c, &mask)) {
      if (offline < 0) offline = c;
    } else if (c != 0) {
      aps[ap_count++] = c;
    }
  }
  printf("smp-test: online=%ld configured=%ld affinity-cpus=%d aps=%d\n",
         online, conf, mask_count, ap_count);
  CHECK(online >= 1 && conf >= online, "sysconf");
  CHECK(mask_count == online, "affinity mask matches online CPUs");
  CHECK(CPU_ISSET(0, &mask), "BSP in affinity mask");
  CHECK(sched_getcpu() >= 0, "sched_getcpu");
  cpu_set_macros_test();

  long busy_before[32] = {0};
  for (int i = 0; i < ap_count; i++) busy_before[aps[i]] = cpu_stat(aps[i], 0);

  /* Affinité vers chaque AP. */
  for (int i = 0; i < ap_count; i++) {
    int c = aps[i];
    pthread_t th;
    void *ret = NULL;
    pthread_create(&th, NULL, pinned_worker, (void *)(intptr_t)c);
    pthread_join(th, &ret);
    CHECK(ret == NULL, "pin to AP");
    if (!pinned_seen[c]) {
      printf("smp-test: FAIL thread pinned to cpu %d never ran there\n", c);
      failures++;
    }
  }
  CHECK(offline < 0 || pin_to(offline) != 0, "pin to offline cpu rejected");
  if (ap_count >= 1) ps_info_test();

  /* Exécution simultanée : ping-pong mémoire partagée entre deux CPU. */
  if (ap_count >= 1) {
    uint64_t elapsed = 0;
    int a = ap_count >= 2 ? aps[0] : 0;
    int b = ap_count >= 2 ? aps[1] : aps[0];
    /* Un CPU qui n'a jamais exécuté de thread épinglé bloquerait le test. */
    if ((a != 0 && !pinned_seen[a]) || !pinned_seen[b]) {
      printf("smp-test: FAIL pingpong skipped, cpu%d/cpu%d unusable\n", a, b);
      failures++;
      goto after_pingpong;
    }
    int done = pingpong(a, b, &elapsed);
    printf("smp-test: pingpong cpu%d<->cpu%d rounds=%d in %llu ms\n", a, b,
           done, (unsigned long long)elapsed);
    CHECK(done == PINGPONG_ROUNDS, "pingpong completed");
    /* En UP, chaque aller-retour exigerait une préemption (>= 1 ms). */
    CHECK(elapsed < 10000, "pingpong concurrent");
  }
after_pingpong:;

  /* Atomiques et mutex sous contention. */
  {
    int n = online > 4 ? (int)online : 4;
    if (n > 8) n = 8;
    pthread_t th[8];
    for (int i = 0; i < n; i++) pthread_create(&th[i], NULL, counter_worker, NULL);
    for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
    CHECK(atomic_counter == (uint64_t)n * ATOMIC_ITERS, "atomic counter");
    CHECK(mutex_counter == (uint64_t)n * MUTEX_ITERS, "mutex counter");
    printf("smp-test: atomic=%llu mutex=%llu threads=%d\n",
           (unsigned long long)atomic_counter,
           (unsigned long long)mutex_counter, n);
  }

  /* Producteurs/consommateurs (futex via condvar). */
  {
    pthread_t th[4];
    pthread_create(&th[0], NULL, producer, NULL);
    pthread_create(&th[1], NULL, producer, NULL);
    pthread_create(&th[2], NULL, consumer, NULL);
    pthread_create(&th[3], NULL, consumer, NULL);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    CHECK(q_count == 0, "queue drained");
    CHECK(q_sum == 2ULL * QUEUE_ITEMS * (QUEUE_ITEMS + 1) / 2, "queue sum");
  }

  /* Scénarios TLB/COW : exigent au moins un AP. */
  if (ap_count >= 1) {
    ap_direct_test();
    cow_fork_test();
    shared_invalidation_test();
    int3_test();
    dbit_test();
  } else {
    printf("smp-test: AP memory scenarios skipped (single CPU)\n");
  }

  /* Mesure : 1 thread puis 4 threads de travail CPU identique. */
  uint64_t t1 = run_work(1);
  uint64_t t4 = run_work(4);
  uint64_t speedup = t4 ? (4 * t1 * 100) / t4 : 0;
  printf("smp-test: work 1 thread=%llu ms, 4 threads=%llu ms, speedup x100=%llu\n",
         (unsigned long long)t1, (unsigned long long)t4,
         (unsigned long long)speedup);

  for (int i = 0; i < ap_count; i++) {
    int c = aps[i];
    long busy = cpu_stat(c, 0) - busy_before[c];
    long direct_sys = cpu_stat(c, 4);
    long direct_pf = cpu_stat(c, 5);
    printf("smp-test: cpu%d busy-ticks=%ld handoffs=%ld idle-ticks=%ld "
           "ap-direct-syscalls=%ld ap-direct-faults=%ld\n",
           c, busy, cpu_stat(c, 1), cpu_stat(c, 2), direct_sys, direct_pf);
    CHECK(busy > 0, "AP executed user code");
  }
  printf("smp-test: tlb-shootdown-resends=%ld\n", cpu_stat(0, 3));

  if (failures == 0) printf("smp-test: PASS\n");
  return failures ? 1 : 0;
}
