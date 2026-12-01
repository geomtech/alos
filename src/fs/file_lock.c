/* src/fs/file_lock.c - Verrous consultatifs POSIX (fcntl) et flock
 *
 * Les verrous sont indexes par identite de vnode (montage + inode). Un verrou
 * fcntl appartient a la table de descripteurs du processus (stable a travers
 * exec, distincte apres fork) ; il est libere des que le processus ferme un
 * descripteur quelconque du meme inode, donc aussi a la sortie. Un verrou
 * flock appartient a la description ouverte et disparait avec elle.
 */
#include "file_lock.h"
#include "vfs.h"
#include "../kernel/process.h"
#include "../kernel/thread.h"
#include "../kernel/uaccess.h"
#include "../mm/kheap.h"
#include "../include/errno.h"

#define FILE_LOCK_MAX_RECORDS 4096
#define FILE_LOCK_MAX_WAITERS 64
#define FILE_LOCK_MAX_DEPTH 16
#define LOCK_EOF INT64_MAX

typedef struct lock_request {
  const void *fs;
  uint32_t inode;
  const void *owner;
  int64_t start, end; /* Bornes inclusives, end = LOCK_EOF : jusqu'a l'infini */
  int16_t type;
  uint8_t flock;
} lock_request_t;

typedef struct file_lock {
  struct file_lock *next;
  lock_request_t range;
  uint32_t pid;
} file_lock_t;

typedef struct lock_waiter {
  thread_t *thread;
  lock_request_t request;
} lock_waiter_t;

static spinlock_t locks_lock;
static file_lock_t *locks;
static unsigned lock_count;
static lock_waiter_t waiters[FILE_LOCK_MAX_WAITERS];
static wait_queue_t lock_waiters;

int file_lock_is_command(int command) {
  return command == F_GETLK || command == F_SETLK || command == F_SETLKW ||
         command == ALOS_F_FLOCK;
}

static void request_key(open_file_description_t *description,
                        lock_request_t *request) {
  vfs_node_t *node = description->vfs_node;
  request->fs = node->mount ? (const void *)node->mount : (const void *)node;
  request->inode = node->inode;
}

static bool same_file(const lock_request_t *a, const lock_request_t *b) {
  return a->fs == b->fs && a->inode == b->inode && a->flock == b->flock;
}

static bool conflicts(const file_lock_t *lock, const lock_request_t *request) {
  const lock_request_t *held = &lock->range;
  return same_file(held, request) && held->owner != request->owner &&
         held->start <= request->end && request->start <= held->end &&
         (held->type == F_WRLCK || request->type == F_WRLCK);
}

static file_lock_t *find_conflict(const lock_request_t *request) {
  for (file_lock_t *lock = locks; lock; lock = lock->next)
    if (conflicts(lock, request)) return lock;
  return NULL;
}

/* Le proprietaire `owner` attend-il, directement ou transitivement, un verrou
 * detenu par `target` ? Profondeur bornee pour rester sur une pile noyau. */
static bool owner_waits_for(const void *owner, const void *target, int depth) {
  if (depth > FILE_LOCK_MAX_DEPTH) return false;
  for (int i = 0; i < FILE_LOCK_MAX_WAITERS; ++i) {
    lock_waiter_t *waiter = &waiters[i];
    if (!waiter->thread || waiter->request.flock ||
        waiter->request.owner != owner) continue;
    for (file_lock_t *lock = locks; lock; lock = lock->next) {
      if (!conflicts(lock, &waiter->request)) continue;
      if (lock->range.owner == target ||
          owner_waits_for(lock->range.owner, target, depth + 1))
        return true;
    }
  }
  return false;
}

static bool would_deadlock(const lock_request_t *request) {
  for (file_lock_t *lock = locks; lock; lock = lock->next)
    if (conflicts(lock, request) &&
        owner_waits_for(lock->range.owner, request->owner, 0))
      return true;
  return false;
}

static void unlink_lock(file_lock_t **link, file_lock_t **freed) {
  file_lock_t *lock = *link;
  *link = lock->next;
  lock->next = *freed;
  *freed = lock;
  lock_count--;
}

static file_lock_t *take_spare(file_lock_t *spare[2]) {
  for (int i = 0; i < 2; ++i) {
    if (spare[i]) {
      file_lock_t *lock = spare[i];
      spare[i] = NULL;
      lock_count++;
      return lock;
    }
  }
  return NULL;
}

/* Remplace la plage du proprietaire par le type demande, avec decoupage et
 * fusion des plages adjacentes de meme type. Les verrous d'un proprietaire ne
 * se chevauchent jamais, donc au plus un decoupage et une insertion. */
