/* src/fs/page_cache.c - Cache de pages partage pour mmap MAP_SHARED de fichiers
 *
 * Un objet par inode (montage + numero d'inode) tant qu'au moins une region
 * MAP_SHARED le reference. Toutes les regions partagees du fichier, dans
 * tous les processus, mappent les memes frames. Les pages sont chargees a la
 * demande et ecrites vers le fichier (sans jamais l'etendre) par msync, a la
 * derniere reference (munmap/exit/exec) et ne sont pas evincees avant.
 * La synchronisation repose sur le noyau UP : preempt_disable protege la
 * liste et les compteurs, file_io_lock serialise les acces au VFS.
 */
#include "page_cache.h"
#include "file.h"
#include "vfs.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../mm/kheap.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include "../kernel/klog.h"
#include "../kernel/thread.h"

struct page_cache {
  struct page_cache *next;
  int ref_count;
  struct vfs_mount *mount;
  uint32_t inode;
  /* Description retenue servant aux lectures/ecritures de backing. */
  open_file_description_t *backing;
  uint32_t capacity;
  void **pages;
  uint8_t *dirty;
};

static page_cache_t *caches;
static uint32_t cached_pages;

static vfs_node_t *backing_node(page_cache_t *cache) {
  return (vfs_node_t *)cache->backing->vfs_node;
}

static page_cache_t *find_cache(struct vfs_mount *mount, uint32_t inode) {
  for (page_cache_t *cache = caches; cache; cache = cache->next)
    if (cache->mount == mount && cache->inode == inode) return cache;
  return NULL;
}

static int grow_cache(page_cache_t *cache, uint32_t capacity) {
  if (capacity <= cache->capacity) return 0;
  void **pages = kmalloc(sizeof(void *) * capacity);
  uint8_t *dirty = kmalloc(capacity);
  if (!pages || !dirty) {
    if (pages) kfree(pages);
    if (dirty) kfree(dirty);
    return -ENOMEM;
  }
  memset(pages, 0, sizeof(void *) * capacity);
  memset(dirty, 0, capacity);
  if (cache->capacity) {
    memcpy(pages, cache->pages, sizeof(void *) * cache->capacity);
    memcpy(dirty, cache->dirty, cache->capacity);
  }
  if (cache->pages) kfree(cache->pages);
  if (cache->dirty) kfree(cache->dirty);
  cache->pages = pages;
  cache->dirty = dirty;
  cache->capacity = capacity;
  return 0;
}

int page_cache_acquire(open_file_description_t *file, uint64_t extent,
                       page_cache_t **output) {
  if (!file || !output || file->type != FILE_TYPE_FILE) return -EINVAL;
  vfs_node_t *node = file->vfs_node;
  if (!node || node->type != VFS_FILE || !node->mount) return -ENOTSUP;
  if (!extent || extent > PAGE_CACHE_MAX_OBJECT_BYTES) return -ENOMEM;
  uint32_t capacity = (uint32_t)(PAGE_ALIGN_UP(extent) / PAGE_SIZE);
  int error = 0;
  preempt_disable();
  page_cache_t *cache = find_cache(node->mount, node->inode);
  if (cache) {
    error = grow_cache(cache, capacity);
    if (!error) cache->ref_count++;
  } else {
    cache = kmalloc(sizeof(*cache));
    if (!cache) {
      error = -ENOMEM;
    } else {
      memset(cache, 0, sizeof(*cache));
      cache->mount = node->mount;
      cache->inode = node->inode;
      error = grow_cache(cache, capacity);
      if (error) {
        kfree(cache);
      } else {
        cache->ref_count = 1;
        cache->backing = file;
        file_description_retain(file);
        cache->next = caches;
        caches = cache;
      }
    }
  }
  preempt_enable();
  if (error) return error;
  *output = cache;
  return 0;
}

void page_cache_retain(page_cache_t *cache) {
  if (!cache) return;
  preempt_disable();
  cache->ref_count++;
  preempt_enable();
}

void page_cache_release(page_cache_t *cache) {
  if (!cache) return;
  preempt_disable();
  if (--cache->ref_count > 0) {
    preempt_enable();
    return;
  }
  /* Reference temporaire : un acquire concurrent pendant l'ecriture finale
   * reprend l'objet au lieu d'en creer un second pour le meme inode. */
  cache->ref_count = 1;
  preempt_enable();
  int error = page_cache_writeback(cache, 0, UINT32_MAX, false);
  if (error) KLOG_ERROR("PCACHE", "Final shared mapping writeback failed");
  preempt_disable();
  if (--cache->ref_count > 0) {
    preempt_enable();
    return;
  }
  page_cache_t **link = &caches;
  while (*link && *link != cache) link = &(*link)->next;
  if (*link) *link = cache->next;
  for (uint32_t i = 0; i < cache->capacity; ++i) {
    if (!cache->pages[i]) continue;
    pmm_free_block(cache->pages[i]);
    cached_pages--;
  }
  preempt_enable();
  file_description_release(cache->backing);
  kfree(cache->pages);
  kfree(cache->dirty);
  kfree(cache);
}

