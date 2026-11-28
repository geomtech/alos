/* Attente privee SMP-safe : verrou g_futex_lock pour les slots, compteur
 * de sequence atomique pour eviter les reveils perdus sans tenir le spinlock
 * pendant copy_from_user ni pendant wait_queue_wait_timeout.
 * Ordre des verrous : g_futex_lock -> slot->queue.lock -> g_scheduler_lock. */
#include "futex.h"
#include "thread.h"
#include "process.h"
#include "uaccess.h"
#include "../include/errno.h"

typedef struct {
  process_t *process;
  uint32_t *address;
  unsigned users;
  uint64_t seq;
  wait_queue_t queue;
} futex_slot_t;

typedef struct {
  futex_slot_t *slot;
  uint64_t start_seq;
} futex_wait_ctx_t;

static futex_slot_t slots[128];
static spinlock_t g_futex_lock = {0};

static futex_slot_t *find_slot_locked(process_t *proc, uint32_t *address,
                                      int allocate) {
  futex_slot_t *free_slot = NULL;
  for (unsigned i = 0; i < 128; i++) {
    if (slots[i].users && slots[i].process == proc &&
        slots[i].address == address)
      return &slots[i];
    if (!slots[i].users && !free_slot) free_slot = &slots[i];
  }
  if (allocate && free_slot) {
    free_slot->process = proc;
    free_slot->address = address;
    wait_queue_init(&free_slot->queue);
    return free_slot;
  }
  return NULL;
}

static bool futex_wake_predicate(void *context) {
  futex_wait_ctx_t *ctx = (futex_wait_ctx_t *)context;
  return __atomic_load_n(&ctx->slot->seq, __ATOMIC_ACQUIRE) != ctx->start_seq;
}

int futex_wait_private(uint32_t *address, uint32_t expected, uint32_t timeout_ms) {
  uint32_t value;
  if ((uint64_t)address & 3) return -EINVAL;
  if (copy_from_user(&value, address, sizeof(value))) return -EFAULT;
  if (value != expected) return -11; /* EAGAIN */

  process_t *proc = process_current();
  uint64_t flags = spinlock_irqsave(&g_futex_lock);
  futex_slot_t *slot = find_slot_locked(proc, address, 1);
  if (!slot) {
    spinlock_irqrestore(&g_futex_lock, flags);
    return -ENOMEM;
  }
  slot->users++;
  uint64_t start_seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
  spinlock_irqrestore(&g_futex_lock, flags);

  /* Relire *address hors spinlock (peut provoquer un #PF) : si un wake a eu
   * lieu apres la lecture de start_seq, le predicat le detectera sous
   * slot->queue.lock sans reveil perdu. */
  if (copy_from_user(&value, address, sizeof(value))) {
    flags = spinlock_irqsave(&g_futex_lock);
    slot->users--;
    spinlock_irqrestore(&g_futex_lock, flags);
    return -EFAULT;
  }
  if (value != expected) {
    flags = spinlock_irqsave(&g_futex_lock);
    slot->users--;
    spinlock_irqrestore(&g_futex_lock, flags);
    return -11; /* EAGAIN */
  }

  futex_wait_ctx_t ctx = {.slot = slot, .start_seq = start_seq};
  int result =
      wait_queue_wait_timeout(&slot->queue, futex_wake_predicate, &ctx, timeout_ms)
          ? 0
          : -ETIMEDOUT;

  flags = spinlock_irqsave(&g_futex_lock);
  slot->users--;
  spinlock_irqrestore(&g_futex_lock, flags);
  return result;
}

int futex_wake_private_ap(uint32_t *address, int count) {
  if (((uint64_t)address & 3) || count < 0) return -EINVAL;
  if (count == 0) return 0;

  process_t *proc = process_current();
  uint64_t flags = spinlock_irqsave(&g_futex_lock);
  futex_slot_t *slot = find_slot_locked(proc, address, 0);
  int woke = 0;
  if (slot) {
    __atomic_fetch_add(&slot->seq, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&slot->queue.head, __ATOMIC_ACQUIRE) &&
           woke < count) {
      wait_queue_wake_one(&slot->queue);
      woke++;
    }
  }
  spinlock_irqrestore(&g_futex_lock, flags);
  return woke;
}

int futex_wake_private(uint32_t *address, int count) {
  if (((uint64_t)address & 3) || count < 0) return -EINVAL;
  if (!user_range_valid(address, sizeof(*address), false)) return -EFAULT;
  return futex_wake_private_ap(address, count);
}
