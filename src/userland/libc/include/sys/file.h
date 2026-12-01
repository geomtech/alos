#ifndef _SYS_FILE_H
#define _SYS_FILE_H

/* LOCK_SH, LOCK_EX, LOCK_NB et LOCK_UN sont definis par l'ABI ALOS. */
#include <fcntl.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Verrou consultatif lie a la description ouverte, distinct des verrous
 * fcntl ; LOCK_NB echoue avec EWOULDBLOCK (EAGAIN). */
int flock(int fd, int operation);
#ifdef __cplusplus
}
#endif
#endif