static void apply_locked(const lock_request_t *request, uint32_t pid,
                         file_lock_t *spare[2], file_lock_t **freed) {
  int64_t start = request->start, end = request->end;
  file_lock_t **link = &locks;
  while (*link) {
    file_lock_t *lock = *link;
    lock_request_t *held = &lock->range;
    if (!same_file(held, request) || held->owner != request->owner) {
      link = &lock->next;
      continue;
    }
    bool overlap = held->start <= end && start <= held->end;
    bool adjacent = (held->end != LOCK_EOF && held->end + 1 == start) ||
                    (end != LOCK_EOF && end + 1 == held->start);
    if (held->type == request->type && (overlap || adjacent)) {
      if (held->start < start) start = held->start;
      if (held->end > end) end = held->end;
      unlink_lock(link, freed);
      continue;
    }
    if (!overlap) {
      link = &lock->next;
      continue;
    }
    if (held->start < start && held->end > end) {
      file_lock_t *tail = take_spare(spare);
      *tail = *lock;
      tail->range.start = end + 1;
      held->end = start - 1;
      lock->next = tail;
      link = &tail->next;
    } else if (held->start < start) {
      held->end = start - 1;
      link = &lock->next;
    } else if (held->end > end) {
      held->start = end + 1;
      link = &lock->next;
    } else {
      unlink_lock(link, freed);
    }
  }
  if (request->type != F_UNLCK) {
    file_lock_t *lock = take_spare(spare);
    lock->range = *request;
    lock->range.start = start;
    lock->range.end = end;
    lock->pid = pid;
    lock->next = locks;
    locks = lock;
  }
}

static bool request_ready(void *context) {
  uint64_t flags = spinlock_irqsave(&locks_lock);
  bool ready = find_conflict(context) == NULL;
  spinlock_irqrestore(&locks_lock, flags);
  return ready;
}

static void free_list(file_lock_t *list) {
  while (list) {
    file_lock_t *next = list->next;
    kfree(list);
    list = next;
  }
}

static uint32_t current_pid(void) {
  process_t *process = process_current();
  return process ? process->pid : 0;
}

static int set_lock(const lock_request_t *request, bool block) {
  file_lock_t *spare[2] = {kmalloc(sizeof(file_lock_t)),
                           kmalloc(sizeof(file_lock_t))};
  if (!spare[0] || !spare[1]) {
    kfree(spare[0]);
    kfree(spare[1]);
    return -ENOLCK;
  }
  uint32_t pid = current_pid();
  file_lock_t *freed = NULL;
  thread_t *self = thread_current();
  int slot = -1, result = -EINVAL;
  for (;;) {
    bool dropped = false;
    uint64_t flags = spinlock_irqsave(&locks_lock);
    if (slot >= 0) {
      waiters[slot].thread = NULL;
      slot = -1;
    }
    file_lock_t *conflict =
        request->type == F_UNLCK ? NULL : find_conflict(request);
    if (!conflict) {
      if (lock_count + 2 > FILE_LOCK_MAX_RECORDS) result = -ENOLCK;
      else {
        apply_locked(request, pid, spare, &freed);
        result = 0;
      }
      spinlock_irqrestore(&locks_lock, flags);
      break;
    }
    if (request->flock) {
      /* Comme Linux, une conversion flock bloquee abandonne d'abord le
       * verrou courant, ce qui evite l'interblocage de deux conversions. */
      for (file_lock_t **link = &locks; *link;) {
        if (same_file(&(*link)->range, request) &&
            (*link)->range.owner == request->owner) {
          unlink_lock(link, &freed);
          dropped = true;
        } else link = &(*link)->next;
      }
    }
    if (!block) result = -EAGAIN;
    else if (!request->flock && would_deadlock(request)) result = -EDEADLK;
    else {
      for (int i = 0; i < FILE_LOCK_MAX_WAITERS && slot < 0; ++i)
        if (!waiters[i].thread) slot = i;
      if (slot < 0) result = -ENOLCK;
      else {
        waiters[slot].thread = self;
        waiters[slot].request = *request;
      }
    }
    spinlock_irqrestore(&locks_lock, flags);
    if (dropped) wait_queue_wake_all(&lock_waiters);
    if (slot < 0) break;
    wait_queue_wait(&lock_waiters, request_ready, (void *)request);
    if (self->should_terminate) {
      flags = spinlock_irqsave(&locks_lock);
      waiters[slot].thread = NULL;
      spinlock_irqrestore(&locks_lock, flags);
      wait_queue_remove(&lock_waiters, self);
      result = -EINTR;
      break;
    }
  }
  kfree(spare[0]);
  kfree(spare[1]);
  free_list(freed);
  if (result == 0) wait_queue_wake_all(&lock_waiters);
  return result;
}

static void release_matching(const void *owner, const lock_request_t *key) {
  file_lock_t *freed = NULL;
  uint64_t flags = spinlock_irqsave(&locks_lock);
  for (file_lock_t **link = &locks; *link;) {
    lock_request_t *held = &(*link)->range;
    if (held->owner == owner && (!key || same_file(held, key)))
      unlink_lock(link, &freed);
    else link = &(*link)->next;
  }
  spinlock_irqrestore(&locks_lock, flags);
  if (freed) {
    free_list(freed);
    wait_queue_wake_all(&lock_waiters);
  }
}

void file_lock_on_close(file_descriptor_t table[MAX_FD],
                        open_file_description_t *description) {
  if (!table || !description || description->type != FILE_TYPE_FILE ||
      !description->vfs_node) return;
  lock_request_t key = {0};
  request_key(description, &key);
  release_matching(table, &key);
}

