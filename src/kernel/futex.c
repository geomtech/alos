/* Attente privee SMP-safe : verrou g_futex_lock pour les slots, compteur
 * de sequence atomique pour eviter les reveils perdus sans tenir le spinlock
 * pendant copy_from_user ni pendant wait_queue_wait_timeout.
 * Ordre des verrous : g_futex_lock -> slot->queue.lock -> g_scheduler_lock. */
#include "futex.h"
#include "thread.h"
#include "process.h"
#include "uaccess.h"
#include "../include/errno.h"
#include "timer.h"
#include "../arch/x86_64/idt.h"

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
/* Attentes garées avec échéance (g_futex_lock). */
static thread_t *g_park_timed;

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

/* Retire une attente garée de la liste datée (g_futex_lock tenu). */
static void park_unlink_timed_locked(thread_t *t) {
  if (!t->futex_park_deadline) return;
  if (t->futex_park_prev) t->futex_park_prev->futex_park_next = t->futex_park_next;
  else g_park_timed = t->futex_park_next;
  if (t->futex_park_next) t->futex_park_next->futex_park_prev = t->futex_park_prev;
  t->futex_park_next = t->futex_park_prev = NULL;
  t->futex_park_deadline = 0;
}

/* Fin d'une attente garée (g_futex_lock tenu, thread déjà hors de la file
 * du slot) : libère la référence du slot et rend la trame Ring 3 éligible. */
static void park_finish_locked(thread_t *t, futex_slot_t *slot, int64_t result) {
  park_unlink_timed_locked(t);
  t->futex_park_slot = NULL;
  slot->users--;
  if (result) ((struct interrupt_frame *)t->rsp)->rax = (uint64_t)result;
  scheduler_wake_user_frame(t);
}

int futex_wake_private_ap(uint32_t *address, int count) {
  return futex_wake_private_ap_ex(address, count, NULL);
}

int futex_wake_private_ap_ex(uint32_t *address, int count, bool *need_bsp) {
  if (((uint64_t)address & 3) || count < 0) return -EINVAL;
  if (count == 0) return 0;

  process_t *proc = process_current();
  uint64_t flags = spinlock_irqsave(&g_futex_lock);
  futex_slot_t *slot = find_slot_locked(proc, address, 0);
  int woke = 0;
  if (slot) {
    __atomic_fetch_add(&slot->seq, 1, __ATOMIC_SEQ_CST);
    while (woke < count) {
      spinlock_lock(&slot->queue.lock);
      thread_t *t = slot->queue.head;
      if (t) {
        slot->queue.head = t->wait_queue_next;
        if (!slot->queue.head) slot->queue.tail = NULL;
        t->wait_queue_next = NULL;
        t->waiting_queue = NULL;
      }
      spinlock_unlock(&slot->queue.lock);
      if (!t) break;
      woke++;
      if (t->futex_park_slot == slot) {
        park_finish_locked(t, slot, 0);
      } else {
        /* Attente noyau (pile du thread) : seul le BSP la reprend. */
        t->state = THREAD_STATE_READY;
        scheduler_enqueue(t);
        if (need_bsp) *need_bsp = true;
      }
    }
  }
  spinlock_irqrestore(&g_futex_lock, flags);
  return woke;
}

/*
 * futex_wait sans pile noyau, depuis un AP (même idée que les « tâches en
 * attente » de Linux, mais sans changer de pile : la continuation de
 * futex_wait se réduit à renvoyer 0 ou -ETIMEDOUT). L'appelant doit sauver
 * l'état utilisateur du thread (t->rsp = trame Ring 3) et quitter son espace
 * d'adressage : publish(ctx) le fait juste avant la mise en file, une fois
 * les lectures utilisateur terminées. Le thread est chaîné dans la file du slot avec rax = 0 ; un
 * réveil ou l'expiration le rend directement éligible pour un AP, sans
 * passer par le BSP.
 *
 * Retourne FUTEX_PARKED, FUTEX_PARK_AGAIN (valeur changée ou réveil déjà
 * survenu : reprendre avec frame->rax déjà écrit) ou FUTEX_PARK_SLOW
 * (défaut de page, table pleine : transférer au BSP).
 */
