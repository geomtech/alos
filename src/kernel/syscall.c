/* src/kernel/syscall.c - System Calls Implementation */
#include "syscall.h"
#include "kprof.h"
#include "../arch/x86_64/idt.h"
#include "../arch/x86_64/io.h"
#include "../fs/file.h"
#include "../fs/file_lock.h"
#include "../fs/vfs.h"
#include "../include/string.h"
#include "../include/mman.h"
#include "../include/errno.h"
#include "../include/time.h"
#include "../include/memlayout.h"
#include "../arch/x86_64/cpu.h"
#include "futex.h"
#include "thread_lifecycle.h"
#include "../mm/kheap.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include "../mm/vm.h"
#include "../net/core/net.h"
#include "../net/l4/tcp.h"
#include "../net/l4/dns.h"
#include "../shell/shell.h"
#include "console.h"
#include "display.h"
#include "../drivers/gpu/gpu.h"
#include "../include/gpu_abi.h"
#include "../include/net_abi.h"
#include "../net/core/netdev.h"
#include "ipc.h"
#include "keyboard.h"
#include "input.h"
#include "klog.h"
#include "process.h"
#include "sync.h"
#include "shared_memory.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "system_identity.h"
#include "system_info.h"
#include "resource.h"
#include "path_ops.h"
#include "native_io.h"
#include "native_network_cleanup.h"
#include "native_socket.h"
#include "native_poll.h"
#include "native_epoll.h"
#include "posix_file.h"
#include "entropy.h"
#include "../arch/x86_64/smp.h"

/* Macro pour activer/désactiver les interruptions */
static inline void enable_interrupts(void) { __asm__ volatile("sti"); }
static inline void disable_interrupts(void) { __asm__ volatile("cli"); }

static file_descriptor_t *current_fd_table(void) {
  process_t *proc = process_current();
  return proc != NULL ? proc->fd_table : NULL;
}

static open_file_description_t *current_fd_get(int fd) {
  file_descriptor_t *table = current_fd_table();
  return table != NULL ? file_table_get(table, fd) : NULL;
}

static int copy_absolute_user_path(const char *path, char **storage,
                                  const char **resolved) {
  char *paths = kmalloc(2 * VFS_MAX_PATH);
  if (!paths) return -ENOMEM;
  int error = copy_string_from_user(paths, path, VFS_MAX_PATH);
  size_t length = error ? 0 : strlen(paths);
  if (!error && !length) error = -ENOENT;
  const char *absolute = paths;
  if (!error && paths[0] != '/') {
    process_t *process = process_current();
    if (!process) error = -ESRCH;
    else {
      size_t cwd_length = 0;
      while (cwd_length < sizeof(process->cwd) && process->cwd[cwd_length])
        ++cwd_length;
      if (cwd_length == sizeof(process->cwd) ||
          cwd_length + 1 + length >= VFS_MAX_PATH) error = -ENAMETOOLONG;
      else {
        char *prefixed = paths + VFS_MAX_PATH;
        memcpy(prefixed, process->cwd, cwd_length);
        prefixed[cwd_length] = '/';
        memcpy(prefixed + cwd_length + 1, paths, length + 1);
        absolute = prefixed;
      }
    }
  }
  if (error) { kfree(paths); return error; }
  *storage = paths;
  *resolved = absolute;
  return 0;
}

/* ========================================
 * Déclarations externes
 * ======================================== */

/* Handler ASM dans interrupts.s */
extern void syscall_handler_asm(void);

/* ========================================
 * Implémentation des Syscalls
 * ======================================== */

/**
 * SYS_EXIT (1) - Terminer le processus courant
 *
 * @param status  Code de sortie (dans EBX)
 */
static int sys_exit(int status) {
  KLOG_INFO("SYSCALL", "sys_exit called with status:");
  KLOG_INFO_HEX("SYSCALL", "  Exit code: ", (uint32_t)status);

  /* Terminer proprement le thread/processus courant */
  thread_t *current = thread_current();
  if (current && current->owner) {
    /* Sauvegarder le code de sortie dans le processus */
    current->owner->exit_status = status;
    KLOG_INFO("SYSCALL", "Terminating user process thread");
  }

  /* Terminer le thread via le scheduler */
  /* thread_exit() ne retourne jamais */
  thread_exit(status);

  /* Ne devrait jamais arriver */
  while (1) {
    asm volatile("hlt");
  }

  return 0; /* Jamais atteint */
}

/**
 * SYS_NANOSLEEP (162) - Dormir pendant un temps spécifié
 *
 * @param milliseconds  Temps de sommeil en millisecondes (simplifié)
 * @return 0 si succès, -1 si interrompu
 *
 * Note: Implémentation simplifiée - accepte des ms au lieu de struct timespec
 */
static int sys_nanosleep(uint64_t milliseconds) {
  if (milliseconds > UINT32_MAX) return -EINVAL;
  if (milliseconds) thread_sleep_ms((uint32_t)milliseconds);
  else thread_yield();
  return 0;
}

/**
 * SYS_GET_MICROSECONDS (163) - Obtenir le temps en microsecondes
 *
 * @return Temps en microsecondes depuis le démarrage
 */
static uint32_t sys_get_microseconds(void) {
  /* Utiliser le timer système pour obtenir le temps en microsecondes */
  /* Cette implémentation est simplifiée et dépend de l'architecture */
  /* Pour l'instant, retourner un temps basé sur le timer */
  /* Dans un vrai système, cela utiliserait le TSC ou un autre timer de haute résolution */
  
  /* Obtenir le temps depuis le démarrage en millisecondes */
  /* et convertir en microsecondes */
  /* Limiter à 32 bits pour éviter les débordements */
  uint32_t uptime_ms = (uint32_t)timer_get_uptime_ms();
  return uptime_ms * 1000;
}

/**
 * SYS_SLEEP_MICROS (164) - Dormir pendant un temps spécifié en microsecondes
 *
 * @param microseconds  Temps de sommeil en microsecondes
 * @return 0 si succès, -1 si interrompu
 */
static int sys_sleep_micros(uint32_t microseconds) {
  /* Convertir les microsecondes en millisecondes pour utiliser le timer */
  uint32_t milliseconds = microseconds / 1000;
  
  /* Si le temps est très court, juste céder le CPU */
  if (milliseconds == 0) {
    thread_t *current = thread_current();
    if (current) {
      current->needs_yield = true;
    }
    return 0;
  }
  
  /* Utiliser le timer pour dormir */
  /* Cette implémentation est simplifiée et dépend de l'architecture */
  /* Dans un vrai système, cela utiliserait un timer de haute résolution */
  timer_sleep_ms(milliseconds);
  
  return 0;
}

/**
 * SYS_WRITE (4) - Écrire une chaîne
 *
 * @param fd      File descriptor (ignoré pour l'instant, tout va à la console)
 * @param buf     Pointeur vers la chaîne (dans EBX)
 * @param count   Nombre de caractères (dans ECX), 0 = null-terminated
 */
static int64_t sys_write(int fd, const char *buffer, uint64_t count) {
  open_file_description_t *description = file_table_acquire(current_fd_table(), fd);
  if (!description) return -EBADF;
  if (description->type != FILE_TYPE_CONSOLE) {
    int64_t result = file_description_write_user(description, buffer, count);
    file_description_release(description);
    return result;
  }
  int64_t result = 0;
  if ((description->flags & O_ACCMODE) == O_RDONLY) result = -EBADF;
  else if (count > INT64_MAX) result = -EINVAL;
  else if (count && !user_range_valid(buffer, (size_t)count, false))
    result = -EFAULT;
  if (result || !count) {
    file_description_release(description);
    return result;
  }
  char *bounce = kmalloc(4096);
  if (!bounce) {
    file_description_release(description);
    return -ENOMEM;
  }
  if (count > INT32_MAX) count = INT32_MAX;
  uint64_t written = 0;
  bool draw_console = console_is_enabled();
  while (written < count) {
    size_t length = (size_t)(count - written);
    if (length > 4096) length = 4096;
    if (copy_from_user(bounce, buffer + written, length)) {
      result = -EFAULT;
      break;
    }
    for (size_t i = 0; i < length; ++i) {
      if (draw_console) console_putc(bounce[i]);
      while ((inb(0x3F8 + 5) & 0x20) == 0);
      outb(0x3F8, bounce[i]);
    }
    written += length;
  }
  kfree(bounce);
  file_description_release(description);
  return written ? (int64_t)written : result;
}

/* ========================================
 * Filesystem Syscalls & Path Resolution
 * ======================================== */

/* Répertoire courant global pour les processus/syscalls */
static char current_working_dir[VFS_MAX_PATH] = "/";

/**
 * Normalise et résout un chemin (relatif ou absolu) par rapport au répertoire courant (CWD).
 */
