/* src/fs/file_lock.h - Verrous consultatifs POSIX (fcntl) et flock */
#ifndef FS_FILE_LOCK_H
#define FS_FILE_LOCK_H

#include <stdint.h>
#include "file.h"

struct thread;

/* Disposition ABI identique a struct flock de la libc (off_t 64 bits). */
typedef struct alos_flock {
    int16_t l_type;
    int16_t l_whence;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
} alos_flock_t;

int file_lock_is_command(int command);
/* F_GETLK/F_SETLK/F_SETLKW (argument = pointeur utilisateur) et
 * ALOS_F_FLOCK (argument = operation LOCK_*). */
int file_lock_fcntl(file_descriptor_t table[MAX_FD], int fd, int command,
                    uint64_t argument);
/* Fermeture d'un descripteur : libere les verrous fcntl de la table. */
void file_lock_on_close(file_descriptor_t table[MAX_FD],
                        open_file_description_t *description);
/* Derniere reference d'une description : libere ses verrous flock. */
void file_lock_on_release(open_file_description_t *description);
/* Thread detruit pendant une attente F_SETLKW/flock. */
void file_lock_thread_cleanup(struct thread *thread);

#endif
