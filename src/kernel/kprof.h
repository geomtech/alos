/* kprof : compteurs de profilage du noyau (inspirés de /proc/schedstat et
 * de perf stat). Toujours comptés (rdtsc + additions atomiques), journalisés
 * toutes les 5 s seulement avec l'option de ligne de commande `kprof`. */
#ifndef ALOS_KPROF_H
#define ALOS_KPROF_H

#include <stdint.h>
#include <stdbool.h>

struct interrupt_frame;

/* Emplacements : 0..KPROF_SYSCALLS-1 = appels système, puis exceptions. */
#define KPROF_SYSCALLS 352
#define KPROF_SLOTS (KPROF_SYSCALLS + 32)

static inline uint64_t kprof_rdtsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

/* Emplacement d'une entrée noyau depuis sa trame. */
uint32_t kprof_slot_of(const struct interrupt_frame *f);
/* Transfert AP -> BSP : attente (file + IPI) puis service sur le BSP. */
void kprof_handoff(uint32_t slot, uint64_t wait_cycles, uint64_t svc_cycles);
/* Appel système exécuté par syscall_dispatcher (BSP), blocage compris. */
void kprof_syscall(uint32_t slot, uint64_t cycles);
/* Tick du BSP : 0 = idle, 1 = Ring 3, 2 = noyau. */
void kprof_bsp_tick(int mode);
/* Échantillon Ring 3 au tick timer (RIP utilisateur), tout CPU. */
void kprof_sample_user(uint64_t rip);
/* Classe d'une faute de page servie (#PF), comme les compteurs de
 * /proc/vmstat (pgfault, pgmajfault...). */
enum kprof_fault_kind {
  KPROF_PF_AP_ANON,     /* anonyme privée, servie sur l'AP */
  KPROF_PF_AP_SHM,      /* vue MAP_SHARED d'un objet shm, servie sur l'AP */
  KPROF_PF_ANON,        /* anonyme privée, servie par le BSP */
  KPROF_PF_READAROUND,  /* fichier privé ou image, lecture groupée */
  KPROF_PF_FILE,        /* fichier privé, page par page */
  KPROF_PF_CACHE,       /* fichier MAP_SHARED (page cache) */
  KPROF_PF_SHM,         /* vue MAP_SHARED d'un objet shm, BSP */
  KPROF_PF_SHM_PRIVATE, /* copie privée d'un objet shm */
  KPROF_PF_COW,         /* écriture copy-on-write */
  KPROF_PF_RACE,        /* déjà installée par un autre CPU */
  KPROF_PF_BAD,         /* hors région ou droits insuffisants */
  KPROF_PF_KINDS
};
void kprof_fault(enum kprof_fault_kind kind);

/* Événements de l'ordonnanceur du BSP et attente des transferts. */
enum kprof_event {
  KPROF_EV_RESCHED,        /* IPI de reschedule reçue par le BSP */
  KPROF_EV_RESCHED_SWITCH, /* ... suivie d'un changement de thread */
  KPROF_EV_RESCHED_KERNEL, /* ... ignorée : BSP en noyau d'un autre thread */
  KPROF_EV_RESCHED_PREEMPT,/* ... ignorée : préemption désactivée */
  KPROF_EV_WAIT_50US,      /* transfert pris en charge en moins de 50 us */
  KPROF_EV_WAIT_500US,
  KPROF_EV_WAIT_2MS,
  KPROF_EV_WAIT_LONG,      /* 2 ms ou plus */
  KPROF_EVENTS
};
void kprof_event(enum kprof_event event);
void kprof_init(void);
bool kprof_enabled(void);

#endif