static int resolve_user_path(const char *in_path, char *out_path, size_t out_size) {
  if (in_path == NULL || out_path == NULL || out_size == 0) {
    return -1;
  }

  char temp[VFS_MAX_PATH];
  if (in_path[0] == '/') {
    strncpy(temp, in_path, sizeof(temp) - 1);
    temp[sizeof(temp) - 1] = '\0';
  } else {
    strncpy(temp, current_working_dir, sizeof(temp) - 1);
    temp[sizeof(temp) - 1] = '\0';
    size_t cwd_len = strlen(temp);
    if (cwd_len > 0 && temp[cwd_len - 1] != '/') {
      strncat(temp, "/", sizeof(temp) - strlen(temp) - 1);
    }
    strncat(temp, in_path, sizeof(temp) - strlen(temp) - 1);
  }

  /* Normaliser les composants . et .. */
  char *components[32];
  int depth = 0;
  char buf[VFS_MAX_PATH];
  strncpy(buf, temp, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';

  char *saveptr = NULL;
  char *token = strtok_r(buf, "/", &saveptr);
  while (token != NULL && depth < 32) {
    if (strcmp(token, ".") == 0) {
      /* Ignorer . */
    } else if (strcmp(token, "..") == 0) {
      if (depth > 0) {
        depth--;
      }
    } else if (strlen(token) > 0) {
      components[depth++] = token;
    }
    token = strtok_r(NULL, "/", &saveptr);
  }

  if (depth == 0) {
    if (out_size < 2) return -1;
    out_path[0] = '/';
    out_path[1] = '\0';
    return 0;
  }

  out_path[0] = '\0';
  for (int i = 0; i < depth; i++) {
    if (strlen(out_path) + 1 + strlen(components[i]) >= out_size) {
      return -1;
    }
    strcat(out_path, "/");
    strcat(out_path, components[i]);
  }

  return 0;
}

void syscall_set_cwd(const char *path) {
  if (!path) return;
  char resolved[VFS_MAX_PATH];
  if (resolve_user_path(path, resolved, sizeof(resolved)) == 0) {
    strncpy(current_working_dir, resolved, sizeof(current_working_dir) - 1);
    current_working_dir[sizeof(current_working_dir) - 1] = '\0';
  }
}

const char *syscall_get_cwd(void) {
  return current_working_dir;
}

/**
 * SYS_OPEN (5) - Ouvrir un fichier
 *
 * @param path   Chemin du fichier
 * @param flags  Flags d'ouverture (O_RDONLY, etc.)
 * @return File descriptor, ou -1 si erreur
 */
static int sys_open(const char *path, int flags, uint32_t mode) {
  char *storage;
  const char *resolved;
  int error = copy_absolute_user_path(path, &storage, &resolved);
  if (error) return error;
  int fd = file_table_open_mode(current_fd_table(), resolved, (uint32_t)flags, mode);
  kfree(storage);
  return fd;
}

/**
 * SYS_READ (3) - Lire depuis un fichier
 *
 * @param fd     File descriptor
 * @param buf    Buffer de destination
 * @param count  Nombre de bytes à lire
 * @return Nombre de bytes lus, ou -1 si erreur
 */
static int64_t sys_read(int fd, void *buffer, uint64_t count) {
  open_file_description_t *description = file_table_acquire(current_fd_table(), fd);
  if (!description) return -EBADF;
  int64_t result;
  if (description->type == FILE_TYPE_CONSOLE) {
    uint32_t flags = description->flags;
    /* Le clavier est global : ne pas garder une reference FD dans une attente
     * abandonnee par exit_group. Les droits ont ete lus avant le blocage. */
    file_description_release(description);
    if ((flags & O_ACCMODE) == O_WRONLY) result = -EBADF;
    else if (count > INT64_MAX) result = -EINVAL;
    else if (!count) result = 0;
    else if (!user_range_valid(buffer, (size_t)count, true)) result = -EFAULT;
    else {
      char value = keyboard_getchar();
      result = copy_to_user(buffer, &value, 1) ? -EFAULT : 1;
    }
    return result;
  }
  result = file_description_read_user(description, buffer, count);
  file_description_release(description);
  return result;
}

/**
 * SYS_GETPID (20) - Obtenir le PID du processus courant
 */
static int sys_getpid(void) {
  process_t *proc = process_current();
  if (proc != NULL) {
    return proc->pid;
  }
  return -1;
}

/**
 * SYS_KBHIT (100) - Lire un caractère du clavier (non-bloquant)
 *
 * @return Le caractère lu, ou 0 si aucun caractère disponible
 */
static int sys_kbhit(void) { return (int)keyboard_getchar_nonblock(); }

/* ========================================
 * Filesystem Syscalls
 * ======================================== */

/**
 * SYS_GETCWD (183) - Obtenir le répertoire courant
 *
 * @param buf   Buffer pour stocker le chemin
 * @param size  Taille du buffer
 * @return 0 si succès, -1 si erreur
 */
static int sys_getcwd(char *buf, uint64_t size) {
  process_t *proc = process_current();
  if (proc == NULL || buf == NULL || size == 0) {
    return -1;
  }

  uint32_t len = 0;
  while (proc->cwd[len] != '\0' && len < PROCESS_CWD_MAX) {
    len++;
  }

  if (len == PROCESS_CWD_MAX || len >= size) {
    return -1; /* Buffer trop petit */
  }

  for (uint32_t i = 0; i <= len; i++) {
    buf[i] = proc->cwd[i];
  }
  return 0;
}

/**
 * SYS_CHDIR (12) - Changer de répertoire courant
 *
 * @param path  Nouveau chemin (absolu ou relatif)
 * @return 0 si succès, -1 si erreur
 */
static int sys_chdir(const char *path) {
  process_t *proc = process_current();
  if (proc == NULL || path == NULL) {
    return -1;
  }

  char new_path[VFS_MAX_PATH];
  if (process_resolve_path(path, new_path, sizeof(new_path)) != 0) {
    return -1;
  }

  /* Vérifier que le répertoire existe */
  vfs_node_t *node = vfs_resolve_path(new_path);
  if (node == NULL) {
    return -1;
  }

  if (!(node->type & VFS_DIRECTORY)) {
    return -1; /* Ce n'est pas un répertoire */
  }

  /* Mettre à jour le cwd */
  uint32_t i = 0;
  while (new_path[i] != '\0' && i < PROCESS_CWD_MAX - 1) {
    proc->cwd[i] = new_path[i];
    i++;
  }
  proc->cwd[i] = '\0';
  strncpy(current_working_dir, proc->cwd, sizeof(current_working_dir) - 1);
  current_working_dir[sizeof(current_working_dir) - 1] = '\0';

  return 0;
}



/**
 * SYS_READDIR (89) - Lire une entrée de répertoire
 *
 * @param path   Chemin du répertoire
 * @param index  Index de l'entrée
 * @param entry  Structure de sortie userspace
 * @return 0 si succès, 1 si fin de répertoire, -1 si erreur
 */
static int sys_readdir(const char *path, uint32_t index,
                       userspace_dirent_t *entry) {
  if (path == NULL || entry == NULL) {
    return -1;
  }

  char resolved[VFS_MAX_PATH];
  if (process_resolve_path(path, resolved, sizeof(resolved)) != 0) {
    return -1;
  }

  vfs_node_t *dir = vfs_resolve_path(resolved);
  if (dir == NULL) {
    return -1;
  }

  if (!(dir->type & VFS_DIRECTORY)) {
    return -1;
  }

  vfs_dirent_t *dirent = vfs_readdir(dir, index);
  if (dirent == NULL) {
    return 1; /* Fin du répertoire */
  }

  /* Copier les infos */
  uint32_t i = 0;
  while (dirent->name[i] != '\0' && i < 255) {
    entry->name[i] = dirent->name[i];
    i++;
  }
  entry->name[i] = '\0';
  /* Obtenir le type et la taille du fichier */
  vfs_node_t *file_node = vfs_finddir(dir, dirent->name);
  if (file_node != NULL) {
    entry->type = file_node->type;
    entry->size = file_node->size;
  } else {
    entry->type = dirent->type;
    entry->size = 0;
  }

  return 0;
}

/**
 * SYS_MKDIR (39) - Créer un répertoire
 *
 * @param path  Chemin du répertoire à créer
 * @return 0 si succès, -1 si erreur
 */
static int sys_mkdir(const char *path) {
  if (path == NULL) {
    return -1;
  }

  char resolved[VFS_MAX_PATH];
  if (process_resolve_path(path, resolved, sizeof(resolved)) != 0) {
    return -1;
  }
  return vfs_mkdir(resolved);
}

/**
 * SYS_CREATE (85) - Créer un fichier
 *
 * @param path  Chemin du fichier à créer
 * @return 0 si succès, -1 si erreur
 */
static int sys_create(const char *path) {
  if (path == NULL) {
    return -1;
  }

  char resolved[VFS_MAX_PATH];
  if (process_resolve_path(path, resolved, sizeof(resolved)) != 0) {
    return -1;
  }

  return vfs_create(resolved);
}

/**
 * SYS_UNLINK (10) - Supprimer un fichier
 */
static int sys_unlink(const char *path) {
  if (path == NULL) {
    return -1;
  }

  char resolved[VFS_MAX_PATH];
  if (process_resolve_path(path, resolved, sizeof(resolved)) != 0) {
    return -1;
  }

  return vfs_unlink(resolved);
}

/**
 * SYS_RMDIR (40) - Supprimer un répertoire
 */
static int sys_rmdir(const char *path) {
  if (path == NULL) {
    return -1;
  }

  char resolved[VFS_MAX_PATH];
  if (process_resolve_path(path, resolved, sizeof(resolved)) != 0) {
    return -1;
  }

  return vfs_rmdir(resolved);
}

/**
 * SYS_PS_INFO (103) - Récupérer les informations sur les processus et threads
 */
extern int thread_get_all_info(void *out_table, int max_entries);
static int sys_ps_info(proc_info_t *table, int max_entries) {
  if (!table || max_entries <= 0) {
    return -1;
  }
  return thread_get_all_info(table, max_entries);
}

/**
 * SYS_PING (104) - Pinger une adresse IP ou un hostname
 */
#include "../net/l3/icmp.h"
extern int ping(const char *hostname);
extern int ping_continuous(const char *hostname);

static int parse_target_ip(const char *str, uint8_t *ip) {
  int octet = 0;
  int value = 0;
  while (*str) {
    if (*str >= '0' && *str <= '9') {
      value = value * 10 + (*str - '0');
      if (value > 255) return -1;
    } else if (*str == '.') {
      if (octet >= 3) return -1;
      ip[octet++] = (uint8_t)value;
      value = 0;
    } else {
      return -1;
    }
    str++;
  }
  if (octet != 3) return -1;
  ip[octet] = (uint8_t)value;
  return 0;
}

static int sys_ping(const char *target, int count) {
  if (!target) return -1;
  uint8_t ip[4];
  if (parse_target_ip(target, ip) == 0) {
    if (count == 1) {
      return ping_ip(ip);
    } else {
      return ping_ip_continuous(ip);
    }
  } else {
    if (count == 1) {
      return ping(target);
    } else {
      return ping_continuous(target);
    }
  }
}

/**
 * SYS_WGET (105) - Télécharger un fichier HTTP
 */
extern int http_download_file(const char *url, const char *dest_path);
static int sys_wget(const char *url, const char *dest_path) {
  if (!url || !dest_path) return -1;
  char resolved[VFS_MAX_PATH];
  if (process_resolve_path(dest_path, resolved, sizeof(resolved)) != 0) {
    return -1;
  }
  return http_download_file(url, resolved);
}

/**
 * SYS_HTTPD (107) - Contrôler le serveur HTTP
 */
#include "../net/l4/httpd.h"
static int sys_httpd(int cmd, int port) {
  if (cmd == 1) {
    /* start */
    if (port <= 0 || port > 65535) port = 80;
    if (httpd_is_running()) return 1; /* Déjà actif */
    return httpd_start((uint16_t)port);
  } else if (cmd == 2) {
    /* stop */
    if (!httpd_is_running()) return 0;
    httpd_stop();
    return 0;
  } else if (cmd == 3) {
    /* status: retourne le port si actif, 0 sinon */
    return httpd_is_running() ? (int)httpd_get_port() : 0;
  }
  return -1;
}

/**
 * SYS_CLEAR (101) - Effacer l'écran
 */
static int sys_clear(void) {
  console_clear(VGA_COLOR_BLACK);
  return 0;
}



/**
 * SYS_MEMINFO (102) - Obtenir les informations mémoire
 *
 * @param info  Structure de sortie
 * @return 0 si succès, -1 si erreur
 */
static int sys_meminfo(meminfo_t *info) {
  if (info == NULL) {
    return -1;
  }

  info->total_size = (uint32_t)kheap_get_total_size();
  info->free_size = (uint32_t)kheap_get_free_size();
  info->block_count = (uint32_t)kheap_get_block_count();
  info->free_block_count = (uint32_t)kheap_get_free_block_count();

  return 0;
}

/* Helper externe depuis kernel.c */
extern struct limine_framebuffer *kernel_get_primary_framebuffer(void);

/* SYS_NET_IFACE_INFO (330) : decrit l'interface d'index `index` (base 0). */
static uint32_t netif_to_net_order(uint32_t host) {
  return ((host & 0xffu) << 24) | ((host & 0xff00u) << 8) |
         ((host >> 8) & 0xff00u) | (host >> 24);
}

static int sys_net_iface_info(uint64_t index, alos_netif_info_t *user_info) {
  if (!user_info || !user_range_valid(user_info, sizeof(*user_info), true))
    return -EFAULT;
  NetInterface *netif = netif_get_default();
  for (uint64_t i = 0; netif && i < index; i++) netif = netif->next;
  if (!netif) return -ENOENT;
  alos_netif_info_t info;
  memset(&info, 0, sizeof(info));
  memcpy(info.name, netif->name, sizeof(info.name) - 1);
  memcpy(info.mac, netif->mac_addr, sizeof(info.mac));
  info.mtu = 1500;
  info.index = (uint32_t)index + 1;
  if (netif->flags & NETIF_FLAG_UP) info.flags |= ALOS_NETIF_UP;
  if (netif->flags & NETIF_FLAG_RUNNING) info.flags |= ALOS_NETIF_RUNNING;
  if (netif->flags & NETIF_FLAG_DHCP) info.flags |= ALOS_NETIF_DHCP;
  info.flags |= ALOS_NETIF_BROADCAST;
  info.ipv4 = netif_to_net_order(netif->ip_addr);
  info.netmask = netif_to_net_order(netif->netmask);
  info.gateway = netif_to_net_order(netif->gateway);
  info.dns = netif_to_net_order(netif->dns_server);
  return copy_to_user(user_info, &info, sizeof(info)) ? -EFAULT : 0;
}

/* SYS_GPU_MAP (320) : mappe la surface scanout du GPU actif dans le display owner. */
static int sys_gpu_map(alos_gpu_info_t *user_info) {
  process_t *proc = process_current();
  if (!user_info || !proc || !proc->pml4 || !display_is_owner(proc->pid) ||
      !user_range_valid(user_info, sizeof(*user_info), true)) return -EPERM;
  gpu_device_t *gpu = gpu_get_active();
  if (!gpu) return -ENODEV;
  uint64_t size = (uint64_t)gpu->surface.pitch * gpu->surface.height;
  uint64_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
  page_directory_t *dir = (page_directory_t *)proc->pml4;
  for (uint64_t i = 0; i < pages; i++) {
    uint64_t phys = gpu->surface.phys + i * PAGE_SIZE;
    if (vmm_map_page_in_dir(dir, phys, USER_GPU_BASE + i * PAGE_SIZE,
                            PAGE_USER | PAGE_RW | PAGE_PRESENT | PAGE_NX) != 0)
      return -ENOMEM;
  }
  alos_gpu_info_t info = {.addr = USER_GPU_BASE, .size = size,
      .width = gpu->surface.width, .height = gpu->surface.height,
      .pitch = gpu->surface.pitch, .format = gpu->surface.format};
  return copy_to_user(user_info, &info, sizeof(info)) ? -EFAULT : 0;
}

/* SYS_GPU_FLUSH (321) : x, y, largeur, hauteur. */
static int sys_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  process_t *proc = process_current();
  if (!proc || !display_is_owner(proc->pid)) return -EPERM;
  return gpu_flush(x, y, w, h);
}

