#ifndef ALOS_KERNEL_ENTROPY_H
#define ALOS_KERNEL_ENTROPY_H

#include <stddef.h>
#include <stdint.h>

int64_t entropy_getentropy(void *user_buffer, size_t length);
/* Chemin AP (IF=0) : faux si le BSP doit servir l'appel (non semé, resemis
 * dû, erreur, page absente). */
#include <stdbool.h>
bool entropy_try_ap(void *user_buffer, size_t length, int64_t *out_result);

#endif
