/* src/fs/page_cache.h - Cache de pages partage pour mmap MAP_SHARED de fichiers */
#ifndef FS_PAGE_CACHE_H
#define FS_PAGE_CACHE_H

#include <stdbool.h>
#include <stdint.h>

struct open_file_description;
struct vfs_node;

typedef struct page_cache page_cache_t;

/* Etendue maximale (offset + taille) d'un objet et pages residentes globales. */
#define PAGE_CACHE_MAX_OBJECT_BYTES (64ULL * 1024ULL * 1024ULL)
#define PAGE_CACHE_MAX_PAGES 16384U

/* Trouve ou cree l'objet (cle : montage + inode) couvrant extent octets. */
int page_cache_acquire(struct open_file_description *file, uint64_t extent,
                       page_cache_t **output);
void page_cache_retain(page_cache_t *cache);
/* La derniere reference ecrit les pages sales puis libere l'objet. */
void page_cache_release(page_cache_t *cache);

/* Fault-in sans file_io_lock : -EFAULT au-dela de l'EOF, -ENOMEM, -EIO. */
int page_cache_fault(page_cache_t *cache, uint64_t index, uint64_t *physical);
bool page_cache_resident(page_cache_t *cache, uint64_t index);
void page_cache_mark_dirty(page_cache_t *cache, uint64_t index);
/* Prend file_io_lock ; n'etend jamais le fichier. */
int page_cache_writeback(page_cache_t *cache, uint64_t first, uint64_t count,
                         bool flush_device);

/* Hooks read/write/resize, appeles avec file_io_lock tenu. */
page_cache_t *page_cache_lookup(struct vfs_node *node);
void page_cache_copy_out(page_cache_t *cache, uint32_t offset, uint32_t length,
                         uint8_t *buffer);
void page_cache_copy_in(page_cache_t *cache, uint32_t offset, uint32_t length,
                        const uint8_t *buffer);
void page_cache_truncate(page_cache_t *cache, uint32_t length);

/* Copie length octets de la page index si elle est residente dans le cache du
 * fichier (donnees les plus recentes, y compris mmap non synchronise). Sans
 * reference ni blocage : utilisable dans le fault handler. */
/* Vrai si le fichier a des pages en cache (une vue MAP_SHARED existe). */
bool page_cache_exists(struct vfs_node *node);
bool page_cache_copy_resident(struct vfs_node *node, uint64_t index,
                              void *destination, uint32_t length);

#endif
