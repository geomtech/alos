/* wake-bench : latence de réveil entre threads, cause probable des « trous »
 * où les CPU sont inoccupés pendant un chargement Chromium (chaque requête
 * passe par plusieurs threads qui se réveillent mutuellement).
 * Mesure l'aller-retour moyen d'un ping-pong bloquant par futex (condvar),
 * puis par tube avec poll, et la durée réelle de nanosleep(1 ms). */
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 2000

static long long now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int turn;

static void *cond_peer(void *arg) {
  (void)arg;
  for (int i = 0; i < ROUNDS; i++) {
    pthread_mutex_lock(&lock);
    while (turn != 1) pthread_cond_wait(&cond, &lock);
    turn = 0;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
  }
  return NULL;
}

static int to_peer[2], to_main[2];

static void *pipe_peer(void *arg) {
  (void)arg;
  char c;
  for (int i = 0; i < ROUNDS; i++) {
    struct pollfd p = {to_peer[0], POLLIN, 0};
    if (poll(&p, 1, -1) != 1 || read(to_peer[0], &c, 1) != 1) return NULL;
    if (write(to_main[1], &c, 1) != 1) return NULL;
  }
  return NULL;
}

int main(void) {
  pthread_t t;
  long long start = now_us();
  pthread_create(&t, NULL, cond_peer, NULL);
  for (int i = 0; i < ROUNDS; i++) {
    pthread_mutex_lock(&lock);
    turn = 1;
    pthread_cond_broadcast(&cond);
    while (turn != 0) pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
  }
  pthread_join(t, NULL);
  long long cond_us = now_us() - start;

  if (pipe(to_peer) || pipe(to_main)) {
    printf("wake-bench: FAIL pipe\n");
    return 1;
  }
  start = now_us();
  pthread_create(&t, NULL, pipe_peer, NULL);
  char c = 'x';
  for (int i = 0; i < ROUNDS; i++) {
    struct pollfd p = {to_main[0], POLLIN, 0};
    if (write(to_peer[1], &c, 1) != 1 || poll(&p, 1, -1) != 1 ||
        read(to_main[0], &c, 1) != 1) {
      printf("wake-bench: FAIL pipe round %d\n", i);
      return 1;
    }
  }
  pthread_join(t, NULL);
  long long pipe_us = now_us() - start;

  long long sleep_max = 0;
  start = now_us();
  for (int i = 0; i < 100; i++) {
    long long before = now_us();
    struct timespec ms = {0, 1000000};
    nanosleep(&ms, NULL);
    long long took = now_us() - before;
    if (took > sleep_max) sleep_max = took;
  }
  long long sleep_us = now_us() - start;
  printf("wake-bench: condvar round trip %lld us, pipe+poll round trip %lld us, "
         "nanosleep(1ms) avg %lld us max %lld us\n",
         cond_us / ROUNDS, pipe_us / ROUNDS, sleep_us / 100, sleep_max);
  return 0;
}
