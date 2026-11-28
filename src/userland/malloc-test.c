/* malloc-test : classes de tailles, alignement, realloc, grands blocs et
 * contention multithread de l'allocateur libc (src/stdlib/malloc.c). */
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("malloc-test: FAIL line=%d\n", __LINE__); failures++; } } while (0)

static uint32_t next_random(uint32_t *state) {
  *state = *state * 1103515245u + 12345u;
  return *state >> 8;
}

#define SLOTS 256
static void *worker(void *arg) {
  uint32_t seed = (uint32_t)(uintptr_t)arg;
  unsigned char *ptrs[SLOTS] = {0};
  size_t sizes[SLOTS] = {0};
  for (int round = 0; round < 20000; round++) {
    int i = (int)(next_random(&seed) % SLOTS);
    if (ptrs[i]) {
      unsigned char tag = (unsigned char)(i ^ (uintptr_t)arg);
      for (size_t k = 0; k < sizes[i]; k += 61)
        if (ptrs[i][k] != tag) { failures++; return NULL; }
      if (next_random(&seed) & 1) {
        free(ptrs[i]);
        ptrs[i] = NULL;
        continue;
      }
      size_t grow = sizes[i] + next_random(&seed) % 3000;
      unsigned char *p = realloc(ptrs[i], grow);
      if (!p) { failures++; return NULL; }
      for (size_t k = 0; k < sizes[i]; k += 61)
        if (p[k] != tag) { failures++; return NULL; }
      memset(p, tag, grow);
      ptrs[i] = p;
      sizes[i] = grow;
      continue;
    }
    uint32_t r = next_random(&seed);
    size_t size = (r & 15) == 0 ? 300000 + r % 200000 : 1 + r % 4096;
    ptrs[i] = malloc(size);
    if (!ptrs[i] || ((uintptr_t)ptrs[i] & 15)) { failures++; return NULL; }
    memset(ptrs[i], (unsigned char)(i ^ (uintptr_t)arg), size);
    sizes[i] = size;
  }
  for (int i = 0; i < SLOTS; i++) free(ptrs[i]);
  return NULL;
}

int main(void) {
  struct alos_malloc_stats before, after;
  CHECK(alos_malloc_get_stats(&before) == 0);
  for (size_t size = 1; size <= 300000; size = size * 3 / 2 + 1) {
    unsigned char *p = malloc(size);
    CHECK(p && ((uintptr_t)p & 15) == 0 && malloc_usable_size(p) >= size);
    if (p) { memset(p, 0xa5, size); free(p); }
  }
  void *aligned = NULL;
  CHECK(posix_memalign(&aligned, 4096, 10000) == 0 && ((uintptr_t)aligned & 4095) == 0);
  CHECK(malloc_usable_size(aligned) >= 10000);
  free(aligned);
  unsigned char *a = aligned_alloc(64, 640);
  CHECK(a && ((uintptr_t)a & 63) == 0);
  free(a);
  unsigned *z = calloc(1000, sizeof(unsigned));
  CHECK(z != NULL);
  for (int i = 0; z && i < 1000; i++) CHECK(z[i] == 0);
  free(z);
  free(NULL); /* free(NULL) ne fait rien */

  pthread_t threads[4];
  for (uintptr_t i = 0; i < 4; i++)
    CHECK(pthread_create(&threads[i], NULL, worker, (void *)(i + 1)) == 0);
  for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
  CHECK(alos_malloc_get_stats(&after) == 0);
  CHECK(after.allocated_blocks == before.allocated_blocks);
  CHECK(after.arena_bytes == after.allocated_bytes + after.free_bytes + after.metadata_bytes);
  if (failures) { printf("malloc-test: FAIL (%d)\n", failures); return 1; }
  printf("malloc-test: PASS\n");
  return 0;
}
