#ifndef FUTEX_H
#define FUTEX_H
#include <stdint.h>
#include <stdbool.h>
struct thread;
struct interrupt_frame;
int futex_wait_private(uint32_t *address, uint32_t expected, uint32_t timeout_ms);
int futex_wake_private(uint32_t *address, int count);
int futex_wake_private_ap(uint32_t *address, int count);
/* need_bsp passe à true si un thread réveillé attend sur sa pile noyau. */
int futex_wake_private_ap_ex(uint32_t *address, int count, bool *need_bsp);

#define FUTEX_PARKED 0
#define FUTEX_PARK_AGAIN 1
#define FUTEX_PARK_SLOW 2
int futex_park_ap(struct thread *t, struct interrupt_frame *f,
                  void (*publish)(void *ctx), void *ctx);
void futex_park_cancel(struct thread *t);
void futex_park_expire(uint64_t now);
#endif