int page_cache_fault(page_cache_t *cache, uint64_t index, uint64_t *physical) {
  if (!cache || !physical || index >= cache->capacity) return -EFAULT;
  if (!cache->pages[index]) {
    if (cached_pages >= PAGE_CACHE_MAX_PAGES) return -ENOMEM;
    vfs_node_t *node = backing_node(cache);
    struct stat metadata;
    if (vfs_stat_node(node, &metadata)) return -EIO;
    uint64_t offset = index * PAGE_SIZE;
    if (metadata.st_size < 0 || offset >= (uint64_t)metadata.st_size)
      return -EFAULT;
    uint64_t bytes = (uint64_t)metadata.st_size - offset;
    if (bytes > PAGE_SIZE) bytes = PAGE_SIZE;
    void *page = pmm_alloc_block();
    if (!page) return -ENOMEM;
    memset(page, 0, PAGE_SIZE);
    /* Une lecture courte est une erreur, comme pour les mappings prives : la
     * page ne doit pas etre publiee avec des zeros a la place des donnees. */
    if (vfs_read(node, (uint32_t)offset, (uint32_t)bytes, page) != (int)bytes) {
      pmm_free_block(page);
      return -EIO;
    }
    /* Une lecture bloquante peut laisser un autre fault installer la page. */
    if (index >= cache->capacity) {
      pmm_free_block(page);
      return -EFAULT;
    }
    if (cache->pages[index]) {
      pmm_free_block(page);
    } else {
      cache->pages[index] = page;
      cached_pages++;
    }
  }
  *physical = pmm_virt_to_phys(cache->pages[index]);
  return 0;
}

bool page_cache_resident(page_cache_t *cache, uint64_t index) {
  return cache && index < cache->capacity && cache->pages[index];
}

void page_cache_mark_dirty(page_cache_t *cache, uint64_t index) {
  if (page_cache_resident(cache, index)) cache->dirty[index] = 1;
}

int page_cache_writeback(page_cache_t *cache, uint64_t first, uint64_t count,
                         bool flush_device) {
  if (!cache) return -EINVAL;
  if (file_io_lock_acquire()) return -EIO;
  vfs_node_t *node = backing_node(cache);
  struct stat metadata;
  int error = vfs_stat_node(node, &metadata);
  uint64_t size = !error && metadata.st_size > 0 ? (uint64_t)metadata.st_size : 0;
  for (uint64_t i = first; !error && i < cache->capacity && i - first < count; ++i) {
    if (!cache->dirty[i] || !cache->pages[i]) continue;
    cache->dirty[i] = 0;
    uint64_t offset = i * PAGE_SIZE;
    if (offset >= size) continue;
    uint64_t bytes = size - offset;
    if (bytes > PAGE_SIZE) bytes = PAGE_SIZE;
    int written = vfs_write(node, (uint32_t)offset, (uint32_t)bytes,
                            cache->pages[i]);
    if (written != (int)bytes) {
      cache->dirty[i] = 1;
      error = written < 0 && written != -1 ? written : -EIO;
    }
  }
  if (!error && flush_device)
    error = node->sync ? node->sync(node) : -ENOTSUP;
  file_io_lock_release();
  return error;
}

page_cache_t *page_cache_lookup(vfs_node_t *node) {
  if (!node || node->type != VFS_FILE || !node->mount) return NULL;
  preempt_disable();
  page_cache_t *cache = find_cache(node->mount, node->inode);
  if (cache) cache->ref_count++;
  preempt_enable();
  return cache;
}

static void copy_pages(page_cache_t *cache, uint32_t offset, uint32_t length,
                       uint8_t *buffer, bool into_cache) {
  uint64_t end = (uint64_t)offset + length;
  for (uint64_t cursor = offset; cursor < end;) {
    uint64_t index = cursor / PAGE_SIZE;
    uint64_t within = cursor % PAGE_SIZE;
    uint64_t chunk = PAGE_SIZE - within;
    if (chunk > end - cursor) chunk = end - cursor;
    if (page_cache_resident(cache, index)) {
      uint8_t *page = (uint8_t *)cache->pages[index] + within;
      uint8_t *bytes = buffer + (cursor - offset);
      if (into_cache) memcpy(page, bytes, chunk);
      else memcpy(bytes, page, chunk);
    }
    cursor += chunk;
  }
}

void page_cache_copy_out(page_cache_t *cache, uint32_t offset, uint32_t length,
                         uint8_t *buffer) {
  if (cache && buffer) copy_pages(cache, offset, length, buffer, false);
}

void page_cache_copy_in(page_cache_t *cache, uint32_t offset, uint32_t length,
                        const uint8_t *buffer) {
  if (cache && buffer)
    copy_pages(cache, offset, length, (uint8_t *)buffer, true);
}

void page_cache_truncate(page_cache_t *cache, uint32_t length) {
  if (!cache) return;
  for (uint32_t i = 0; i < cache->capacity; ++i) {
    if (!cache->pages[i]) continue;
    uint64_t offset = (uint64_t)i * PAGE_SIZE;
    if (offset >= length) {
      memset(cache->pages[i], 0, PAGE_SIZE);
      cache->dirty[i] = 0;
    } else if (offset + PAGE_SIZE > length) {
      uint64_t keep = length - offset;
      memset((uint8_t *)cache->pages[i] + keep, 0, PAGE_SIZE - keep);
    }
  }
}

bool page_cache_copy_resident(vfs_node_t *node, uint64_t index,
                              void *destination, uint32_t length) {
  if (!node || node->type != VFS_FILE || !node->mount || !destination ||
      length > PAGE_SIZE) return false;
  bool copied = false;
  preempt_disable();
  page_cache_t *cache = find_cache(node->mount, node->inode);
  if (cache && index < cache->capacity && cache->pages[index]) {
    memcpy(destination, cache->pages[index], length);
    copied = true;
  }
  preempt_enable();
  return copied;
}
