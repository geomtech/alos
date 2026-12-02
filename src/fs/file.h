/* src/fs/file.h - File Descriptor Management */
#ifndef FS_FILE_H
#define FS_FILE_H

#include <stdint.h>
#include <stddef.h>
#include "../include/fcntl.h"
#include "../include/statvfs.h"

/* Forward declaration */
struct tcp_socket;
struct ipc_endpoint;
struct shm_object;
struct wait_queue;
struct vfs_node;
struct unix_socket;
struct epoll_set;
struct udp_socket;

/* ========================================
 * Constantes
 * ======================================== */

#define MAX_FD              128     /* Maximum file descriptors per process */
#define FD_STDIN            0       /* Standard input */
#define FD_STDOUT           1       /* Standard output */
#define FD_STDERR           2       /* Standard error */

/* ========================================
 * Types de fichiers
 * ======================================== */

typedef enum {
    FILE_TYPE_NONE = 0,         /* Unused slot */
    FILE_TYPE_CONSOLE,          /* Console (stdin/stdout/stderr) */
    FILE_TYPE_FILE,             /* Regular file (VFS) */
    FILE_TYPE_SOCKET,           /* Network socket (TCP/UDP) */
    FILE_TYPE_PIPE,             /* Bounded anonymous byte stream */
    FILE_TYPE_IPC,
    FILE_TYPE_SHM,
    FILE_TYPE_UNIX_SOCKET,
    FILE_TYPE_EPOLL,
    FILE_TYPE_UDP_SOCKET        /* Socket AF_INET/SOCK_DGRAM natif */
} file_type_t;

/* ========================================
 * Flags pour les fichiers
 * ======================================== */

/* ========================================
 * Structure File Descriptor
 * ======================================== */

typedef struct open_file_description {
    file_type_t type;           /* Type of file */
    uint32_t    flags;          /* Open flags (O_RDONLY, etc.) */
    uint64_t    position;       /* Shared offset after fork() */
    
    union {
        void*               vfs_node;   /* VFS node (for FILE_TYPE_FILE) */
        struct tcp_socket*  socket;     /* TCP socket (for FILE_TYPE_SOCKET) */
        struct ipc_endpoint* ipc_endpoint;
        struct shm_object* shm_object;
        struct unix_socket* unix_socket;
        struct epoll_set* epoll_set;
        struct udp_socket* udp_socket;
    };
    
    volatile int ref_count;     /* Descriptor-table references */
} open_file_description_t;

/**
 * Entrée d'une table de descripteurs propre à un processus.
 * Plusieurs entrées/processus peuvent référencer la même description ouverte.
 */
typedef struct file_descriptor {
    open_file_description_t* description;
    uint32_t descriptor_flags; /* Réservé pour FD_CLOEXEC */
} file_descriptor_t;

void file_table_init(file_descriptor_t table[MAX_FD],
                     const file_descriptor_t parent[MAX_FD]);
void file_table_destroy(file_descriptor_t table[MAX_FD]);
void file_table_close_on_exec(file_descriptor_t table[MAX_FD]);
int file_table_install(file_descriptor_t table[MAX_FD],
                       open_file_description_t* description);
int file_table_install_flags(file_descriptor_t table[MAX_FD],
                             open_file_description_t* description,
                             uint32_t descriptor_flags);
open_file_description_t* file_table_acquire(file_descriptor_t table[MAX_FD],
                                            int fd);
int file_table_open(file_descriptor_t table[MAX_FD], const char* path,
                    uint32_t flags);
int file_table_open_mode(file_descriptor_t table[MAX_FD], const char* path,
                         uint32_t flags, uint32_t mode);
int file_table_open_at_mode(file_descriptor_t table[MAX_FD], struct vfs_node* anchor,
                            const char* path, uint32_t flags, uint32_t mode);
int file_description_sync(open_file_description_t* description);
/* Verrou global des E/S VFS ; ne pas le prendre depuis un page fault. */
int file_io_lock_acquire(void);
void file_io_lock_release(void);
int file_statvfs_path(const char *path, struct statvfs *information);
int file_description_set_times(open_file_description_t *description,
                                uint32_t atime, uint32_t mtime, uint32_t ctime);