void file_lock_on_release(open_file_description_t *description) {
  if (description && description->type == FILE_TYPE_FILE)
    release_matching(description, NULL);
}

void file_lock_thread_cleanup(thread_t *thread) {
  uint64_t flags = spinlock_irqsave(&locks_lock);
  for (int i = 0; i < FILE_LOCK_MAX_WAITERS; ++i)
    if (waiters[i].thread == thread) waiters[i].thread = NULL;
  spinlock_irqrestore(&locks_lock, flags);
  wait_queue_remove(&lock_waiters, thread);
}

static int lock_range(open_file_description_t *description,
                      const alos_flock_t *lock, lock_request_t *request) {
  int64_t base;
  if (lock->l_whence == SEEK_SET) base = 0;
  else if (lock->l_whence == SEEK_CUR) base = description->position;
  else if (lock->l_whence == SEEK_END) {
    int error = file_description_size(description, &base);
    if (error) return error;
  } else return -EINVAL;
  if (lock->l_start > LOCK_EOF - base) return -EOVERFLOW;
  int64_t start = base + lock->l_start;
  int64_t end;
  if (lock->l_len > 0) {
    if (start < 0) return -EINVAL;
    if (lock->l_len - 1 > LOCK_EOF - start) return -EOVERFLOW;
    end = start + (lock->l_len - 1);
  } else if (lock->l_len == 0) {
    if (start < 0) return -EINVAL;
    end = LOCK_EOF;
  } else {
    if (lock->l_len == INT64_MIN || start < 0 || start + lock->l_len < 0)
      return -EINVAL;
    end = start - 1;
    start += lock->l_len;
  }
  request->start = start;
  request->end = end;
  return 0;
}

static int posix_lock(file_descriptor_t table[MAX_FD], int fd,
                      open_file_description_t *description, int command,
                      void *user) {
  alos_flock_t lock;
  if (copy_from_user(&lock, user, sizeof(lock))) return -EFAULT;
  if (lock.l_type != F_RDLCK && lock.l_type != F_WRLCK &&
      lock.l_type != F_UNLCK) return -EINVAL;
  if (command == F_GETLK && lock.l_type == F_UNLCK) return -EINVAL;
  uint32_t mode = __atomic_load_n(&description->flags, __ATOMIC_RELAXED) &
                  O_ACCMODE;
  if (command != F_GETLK &&
      ((lock.l_type == F_RDLCK && mode == O_WRONLY) ||
       (lock.l_type == F_WRLCK && mode == O_RDONLY))) return -EBADF;
  lock_request_t request = {0};
  request_key(description, &request);
  request.owner = table;
  request.type = lock.l_type;
  int error = lock_range(description, &lock, &request);
  if (error) return error;
  if (command == F_GETLK) {
    uint64_t flags = spinlock_irqsave(&locks_lock);
    file_lock_t *conflict = find_conflict(&request);
    if (conflict) {
      lock.l_type = conflict->range.type;
      lock.l_whence = SEEK_SET;
      lock.l_start = conflict->range.start;
      lock.l_len = conflict->range.end == LOCK_EOF
                       ? 0 : conflict->range.end - conflict->range.start + 1;
      lock.l_pid = (int32_t)conflict->pid;
    } else lock.l_type = F_UNLCK;
    spinlock_irqrestore(&locks_lock, flags);
    return copy_to_user(user, &lock, sizeof(lock)) ? -EFAULT : 0;
  }
  error = set_lock(&request, command == F_SETLKW);
  if (!error && request.type != F_UNLCK) {
    /* Un close concurrent a pu precede l'insertion : ne pas laisser de verrou
     * orphelin sans descripteur de ce processus. */
    open_file_description_t *current = file_table_acquire(table, fd);
    if (current != description) {
      file_lock_on_close(table, description);
      error = -EBADF;
    }
    file_description_release(current);
  }
  return error;
}

static int flock_lock(open_file_description_t *description, int operation) {
  bool nonblocking = (operation & LOCK_NB) != 0;
  lock_request_t request = {0};
  switch (operation & ~LOCK_NB) {
  case LOCK_SH: request.type = F_RDLCK; break;
  case LOCK_EX: request.type = F_WRLCK; break;
  case LOCK_UN: request.type = F_UNLCK; break;
  default: return -EINVAL;
  }
  request_key(description, &request);
  request.owner = description;
  request.flock = 1;
  request.start = 0;
  request.end = LOCK_EOF;
  return set_lock(&request, !nonblocking);
}

int file_lock_fcntl(file_descriptor_t table[MAX_FD], int fd, int command,
                    uint64_t argument) {
  if (!table) return -EBADF;
  open_file_description_t *description = file_table_acquire(table, fd);
  if (!description) return -EBADF;
  int result;
  if (description->type != FILE_TYPE_FILE || !description->vfs_node)
    result = -EINVAL;
  else if (command == ALOS_F_FLOCK)
    result = flock_lock(description, (int)argument);
  else
    result = posix_lock(table, fd, description, command,
                        (void *)(uintptr_t)argument);
  file_description_release(description);
  return result;
}