int futex_park_ap(thread_t *t, struct interrupt_frame *f,
                  void (*publish)(void *ctx), void *ctx) {
  uint32_t *address = (uint32_t *)f->rdi;
  uint32_t expected = (uint32_t)f->rsi;
  uint32_t timeout_ms = (uint32_t)f->rdx;
  uint32_t value;
  if ((uint64_t)address & 3) {
    f->rax = (uint64_t)(int64_t)-EINVAL;
    return FUTEX_PARK_AGAIN;
  }
  if (copy_from_user_nofault(&value, address, sizeof(value)) != 0)
    return FUTEX_PARK_SLOW;
  if (value != expected) {
    f->rax = (uint64_t)(int64_t)-11; /* EAGAIN */
    return FUTEX_PARK_AGAIN;
  }

  process_t *proc = t->owner;
  uint64_t flags = spinlock_irqsave(&g_futex_lock);
  futex_slot_t *slot = find_slot_locked(proc, address, 1);
  if (!slot) {
    spinlock_irqrestore(&g_futex_lock, flags);
    return FUTEX_PARK_SLOW;
  }
  /* Sous g_futex_lock, aucun wake ne peut s'intercaler entre la relecture et
   * la mise en file : la relecture suffit (pas de compteur de séquence). La
   * lecture sans faute ne dort pas et ne prend aucun verrou. */
  if (copy_from_user_nofault(&value, address, sizeof(value)) != 0 ||
      value != expected) {
    spinlock_irqrestore(&g_futex_lock, flags);
    if (value != expected) {
      f->rax = (uint64_t)(int64_t)-11;
      return FUTEX_PARK_AGAIN;
    }
    return FUTEX_PARK_SLOW;
  }
  slot->users++;
  f->rax = 0;
  publish(ctx);
  t->futex_park_slot = slot;
  t->smp_cpu = 0;
  t->state = THREAD_STATE_BLOCKED;
  if (timeout_ms) {
    t->futex_park_deadline = timer_get_ticks() + timeout_ms;
    t->futex_park_prev = NULL;
    t->futex_park_next = g_park_timed;
    if (g_park_timed) g_park_timed->futex_park_prev = t;
    g_park_timed = t;
  }
  spinlock_lock(&slot->queue.lock);
  t->wait_queue_next = NULL;
  t->waiting_queue = &slot->queue;
  if (slot->queue.tail) slot->queue.tail->wait_queue_next = t;
  else slot->queue.head = t;
  slot->queue.tail = t;
  spinlock_unlock(&slot->queue.lock);
  spinlock_irqrestore(&g_futex_lock, flags);
  return FUTEX_PARKED;
}

/* Retire un thread garé de la file de son slot (g_futex_lock tenu). */
static bool park_dequeue_locked(thread_t *t) {
  futex_slot_t *slot = (futex_slot_t *)t->futex_park_slot;
  if (!slot) return false;
  spinlock_lock(&slot->queue.lock);
  thread_t **link = &slot->queue.head;
  thread_t *prev = NULL;
  while (*link && *link != t) { prev = *link; link = &(*link)->wait_queue_next; }
  bool found = *link == t;
  if (found) {
    *link = t->wait_queue_next;
    if (slot->queue.tail == t) slot->queue.tail = prev;
    t->wait_queue_next = NULL;
    t->waiting_queue = NULL;
  }
  spinlock_unlock(&slot->queue.lock);
  return found;
}

/* thread_kill : réveille une attente garée (rax = 0, la reprise sur un AP
 * renvoie le thread au BSP qui le termine). */
void futex_park_cancel(thread_t *t) {
  uint64_t flags = spinlock_irqsave(&g_futex_lock);
  futex_slot_t *slot = (futex_slot_t *)t->futex_park_slot;
  if (slot && park_dequeue_locked(t)) park_finish_locked(t, slot, 0);
  spinlock_irqrestore(&g_futex_lock, flags);
}

/* Tick du BSP : expire les attentes garées datées. */
void futex_park_expire(uint64_t now) {
  if (!__atomic_load_n(&g_park_timed, __ATOMIC_RELAXED)) return;
  uint64_t flags = spinlock_irqsave(&g_futex_lock);
  thread_t *t = g_park_timed;
  while (t) {
    thread_t *next = t->futex_park_next;
    futex_slot_t *slot = (futex_slot_t *)t->futex_park_slot;
    if (t->futex_park_deadline <= now && slot && park_dequeue_locked(t))
      park_finish_locked(t, slot, -ETIMEDOUT);
    t = next;
  }
  spinlock_irqrestore(&g_futex_lock, flags);
}

int futex_wake_private(uint32_t *address, int count) {
  if (((uint64_t)address & 3) || count < 0) return -EINVAL;
  if (!user_range_valid(address, sizeof(*address), false)) return -EFAULT;
  return futex_wake_private_ap(address, count);
}