int file_description_poll(open_file_description_t* description, short events);
struct wait_queue* file_poll_waitqueue(void);
void file_poll_notify(void);
int file_table_fcntl(file_descriptor_t table[MAX_FD], int fd, int command,
                     int argument);
int file_table_dup(file_descriptor_t table[MAX_FD], int fd);
int file_table_dup2(file_descriptor_t table[MAX_FD], int fd, int target);
int64_t file_description_read_user(open_file_description_t* description,
                                   void* buffer, uint64_t count);
int64_t file_description_write_user(open_file_description_t* description,
                                    const void* buffer, uint64_t count);
int64_t file_description_pread_user(open_file_description_t*, void*, uint64_t, int64_t);
int64_t file_description_pwrite_user(open_file_description_t*, const void*, uint64_t, int64_t);
int file_description_resize(open_file_description_t*, int64_t length);
int file_description_allocate(open_file_description_t*, int mode, int64_t offset, int64_t length);
int64_t file_description_seek(open_file_description_t* description,
                              int64_t offset, int whence);
int file_description_size(open_file_description_t* description, int64_t* size);
int file_description_readdir_user(open_file_description_t* description,
                                  void* output);
/* Verrou global des tables de descripteurs : tenu, aucune description
 * présente dans une table ne peut être libérée (close la retire d'abord). */
uint64_t file_table_lock(void);
void file_table_unlock(uint64_t flags);
open_file_description_t* file_table_get(file_descriptor_t table[MAX_FD],
                                        int fd);
int file_table_close(file_descriptor_t table[MAX_FD], int fd);
open_file_description_t* file_description_create(file_type_t type,
                                                 uint32_t flags,
                                                 void* resource);
void file_description_retain(open_file_description_t* description);
void file_description_release(open_file_description_t* description);

/* ========================================
 * Socket Address Structures (BSD-like)
 * ======================================== */

/* Address families */
#define AF_INET     2           /* Internet IP Protocol */

/* Socket types */
#define SOCK_STREAM 1           /* TCP - Sequenced, reliable, connection-based byte streams */
#define SOCK_DGRAM  2           /* UDP - Connectionless, unreliable datagrams */

/* Protocols */
#define IPPROTO_TCP 6           /* TCP */
#define IPPROTO_UDP 17          /* UDP */

/**
 * Generic socket address structure.
 * Used as a generic pointer type for socket functions.
 */
typedef struct sockaddr {
    uint16_t sa_family;         /* Address family (AF_INET, etc.) */
    char     sa_data[14];       /* Protocol-specific address */
} sockaddr_t;

/**
 * IPv4 socket address structure.
 * Used for bind(), connect(), accept(), etc.
 */
typedef struct sockaddr_in {
    uint16_t sin_family;        /* Address family (AF_INET) */
    uint16_t sin_port;          /* Port number (network byte order!) */
    uint32_t sin_addr;          /* IPv4 address (network byte order!) */
    char     sin_zero[8];       /* Padding to match sockaddr size */
} sockaddr_in_t;

/* ========================================
 * Helper macros
 * ======================================== */

/**
 * Convert host byte order to network byte order (16-bit).
 */
#define htons(x) ((uint16_t)(((x) >> 8) | (((x) & 0xFF) << 8)))

/**
 * Convert network byte order to host byte order (16-bit).
 */
#define ntohs(x) htons(x)

/**
 * Convert host byte order to network byte order (32-bit).
 */
#define htonl(x) ((uint32_t)( \
    (((x) & 0xFF000000) >> 24) | \
    (((x) & 0x00FF0000) >> 8)  | \
    (((x) & 0x0000FF00) << 8)  | \
    (((x) & 0x000000FF) << 24)))

/**
 * Convert network byte order to host byte order (32-bit).
 */
#define ntohl(x) htonl(x)

/**
 * Create an IPv4 address from 4 bytes.
 * Example: INADDR(10, 0, 2, 15) = 10.0.2.15
 */
#define INADDR(a, b, c, d) ((uint32_t)((a) | ((b) << 8) | ((c) << 16) | ((d) << 24)))

#define INADDR_ANY      0x00000000      /* 0.0.0.0 - Listen on all interfaces */

#endif /* FS_FILE_H */