/* SYS_GPU_QUERY (322) : capacites du pilote actif, independant du pilote. */
static long sys_sched_cpu(uint64_t op, uint64_t arg) {
  thread_t *t = thread_current();
  switch (op) {
  case 0:
    return smp_sched_cpu_count();
  case 1:
    return smp_cpu_detected_count();
  case 2:
    return t ? t->smp_entry_cpu : 0;
  case 3: {
    uint32_t mask = (uint32_t)arg;
    if (t == NULL || arg > 0xFFFFFFFFULL || (mask & smp_sched_cpu_mask()) == 0)
      return -EINVAL;
    t->cpu_affinity = mask;
    return 0;
  }
  case 4:
    return t ? (long)(t->cpu_affinity & smp_sched_cpu_mask()) : -EINVAL;
  case 5:
  case 6:
  case 7:
  case 8:
  case 9:
  case 10:
    return arg < SMP_MAX_CPUS ? (long)smp_cpu_stat((uint32_t)arg, (int)(op - 5))
                              : -EINVAL;
  default:
    return -EINVAL;
  }
}

static int sys_gpu_query(alos_gpu_caps_t *user_caps) {
  alos_gpu_caps_t caps;
  if (!user_caps || !user_range_valid(user_caps, sizeof(*user_caps), true))
    return -EFAULT;
  int error = gpu_query(&caps);
  if (error) return error;
  return copy_to_user(user_caps, &caps, sizeof(caps)) ? -EFAULT : 0;
}

/**
 * SYS_GET_FRAMEBUFFER (110) - Obtenir les infos et mapper le framebuffer
 *
 * @param info  Pointeur vers la structure framebuffer_info_t
 * @return 0 si succès, -1 si erreur
 */
static int sys_get_framebuffer(framebuffer_info_t *user_info) {
  process_t *proc = process_current();
  if (user_info == NULL || proc == NULL || !display_is_owner(proc->pid) ||
      !user_range_valid(user_info, sizeof(*user_info), true)) {
    return -1;
  }

  struct limine_framebuffer *fb = kernel_get_primary_framebuffer();
  if (!fb) {
    return -1;
  }

  uint64_t size = (uint64_t)fb->pitch * fb->height;

  /*
   * Ne pas supposer que l'adresse framebuffer fournie par Limine est un simple
   * alias HHDM. Lire le mapping kernel réellement installé par le bootloader.
   */
  vmm_mapping_info_t fb_mapping;
  if (vmm_query_mapping(vmm_get_kernel_directory(), (uint64_t)fb->address,
                        &fb_mapping) != 0) {
    KLOG_ERROR("SYSCALL", "Unable to resolve Limine framebuffer mapping");
    return -1;
  }

  uint64_t kernel_fb_addr = (uint64_t)fb->address;
  uint64_t kernel_fb_page = PAGE_ALIGN_DOWN(kernel_fb_addr);
  uint64_t page_offset = kernel_fb_addr - kernel_fb_page;
  uint64_t pages = (page_offset + size + PAGE_SIZE - 1) / PAGE_SIZE;

  /* Adresse virtuelle cible pour le framebuffer en userland. */
  uint64_t vaddr_base = USER_FRAMEBUFFER_BASE;

  uint8_t base_pat_index = vmm_mapping_pat_index(&fb_mapping);

  KLOG_INFO_HEX64("SYSCALL", "Framebuffer Limine virt: ", kernel_fb_addr);
  KLOG_INFO_HEX64("SYSCALL", "Framebuffer phys: ",
                  fb_mapping.physical_address);
  KLOG_INFO_HEX64("SYSCALL", "Framebuffer mapping entry: ",
                  fb_mapping.raw_entry);
  KLOG_INFO_DEC("SYSCALL", "Framebuffer kernel page size (KiB): ",
                (uint32_t)(fb_mapping.page_size / 1024));
  KLOG_INFO_DEC("SYSCALL", "Framebuffer PAT index: ",
                (uint32_t)base_pat_index);
  if (base_pat_index == 5) {
    KLOG_INFO("SYSCALL", "Framebuffer cache mode: Write-Combining (PAT[5])");
  } else {
    KLOG_WARN("SYSCALL",
              "Framebuffer is not PAT[5]; mirroring bootloader cache mode");
  }
  KLOG_INFO_DEC("SYSCALL", "Framebuffer user pages: ", (uint32_t)pages);

  /* Get the current process's page directory */
  if (!proc || !proc->pml4) {
    KLOG_ERROR("SYSCALL", "sys_get_framebuffer: no process or pml4");
    return -1;
  }

  /* proc->pml4 is actually a page_directory_t* cast to uint64_t* */
  page_directory_t *user_dir = (page_directory_t *)proc->pml4;
  page_directory_t *kernel_dir = vmm_get_kernel_directory();

  /*
   * Mirror the bootloader's cache type page by page.
   * Limine maps framebuffer regions with a framebuffer-safe memory type
   * (PAT[5]/WC on x86-64 when PAT is available). Reusing the exact PAT index
   * avoids conflicting cache aliases for the same physical VRAM.
   */
  for (uint64_t i = 0; i < pages; i++) {
    uint64_t offset = i * PAGE_SIZE;
    vmm_mapping_info_t page_mapping;

    if (vmm_query_mapping(kernel_dir, kernel_fb_page + offset,
                          &page_mapping) != 0) {
      KLOG_ERROR("SYSCALL",
                 "Framebuffer page missing from Limine kernel mapping");
      return -1;
    }

    uint64_t phys_page = PAGE_ALIGN_DOWN(page_mapping.physical_address);
    uint8_t pat_index = vmm_mapping_pat_index(&page_mapping);
    uint64_t cache_flags = vmm_pat_index_to_4k_flags(pat_index);

    if (pat_index != base_pat_index) {
      KLOG_WARN("SYSCALL",
                "Framebuffer PAT index changes across pages; mirroring it");
    }

    if (vmm_map_page_in_dir(user_dir, phys_page, vaddr_base + offset,
                            PAGE_USER | PAGE_RW | PAGE_PRESENT |
                                cache_flags) != 0) {
      KLOG_ERROR("SYSCALL", "Failed to map framebuffer page into userland");
      return -1;
    }
  }

  /* Remplir la structure */
  framebuffer_info_t info;
  info.addr = vaddr_base + page_offset;
  info.width = (uint32_t)fb->width;
  info.height = (uint32_t)fb->height;
  info.pitch = (uint32_t)fb->pitch;
  info.bpp = (uint16_t)fb->bpp;
  info.red_mask_size = fb->red_mask_size;
  info.red_mask_shift = fb->red_mask_shift;
  info.green_mask_size = fb->green_mask_size;
  info.green_mask_shift = fb->green_mask_shift;
  info.blue_mask_size = fb->blue_mask_size;
  info.blue_mask_shift = fb->blue_mask_shift;

  if (copy_to_user(user_info, &info, sizeof(info)) != 0) {
    return -1;
  }

  /* Marquer le processus comme utilisant le framebuffer et désactiver la console texte */
  proc->uses_framebuffer = true;
  console_set_enabled(false);
  input_clear_events();

  return 0;
}

/**
 * SYS_GET_EVENT (111) - Obtenir un événement d'entrée
 * @return 1 si événement trouvé, 0 sinon
 */
static int sys_get_event(input_event_t *user_event) {
  process_t *proc = process_current();
  if (user_event == NULL || proc == NULL || !display_is_owner(proc->pid))
    return -1;
  input_event_t event;
  int result = input_pop_event(&event);
  if (result == 1 && copy_to_user(user_event, &event, sizeof(event)) != 0) {
    return -1;
  }
  return result;
}

/**
 * SYS_WAIT_EVENT (112) - Attend un événement sans polling.
 * timeout_ms == 0 signifie attente infinie.
 */
static int sys_wait_event(input_event_t *user_event, uint32_t timeout_ms) {
  process_t *proc = process_current();
  if (user_event == NULL || proc == NULL || !display_is_owner(proc->pid))
    return -1;
  input_event_t event;
  int result = input_wait_event(&event, timeout_ms);
  if (result == 1 && copy_to_user(user_event, &event, sizeof(event)) != 0) {
    return -1;
  }
  return result;
}

static int install_resource(file_type_t type, void *resource) {
  open_file_description_t *description =
      file_description_create(type, O_RDWR, resource);
  if (description == NULL) {
    return -1;
  }
  uint32_t descriptor_flags =
      type == FILE_TYPE_IPC || type == FILE_TYPE_SHM ? FD_CLOEXEC : 0;
  int fd = file_table_install_flags(current_fd_table(), description, descriptor_flags);
  if (fd < 0) {
    file_description_release(description);
  }
  return fd;
}

static int sys_ipc_listen(const char *user_name) {
  char name[IPC_NAME_MAX + 1];
  if (copy_string_from_user(name, user_name, sizeof(name)) != 0) {
    return -1;
  }
  ipc_endpoint_t *endpoint = ipc_listen(name);
  return endpoint != NULL ? install_resource(FILE_TYPE_IPC, endpoint) : -1;
}

static int sys_ipc_connect(const char *user_name) {
  char name[IPC_NAME_MAX + 1];
  if (copy_string_from_user(name, user_name, sizeof(name)) != 0) {
    return -1;
  }
  ipc_endpoint_t *endpoint = ipc_connect(name);
  return endpoint != NULL ? install_resource(FILE_TYPE_IPC, endpoint) : -1;
}

static int sys_ipc_accept(int fd, uint32_t timeout_ms) {
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_IPC) {
    return -1;
  }
  ipc_endpoint_t *endpoint =
      ipc_accept(description->ipc_endpoint, timeout_ms);
  return endpoint != NULL ? install_resource(FILE_TYPE_IPC, endpoint) : -1;
}

static int sys_ipc_send(int fd, const ipc_user_message_t *user_message) {
  open_file_description_t *description = current_fd_get(fd);
  ipc_user_message_t message;
  if (description == NULL || description->type != FILE_TYPE_IPC ||
      copy_from_user(&message, user_message, sizeof(message)) != 0 ||
      message.length == 0 || message.length > IPC_MAX_PAYLOAD) {
    return -1;
  }

  shm_object_t *attachment = NULL;
  if (message.attachment_fd >= 0) {
    open_file_description_t *attached =
        current_fd_get(message.attachment_fd);
    if (attached == NULL || attached->type != FILE_TYPE_SHM) {
      return -1;
    }
    if ((attached->flags & O_ACCMODE) == O_RDONLY) return -ENOTSUP;
    attachment = attached->shm_object;
  }
  return ipc_send(description->ipc_endpoint, message.data, message.length,
                  attachment);
}

static int sys_ipc_recv(int fd, ipc_user_message_t *user_message,
                        uint32_t timeout_ms) {
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_IPC ||
      !user_range_valid(user_message, sizeof(*user_message), true)) {
    return -1;
  }

  ipc_user_message_t message;
  memset(&message, 0, sizeof(message));
  message.attachment_fd = -1;
  shm_object_t *attachment = NULL;
  int result = ipc_receive(description->ipc_endpoint, message.data,
                           sizeof(message.data), &message.length, &attachment,
                           timeout_ms);
  if (result != 1) {
    return result;
  }

  message.connection_id = ipc_endpoint_id(description->ipc_endpoint);
  if (attachment != NULL) {
    message.attachment_fd = install_resource(FILE_TYPE_SHM, attachment);
    if (message.attachment_fd < 0) {
      shm_release(attachment);
      return -1;
    }
  }
  if (copy_to_user(user_message, &message, sizeof(message)) != 0) {
    if (message.attachment_fd >= 0) {
      file_table_close(current_fd_table(), message.attachment_fd);
    }
    return -1;
  }
  return 1;
}

static int sys_shm_create(uint64_t size) {
  shm_object_t *object = shm_create((size_t)size);
  return object != NULL ? install_resource(FILE_TYPE_SHM, object) : -1;
}

