/* src/userland/libc/src/stdlib/malloc.c - Userland Memory Allocation
 *
 * Allocateur à classes de tailles, sur le modèle des listes ségréguées de
 * dlmalloc/tcmalloc et des arènes mmap de musl mallocng :
 *
 * - jusqu'à MALLOC_SMALL_MAX octets, chaque demande est arrondie à l'une des
 *   96 classes (pas de 16 octets jusqu'à 1 Kio, puis quatre classes par
 *   puissance de deux). Chaque classe a sa liste LIFO de blocs libres :
 *   malloc et free sont en O(1). Les blocs neufs sont découpés dans des
 *   arènes mmap de 4 Mio, chargées à la demande par le noyau ;
 * - au-delà, une projection anonyme dédiée, rendue au noyau par free.
 *
 * L'ancien allocateur parcourait la liste de tous les blocs à chaque malloc
 * et à chaque free (fusion) : sous Chromium, environ deux tiers du temps CPU
 * utilisateur s'y passaient (échantillons kprof).
 *
 * Chaque bloc est précédé d'un en-tête de 16 octets (magic, classe, taille
 * utile ou décalage d'alignement) qui permet de rejeter les pointeurs
 * étrangers. Un verrou futex à trois états (libre / pris / contesté) ne fait
 * d'appel système qu'en cas de contention.
 */
#include "../internal/syscall.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/futex.h>
#include <sys/mman.h>
#include <stdio.h>
#include <unistd.h>
#include <malloc.h>

#define MALLOC_ALIGN 16u
#define MALLOC_HEADER 16u
#define MALLOC_SMALL_MAX (256u * 1024u)
#define MALLOC_ARENA_SIZE (4u * 1024u * 1024u)
#define MALLOC_CLASSES 96u
#define MALLOC_PAGE 4096u

#define MAGIC_SMALL 0xA105A110u
#define MAGIC_LARGE 0xA105B16Eu
#define MAGIC_ALIGNED 0xA105A119u
#define MAGIC_FREE 0xA105F4EEu

typedef struct block_header {
  uint32_t magic;
  uint32_t klass;       /* classe (petit bloc) */
  uint64_t value;       /* taille utile (grand bloc) ou décalage (aligné) */
} block_header_t;

typedef struct free_block {
  struct free_block *next;
} free_block_t;

_Static_assert(sizeof(block_header_t) == MALLOC_HEADER, "en-tete de 16 octets");

static free_block_t *free_lists[MALLOC_CLASSES];
static uint8_t *arena_cursor;
static uint8_t *arena_end;

/* Statistiques : arena = metadata + allocated + free. */
static size_t stat_arena, stat_allocated, stat_free, stat_metadata;
static size_t stat_allocated_blocks, stat_free_blocks;

static uint32_t allocator_lock; /* 0 libre, 1 pris, 2 pris avec attente */

