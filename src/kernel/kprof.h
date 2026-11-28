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
void kprof_init(void);
bool kprof_enabled(void);

#endif