static void *sys_shm_map(int fd) {
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SHM) {
    return (void *)-1;
  }
  if ((description->flags & O_ACCMODE) == O_RDONLY) return (void *)-ENOTSUP;
  return shm_map_process(process_current(), description->shm_object);
}

static int sys_shm_unmap(void *address) {
  return shm_unmap_process(process_current(), address);
}

static int sys_shm_size(int fd) {
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SHM) {
    return -1;
  }
  size_t size = shm_size(description->shm_object);
  return size <= 0x7FFFFFFFU ? (int)size : -1;
}

/* ========================================
 * Socket Syscalls
 * ======================================== */

/**
 * SYS_SOCKET (41) - Créer un socket
 *
 * @param domain    Famille d'adresses (AF_INET)
 * @param type      Type de socket (SOCK_STREAM pour TCP)
 * @param protocol  Protocole (IPPROTO_TCP ou 0)
 * @return File descriptor du socket, ou -1 si erreur
 */
static int sys_socket(int domain, int type, int protocol) {
  (void)protocol;

  KLOG_INFO("SYSCALL", "sys_socket called");
  KLOG_INFO_HEX("SYSCALL", "  domain: ", domain);
  KLOG_INFO_HEX("SYSCALL", "  type: ", type);

  /* Vérifier les paramètres */
  if (domain != AF_INET) {
    KLOG_ERROR_DEC("SYSCALL", "sys_socket: unsupported domain ", domain);
    return -1;
  }

  if (type != SOCK_STREAM) {
    KLOG_ERROR_DEC("SYSCALL", "sys_socket: unsupported type ", type);
    return -1;
  }

  /* Créer le socket TCP kernel (protected) */
  net_lock();
  tcp_socket_t *sock = tcp_socket_create();
  net_unlock();

  if (sock == NULL) {
    KLOG_ERROR("SYSCALL", "sys_socket: failed to create TCP socket");
    return -1;
  }

  open_file_description_t *description =
      file_description_create(FILE_TYPE_SOCKET, O_RDWR, sock);
  if (description == NULL) {
    tcp_close(sock);
    return -1;
  }

  file_descriptor_t *table = current_fd_table();
  int fd = table != NULL ? file_table_install(table, description) : -1;
  if (fd < 0) {
    file_description_release(description);
    KLOG_ERROR("SYSCALL", "sys_socket: no free file descriptors");
    return -1;
  }

  KLOG_DEBUG_DEC("SYSCALL", "sys_socket: created fd ", fd);

  return fd;
}

/**
 * SYS_BIND (49) - Lier un socket à une adresse
 *
 * @param fd    File descriptor du socket
 * @param addr  Pointeur vers sockaddr_in
 * @param len   Taille de la structure (ignoré)
 * @return 0 si succès, -1 si erreur
 */
static int sys_bind(int fd, sockaddr_in_t *addr, int len) {
  (void)len;

  KLOG_INFO("SYSCALL", "sys_bind called");
  KLOG_INFO_HEX("SYSCALL", "  fd: ", fd);
  KLOG_INFO_HEX("SYSCALL", "  addr: ", (uint32_t)addr);

  /* Vérifier le FD */
  if (fd < 0 || fd >= MAX_FD) {
    KLOG_ERROR_DEC("SYSCALL", "sys_bind: invalid fd ", fd);
    return -1;
  }

  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SOCKET) {
    KLOG_ERROR("SYSCALL", "sys_bind: not a socket");
    return -1;
  }

  tcp_socket_t *sock = description->socket;
  if (sock == NULL) {
    KLOG_ERROR("SYSCALL", "sys_bind: socket is NULL");
    return -1;
  }

  /* Vérifier que addr est valide */
  if (addr == NULL) {
    KLOG_ERROR("SYSCALL", "sys_bind: addr is NULL");
    return -1;
  }

  /* Extraire le port (attention: network byte order) */
  uint16_t port = ntohs(addr->sin_port);

  KLOG_DEBUG_DEC("SYSCALL", "sys_bind: binding to port ", port);

  net_lock();
  int result = tcp_bind(sock, port);
  net_unlock();

  return result;
}

/**
 * SYS_LISTEN (50) - Mettre un socket en écoute
 *
 * @param fd       File descriptor du socket
 * @param backlog  Taille de la queue (ignoré pour V1)
 * @return 0 si succès, -1 si erreur
 */
static int sys_listen(int fd, int backlog) {
  (void)backlog;

  KLOG_INFO("SYSCALL", "sys_listen called");
  KLOG_INFO_HEX("SYSCALL", "  fd: ", fd);

  /* Vérifier le FD */
  if (fd < 0 || fd >= MAX_FD) {
    return -1;
  }

  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SOCKET) {
    KLOG_ERROR("SYSCALL", "sys_listen: not a socket");
    return -1;
  }

  tcp_socket_t *sock = description->socket;
  if (sock == NULL) {
    return -1;
  }

  /* Vérifier que le socket est bindé */
  if (sock->local_port == 0) {
    KLOG_ERROR("SYSCALL", "sys_listen: socket not bound");
    return -1;
  }

  /* Passer en mode LISTEN (protected) */
  net_lock();
  sock->state = TCP_STATE_LISTEN;
  net_unlock();

  KLOG_DEBUG_DEC("SYSCALL", "sys_listen: listening on port ", sock->local_port);

  KLOG_INFO("SYSCALL", "sys_listen returning 0");
  return 0;
}

/**
 * SYS_ACCEPT (43) - Accepter une connexion entrante (non-bloquant avec timeout)
 *
 * Modèle MULTI-SOCKET: le socket serveur reste TOUJOURS en LISTEN.
 * Les sockets clients sont créés automatiquement par tcp_handle_packet
 * quand un SYN arrive. Cette fonction trouve juste le socket client prêt.
 *
 * Polling non-bloquant avec timeout de 10 secondes (100 tentatives × 100ms).
 * Interruptible par CTRL+C ou CTRL+D.
 *
 * @param fd    File descriptor du socket en écoute
 * @param addr  Pointeur vers sockaddr_in pour l'adresse du client (peut être
 * NULL)
 * @param len   Pointeur vers la taille (ignoré)
 * @return NOUVEAU FD pour le socket client, ou -1 si
 * erreur/timeout/interruption
 */
/* Prédicat pour wait_queue: vérifie si un client est prêt */
static bool accept_client_ready(void *context) {
  tcp_socket_t *listen_sock = (tcp_socket_t *)context;
  return tcp_find_ready_client(listen_sock->local_port) != NULL;
}

static int sys_accept(int fd, sockaddr_in_t *addr, int *len) {
  (void)len;

  /* Vérifier le FD du socket serveur */
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SOCKET) {
    return -1;
  }

  tcp_socket_t *listen_sock = description->socket;
  if (listen_sock == NULL || listen_sock->state != TCP_STATE_LISTEN) {
    return -1;
  }

  /* Chercher un client prêt SANS bloquer */
  tcp_socket_t *client_sock = tcp_find_ready_client(listen_sock->local_port);

  if (client_sock == NULL) {
    /* Pas de connexion prête - attendre avec wait_queue (IRQ-safe) */
    KLOG_DEBUG("SYSCALL", "sys_accept: no client ready, waiting...");

    /* Attendre avec timeout de 10 secondes */
    bool got_client =
        wait_queue_wait_timeout(&listen_sock->accept_waitqueue,
                                accept_client_ready, listen_sock, 10000);
    if (!got_client) {
      KLOG_DEBUG("SYSCALL", "sys_accept: timeout waiting for connection");
      return -1;
    }

    /* Re-chercher le client après le réveil */
    client_sock = tcp_find_ready_client(listen_sock->local_port);
    if (client_sock == NULL) {
      KLOG_DEBUG("SYSCALL", "sys_accept: spurious wakeup, no client");
      return -1;
    }
  }

  open_file_description_t *client_description =
      file_description_create(FILE_TYPE_SOCKET, O_RDWR, client_sock);
  if (client_description == NULL) {
    KLOG_ERROR("SYSCALL", "sys_accept: no free fd");
    net_lock();
    tcp_close(client_sock);
    net_unlock();
    return -1;
  }

  file_descriptor_t *table = current_fd_table();
  int client_fd =
      table != NULL ? file_table_install(table, client_description) : -1;
  if (client_fd < 0) {
    file_description_release(client_description);
    KLOG_ERROR("SYSCALL", "sys_accept: no free fd");
    return -1;
  }

  /* Remplir l'adresse du client si demandé */
  if (addr != NULL) {
    addr->sin_family = AF_INET;
    addr->sin_port = htons(client_sock->remote_port);
    addr->sin_addr = ((uint32_t)client_sock->remote_ip[0]) |
                     ((uint32_t)client_sock->remote_ip[1] << 8) |
                     ((uint32_t)client_sock->remote_ip[2] << 16) |
                     ((uint32_t)client_sock->remote_ip[3] << 24);
  }

  KLOG_DEBUG_DEC("SYSCALL", "sys_accept: new client fd ", client_fd);

  /* Retourner le NOUVEAU FD client (pas le FD serveur!) */
  return client_fd;
}

/**
 * SYS_RECV (45) - Recevoir des données depuis un socket
 * Utilise le FD pour trouver le socket (modèle multi-socket).
 */
static int sys_recv(int fd, uint8_t *buf, int len, int flags) {
  (void)flags;

  /* Vérifier le FD */
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SOCKET) {
    return -1;
  }

  tcp_socket_t *sock = description->socket;
  if (sock == NULL || sock->state != TCP_STATE_ESTABLISHED) {
    return 0;
  }

  /* Attente des données avec sleep pour permettre aux IRQ de s'exécuter.
   * On ne prend PAS le lock pendant l'attente pour éviter les deadlocks
   * avec l'IRQ réseau qui traite les paquets entrants.
   */
  while (tcp_available(sock) == 0) {
    if (sock->state != TCP_STATE_ESTABLISHED) {
      return 0;
    }
    /* Attendre les données (IRQ-safe wait queue) */
    wait_queue_wait(&sock->recv_waitqueue, NULL, NULL);
  }

  /* Prendre le lock seulement pour la lecture des données */
  net_lock();
  int n = tcp_recv(sock, buf, len);
  net_unlock();

  return n;
}

/**
 * SYS_SEND (44) - Envoyer des données via un socket
 * Utilise le FD pour trouver le socket (modèle multi-socket).
 */
static int sys_send(int fd, const uint8_t *buf, int len, int flags) {
  (void)flags;

  /* Vérifier le FD */
  open_file_description_t *description = current_fd_get(fd);
  if (description == NULL || description->type != FILE_TYPE_SOCKET) {
    return -1;
  }

  tcp_socket_t *sock = description->socket;
  if (sock == NULL) {
    return -1;
  }

  return tcp_send(sock, buf, len);
}

/**
 * SYS_CLOSE (6) - Fermer un file descriptor
 *
 * @param fd  File descriptor à fermer
 * @return 0 si succès, -1 si erreur
 */
static int sys_close(int fd) {
  return file_table_close(current_fd_table(), fd);
}

static int sys_resolve_ipv4(const char *user_hostname, uint8_t *user_address) {
  if (!user_hostname || !user_range_valid(user_address, 4, true))
    return -EFAULT;

  char hostname[DNS_MAX_NAME_LEN + 1];
  int result = copy_string_from_user(hostname, user_hostname, sizeof(hostname));
  if (result) return result;

  uint8_t address[4];
  result = dns_resolve_ipv4(hostname, address, 5000);
  if (result) return result;
  return copy_to_user(user_address, address, sizeof(address)) ? -EFAULT : 0;
}

static int64_t sys_lseek(int fd, int64_t offset, int whence) {
  open_file_description_t *description = file_table_acquire(current_fd_table(), fd);
  if (!description) return -EBADF;
  int64_t result = file_description_seek(description, offset, whence);
  file_description_release(description);
  return result;
}

static int sys_metadata_stat(const char *path, struct stat *output, int flags) {
  if (flags & ~ALOS_STAT_NOFOLLOW) return -EINVAL;
  if (!user_range_valid(output, sizeof(*output), true)) return -EFAULT;
  char *storage;
  const char *resolved;
  int error = copy_absolute_user_path(path, &storage, &resolved);
  if (error) return error;
  struct stat metadata;
  error = vfs_stat_path(resolved, &metadata, flags);
  if (!error && copy_to_user(output, &metadata, sizeof(metadata))) error = -EFAULT;
  kfree(storage);
  return error;
}