static void lock_heap(void) {
  uint32_t expected = 0;
  if (__atomic_compare_exchange_n(&allocator_lock, &expected, 1, false,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return;
  for (int spin = 0; spin < 64; spin++) {
    __builtin_ia32_pause();
    expected = 0;
    if (__atomic_load_n(&allocator_lock, __ATOMIC_RELAXED) == 0 &&
        __atomic_compare_exchange_n(&allocator_lock, &expected, 1, false,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return;
  }
  while (__atomic_exchange_n(&allocator_lock, 2, __ATOMIC_ACQUIRE) != 0) {
    if (futex_wait(&allocator_lock, 2, 0) && errno != EAGAIN) {
      puts("malloc: heap wait failed");
      _exit(134);
    }
  }
}

static void unlock_heap(void) {
  if (__atomic_exchange_n(&allocator_lock, 0, __ATOMIC_RELEASE) == 2)
    futex_wake(&allocator_lock, 1);
}

/* Taille utile de chaque classe. */
static size_t class_size(uint32_t klass) {
  if (klass < 64) return (size_t)(klass + 1) * 16u;
  uint32_t octave = (klass - 64) / 4;          /* 0 => ]1 Kio, 2 Kio] */
  uint32_t step = (klass - 64) % 4 + 1;        /* 1..4 quarts */
  size_t base = (size_t)1024u << octave;
  return base + step * (base / 4);
}

static uint32_t size_to_class(size_t size) {
  if (size <= 1024) return size ? (uint32_t)((size - 1) / 16u) : 0;
  uint32_t octave = 0;
  size_t base = 1024;
  while (size > base * 2) {
    base *= 2;
    octave++;
  }
  size_t quarter = base / 4;
  uint32_t step = (uint32_t)((size - base + quarter - 1) / quarter); /* 1..4 */
  return 64 + octave * 4 + (step - 1);
}

static void *map_anonymous(size_t length) {
  void *p = mmap(NULL, length, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}

/* Découpe un bloc neuf dans l'arène courante (verrou tenu). */
static block_header_t *carve(size_t usable) {
  size_t total = MALLOC_HEADER + usable;
  if (!arena_cursor || (size_t)(arena_end - arena_cursor) < total) {
    uint8_t *arena = map_anonymous(MALLOC_ARENA_SIZE);
    if (!arena) return NULL;
    /* La fin de l'arène précédente reste inutilisée (jamais touchée). */
    arena_cursor = arena;
    arena_end = arena + MALLOC_ARENA_SIZE;
  }
  block_header_t *header = (block_header_t *)arena_cursor;
  arena_cursor += total;
  stat_arena += total;
  stat_metadata += MALLOC_HEADER;
  return header;
}

static void *small_alloc_locked(size_t size) {
  uint32_t klass = size_to_class(size);
  size_t usable = class_size(klass);
  block_header_t *header;
  free_block_t *block = free_lists[klass];
  if (block) {
    free_lists[klass] = block->next;
    header = (block_header_t *)block - 1;
    stat_free -= usable;
    stat_free_blocks--;
  } else {
    header = carve(usable);
    if (!header) return NULL;
  }
  header->magic = MAGIC_SMALL;
  header->klass = klass;
  header->value = usable;
  stat_allocated += usable;
  stat_allocated_blocks++;
  return header + 1;
}

static void *large_alloc(size_t size) {
  if (size > SIZE_MAX - MALLOC_HEADER - MALLOC_PAGE) return NULL;
  size_t length = (size + MALLOC_HEADER + MALLOC_PAGE - 1) & ~(size_t)(MALLOC_PAGE - 1);
  block_header_t *header = map_anonymous(length);
  if (!header) return NULL;
  header->magic = MAGIC_LARGE;
  header->klass = 0;
  header->value = length - MALLOC_HEADER;
  lock_heap();
  stat_arena += length;
  stat_metadata += MALLOC_HEADER;
  stat_allocated += length - MALLOC_HEADER;
  stat_allocated_blocks++;
  unlock_heap();
  return header + 1;
}

/* En-tête du bloc réel (les blocs alignés renvoient vers leur bloc). */
static block_header_t *header_of(void *ptr) {
  if (!ptr || ((uintptr_t)ptr & (MALLOC_ALIGN - 1))) return NULL;
  block_header_t *header = (block_header_t *)ptr - 1;
  if (header->magic == MAGIC_ALIGNED) {
    if (header->value < MALLOC_HEADER || header->value > (uintptr_t)ptr)
      return NULL;
    header = (block_header_t *)((uint8_t *)ptr - header->value) - 1;
  }
  if (header->magic == MAGIC_SMALL && header->klass < MALLOC_CLASSES)
    return header;
  if (header->magic == MAGIC_LARGE) return header;
  return NULL;
}

static size_t usable_of(block_header_t *header) {
  return header->magic == MAGIC_SMALL ? class_size(header->klass)
                                      : (size_t)header->value;
}

void *malloc(size_t size) {
  if (size == 0) return NULL;
  void *result;
  if (size > MALLOC_SMALL_MAX) {
    result = large_alloc(size);
  } else {
    lock_heap();
    result = small_alloc_locked(size);
    unlock_heap();
  }
  if (!result) errno = ENOMEM;
  return result;
}

void free(void *ptr) {
  block_header_t *header = header_of(ptr);
  if (!header) return; /* pointeur étranger ou double libération */
  if (header->magic == MAGIC_LARGE) {
    size_t length = (size_t)header->value + MALLOC_HEADER;
    header->magic = MAGIC_FREE;
    lock_heap();
    stat_arena -= length;
    stat_metadata -= MALLOC_HEADER;
    stat_allocated -= length - MALLOC_HEADER;
    stat_allocated_blocks--;
    unlock_heap();
    munmap(header, length);
    return;
  }
  uint32_t klass = header->klass;
  size_t usable = class_size(klass);
  lock_heap();
  if (header->magic == MAGIC_SMALL) {
    header->magic = MAGIC_FREE;
    free_block_t *block = (free_block_t *)(header + 1);
    block->next = free_lists[klass];
    free_lists[klass] = block;
    stat_allocated -= usable;
    stat_allocated_blocks--;
    stat_free += usable;
    stat_free_blocks++;
  }
  unlock_heap();
}

static void *allocate_aligned(size_t alignment, size_t size) {
  if (alignment <= MALLOC_ALIGN) return malloc(size ? size : 1);
  if (size > SIZE_MAX - alignment - MALLOC_HEADER) {
    errno = ENOMEM;
    return NULL;
  }
  /* Réserver de quoi placer un en-tête « aligné » devant l'adresse. */
  uint8_t *raw = malloc(size + alignment + MALLOC_HEADER);
  if (!raw) return NULL;
  uintptr_t data = ((uintptr_t)raw + MALLOC_HEADER + alignment - 1) &
                   ~(uintptr_t)(alignment - 1);
  block_header_t *aligned = (block_header_t *)data - 1;
  aligned->magic = MAGIC_ALIGNED;
  aligned->klass = 0;
  aligned->value = data - (uintptr_t)raw;
  return (void *)data;
}

void *aligned_alloc(size_t alignment, size_t size) {
  if (!alignment || (alignment & (alignment - 1)) || size % alignment) {
    errno = EINVAL;
    return NULL;
  }
  return allocate_aligned(alignment, size);
}

int posix_memalign(void **result, size_t alignment, size_t size) {
  if (!result || alignment < sizeof(void *) ||
      (alignment & (alignment - 1))) return EINVAL;
  int saved_errno = errno;
  void *allocation = allocate_aligned(alignment, size);
  int error = allocation || !size ? 0 : ENOMEM;
  errno = saved_errno;
  if (!error) *result = allocation;
  return error;
}

void *realloc(void *ptr, size_t size) {
  if (!ptr) return malloc(size);
  if (size == 0) {
    free(ptr);
    return NULL;
  }
  block_header_t *header = header_of(ptr);
  if (!header) {
    errno = EINVAL;
    return NULL;
  }
  size_t available = usable_of(header) -
                     (size_t)((uint8_t *)ptr - (uint8_t *)(header + 1));
  if (size <= available) return ptr;
  void *result = malloc(size);
  if (!result) return NULL;
  memcpy(result, ptr, available);
  free(ptr);
  return result;
}

void *calloc(size_t nmemb, size_t size) {
  if (size && nmemb > SIZE_MAX / size) {
    errno = ENOMEM;
    return NULL;
  }
  size_t total_size = nmemb * size;
  void *ptr = malloc(total_size ? total_size : 1);
  /* Les grandes projections sont neuves, donc déjà nulles. */
  if (ptr && total_size <= MALLOC_SMALL_MAX) memset(ptr, 0, total_size);
  return ptr;
}

int alos_malloc_get_stats(struct alos_malloc_stats *stats) {
  if (!stats) {
    errno = EINVAL;
    return -1;
  }
  lock_heap();
  struct alos_malloc_stats result = {
      .arena_bytes = stat_arena,
      .allocated_bytes = stat_allocated,
      .free_bytes = stat_free,
      .allocated_blocks = stat_allocated_blocks,
      .free_blocks = stat_free_blocks,
      .metadata_bytes = stat_metadata,
  };
  unlock_heap();
  *stats = result;
  return 0;
}

size_t malloc_usable_size(void *allocation) {
  block_header_t *header = header_of(allocation);
  if (!header) return 0;
  return usable_of(header) -
         (size_t)((uint8_t *)allocation - (uint8_t *)(header + 1));
}
