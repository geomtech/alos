#include "entropy.h"
#include "uaccess.h"
#include "thread.h"
#include "timer.h"
#include "../arch/x86_64/smp.h"
#include "../drivers/virtio_rng.h"
#include "../include/entropy_abi.h"
#include "../include/errno.h"
#include "../include/string.h"

/*
 * CRNG ChaCha20 à effacement de clé rapide, comme random.c sous Linux :
 * une clé de base semée par virtio-rng (puis resemée toutes les 5 min), une
 * clé par CPU dérivée de la base à chaque nouvelle génération. Chaque appel
 * remplace la clé du CPU par un bloc frais avant de rendre la sortie, si bien
 * qu'une fuite de l'état ne révèle pas les sorties passées. getentropy n'a
 * plus besoin d'un aller-retour vers le périphérique ni du BSP : les AP
 * servent l'appel directement (entropy_try_ap).
 */
#define CRNG_RESEED_MS (300u * 1000u)

static spinlock_t crng_lock;
static uint8_t base_key[32];
static volatile uint64_t base_generation; /* 0 : pas encore semé */
static uint64_t base_seeded_ms;

struct crng_cpu {
  uint8_t key[32];
  uint64_t generation;
  uint64_t counter;
};
static struct crng_cpu cpu_state[SMP_MAX_CPUS];

static inline uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

#define QR(a, b, c, d)                                                        \
  a += b; d ^= a; d = rotl(d, 16); c += d; b ^= c; b = rotl(b, 12);           \
  a += b; d ^= a; d = rotl(d, 8);  c += d; b ^= c; b = rotl(b, 7);

static void chacha20_block(const uint8_t key[32], uint64_t counter,
                           uint64_t nonce, uint8_t out[64]) {
  uint32_t s[16], x[16];
  s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
  for (int i = 0; i < 8; i++)
    s[4 + i] = (uint32_t)key[4 * i] | (uint32_t)key[4 * i + 1] << 8 |
               (uint32_t)key[4 * i + 2] << 16 | (uint32_t)key[4 * i + 3] << 24;
  s[12] = (uint32_t)counter; s[13] = (uint32_t)(counter >> 32);
  s[14] = (uint32_t)nonce;   s[15] = (uint32_t)(nonce >> 32);
  for (int i = 0; i < 16; i++) x[i] = s[i];
  for (int i = 0; i < 10; i++) {
    QR(x[0], x[4], x[8], x[12]) QR(x[1], x[5], x[9], x[13])
    QR(x[2], x[6], x[10], x[14]) QR(x[3], x[7], x[11], x[15])
    QR(x[0], x[5], x[10], x[15]) QR(x[1], x[6], x[11], x[12])
    QR(x[2], x[7], x[8], x[13]) QR(x[3], x[4], x[9], x[14])
  }
  for (int i = 0; i < 16; i++) {
    uint32_t v = x[i] + s[i];
    out[4 * i] = (uint8_t)v; out[4 * i + 1] = (uint8_t)(v >> 8);
    out[4 * i + 2] = (uint8_t)(v >> 16); out[4 * i + 3] = (uint8_t)(v >> 24);
  }
}

static void wipe(void *p, size_t n) {
  volatile uint8_t *b = p;
  while (n--) *b++ = 0;
}

/* IF=0 : l'état du CPU n'est touché que par lui-même. Faux si non semé ou
 * si le verrou de la base est pris (l'appelant AP repasse alors au BSP). */
static bool crng_fill(uint8_t *out, size_t length, bool may_spin) {
  uint64_t generation = __atomic_load_n(&base_generation, __ATOMIC_ACQUIRE);
  if (!generation) return false;
  struct smp_cpu *cpu = smp_this_cpu();
  uint32_t index = cpu ? cpu->cpu_id : 0;
  if (index >= SMP_MAX_CPUS) return false;
  struct crng_cpu *c = &cpu_state[index];
  if (c->generation != generation) {
    if (may_spin) spinlock_lock(&crng_lock);
    else if (!spinlock_trylock(&crng_lock)) return false;
    uint8_t block[64];
    chacha20_block(base_key, ++c->counter, 0x435055ull << 32 | index, block);
    memcpy(c->key, block, 32);
    c->generation = base_generation;
    spinlock_unlock(&crng_lock);
    wipe(block, sizeof(block));
  }
  uint8_t block[64];
  for (uint64_t n = 1; length; n++) {
    chacha20_block(c->key, n, 0, block);
    size_t take = length < sizeof(block) ? length : sizeof(block);
    memcpy(out, block, take);
    out += take;
    length -= take;
  }
  chacha20_block(c->key, 0, 0, block); /* effacement rapide de la clé */
  memcpy(c->key, block, 32);
  wipe(block, sizeof(block));
  return true;
}

/* BSP, contexte thread (virtio-rng peut dormir). */
static int crng_seed_if_needed(void) {
  uint64_t now = timer_get_ticks();
  if (base_generation && now - base_seeded_ms < CRNG_RESEED_MS) return 0;
  uint8_t seed[32];
  int result = virtio_rng_read(seed, sizeof(seed));
  if (result) {
    wipe(seed, sizeof(seed));
    return base_generation ? 0 : result; /* clé déjà semée : la garder */
  }
  uint64_t flags = spinlock_irqsave(&crng_lock);
  /* Mélange avec l'ancienne clé : une graine faible n'efface pas l'acquis. */
  uint8_t mixed[64];
  for (int i = 0; i < 32; i++) base_key[i] ^= seed[i];
  chacha20_block(base_key, base_generation + 1, 0x52455345454455ull, mixed);
  memcpy(base_key, mixed, 32);
  base_seeded_ms = now;
  __atomic_store_n(&base_generation, base_generation + 1, __ATOMIC_RELEASE);
  spinlock_irqrestore(&crng_lock, flags);
  wipe(seed, sizeof(seed));
  wipe(mixed, sizeof(mixed));
  return 0;
}

int64_t entropy_getentropy(void *user_buffer, size_t length) {
    if (length > ALOS_GETENTROPY_MAX) return -EIO;
    if (!length) return 0;
    if (!user_buffer || !user_range_valid(user_buffer, length, true))
        return -EFAULT;
    int result = crng_seed_if_needed();
    if (result) return result;
    uint8_t bytes[ALOS_GETENTROPY_MAX];
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    bool filled = crng_fill(bytes, length, true);
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
    if (!filled) result = -EIO;
    /* Revalider apres le sommeil: un autre thread peut changer le mapping. */
    if (!result && copy_to_user(user_buffer, bytes, length)) result = -EFAULT;
    wipe(bytes, sizeof(bytes));
    return result;
}

bool entropy_try_ap(void *user_buffer, size_t length, int64_t *out_result) {
  if (length > ALOS_GETENTROPY_MAX || !length || !user_buffer ||
      !user_range_valid(user_buffer, length, true))
    return false; /* cas d'erreur : le BSP répond */
  if (timer_get_ticks() - base_seeded_ms >= CRNG_RESEED_MS) return false;
  uint8_t bytes[ALOS_GETENTROPY_MAX];
  bool ok = crng_fill(bytes, length, false) &&
            copy_to_user_nofault(user_buffer, bytes, length) == 0;
  wipe(bytes, sizeof(bytes));
  if (ok) *out_result = 0;
  return ok;
}