static int sys_statvfs(const char *path, struct statvfs *output) {
  if (!user_range_valid(output, sizeof(*output), true)) return -EFAULT;
  char *storage;
  const char *resolved;
  int result = copy_absolute_user_path(path, &storage, &resolved);
  if (result) return result;
  native_network_resources_t held = {.allocation1 = storage};
  native_network_resources_register(&held);
  struct statvfs information;
  result = file_statvfs_path(resolved, &information);
  if (!result && copy_to_user(output, &information, sizeof(information)))
    result = -EFAULT;
  native_network_resources_unregister(&held);
  kfree(storage);
  return result;
}

static int sys_futimes(int fd, const void *user_times) {
  open_file_description_t *description = file_table_acquire(current_fd_table(), fd);
  if (!description) return -EBADF;
  uint64_t now = timer_get_realtime_ms() / 1000;
  int result = now > UINT32_MAX ? -EOVERFLOW : 0;
  uint32_t atime = (uint32_t)now, mtime = atime;
  if (!result && user_times) {
    int64_t times[2][2];
    if (copy_from_user(times, user_times, sizeof(times))) result = -EFAULT;
    else {
      for (unsigned i = 0; i < 2; ++i) {
        if (times[i][1] < 0 || times[i][1] >= 1000000) result = -EINVAL;
        else if (times[i][0] < 0 || (uint64_t)times[i][0] > UINT32_MAX)
          result = -EOVERFLOW;
        if (result) break;
      }
      if (!result) {
        atime = (uint32_t)times[0][0];
        mtime = (uint32_t)times[1][0];
      }
    }
  }
  if (!result) {
    native_network_resources_t held = {.description = description};
    native_network_resources_register(&held);
    result = file_description_set_times(description, atime, mtime, (uint32_t)now);
    native_network_resources_unregister(&held);
  }
  file_description_release(description);
  return result;
}

static int sys_set_process_title(const char *title) {
  char name[PROCESS_NAME_MAX];
  size_t length;
  for (length = 0; length < sizeof(name); ++length) {
    if (!title || copy_from_user(&name[length], title + length, 1))
      return -EFAULT;
    if (!name[length]) break;
  }
  if (length == sizeof(name)) return -ENAMETOOLONG;
  if (!length) return -EINVAL;
  process_t *process = process_current();
  if (!process) return -ESRCH;
  memcpy(process->name, name, length + 1);
  if (process->main_thread) {
    strncpy(process->main_thread->name, name,
             sizeof(process->main_thread->name) - 1);
    process->main_thread->name[sizeof(process->main_thread->name) - 1] = 0;
  }
  return 0;
}

static int sys_metadata_fstat(int fd, struct stat *output) {
  open_file_description_t *description = file_table_acquire(current_fd_table(), fd);
  if (!description) return -EBADF;
  int error;
  struct stat metadata;
  if (!user_range_valid(output, sizeof(*output), true)) error = -EFAULT;
  else if (description->type != FILE_TYPE_FILE) error = -ENOTSUP;
  else {
    error = vfs_stat_node(description->vfs_node, &metadata);
    if (!error && copy_to_user(output, &metadata, sizeof(metadata))) error = -EFAULT;
  }
  file_description_release(description);
  return error;
}

static int sys_metadata_readdir(int fd, alos_dir_record_t *output) {
  open_file_description_t *description = file_table_acquire(current_fd_table(), fd);
  if (!description) return -EBADF;
  int result = file_description_readdir_user(description, output);
  file_description_release(description);
  return result;
}

/* ========================================
 * Forward declarations for new syscalls
 * ======================================== */
static int sys_fork(syscall_regs_t *regs);
static int sys_execve(syscall_regs_t *regs, const char *filename, char **argv,
                      char **envp);
static int sys_waitpid(int pid, int *status, int options);
static int sys_create_thread(void *entry, void *stack, void *arg);
static int sys_spawn_wait(const char *path, int argc, char **argv);

/* ========================================
 * Memory Management Syscalls
 * ======================================== */

/**
 * SYS_BRK (120) - Change data segment size (heap)
 *
 * @param addr  Requested new program break (0 to get current)
 * @return Current/New program break on success, -1 on failure
 */
static void *sys_brk(void *addr) {
  process_t *proc = process_current();
  if (!proc)
    return (void *)-1;

  uint64_t vm_flags = spinlock_irqsave(&proc->vm_lock);

  /* If addr is NULL or 0, just return current break */
  if (addr == NULL || addr == 0) {
    uint64_t cur = proc->heap_brk;
    spinlock_irqrestore(&proc->vm_lock, vm_flags);
    return (void *)cur;
  }

  uint64_t new_brk = (uint64_t)addr;
  uint64_t old_brk = proc->heap_brk;

  /* Validate range - cannot shrink below heap_start */
  if (new_brk < proc->heap_start) {
    spinlock_irqrestore(&proc->vm_lock, vm_flags);
    return (void *)-1;
  }

  /* Page align addresses for allocation/deallocation */
  uint64_t old_page_aligned = PAGE_ALIGN_UP(old_brk);
  uint64_t new_page_aligned = PAGE_ALIGN_UP(new_brk);

  if (new_brk > old_brk) {
    /* Expanding heap */
    if (new_page_aligned > old_page_aligned) {
      uint64_t pages_needed = (new_page_aligned - old_page_aligned) / PAGE_SIZE;

      for (uint64_t i = 0; i < pages_needed; i++) {
        uint64_t virt = old_page_aligned + (i * PAGE_SIZE);

        /* Check safety limit (e.g. dont overwrite stack 2GB limit) */
        if (virt >= USER_FRAMEBUFFER_BASE) {
          spinlock_irqrestore(&proc->vm_lock, vm_flags);
          KLOG_ERROR("SYSCALL", "sys_brk: Heap/Stack collision");
          return (void *)-1;
        }

        /* Allocate physical page */
        void *phys_virt = pmm_alloc_block();
        if (!phys_virt) {
          spinlock_irqrestore(&proc->vm_lock, vm_flags);
          KLOG_ERROR("SYSCALL", "sys_brk: OOM");
          return (void *)-1;
        }

        /* Zero BEFORE mapping so no other CPU can observe unzeroed memory. */
        memset(phys_virt, 0, PAGE_SIZE);
        uint64_t phys = pmm_virt_to_phys(phys_virt);

        /* Map page in the PROCESS's page directory, not kernel's */
        if (vmm_map_page_in_dir((page_directory_t *)proc->pml4, phys, virt,
                                PAGE_USER | PAGE_RW | PAGE_PRESENT |
                                    PAGE_OWNED) != 0) {
          pmm_free_block(phys_virt);
          spinlock_irqrestore(&proc->vm_lock, vm_flags);
          KLOG_ERROR("SYSCALL", "sys_brk: Failed to map page");
          return (void *)-1;
        }
        process_note_resident_pages(proc, 1);
      }
    }
  } else {
    /* Shrinking heap */
    if (new_page_aligned < old_page_aligned) {
      uint64_t released =
          vmm_resident_pages((page_directory_t *)proc->pml4, new_page_aligned,
                             old_page_aligned);
      vmm_update_range((page_directory_t *)proc->pml4, new_page_aligned,
                       old_page_aligned, 0, true);
      process_note_resident_pages(proc, -(int64_t)released);
    }
  }

  proc->heap_brk = new_brk;
  spinlock_irqrestore(&proc->vm_lock, vm_flags);
  return (void *)new_brk;
}

static bool sys_brk_try_ap(void *addr, uint64_t *out_result) {
  process_t *proc = process_current();
  if (!proc || !proc->pml4 || !out_result) return false;

  if (!spinlock_trylock(&proc->vm_lock)) return false;

  if (addr == NULL) {
    *out_result = proc->heap_brk;
    spinlock_unlock(&proc->vm_lock);
    return true;
  }

  uint64_t new_brk = (uint64_t)addr;
  uint64_t old_brk = proc->heap_brk;
  if (new_brk < proc->heap_start) {
    spinlock_unlock(&proc->vm_lock);
    *out_result = (uint64_t)-1;
    return true;
  }

  uint64_t old_page_aligned = PAGE_ALIGN_UP(old_brk);
  uint64_t new_page_aligned = PAGE_ALIGN_UP(new_brk);

  /* Réduction de pages => vmm_update_range / TLB shootdown : déléguer au BSP. */
  if (new_page_aligned < old_page_aligned) {
    spinlock_unlock(&proc->vm_lock);
    return false;
  }

  if (new_page_aligned > old_page_aligned) {
    uint64_t pages_needed = (new_page_aligned - old_page_aligned) / PAGE_SIZE;
    if (pages_needed > 16 || new_page_aligned > USER_FRAMEBUFFER_BASE) {
      spinlock_unlock(&proc->vm_lock);
      return false;
    }
    void *blocks[16];
    uint64_t allocated = 0;
    for (uint64_t i = 0; i < pages_needed; i++) {
      blocks[i] = pmm_alloc_block();
      if (!blocks[i]) {
        for (uint64_t j = 0; j < allocated; j++) pmm_free_block(blocks[j]);
        spinlock_unlock(&proc->vm_lock);
        return false;
      }
      allocated++;
    }
    for (uint64_t i = 0; i < pages_needed; i++) {
      uint64_t virt = old_page_aligned + i * PAGE_SIZE;
      memset(blocks[i], 0, PAGE_SIZE);
      uint64_t phys = pmm_virt_to_phys(blocks[i]);
      if (vmm_map_page_in_dir((page_directory_t *)proc->pml4, phys, virt,
                              PAGE_USER | PAGE_RW | PAGE_PRESENT |
                                  PAGE_OWNED) != 0) {
        /* Garder les pages déjà mappées cohérentes dans heap_brk et déléguer
         * le reste au BSP. */
        proc->heap_brk = virt;
        for (uint64_t j = i; j < pages_needed; j++) pmm_free_block(blocks[j]);
        spinlock_unlock(&proc->vm_lock);
        return false;
      }
      process_note_resident_pages(proc, 1);
    }
  }

  proc->heap_brk = new_brk;
  spinlock_unlock(&proc->vm_lock);
  *out_result = new_brk;
  return true;
}

bool syscall_try_ap_fast(struct interrupt_frame *frame) {
  if (!frame) return false;
  uint32_t syscall_num = (uint32_t)frame->rax;

  switch (syscall_num) {
  case SYS_GETPID: {
    process_t *proc = process_current();
    frame->rax = proc ? (uint64_t)(int64_t)proc->pid : (uint64_t)-1;
    return true;
  }

  case SYS_GETTID: {
    thread_t *t = thread_current();
    frame->rax = t ? (uint64_t)t->tid : 0;
    return true;
  }

  case SYS_GET_FS:
    frame->rax = thread_current()->fs_base;
    return true;

  case SYS_ERRNO_LOCATION: {
    thread_t *t = thread_current();
    if (!t->errno_address) return false;
    frame->rax = t->errno_address;
    return true;
  }

  case SYS_GET_MICROSECONDS:
    frame->rax = (uint64_t)((uint32_t)timer_get_uptime_ms() * 1000U);
    return true;

  case SYS_GETENTROPY: {
    int64_t res;
    if (!entropy_try_ap((void *)frame->rdi, (size_t)frame->rsi, &res))
      return false;
    frame->rax = (uint64_t)res;
    return true;
  }

  case SYS_NATIVE_POLL: {
    int64_t res;
    if (!native_poll_try_ap((void *)frame->rdi, frame->rsi, (int)frame->rdx,
                            &res))
      return false;
    frame->rax = (uint64_t)res;
    return true;
  }

  case SYS_CLOCK_GETTIME: {
    uint64_t ms;
    if (frame->rdi == CLOCK_MONOTONIC || frame->rdi == CLOCK_BOOTTIME ||
        frame->rdi == CLOCK_MONOTONIC_RAW ||
        frame->rdi == CLOCK_MONOTONIC_COARSE) {
      ms = timer_get_uptime_ms();
    } else if (frame->rdi == CLOCK_REALTIME ||
               frame->rdi == CLOCK_REALTIME_COARSE) {
      ms = timer_get_realtime_ms();
    } else if (frame->rdi == CLOCK_THREAD_CPUTIME_ID) {
      ms = thread_get_cpu_time_ms(thread_current());
    } else {
      frame->rax = (uint64_t)(int64_t)-EINVAL;
      return true;
    }
    struct timespec time = {(int64_t)(ms / 1000),
                            (int64_t)(ms % 1000) * 1000000};
    if (copy_to_user_nofault((void *)frame->rsi, &time, sizeof(time)) != 0)
      return false; /* page non mappée/COW/invalide : déléguer au BSP */
    frame->rax = 0;
    return true;
  }

  case SYS_SCHED_CPU: {
    uint64_t op = frame->rdi;
    uint64_t arg = frame->rsi;
    thread_t *t = thread_current();
    switch (op) {
    case 0:
      frame->rax = (uint64_t)smp_sched_cpu_count();
      return true;
    case 1:
      frame->rax = (uint64_t)smp_cpu_detected_count();
      return true;
    case 2:
      frame->rax = (uint64_t)smp_this_cpu_id();
      return true;
    case 3:
      /* Changement d'affinité : déléguer au BSP pour migrer si besoin. */
      return false;
    case 4:
      frame->rax = t ? (uint64_t)(long)(t->cpu_affinity & smp_sched_cpu_mask())
                     : (uint64_t)(long)-EINVAL;
      return true;
    case 5:
    case 6:
    case 7:
    case 8:
    case 9:
    case 10:
      frame->rax = arg < SMP_MAX_CPUS
                       ? (uint64_t)(long)smp_cpu_stat((uint32_t)arg,
                                                      (int)(op - 5))
                       : (uint64_t)(long)-EINVAL;
      return true;
    default:
      frame->rax = (uint64_t)(long)-EINVAL;
      return true;
    }
  }

  case SYS_FUTEX_WAKE: {
    uint32_t *addr = (uint32_t *)frame->rdi;
    int count = (int)frame->rsi;
    if (((uint64_t)addr & 3) || count < 0) {
      frame->rax = (uint64_t)(int64_t)-EINVAL;
      return true;
    }
    if (!user_range_present(addr, sizeof(*addr), false)) return false;
    bool need_bsp = false;
    int woke = futex_wake_private_ap_ex(addr, count, &need_bsp);
    if (need_bsp) smp_kick_bsp();
    frame->rax = (uint64_t)(int64_t)woke;
    return true;
  }

  case SYS_FUTEX_WAIT: {
    uint32_t *addr = (uint32_t *)frame->rdi;
    uint32_t expected = (uint32_t)frame->rsi;
    if ((uint64_t)addr & 3) {
      frame->rax = (uint64_t)(int64_t)-EINVAL;
      return true;
    }
    uint32_t value = 0;
    if (copy_from_user_nofault(&value, addr, sizeof(value)) != 0) return false;
    if (value != expected) {
      frame->rax = (uint64_t)(int64_t)-11; /* EAGAIN */
      return true;
    }
    /* Bloquer sur la wait queue : déléguer au BSP. */
    return false;
  }

  case SYS_MMAP: {
    int flags = (int)frame->r10;
    if ((flags & MAP_ANONYMOUS) && (flags & MAP_PRIVATE) &&
        !(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))) {
      int64_t res = 0;
      if (vm_try_ap_mmap_anon(process_current(), frame->rdi, frame->rsi,
                              (int)frame->rdx, flags, &res)) {
        frame->rax = (uint64_t)res;
        return true;
      }
    }
    return false;
  }

  case SYS_BRK: {
    uint64_t res = 0;
    if (sys_brk_try_ap((void *)frame->rdi, &res)) {
      frame->rax = res;
      return true;
    }
    return false;
  }

  case SYS_MPROTECT: {
    int result;
    if (!vm_try_ap_mprotect(process_current(), frame->rdi, frame->rsi,
                            (int)frame->rdx, &result))
      return false;
    frame->rax = (uint64_t)(int64_t)result;
    return true;
  }

  default:
    return false;
  }
}



/* ========================================
 * Dispatcher principal
 * ======================================== */

static void syscall_dispatch_one(syscall_regs_t *regs);

/* Compte chaque appel (blocage compris) pour kprof. */
void syscall_dispatcher(syscall_regs_t *regs) {
  uint32_t slot = regs->rax < KPROF_SYSCALLS ? (uint32_t)regs->rax
                                             : KPROF_SYSCALLS - 1;
  thread_t *t = thread_current();
  uint64_t switches = t ? t->context_switches : 0;
  uint64_t start = kprof_rdtsc();
  syscall_dispatch_one(regs);
  kprof_syscall(slot, kprof_rdtsc() - start);
  /* Repris après un sommeil : smp_bsp_syscall_exit peut le confier à un AP
   * inactif, comme Linux choisit un CPU libre au réveil (select_idle_sibling). */
  if (t && t->context_switches != switches) t->sys_slept = 1;
}

static void syscall_dispatch_one(syscall_regs_t *regs) {
  uint32_t syscall_num = regs->rax;
  int64_t result = -1;
  thread_t *caller = thread_current();
  if (caller && caller->should_terminate) thread_exit(caller->exit_status);

  /* DEBUG: Vérification de sanité du RIP */
  /* La vérification précédente était trop restrictive - elle bloquait les adresses légitimes dans la plage utilisateur */
  /* Nouvelle vérification: seulement bloquer les adresses clairement invalides */
  if (regs->rip == 0 || regs->rip > USER_SPACE_END) {
    KLOG_ERROR("SYSCALL", "FATAL: Entry RIP invalid!");
    KLOG_ERROR_HEX("SYSCALL", "  RIP (high): ", (uint32_t)(regs->rip >> 32));
    KLOG_ERROR_HEX("SYSCALL", "  RIP (low): ", (uint32_t)regs->rip);
    KLOG_ERROR_HEX("SYSCALL", "  RSP (high): ", (uint32_t)(regs->rsp >> 32));
    KLOG_ERROR_HEX("SYSCALL", "  RSP (low): ", (uint32_t)regs->rsp);
    KLOG_ERROR_HEX("SYSCALL", "  RFLAGS: ", (uint32_t)regs->rflags);
    process_terminate_fault(13, regs->rip, 0, 0);
  }

  /* Vérifier si l'adresse de retour est dans la plage utilisateur valide */
  if (regs->rip < USER_CODE_BASE) {
    KLOG_ERROR("SYSCALL", "FATAL: Entry RIP out of user space range!");
    KLOG_ERROR_HEX("SYSCALL", "  RIP (high): ", (uint32_t)(regs->rip >> 32));
    KLOG_ERROR_HEX("SYSCALL", "  RIP (low): ", (uint32_t)regs->rip);
    KLOG_ERROR_HEX("SYSCALL", "  RSP (high): ", (uint32_t)(regs->rsp >> 32));
    KLOG_ERROR_HEX("SYSCALL", "  RSP (low): ", (uint32_t)regs->rsp);
    KLOG_ERROR_HEX("SYSCALL", "  RFLAGS: ", (uint32_t)regs->rflags);
    process_terminate_fault(13, regs->rip, 0, 0);
  }

  switch (syscall_num) {
  case SYS_EXIT:
    result = sys_exit((int)regs->rdi);
    break;
  case SYS_EXIT_GROUP: {
    process_t *process = process_current();
    process->exit_status = (int)regs->rdi;
    for (thread_t *thread = process->thread_list; thread; thread = thread->proc_next)
      if (thread != thread_current()) thread_kill(thread, (int)regs->rdi);
    thread_exit((int)regs->rdi);
    break;
  }

  case SYS_READ:
    result = sys_read((int)regs->rdi, (void *)regs->rsi, regs->rdx);
    break;

  case SYS_WRITE:
    result = sys_write((int)regs->rdi, (const char *)regs->rsi, regs->rdx);
    break;

  case SYS_OPEN:
    result = sys_open((const char *)regs->rdi, (int)regs->rsi, (uint32_t)regs->rdx);
    break;
  case SYS_NATIVE_SOCKET:
    result = native_socket_call(regs->rdi, regs->rsi, regs->rdx,
                                regs->r10, regs->r8, regs->r9);
    break;
  case SYS_NATIVE_POLL:
    result = native_poll((void *)regs->rdi, regs->rsi, (int)regs->rdx);
    break;
  case SYS_NATIVE_EPOLL:
    result = native_epoll_call(regs->rdi, regs->rsi, regs->rdx,
                               regs->r10, regs->r8);
    break;
  case SYS_FSYNC:
    result = posix_fsync((int)regs->rdi);
    break;
  case SYS_PREAD:
    result = posix_pread((int)regs->rdi, (void *)regs->rsi, regs->rdx,
                         (int64_t)regs->r10);
    break;
  case SYS_PWRITE:
    result = posix_pwrite((int)regs->rdi, (const void *)regs->rsi, regs->rdx,
                          (int64_t)regs->r10);
    break;
  case SYS_FTRUNCATE:
    result = posix_ftruncate((int)regs->rdi, (int64_t)regs->rsi);
    break;
  case SYS_MINCORE:
    result = vm_mincore(process_current(), regs->rdi, regs->rsi,
                        (unsigned char *)regs->rdx);
    break;
  case SYS_SYSTEM_INFO:
    result = sys_system_info((alos_system_info_t *)regs->rdi,
                              (size_t)regs->rsi, (unsigned)regs->rdx);
    break;
  case SYS_READV:
    result = native_vector_io((int)regs->rdi, (const void *)regs->rsi,
                               (int)regs->rdx, 0);
    break;
  case SYS_WRITEV:
    result = native_vector_io((int)regs->rdi, (const void *)regs->rsi,
                               (int)regs->rdx, 1);
    break;
  case SYS_IOCTL:
    result = native_ioctl((int)regs->rdi, regs->rsi, (void *)regs->rdx);
    break;
  case SYS_SHM_CREATE_NATIVE:
    result = shm_create_descriptor(process_current(), regs->rdi);
    break;
  case SYS_SHM_READONLY:
    result = shm_readonly_descriptor(process_current(), (int)regs->rdi);
    break;
  case SYS_SHM_INFO:
    result = shm_descriptor_info(process_current(), (int)regs->rdi, (int)regs->rsi);
    break;
  case SYS_SHM_SAME:
    result = shm_descriptors_same(process_current(), (int)regs->rdi, (int)regs->rsi);
    break;
  case SYS_RESOURCE_LIMIT:
    result = sys_resource_limit((int)regs->rdi,
                                 (alos_resource_limit_t *)regs->rsi);
    break;
  case SYS_RESOURCE_SET_LIMIT:
    result = sys_resource_set_limit((int)regs->rdi,
                                     (const alos_resource_limit_t *)regs->rsi);
    break;
  case SYS_THREAD_NICE:
    result = sys_thread_nice((int)regs->rdi, (int)regs->rsi, (int *)regs->rdx);
    break;
  case SYS_RESOURCE_USAGE:
    result = sys_resource_usage((int)regs->rdi, (alos_rusage_t *)regs->rsi);
    break;
  case SYS_STATVFS:
    result = sys_statvfs((const char *)regs->rdi, (struct statvfs *)regs->rsi);
    break;
  case SYS_FUTIMES:
    result = sys_futimes((int)regs->rdi, (const void *)regs->rsi);
    break;
  case SYS_SET_PROCESS_TITLE:
    result = sys_set_process_title((const char *)regs->rdi);
    break;
  case SYS_MSYNC:
    result = vm_msync(process_current(), regs->rdi, regs->rsi, (int)regs->rdx);
    break;
  case SYS_PROCESS_TERMINATE:
    result = process_native_terminate((int)regs->rdi, (int)regs->rsi);
    break;
  case SYS_PROCESS_WAIT:
    result = process_native_wait((int)regs->rdi,
                                  (alos_process_exit_t *)regs->rsi,
                                  (uint32_t)regs->rdx);
    break;
  case SYS_PROCESS_QUERY:
    result = process_native_query((int)regs->rdi,
                                   (alos_process_info_t *)regs->rsi);
    break;
  case SYS_NATIVE_PATH:
    result = native_path_call((int)regs->rdi, (int)regs->rsi,
                               (const char*)regs->rdx, regs->r10, regs->r8, regs->r9);
    break;
  case SYS_PIPE2:
    result = posix_pipe2((int *)regs->rdi, (int)regs->rsi);
    break;
  case SYS_ACCESS:
    result = posix_access((const char *)regs->rdi, (int)regs->rsi);
    break;
  case SYS_MKDIR_MODE:
    result = posix_mkdir((const char *)regs->rdi, (uint32_t)regs->rsi);
    break;
  case SYS_GETENTROPY:
    result = entropy_getentropy((void *)regs->rdi, (size_t)regs->rsi);
    break;

  case SYS_LSEEK:
    result = sys_lseek((int)regs->rdi, (int64_t)regs->rsi, (int)regs->rdx);
    break;
  case SYS_FCNTL:
    if (file_lock_is_command((int)regs->rsi))
      result = file_lock_fcntl(current_fd_table(), (int)regs->rdi,
                               (int)regs->rsi, regs->rdx);
    else
      result = file_table_fcntl(current_fd_table(), (int)regs->rdi,
                                (int)regs->rsi, (int)regs->rdx);
    break;
  case SYS_DUP:
    result = file_table_dup(current_fd_table(), (int)regs->rdi);
    break;
  case SYS_DUP2:
    result = file_table_dup2(current_fd_table(), (int)regs->rdi, (int)regs->rsi);
    break;
  case SYS_STAT:
    preempt_disable();
    result = sys_metadata_stat((const char *)regs->rdi,
                               (struct stat *)regs->rsi, (int)regs->rdx);
    preempt_enable();
    break;
  case SYS_FSTAT:
    preempt_disable();
    result = sys_metadata_fstat((int)regs->rdi, (struct stat *)regs->rsi);
    preempt_enable();
    break;
  case SYS_READDIR_FD:
    result = sys_metadata_readdir((int)regs->rdi, (alos_dir_record_t *)regs->rsi);
    break;

  case SYS_GETPID:
    result = sys_getpid();
    break;
  case SYS_UNAME:
    result = sys_uname((struct utsname *)regs->rdi);
    break;
  case SYS_RESOLVE_IPV4:
    result = sys_resolve_ipv4((const char *)regs->rdi, (uint8_t *)regs->rsi);
    break;

  case SYS_GETTID:
    result = thread_get_tid();
    break;
  case SYS_SCHED_CPU:
    result = sys_sched_cpu(regs->rdi, regs->rsi);
    break;
  case SYS_FALLOCATE:
    result = posix_fallocate_call((int)regs->rdi, (int)regs->rsi, (int64_t)regs->rdx,
                                  (int64_t)regs->r10);
    break;
  case SYS_ISATTY: {
    open_file_description_t *description = current_fd_get((int)regs->rdi);
    result = !description ? -EBADF :
             description->type == FILE_TYPE_CONSOLE ? 1 : -ENOTTY;
    break;
  }

  case SYS_CONTEXT_SWITCHES:
    result = thread_current()->context_switches;
    break;
  case SYS_FUTEX_WAIT:
    result = futex_wait_private((uint32_t *)regs->rdi, (uint32_t)regs->rsi,
                                (uint32_t)regs->rdx);
    break;
  case SYS_FUTEX_WAKE:
    result = futex_wake_private((uint32_t *)regs->rdi, (int)regs->rsi);
    break;
  case SYS_THREAD_JOIN:
    result = thread_user_join((uint32_t)regs->rdi);
    break;
  case SYS_THREAD_DETACH:
    result = thread_user_detach((uint32_t)regs->rdi);
    break;
  case SYS_THREAD_REGISTER:
    result = thread_user_register((uint32_t)regs->rdi, regs->rsi, regs->rdx,
                                  regs->r10, regs->r8);
    break;
  case SYS_GET_FS:
    result = (int64_t)thread_current()->fs_base;
    break;
  case SYS_SET_FS:
    if (regs->rdi > USER_SPACE_END) result = -EINVAL;
    else {
      thread_current()->fs_base = regs->rdi;
      wrmsr(0xC0000100, regs->rdi);
      result = 0;
    }
    break;
  case SYS_CLOCK_GETTIME: {
    uint64_t ms;
    /* Sans suspend/resume, BOOTTIME et MONOTONIC partagent l'uptime reel. */
    if (regs->rdi == CLOCK_MONOTONIC || regs->rdi == CLOCK_BOOTTIME ||
        regs->rdi == CLOCK_MONOTONIC_RAW ||
        regs->rdi == CLOCK_MONOTONIC_COARSE)
      ms = timer_get_uptime_ms();
    else if (regs->rdi == CLOCK_REALTIME || regs->rdi == CLOCK_REALTIME_COARSE)
      ms = timer_get_realtime_ms();
    else if (regs->rdi == CLOCK_THREAD_CPUTIME_ID)
      ms = thread_get_cpu_time_ms(thread_current());
    else { result = -EINVAL; break; }
    struct timespec time = {(int64_t)(ms / 1000), (int64_t)(ms % 1000) * 1000000};
    result = copy_to_user((void *)regs->rsi, &time, sizeof(time)) ? -EFAULT : 0;
    break;
  }
  case SYS_NANOSLEEP_POSIX: {
    struct timespec time;
    if (copy_from_user(&time, (void *)regs->rdi, sizeof(time))) {
      result = -EFAULT;
      break;
    }
    if (time.tv_sec < 0 || time.tv_nsec < 0 || time.tv_nsec >= 1000000000 ||
        (uint64_t)time.tv_sec > UINT32_MAX / 1000 ||
        (regs->rsi && !user_range_valid((void *)regs->rsi, sizeof(time), true))) {
      result = -EINVAL;
      break;
    }
    uint64_t ms = (uint64_t)time.tv_sec * 1000 +
                  ((uint64_t)time.tv_nsec + 999999) / 1000000;
    if (ms) ms++; /* Inclure la fraction du tick courant. */
    result = sys_nanosleep(ms);
    break;
  }

  case SYS_THREAD_STACK: {
    process_t *process = process_current();
    thread_t *thread = thread_current();
    preempt_disable();
    if ((regs->cs & 3) != 3 || !process || !process->pml4 ||
        !thread || thread->owner != process || !process->main_thread ||
        process->main_thread->owner != process) {
      result = -EINVAL;
    } else if (regs->rdi != process->main_thread->tid) {
      thread_t *target = process->thread_list;
      while (target && target->tid != regs->rdi) target = target->proc_next;
      result = target ? -ENOTSUP : -ESRCH;
    } else {
      /* Bornes exactes du mapping cree par process_spawn pour la pile ELF. */
      uint64_t base = USER_STACK_TOP - USER_STACK_SIZE;
      uint64_t size = USER_STACK_SIZE;
      if (!user_range_valid((void *)base, size, true) ||
          !user_range_valid((void *)regs->rsi, sizeof(base), true) ||
          !user_range_valid((void *)regs->rdx, sizeof(size), true)) {
        result = -EFAULT;
      } else {
        result = copy_to_user((void *)regs->rsi, &base, sizeof(base)) ||
                         copy_to_user((void *)regs->rdx, &size, sizeof(size))
                     ? -EFAULT : 0;
      }
    }
    preempt_enable();
    break;
  }

  case SYS_VMINFO: {
    vm_info_t info;
    preempt_disable();
    vm_get_info(process_current(), &info);
    result = copy_to_user((void *)regs->rdi, &info, sizeof(info)) == 0
                 ? 0 : -EFAULT;
    preempt_enable();
    break;
  }

  case SYS_ERRNO_LOCATION: {
    thread_t *thread = thread_current();
    preempt_disable();
    result = thread != NULL ? (int64_t)thread->errno_address : -EINVAL;
    if (thread != NULL && result == 0) {
      result = vm_mmap(process_current(), 0, PAGE_SIZE,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                        -1, 0);
      if (result > 0) thread->errno_address = (uint64_t)result;
    }
    preempt_enable();
    break;
  }

  case SYS_MMAP:
    preempt_disable();
    result = vm_mmap(process_current(), regs->rdi, regs->rsi,
                      (int)regs->rdx, (int)regs->r10, (int)regs->r8,
                      (int64_t)regs->r9);
    preempt_enable();
    if ((int64_t)result < 0)
      vm_log_failure("mmap", (int64_t)result, regs->rdi, regs->rsi,
                     (regs->rdx << 32) | (uint32_t)regs->r10);
    break;

  case SYS_MUNMAP:
    preempt_disable();
    result = vm_munmap(process_current(), regs->rdi, regs->rsi);
    preempt_enable();
    vm_log_failure("munmap", (int64_t)result, regs->rdi, regs->rsi, 0);
    break;

  case SYS_MPROTECT:
    preempt_disable();
    result = vm_mprotect(process_current(), regs->rdi, regs->rsi,
                          (int)regs->rdx);
    preempt_enable();
    vm_log_failure("mprotect", (int64_t)result, regs->rdi, regs->rsi, regs->rdx);
    break;

  case SYS_MADVISE:
    preempt_disable();
    result = vm_madvise(process_current(), regs->rdi, regs->rsi,
                        (int)regs->rdx);
    preempt_enable();
    vm_log_failure("madvise", (int64_t)result, regs->rdi, regs->rsi, regs->rdx);
    break;

  /* Socket syscalls */
  case SYS_SOCKET:
    result = sys_socket((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
    break;

  case SYS_BIND:
    result =
        sys_bind((int)regs->rdi, (sockaddr_in_t *)regs->rsi, (int)regs->rdx);
    break;

  case SYS_LISTEN:
    result = sys_listen((int)regs->rdi, (int)regs->rsi);
    break;

  case SYS_ACCEPT:
    result = sys_accept((int)regs->rdi, (sockaddr_in_t *)regs->rsi,
                        (int *)regs->rdx);
    KLOG_INFO_HEX("SYSCALL", "sys_accept returned: ", (uint32_t)result);
    KLOG_INFO_HEX("SYSCALL", "Post-accept RIP: ", regs->rip);
    KLOG_INFO_HEX("SYSCALL", "Post-accept RSP: ", regs->rsp);
    break;

  case SYS_RECV:
    /* recv(fd, buf, len, flags) - EDI contient flags */
    result = sys_recv((int)regs->rdi, (uint8_t *)regs->rsi, (int)regs->rdx,
                      (int)regs->r8);
    break;

  case SYS_SEND:
    /* send(fd, buf, len, flags) - EDI contient flags */
    result = sys_send((int)regs->rdi, (const uint8_t *)regs->rsi,
                      (int)regs->rdx, (int)regs->r8);
    break;

  case SYS_CLOSE:
    result = sys_close((int)regs->rdi);
    break;

  case SYS_UNLINK:
    result = sys_unlink((const char *)regs->rdi);
    break;

  case SYS_KBHIT:
    result = sys_kbhit();
    break;

  /* Filesystem syscalls */
  case SYS_GETCWD:
    result = sys_getcwd((char *)regs->rdi, regs->rsi);
    break;

  case SYS_CHDIR:
    result = sys_chdir((const char *)regs->rdi);
    break;

  case SYS_READDIR:
    result = sys_readdir((const char *)regs->rdi, regs->rsi,
                         (userspace_dirent_t *)regs->rdx);
    break;

  case SYS_MKDIR:
    result = sys_mkdir((const char *)regs->rdi);
    break;

  case SYS_RMDIR:
    result = sys_rmdir((const char *)regs->rdi);
    break;

  case SYS_CREATE:
    result = sys_create((const char *)regs->rdi);
    break;


  /* System syscalls */
  case SYS_CLEAR:
    result = sys_clear();
    break;

  case SYS_MEMINFO:
    result = sys_meminfo((meminfo_t *)regs->rdi);
    break;

  case SYS_PS_INFO:
    result = sys_ps_info((proc_info_t *)regs->rdi, (int)regs->rsi);
    break;

  case SYS_PING:
    result = sys_ping((const char *)regs->rdi, (int)regs->rsi);
    break;

  case SYS_WGET:
    result = sys_wget((const char *)regs->rdi, (const char *)regs->rsi);
    break;

  case SYS_HTTPD:
    result = sys_httpd((int)regs->rdi, (int)regs->rsi);
    break;

  case SYS_GPU_MAP:
    result = sys_gpu_map((alos_gpu_info_t *)regs->rdi);
    break;

  case SYS_GPU_FLUSH:
    result = sys_gpu_flush((uint32_t)regs->rdi, (uint32_t)regs->rsi,
                           (uint32_t)regs->rdx, (uint32_t)regs->r10);
    break;

  case SYS_NET_IFACE_INFO:
    result = sys_net_iface_info(regs->rdi, (alos_netif_info_t *)regs->rsi);
    break;

  case SYS_GPU_QUERY:
    result = sys_gpu_query((alos_gpu_caps_t *)regs->rdi);
    break;

  case SYS_GET_FRAMEBUFFER:
    result = sys_get_framebuffer((framebuffer_info_t *)regs->rdi);
    break;

  case SYS_BRK:
    regs->rax = (uint64_t)sys_brk((void *)regs->rdi);
    /* Special handling: sys_brk returns void*, possibly > 2GB or negative error
     */
    /* If we cast void* to int directly, it might truncate or look weird */
    /* But for syscall result variable 'result' (int), we might have issues if
     * address > 2GB */
    /* So we write directly to RAX and return via return; or break; */
    /* However, the end of function does regs->rax = result; */
    /* We should probably change result to uint64_t or int64_t */
    /* For now, let's treat it carefully. */
    return; /* Early return to avoid overwriting RAX with (int)result */

  case SYS_GET_EVENT:
    result = sys_get_event((input_event_t *)regs->rdi);
    break;

  case SYS_WAIT_EVENT:
    result = sys_wait_event((input_event_t *)regs->rdi, (uint32_t)regs->rsi);
    break;

  case SYS_IPC_LISTEN:
    result = sys_ipc_listen((const char *)regs->rdi);
    break;
  case SYS_IPC_CONNECT:
    result = sys_ipc_connect((const char *)regs->rdi);
    break;
  case SYS_IPC_ACCEPT:
    result = sys_ipc_accept((int)regs->rdi, (uint32_t)regs->rsi);
    break;
  case SYS_IPC_SEND:
    result = sys_ipc_send((int)regs->rdi,
                          (const ipc_user_message_t *)regs->rsi);
    break;
  case SYS_IPC_RECV:
    result = sys_ipc_recv((int)regs->rdi, (ipc_user_message_t *)regs->rsi,
                          (uint32_t)regs->rdx);
    break;
  case SYS_SHM_CREATE:
    result = sys_shm_create(regs->rdi);
    break;
  case SYS_SHM_MAP:
    regs->rax = (uint64_t)sys_shm_map((int)regs->rdi);
    return;
  case SYS_SHM_UNMAP:
    result = sys_shm_unmap((void *)regs->rdi);
    break;
  case SYS_DISPLAY_ACQUIRE:
    result = display_acquire(getpid());
    break;
  case SYS_DISPLAY_RELEASE:
    result = display_release(getpid());
    break;
  case SYS_SHM_SIZE:
    result = sys_shm_size((int)regs->rdi);
    break;

  /* Process syscalls - forward declarations */
  case SYS_FORK:
    result = sys_fork(regs);
    break;

  case SYS_EXECVE:
    result = sys_execve(regs, (const char *)regs->rdi, (char **)regs->rsi,
                        (char **)regs->rdx);
    break;

  case SYS_WAITPID:
    result = sys_waitpid((int)regs->rdi, (int *)regs->rsi, (int)regs->rdx);
    break;

  case SYS_THREAD_CREATE:
    result = sys_create_thread((void *)regs->rdi, (void *)regs->rsi,
                               (void *)regs->rdx);
    break;

  case SYS_NANOSLEEP:
    result = sys_nanosleep(regs->rdi);
    break;

  case SYS_GET_MICROSECONDS:
    result = sys_get_microseconds();
    break;

  case SYS_SLEEP_MICROS:
    result = sys_sleep_micros((uint32_t)regs->rdi);
    break;

  case SYS_SPAWN_WAIT:
    result = sys_spawn_wait((const char *)regs->rdi, (int)regs->rsi,
                            (char **)regs->rdx);
    break;

  default:
    KLOG_ERROR("SYSCALL", "Unknown syscall number!");
    KLOG_ERROR_DEC("SYSCALL", "  syscall_num: ", syscall_num);
    result = -1;
    break;
  }

  thread_t *exiting = thread_current();
  if (exiting && exiting->should_terminate) thread_exit(exiting->exit_status);
  regs->rax = (uint64_t)result;

  /* NOUVEAU: Vérifier si le thread doit céder le CPU */
  thread_t *current = thread_current();
  if (current && current->needs_yield &&
      current->state == THREAD_STATE_BLOCKED) {
    /* Le thread est bloqué (ex: dans condvar_wait).
     * On doit céder le CPU MAINTENANT, avec le contexte syscall complet.
     *
     * IMPORTANT: Ne PAS retourner au user space - appeler scheduler.
     */
    KLOG_INFO("SYSCALL", "Thread blocked, yielding from syscall");

    /* Sauvegarder le contexte complet (RIP, RSP, etc. sont dans regs) */
    current->rsp = (uint64_t)regs; /* Sauvegarder le frame syscall */

    /* Marquer comme BLOCKED (déjà fait par condvar_wait) */
    /* current->state = THREAD_STATE_BLOCKED; */

    /* Retirer de la run queue */
    scheduler_dequeue(current);

    /* Appeler le scheduler - il va choisir un autre thread */
    scheduler_schedule();

    /* Quand on revient ici, on a été réveillé.
     * Le contexte est restauré, on peut continuer. */
    KLOG_INFO("SYSCALL", "Thread woken up, resuming syscall");
  }

  /* Logging disabled for performance - uncomment for debugging:
   * KLOG_INFO("SYSCALL", "syscall_dispatcher returning");
   */
}

/* ========================================
 * Initialisation
 * ======================================== */

void syscall_init(void) {
  KLOG_INFO("SYSCALL", "=== Initializing Syscall Interface ===");

  /*
   * Enregistrer l'interruption 0x80 avec DPL=3.
   * CRITIQUE: Le DPL doit être 3 pour que Ring 3 puisse déclencher
   * l'interruption !
   *
   * Flags = 0xEE:
   *   - Bit 7 (0x80): Present = 1
   *   - Bits 5-6 (0x60): DPL = 3 (Ring 3 autorisé)
   *   - Bit 4 (0x00): Storage Segment = 0 (pour une gate)
   *   - Bits 0-3 (0x0E): Type = 0xE (32-bit Interrupt Gate)
   *
   *   0x80 | 0x60 | 0x0E = 0xEE
   */
  /* 0x08 = Kernel Code Segment, 0x8E = Present | DPL=0 | Interrupt Gate
   * Pour permettre l'appel depuis Ring 3, on utilise 0xEE (DPL=3)
   * IST=0 pour utiliser la stack normale */
  idt_set_gate(0x80, (uint64_t)syscall_handler_asm, 0x08, 0xEE, 0);
  syscall_init_msr();

  KLOG_INFO("SYSCALL", "INT 0x80 registered (DPL=3) + SYSCALL/SYSRET enabled");
  ipc_init();
  display_init();
  KLOG_INFO("SYSCALL", "Syscall interface ready!");
}

/* ========================================
 * Implémentation des nouveaux syscalls
 * ======================================== */

/**
 * SYS_FORK (57) - Créer un nouveau processus
 *
 * @return PID du processus fils, ou -1 si erreur
 */
static int sys_fork(syscall_regs_t *regs) {
  KLOG_INFO("SYSCALL", "sys_fork called");
  return process_fork((const interrupt_frame_t *)regs);
}

/**
 * SYS_EXECVE (59) - Exécuter un programme
 *
 * @param filename  Chemin du fichier à exécuter
 * @param argv      Tableau d'arguments
 * @param envp      Tableau d'environnement
 * @return 0 si succès, -1 si erreur
 */
static int sys_execve(syscall_regs_t *regs, const char *filename, char **argv,
                      char **envp) {
  KLOG_INFO("SYSCALL", "sys_execve called");

  if (process_execve((interrupt_frame_t *)regs, filename, argv, envp) != 0) {
    KLOG_ERROR("SYSCALL", "sys_execve: failed to execute program");
    return -1;
  }
  return 0;
}

static bool has_zombie_child(void *context) {
  process_t *parent = (process_t *)context;
  if (!parent)
    return false;
  process_t *child = parent->first_child;
  while (child) {
    if (child->state == PROCESS_STATE_ZOMBIE ||
        child->state == PROCESS_STATE_TERMINATED) {
      return true;
    }
    child = child->sibling_next;
  }
  return false;
}

/**
 * SYS_WAITPID (61) - Attendre la fin d'un processus fils
 *
 * @param pid       PID du processus à attendre (-1 pour n'importe quel fils)
 * @param status    Pointeur pour stocker le code de sortie
 * @param options   Options (0 = bloquant, 1 = WNOHANG)
 * @return PID du processus terminé, 0 si WNOHANG et non terminé, ou -1 si erreur
 */
static int sys_waitpid(int pid, int *status, int options) {
  return process_waitpid(pid, status, options);
}

/**
 * SYS_SPAWN_WAIT (201) - Lancer un programme ELF et attendre sa terminaison
 *
 * Syscall "tout-en-un" utilisé par le shell userland (/bin/sh) pour lancer
 * une commande externe et bloquer jusqu'à ce qu'elle se termine, sans avoir
 * à gérer fork()/execve() séparément.
 *
 * @param path  Chemin du fichier ELF à exécuter
 * @param argc  Nombre d'arguments
 * @param argv  Tableau d'arguments (pointeurs user space)
 * @return Code de sortie du programme, ou -1 si erreur
 */
static int sys_spawn_wait(const char *path, int argc, char **argv) {
  if (path == NULL) {
    return -1;
  }

  KLOG_INFO("SYSCALL", "sys_spawn_wait called");
  KLOG_INFO("SYSCALL", path);

  process_t *child = process_spawn_joined(path, argc, argv);
  if (child == NULL) {
    KLOG_ERROR("SYSCALL", "sys_spawn_wait: failed to spawn process");
    return -1;
  }

  /* Bloque (via wait_queue) jusqu'à la terminaison du processus fils */
  int exit_status = process_join(child);

  return exit_status;
}

/**
 * SYS_THREAD_CREATE (60) - Créer un nouveau thread dans le processus courant
 *
 * Ce syscall permet aux programmes utilisateurs (Ring 3) de créer des threads
 * partageant le même espace mémoire (même processus).
 *
 * @param entry  Point d'entrée du thread (adresse en user space)
 * @param stack  Stack pointer user pour le nouveau thread
 * @param arg    Argument à passer au thread (non utilisé pour l'instant)
 * @return TID du nouveau thread si succès, -1 si erreur
 */
static int sys_create_thread(void *entry, void *stack, void *arg) {
  /* 1. Récupérer le processus parent via current_process */
  process_t *proc = current_process;
  if (proc == NULL) {
    KLOG_ERROR("SYSCALL", "sys_create_thread: no current process");
    return -1;
  }

  /* 2. Allouer une nouvelle kernel stack pour le nouveau thread */
  uint64_t user_stack = ((uint64_t)stack & ~15ULL) - 8;
  uint64_t return_address = 0;
  if (!user_range_valid(entry, 1, false) ||
      copy_to_user((void *)user_stack, &return_address, sizeof(return_address)))
    return -1;
  void *kernel_stack = kmalloc(THREAD_DEFAULT_STACK_SIZE);
  if (kernel_stack == NULL) {
    KLOG_ERROR("SYSCALL", "sys_create_thread: failed to allocate kernel stack");
    return -1;
  }

  /* 3. Créer le thread user via thread_create_user */
  thread_t *new_thread = thread_create_user(
      proc,                     /* Processus propriétaire */
      "user_thread",            /* Nom du thread */
      (uint64_t)entry,          /* Point d'entrée user */
      user_stack,              /* ABI SysV : RSP modulo 16 = 8 a l'entree */
      arg,                      /* Argument pour le thread */
      kernel_stack,             /* Kernel stack allouée */
      THREAD_DEFAULT_STACK_SIZE /* Taille de la kernel stack */
  );

  if (new_thread == NULL) {
    KLOG_ERROR("SYSCALL", "sys_create_thread: thread_create_user failed");
    /* Libérer la kernel stack en cas d'échec */
    kfree(kernel_stack);
    return -1;
  }

  /* Incrémenter le compteur de threads du processus et lier dans la liste */
  new_thread->proc_next = proc->thread_list;
  proc->thread_list = new_thread;
  proc->thread_count++;

  uint32_t tid = new_thread->tid;
  KLOG_DEBUG_DEC("SYSCALL", "Created user thread TID: ", tid);
  scheduler_enqueue_user(new_thread);
  return (int)tid;
}
