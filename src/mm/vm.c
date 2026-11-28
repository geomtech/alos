/* src/mm/vm.c - mmap sparse, protections et backing par processus
 *
 * Verrouillage SMP : process->vm_lock (spinlock IRQ-safe) protege
 * process->vm_areas et les modifications concurrentes de tables de pages.
 * Ordre des verrous : process->vm_lock -> g_kheap_lock -> g_pmm_lock.
 * Ne jamais dormir, ni acquerir file_io_lock, ni appeler vfs_read /
 * page_cache_fault / page_cache_writeback / copy_to_user / copy_from_user,
 * ni liberer une derniere reference de page_cache sous process->vm_lock. */
#include "vm.h"
#include "vmm.h"
#include "pmm.h"
#include "kheap.h"
#include "../include/mman.h"
#include "../include/errno.h"
#include "../include/memlayout.h"
#include "../include/string.h"
#include "../kernel/process.h"
#include "../kernel/klog.h"
#include "../kernel/uaccess.h"
#include "../fs/vfs.h"
#include "../fs/page_cache.h"
#include "../arch/x86_64/cpu.h"
#include "../kernel/kprof.h"

typedef struct vm_area {
  uint64_t start;
  uint64_t end;
  uint64_t offset;
  int prot;
  int max_prot;
  int flags;
  uint64_t file_backing_end;
  uint64_t image_read_ahead_end;
  bool zero_fill_tail;
  open_file_description_t *file;
  shm_object_t *shared;
  page_cache_t *cache;
  struct vm_area *next;
} vm_area_t;

/* Base du premier segment PT_LOAD des ELF statiques ALOS. */
#define USER_IMAGE_BASE 0x400000ULL

static bool prot_is_wx(int prot) {
  return (prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC);
}

/* RWX n'est accepte que pour un mapping MAP_JIT (allow_wx). */
static int protection_valid(int prot, bool allow_wx) {
  if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
  if (prot_is_wx(prot) && !allow_wx) return -EACCES;
  return 0;
}

static uint64_t jit_bytes(const process_t *process) {
  uint64_t total = 0;
  for (const vm_area_t *area = process->vm_areas; area; area = area->next)
    if (area->flags & MAP_JIT) total += area->end - area->start;
  return total;
}

static bool range_valid(uint64_t address, uint64_t length, uint64_t *end) {
  if (address < USER_MMAP_BASE || address >= USER_MMAP_END ||
      (address & (PAGE_SIZE - 1)) || length == 0 ||
      length > USER_MMAP_END - address) return false;
  *end = address + PAGE_ALIGN_UP(length);
  return *end <= USER_MMAP_END;
}

int vm_map_image_file(process_t *process, const char *path, uint64_t address,
                      uint64_t memory_size, uint64_t file_offset,
                      uint64_t file_size, int prot) {
  if (!process || !process->pml4 || !path || !memory_size ||
      address < USER_IMAGE_BASE || address >= USER_MMAP_BASE ||
      memory_size > USER_MMAP_BASE - address || file_size > memory_size ||
      file_offset > UINT32_MAX ||
      file_size > (uint64_t)UINT32_MAX + 1 - file_offset)
    return -EINVAL;

  uint64_t start = PAGE_ALIGN_DOWN(address);
  uint64_t address_delta = address - start;
  if (file_offset < address_delta ||
      (address_delta & (PAGE_SIZE - 1)) !=
          (file_offset & (PAGE_SIZE - 1)))
    return -EINVAL;
  uint64_t backing_offset = file_offset - address_delta;
  uint64_t end = PAGE_ALIGN_UP(address + memory_size);
  if (backing_offset > UINT32_MAX || file_offset > UINT32_MAX ||
      file_size > (uint64_t)UINT32_MAX + 1 - file_offset)
    return -EINVAL;

  vfs_node_t *node = vfs_open(path, VFS_O_RDONLY);
  if (!node || node->type != VFS_FILE ||
      file_offset + file_size > node->size) {
    if (node) vfs_close(node);
    return -ENOENT;
  }
  open_file_description_t *file =
      file_description_create(FILE_TYPE_FILE, VFS_O_RDONLY, node);
  if (!file) {
    vfs_close(node);
    return -ENOMEM;
  }
  vm_area_t *area = kmalloc(sizeof(*area));
  if (!area) {
    file_description_release(file);
    return -ENOMEM;
  }
  memset(area, 0, sizeof(*area));
  area->start = start;
  area->end = end;
  area->offset = backing_offset;
  area->prot = prot;
  area->max_prot = prot;
  area->flags = MAP_PRIVATE;
  area->file = file;
  area->file_backing_end = file_offset + file_size;
  area->zero_fill_tail = true;

  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  for (vm_area_t *current = process->vm_areas; current;
       current = current->next) {
    if (current->end <= start) continue;
    if (current->start >= end) break;
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    file_description_release(file);
    kfree(area);
    return -EEXIST;
  }
  vm_area_t **link = &process->vm_areas;
  while (*link && (*link)->start < start) link = &(*link)->next;
  area->next = *link;
  *link = area;
  spinlock_irqrestore(&process->vm_lock, vm_flags);
  return 0;
}

static uint64_t page_flags(int prot) {
  uint64_t flags = PAGE_USER;
  if (prot != PROT_NONE) flags |= PAGE_PRESENT;
  if (prot & PROT_WRITE) flags |= PAGE_RW;
  if (!(prot & PROT_EXEC)) flags |= PAGE_NX;
  return flags;
}

static vm_area_t *find_area(const process_t *process, uint64_t address) {
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    if (address < area->start) break;
    if (address < area->end) return area;
  }
  return NULL;
}

static void harvest_dirty(process_t *process, vm_area_t *area, uint64_t start,
                          uint64_t end, bool clear);
static void harvest_cache_mappers(page_cache_t *cache, uint64_t first,
                                  uint64_t count);

static int page_residency(process_t *process, uint64_t address) {
  page_directory_t *directory = (page_directory_t *)process->pml4;
  vmm_mapping_info_t mapping;
  if (!vmm_query_mapping(directory, address, &mapping) &&
      (mapping.raw_entry & PAGE_USER)) return 1;
  uint64_t entry = vmm_get_page_entry(directory, address);
  /* PROT_NONE garde le frame mais retire PAGE_PRESENT. */
  if ((entry & PAGE_USER) && (entry & PAGE_FRAME_MASK)) return 1;
  vm_area_t *area = find_area(process, address);
  if (!area) return -ENOMEM;
  /* Comme un page cache : resident meme si ce processus ne l'a pas mappe. */
  return area->cache && page_cache_resident(area->cache,
      (area->offset + PAGE_ALIGN_DOWN(address) - area->start) / PAGE_SIZE);
}

int vm_msync(process_t *process, uint64_t address, uint64_t length, int flags) {
  if ((address & (PAGE_SIZE - 1)) ||
      (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) ||
      ((flags & MS_ASYNC) && (flags & MS_SYNC)) ||
      !(flags & (MS_ASYNC | MS_SYNC))) return -EINVAL;
  if (!length) return 0;
  uint64_t pages = length / PAGE_SIZE + !!(length % PAGE_SIZE);
  if (!process || !process->pml4 || !is_user_address(address) ||
      pages > (UINT64_MAX - address) / PAGE_SIZE ||
      !is_user_address(address + pages * PAGE_SIZE - 1)) return -ENOMEM;
  uint64_t end = address + pages * PAGE_SIZE;
  for (uint64_t cursor = address; cursor < end;) {
    uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
    vm_area_t *area = find_area(process, cursor);
    if (area) {
      uint64_t next = area->end < end ? area->end : end;
      if (area->cache) {
        /* MS_ASYNC ecrit aussi immediatement ; MS_SYNC vide en plus le cache
         * disque. MS_INVALIDATE est sans effet : le cache est la seule copie
         * partagee coherente du fichier. */
        page_cache_t *cache = area->cache;
        uint64_t first = (area->offset + cursor - area->start) / PAGE_SIZE;
        uint64_t count = (next - cursor) / PAGE_SIZE;
        harvest_dirty(process, area, cursor, next, true);
        page_cache_retain(cache);
        spinlock_irqrestore(&process->vm_lock, vm_flags);
        harvest_cache_mappers(cache, first, count);
        int error = page_cache_writeback(cache, first, count, flags & MS_SYNC);
        page_cache_release(cache);
        if (error) return error;
        cursor = next;
        continue;
      }
      /* Les SHM sont des frames coherents ; les fichiers prives ne s'ecrivent
       * pas vers le backing. Leur invalidation n'est pas implemente ici. */
      bool reject = area->file && (flags & MS_INVALIDATE);
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      if (reject) return -ENOTSUP;
      cursor = next;
    } else {
      if (page_residency(process, cursor) < 0) {
        spinlock_irqrestore(&process->vm_lock, vm_flags);
        return -ENOMEM;
      }
      bool legacy_shared = false;
      for (unsigned i = 0; i < SHM_MAX_MAPPINGS; ++i) {
        const shm_process_mapping_t *mapping = &process->shm_mappings[i];
        if (mapping->object && cursor >= mapping->address &&
            cursor - mapping->address < mapping->size) {
          uint64_t mapping_end = mapping->address + mapping->size;
          cursor = mapping_end < end ? mapping_end : end;
          legacy_shared = true;
          break;
        }
      }
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      /* Une PTE user ne prouve pas un backing RAM coherent : les mappings
       * externes peuvent notamment etre du framebuffer ou MMIO. */
      if (!legacy_shared) return -ENOTSUP;
    }
  }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return 0;
}

int vm_mincore(process_t *process, uint64_t address, uint64_t length,
                unsigned char *vector) {
  if (address & (PAGE_SIZE - 1)) return -EINVAL;
  if (!length) return 0;
  uint64_t pages = length / PAGE_SIZE + !!(length % PAGE_SIZE);
  if (!process || !process->pml4 || !is_user_address(address) ||
      pages > (UINT64_MAX - address) / PAGE_SIZE ||
      !is_user_address(address + pages * PAGE_SIZE - 1)) return -ENOMEM;
  if (!user_range_valid(vector, pages, true)) return -EFAULT;

  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  for (uint64_t i = 0; i < pages; ++i) {
    if (page_residency(process, address + i * PAGE_SIZE) < 0) {
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      return -ENOMEM;
    }
  }
  spinlock_irqrestore(&process->vm_lock, vm_flags);

  unsigned char chunk[256];
  for (uint64_t offset = 0; offset < pages;) {
    size_t count = pages - offset < sizeof(chunk)
        ? (size_t)(pages - offset) : sizeof(chunk);
    vm_flags = spinlock_irqsave(&process->vm_lock);
    for (size_t i = 0; i < count; ++i) {
      int resident = page_residency(process, address + (offset + i) * PAGE_SIZE);
      if (resident < 0) {
        spinlock_irqrestore(&process->vm_lock, vm_flags);
        return resident;
      }
      chunk[i] = (unsigned char)resident;
    }
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    if (copy_to_user(vector + offset, chunk, count)) return -EFAULT;
    offset += count;
  }
  return 0;
}

static void retain_backing(vm_area_t *area) {
  file_description_retain(area->file);
  shm_retain(area->shared);
  page_cache_retain(area->cache);
}

static void free_area(vm_area_t *area) {
  page_cache_release(area->cache);
  file_description_release(area->file);
  shm_release(area->shared);
  kfree(area);
}

/* Reporte les bits D materiels d'une region MAP_SHARED de fichier dans le
 * cache ; clear les efface pour detecter les ecritures suivantes. */
static void harvest_dirty(process_t *process, vm_area_t *area, uint64_t start,
                          uint64_t end, bool clear) {
  if (!area->cache || !(area->max_prot & PROT_WRITE) || !process->pml4) return;
  if (start < area->start) start = area->start;
  if (end > area->end) end = area->end;
  page_directory_t *dir = (page_directory_t *)process->pml4;
  for (uint64_t page = start; page < end; page += PAGE_SIZE) {
    uint64_t entry = vmm_get_page_entry(dir, page);
    if (!(entry & PAGE_DIRTY)) continue;
    page_cache_mark_dirty(area->cache,
                          (area->offset + page - area->start) / PAGE_SIZE);
    if (clear) vmm_test_and_clear_dirty(dir, page);
  }
}

/* Sans reverse map, msync parcourt tous les processus pour reporter dans le
 * cache les bits D des pages [first, first + count) mappees ailleurs. Effacer
 * un bit D d'un espace inactif est sur en UP sans PCID : le rechargement de
 * CR3 au prochain switch vide ses entrees TLB (SMP exigerait un shootdown).
 * Aucun appel bloquant : la liste et les regions restent stables sous cli. */
static void harvest_cache_mappers(page_cache_t *cache, uint64_t first,
                                  uint64_t count) {
  uint64_t last = count > UINT64_MAX - first ? UINT64_MAX : first + count;
  uint64_t *kernel_dir = (uint64_t *)vmm_get_kernel_directory();
  uint64_t irq;
  asm volatile("pushfq; popq %0; cli" : "=r"(irq) : : "memory");
  process_t *owner = process_list;
  if (owner) do {
    if (owner->pml4 && owner->pml4 != kernel_dir) {
      uint64_t vm_flags = spinlock_irqsave(&owner->vm_lock);
      for (vm_area_t *area = owner->vm_areas; area; area = area->next) {
        if (area->cache != cache) continue;
        uint64_t area_first = area->offset / PAGE_SIZE;
        uint64_t area_last = area_first + (area->end - area->start) / PAGE_SIZE;
        uint64_t low = first > area_first ? first : area_first;
        uint64_t high = last < area_last ? last : area_last;
        if (low >= high) continue;
        harvest_dirty(owner, area, area->start + (low - area_first) * PAGE_SIZE,
                      area->start + (high - area_first) * PAGE_SIZE, true);
      }
      spinlock_irqrestore(&owner->vm_lock, vm_flags);
    }
    owner = owner->next;
  } while (owner && owner != process_list);
  asm volatile("pushq %0; popfq" : : "r"(irq) : "memory", "cc");
}

int vm_sync_file(open_file_description_t *file) {
  if (!file || file->type != FILE_TYPE_FILE) return 0;
  page_cache_t *cache = page_cache_lookup(file->vfs_node);
  if (!cache) return 0;
  harvest_cache_mappers(cache, 0, UINT64_MAX);
  /* La writeback prend file_io_lock elle-meme ; la reference est rendue
   * apres, hors verrou, car une derniere release ecrit aussi sous ce verrou. */
  int error = page_cache_writeback(cache, 0, UINT64_MAX, false);
  page_cache_release(cache);
  return error;
}

/* Les deux allocations precedant les splits evitent une modification partielle. */
static int split_range(process_t *process, uint64_t start, uint64_t end) {
  vm_area_t *left = find_area(process, start);
  vm_area_t *right = find_area(process, end);
  vm_area_t *a = NULL;
  vm_area_t *b = NULL;
  if (left && left->start != start) {
    a = kmalloc(sizeof(*a));
    if (!a) return -ENOMEM;
  }
  if (right && right->start != end) {
    b = kmalloc(sizeof(*b));
    if (!b) {
      kfree(a);
      return -ENOMEM;
    }
  }
  if (a) {
    *a = *left;
    a->offset += start - left->start;
    a->start = start;
    left->end = start;
    left->next = a;
    retain_backing(a);
    if (right == left) right = a;
  }
  if (b) {
    *b = *right;
    b->offset += end - right->start;
    b->start = end;
    right->end = end;
    right->next = b;
    retain_backing(b);
  }
  return 0;
}

static bool range_covered(process_t *process, uint64_t start, uint64_t end) {
  uint64_t cursor = start;
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    if (area->end <= cursor) continue;
    if (area->start > cursor) return false;
    cursor = area->end;
    if (cursor >= end) return true;
  }
  return false;
}

static void merge_areas(process_t *process) {
  vm_area_t *area = process->vm_areas;
  while (area && area->next) {
    vm_area_t *next = area->next;
    bool offset_matches = (!area->file && !area->shared) ||
        area->offset + area->end - area->start == next->offset;
    if (area->end == next->start && area->prot == next->prot &&
        area->max_prot == next->max_prot &&
        area->flags == next->flags && area->file == next->file &&
        area->shared == next->shared && area->cache == next->cache &&
        offset_matches) {
      area->end = next->end;
      area->next = next->next;
      free_area(next);
    } else {
      area = next;
    }
  }
}

static void free_area_list(vm_area_t *list) {
  while (list) {
    vm_area_t *area = list;
    list = area->next;
    free_area(area);
  }
}

static vm_area_t *remove_range_locked(process_t *process, uint64_t start,
                                      uint64_t end) {
  vm_area_t **link = &process->vm_areas;
  vm_area_t *removed = NULL;
  while (*link) {
    vm_area_t *area = *link;
    if (area->start >= start && area->end <= end) {
      harvest_dirty(process, area, area->start, area->end, false);
      uint64_t released =
          vmm_resident_pages((page_directory_t *)process->pml4,
                             area->start, area->end);
      vmm_update_range((page_directory_t *)process->pml4, area->start,
                        area->end, 0, true);
      process_note_resident_pages(process, -(int64_t)released);
      *link = area->next;
      area->next = removed;
      removed = area;
    } else {
      link = &area->next;
    }
  }
  return removed;
}

static uint64_t find_gap(process_t *process, uint64_t hint, uint64_t size) {
  uint64_t cursor = hint;
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    if (area->end <= cursor) continue;
    if (area->start > cursor && size <= area->start - cursor) return cursor;
    cursor = area->end;
  }
  return size <= USER_MMAP_END - cursor ? cursor : 0;
}

static uint64_t find_slot(process_t *process, uint64_t hint, uint64_t size) {
  uint64_t cursor = hint;
  while (cursor < USER_MMAP_END) {
    uint64_t address = find_gap(process, cursor, size);
    if (!address) return 0;
    uint64_t occupied = vmm_first_occupied_end(
        (page_directory_t *)process->pml4, address, address + size);
    if (!occupied) return address;
    cursor = occupied;
  }
  return 0;
}

static bool has_external_mapping(process_t *process, uint64_t start,
                                  uint64_t end) {
  page_directory_t *dir = (page_directory_t *)process->pml4;
  uint64_t cursor = start;
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    if (area->end <= cursor) continue;
    if (area->start >= end) break;
    if (area->start > cursor &&
        vmm_first_occupied_end(dir, cursor, area->start)) return true;
    cursor = area->end;
    if (cursor >= end) return false;
  }
  return cursor < end && vmm_first_occupied_end(dir, cursor, end) != 0;
}

/* Journal des échecs mmap/munmap/mprotect/madvise (64 premiers) : un
 * allocateur comme PartitionAlloc transforme un refus en arrêt « out of
 * memory » sans dire quel appel a échoué. */
void vm_log_failure(const char *op, int64_t error, uint64_t address,
                    uint64_t length, uint64_t arg) {
  static uint32_t logged;
  if (error >= 0 || __atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) >= 64)
    return;
  char line[160];
  char *p = line;
  const char *digits = "0123456789abcdef";
  for (const char *q = op; *q; q++) *p++ = *q;
  const char *labels[4] = {" err=-", " addr=0x", " len=0x", " arg=0x"};
  uint64_t values[4] = {(uint64_t)-error, address, length, arg};
  for (int i = 0; i < 4; i++) {
    for (const char *q = labels[i]; *q; q++) *p++ = *q;
    char tmp[20];
    int n = 0;
    uint64_t v = values[i];
    uint64_t base = i == 0 ? 10 : 16;
    do { tmp[n++] = digits[v % base]; v /= base; } while (v);
    while (n) *p++ = tmp[--n];
  }
  *p = 0;
  KLOG_WARN("VM", line);
}

int64_t vm_mmap(process_t *process, uint64_t address, uint64_t length,
                 int prot, int flags, int fd, int64_t offset) {
  if (!process || !process->pml4) return -EINVAL;
  int supported = MAP_PRIVATE | MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED |
                  MAP_FIXED_NOREPLACE | MAP_NORESERVE | MAP_JIT;
  if (flags & ~supported) return -ENOTSUP;
  bool jit = flags & MAP_JIT;
  int error = protection_valid(prot, jit);
  if (error) return error;
  int kind = flags & (MAP_PRIVATE | MAP_SHARED);
  if (kind != MAP_PRIVATE && kind != MAP_SHARED) return -EINVAL;
  /* MAP_JIT : anonyme prive uniquement, jamais SHM ni fichier. */
  if (jit && (kind != MAP_PRIVATE || !(flags & MAP_ANONYMOUS))) return -EINVAL;
  if (!length || length > USER_MMAP_END - USER_MMAP_BASE ||
      offset < 0 || ((uint64_t)offset & (PAGE_SIZE - 1))) return -EINVAL;
  uint64_t size = PAGE_ALIGN_UP(length);
  uint64_t end = 0;
  bool fixed = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
  if (fixed && !range_valid(address, length, &end)) return -EINVAL;
  if (jit && size > ALOS_JIT_MAX_BYTES) {
    KLOG_WARN_HEX64("VM", "MAP_JIT refused: over cap, size", size);
    return -ENOMEM;
  }

  vm_area_t *area = kmalloc(sizeof(*area));
  if (!area) return -ENOMEM;
  memset(area, 0, sizeof(*area));
  area->offset = (uint64_t)offset;
  area->prot = prot;
  area->max_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
  area->flags = flags & (MAP_PRIVATE | MAP_SHARED | MAP_ANONYMOUS | MAP_JIT);

  if (flags & MAP_ANONYMOUS) {
    area->offset = 0;
    if (kind == MAP_SHARED) {
      area->shared = shm_create(size);
      if (!area->shared) error = -ENOMEM;
    }
  } else {
    open_file_description_t *file = file_table_acquire(process->fd_table, fd);
    if (!file) error = -EBADF;
    else if (file->type == FILE_TYPE_SHM) {
      area->max_prot = PROT_READ;
      if ((file->flags & O_ACCMODE) == O_RDWR)
        area->max_prot |= PROT_WRITE;
      if ((prot & ~area->max_prot) ||
          (file->flags & O_ACCMODE) == O_WRONLY) {
        error = -EACCES;
      } else if ((uint64_t)offset > shm_size(file->shm_object) ||
          size > shm_size(file->shm_object) - (uint64_t)offset) {
        error = -EINVAL;
      } else {
        area->shared = file->shm_object;
        shm_retain(area->shared);
      }
      file_description_release(file);
    } else if (file->type != FILE_TYPE_FILE ||
               ((vfs_node_t *)file->vfs_node)->type != VFS_FILE) {
      error = -ENOTSUP;
      file_description_release(file);
    } else if ((file->flags & O_ACCMODE) == O_WRONLY) {
      error = -EACCES;
      file_description_release(file);
    } else if ((uint64_t)offset > UINT32_MAX ||
               size > (uint64_t)UINT32_MAX + 1 - (uint64_t)offset) {
      error = -EINVAL;
      file_description_release(file);
    } else if (kind == MAP_SHARED) {
      /* Le droit d'ecriture partage suit le mode d'ouverture, y compris
       * pour un mprotect ulterieur. */
      area->max_prot = PROT_READ | PROT_EXEC;
      if ((file->flags & O_ACCMODE) == O_RDWR) area->max_prot |= PROT_WRITE;
      if (prot & ~area->max_prot) error = -EACCES;
      else error = page_cache_acquire(file, (uint64_t)offset + size,
                                      &area->cache);
      if (!error) {
        area->file = file; /* reference transferee */
      } else {
        file_description_release(file);
      }
    } else {
      area->file = file; /* reference transferee */
    }
  }
  if (error) {
    free_area(area);
    return error;
  }

  vm_area_t *removed = NULL;
  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  if (jit && jit_bytes(process) > ALOS_JIT_MAX_BYTES - size) {
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    KLOG_WARN_HEX64("VM", "MAP_JIT refused: over cap, size", size);
    free_area(area);
    return -ENOMEM;
  }
  if (fixed) {
    if ((flags & MAP_FIXED_NOREPLACE) &&
        find_gap(process, address, size) != address) {
      error = -EEXIST;
    } else if (has_external_mapping(process, address, end)) {
      error = (flags & MAP_FIXED_NOREPLACE) ? -EEXIST : -EINVAL;
    } else {
      error = split_range(process, address, end);
    }
  } else {
    uint64_t hint = PAGE_ALIGN_DOWN(address);
    if (hint < USER_MMAP_BASE || hint >= USER_MMAP_END)
      hint = USER_MMAP_BASE;
    address = find_slot(process, hint, size);
    if (!address) address = find_slot(process, USER_MMAP_BASE, size);
    if (!address) error = -ENOMEM;
    else end = address + size;
  }
  if (error) {
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    free_area(area);
    return error;
  }

  area->start = address;
  area->end = end;
  if (fixed) removed = remove_range_locked(process, address, end);
  vm_area_t **link = &process->vm_areas;
  while (*link && (*link)->start < address) link = &(*link)->next;
  area->next = *link;
  *link = area;
  merge_areas(process);
  spinlock_irqrestore(&process->vm_lock, vm_flags);

  /* Liberer hors vm_lock : une derniere ref de cache peut ecrire sur disque. */
  free_area_list(removed);
  return (int64_t)address;
}

int vm_munmap(process_t *process, uint64_t address, uint64_t length) {
  uint64_t end;
  if (!process || !range_valid(address, length, &end)) return -EINVAL;
  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  int error = split_range(process, address, end);
  if (error) {
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    return error;
  }
  vm_area_t *removed = remove_range_locked(process, address, end);
  merge_areas(process);
  spinlock_irqrestore(&process->vm_lock, vm_flags);
  free_area_list(removed);
  return 0;
}

/* vm_lock détenu : la variante AP ne modifie que des régions sans PTE. */
static int protect_mmap_locked(process_t *process, page_directory_t *dir,
                               uint64_t start, uint64_t end, int prot,
                               bool update_ptes) {
  if (!range_covered(process, start, end)) return -ENOMEM;
  for (vm_area_t *area = find_area(process, start); area && area->start < end;
       area = area->next) {
    if ((prot & ~area->max_prot) ||
        (prot_is_wx(prot) && !(area->flags & MAP_JIT)))
      return -EACCES;
  }
  int error = split_range(process, start, end);
  if (error) return error;
  for (vm_area_t *area = find_area(process, start); area && area->start < end;
       area = area->next)
    area->prot = prot;
  if (update_ptes) vmm_update_range(dir, start, end, page_flags(prot), false);
  merge_areas(process);
  return 0;
}

int vm_mprotect(process_t *process, uint64_t address, uint64_t length,
                 int prot) {
  uint64_t end;
  int error = protection_valid(prot, true);
  if (error) return error;
  if (process && address >= USER_IMAGE_BASE && address < process->heap_start) {
    /* Image ELF statique (segments charges eagerment, hors vm_areas) :
     * mprotect ne peut que changer R/W/NONE de pages presentes ; PROT_EXEC
     * n'est pas accorde ici, l'image n'etant pas un mapping suivi. */
    if (prot & PROT_EXEC) return -EACCES;
    if (length == 0 || (address & (PAGE_SIZE - 1)) ||
        length > process->heap_start - address) return -EINVAL;
    end = address + PAGE_ALIGN_UP(length);
    if (end > process->heap_start) return -ENOMEM;
    uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
    page_directory_t *dir = (page_directory_t *)process->pml4;
    if (vmm_resident_pages(dir, address, end) != (end - address) / PAGE_SIZE) {
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      return -ENOMEM;
    }
    vmm_update_range(dir, address, end, page_flags(prot), false);
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    return 0;
  }
  if (!process || !range_valid(address, length, &end)) return -EINVAL;
  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  error = protect_mmap_locked(process, (page_directory_t *)process->pml4,
                             address, end, prot, true);
  spinlock_irqrestore(&process->vm_lock, vm_flags);
  return error;
}

bool vm_try_ap_mprotect(process_t *process, uint64_t address, uint64_t length,
                        int prot, int *out_result) {
  uint64_t end;
  /* Borner la marche des tables pendant que les interruptions sont masquées. */
  if (!process || !process->pml4 || length > 16 * 1024 * 1024 ||
      !range_valid(address, length, &end))
    return false;
  int error = protection_valid(prot, true);
  if (error) {
    return false; /* le BSP refait l'appel et journalise l'échec */
  }
  if (!spinlock_trylock(&process->vm_lock)) return false;
  page_directory_t *dir = (page_directory_t *)process->pml4;
  /* Les backings fichier peuvent avoir un fault-in BSP en cours hors verrou.
   * Restreindre le chemin AP aux mappings anonymes privés. */
  for (vm_area_t *area = process->vm_areas; area && area->start < end;
       area = area->next) {
    if (area->end <= address) continue;
    if (!(area->flags & MAP_ANONYMOUS) || !(area->flags & MAP_PRIVATE) ||
        area->file || area->shared || area->cache) {
      spinlock_unlock(&process->vm_lock);
      return false;
    }
  }
  if (vmm_first_occupied_end(dir, address, end)) {
    spinlock_unlock(&process->vm_lock);
    return false;
  }
  int result = protect_mmap_locked(process, dir, address, end, prot, false);
  spinlock_unlock(&process->vm_lock);
  /* Échec : le BSP refait l'appel (sans effet partiel ici) et le journalise. */
  if (result < 0) return false;
  *out_result = result;
  return true;
}

int vm_madvise(process_t *process, uint64_t address, uint64_t length,
               int advice) {
  uint64_t end;
  if (!process || !range_valid(address, length, &end)) return -EINVAL;
  if (advice != MADV_DONTNEED) return -ENOTSUP;
  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  if (!range_covered(process, address, end)) {
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    return -ENOMEM;
  }
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    if (area->start >= end) break;
    if (area->end <= address) continue;
    if ((area->flags & MAP_SHARED) && !area->cache) {
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      return -ENOTSUP;
    }
  }
  /* MAP_SHARED de fichier : retire seulement les PTE, les pages restent dans
   * le cache (et leurs modifications seront ecrites). */
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    if (area->start >= end) break;
    if (area->end > address) harvest_dirty(process, area, address, end, false);
  }
  uint64_t released =
      vmm_resident_pages((page_directory_t *)process->pml4, address, end);
  vmm_update_range((page_directory_t *)process->pml4, address, end, 0, true);
  process_note_resident_pages(process, -(int64_t)released);
  spinlock_irqrestore(&process->vm_lock, vm_flags);
  return 0;
}

bool vm_try_ap_mmap_anon(process_t *process, uint64_t address, uint64_t length,
                         int prot, int flags, int64_t *out_result) {
  if (!process || !process->pml4 || !out_result) return false;
  if (!(flags & MAP_ANONYMOUS) || !(flags & MAP_PRIVATE) ||
      (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)))
    return false;
  int supported = MAP_PRIVATE | MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED |
                  MAP_FIXED_NOREPLACE | MAP_NORESERVE | MAP_JIT;
  if (flags & ~supported) {
    return false; /* le BSP refait l'appel et journalise l'échec */
  }
  bool jit = (flags & MAP_JIT) != 0;
  int error = protection_valid(prot, jit);
  if (error) {
    return false; /* le BSP refait l'appel et journalise l'échec */
  }
  if ((flags & (MAP_PRIVATE | MAP_SHARED)) != MAP_PRIVATE ||
      !length || length > USER_MMAP_END - USER_MMAP_BASE) {
    return false; /* le BSP refait l'appel et journalise l'échec */
  }
  uint64_t size = PAGE_ALIGN_UP(length);
  if (jit && size > ALOS_JIT_MAX_BYTES) return false; /* laisser le BSP logger */

  vm_area_t *area = kmalloc(sizeof(*area));
  if (!area) return false;
  memset(area, 0, sizeof(*area));
  area->offset = 0;
  area->prot = prot;
  area->max_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
  area->flags = flags & (MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT);

  /* Trylock uniquement : évite tout deadlock AB-BA si le BSP tient vm_lock
   * pendant un TLB shootdown en attente d'un ack de cet AP (IF=0). */
  if (!spinlock_trylock(&process->vm_lock)) {
    kfree(area);
    return false;
  }
  if (jit && jit_bytes(process) > ALOS_JIT_MAX_BYTES - size) {
    spinlock_unlock(&process->vm_lock);
    kfree(area);
    return false;
  }
  uint64_t hint = PAGE_ALIGN_DOWN(address);
  if (hint < USER_MMAP_BASE || hint >= USER_MMAP_END)
    hint = USER_MMAP_BASE;
  uint64_t mapped = find_slot(process, hint, size);
  if (!mapped) mapped = find_slot(process, USER_MMAP_BASE, size);
  if (!mapped) {
    spinlock_unlock(&process->vm_lock);
    kfree(area);
    return false; /* le BSP refait l'appel et journalise l'échec */
  }
  area->start = mapped;
  area->end = mapped + size;
  vm_area_t **link = &process->vm_areas;
  while (*link && (*link)->start < mapped) link = &(*link)->next;
  area->next = *link;
  *link = area;
  merge_areas(process);
  spinlock_unlock(&process->vm_lock);

  *out_result = (int64_t)mapped;
  return true;
}

bool vm_try_ap_anon_fault(process_t *process, uint64_t cr2,
                          uint64_t error_code) {
  if (!process || !process->pml4) return false;
  /* Uniquement faute non-présente utilisateur, sans bit réservé. */
  if ((error_code & 1) || (error_code & 8) || !(error_code & 4)) return false;
  if (!is_user_address(cr2)) return false;

  /* vm_lock n'est tenu que brièvement (les lectures disque se font hors
   * verrou) : patienter un peu coûte moins qu'un transfert vers le BSP. */
  bool locked = false;
  for (int spin = 0; spin < 4096; spin++) {
    if (spinlock_trylock(&process->vm_lock)) { locked = true; break; }
    __asm__ volatile("pause");
  }
  if (!locked) return false;

  vm_area_t *area = find_area(process, cr2);
  /* Vue MAP_SHARED d'un objet shm (PartitionAlloc, mémoire partagée de
   * Chromium) : les pages existent déjà, la région retient l'objet et
   * vm_lock empêche son démontage ; il suffit d'installer la PTE. */
  bool shm_view = area && area->shared && !area->file && !area->cache &&
                  (area->flags & MAP_SHARED);
  if (!area || (!shm_view &&
                (area->file || area->shared || area->cache ||
                 !(area->flags & MAP_ANONYMOUS) ||
                 !(area->flags & MAP_PRIVATE))) ||
      area->prot == PROT_NONE ||
      ((error_code & 2) && !(area->prot & PROT_WRITE)) ||
      ((error_code & 16) && !(area->prot & PROT_EXEC))) {
    spinlock_unlock(&process->vm_lock);
    return false;
  }

  uint64_t page = PAGE_ALIGN_DOWN(cr2);
  page_directory_t *dir = (page_directory_t *)process->pml4;
  if (vmm_get_page_entry(dir, page) != 0) {
    /* Déjà mappée par un autre CPU : invalider le TLB local et reprendre. */
    invlpg(page);
    spinlock_unlock(&process->vm_lock);
    return true;
  }

  if (shm_view) {
    uint64_t phys = shm_page_physical(
        area->shared, (area->offset + page - area->start) / PAGE_SIZE);
    if (!phys ||
        vmm_map_page_in_dir(dir, phys, page, page_flags(area->prot)) != 0) {
      spinlock_unlock(&process->vm_lock);
      return false; /* le BSP décide (SIGBUS, ENOMEM...) */
    }
    process_note_resident_pages(process, 1);
    spinlock_unlock(&process->vm_lock);
    kprof_fault(KPROF_PF_AP_SHM);
    return true;
  }

  void *allocation = pmm_alloc_block();
  if (!allocation) {
    spinlock_unlock(&process->vm_lock);
    return false;
  }
  memset(allocation, 0, PAGE_SIZE);
  uint64_t phys = pmm_virt_to_phys(allocation);
  uint64_t flags = page_flags(area->prot) | PAGE_OWNED;
  if (vmm_map_page_in_dir(dir, phys, page, flags) != 0) {
    pmm_free_block(allocation);
    spinlock_unlock(&process->vm_lock);
    return false;
  }
  process_note_resident_pages(process, 1);
  spinlock_unlock(&process->vm_lock);
  kprof_fault(KPROF_PF_AP_ANON);
  return true;
}

vm_fault_result_t vm_handle_fault(process_t *process, uint64_t address,
                                  uint64_t error_code) {
  if (!process || !process->pml4 || (error_code & 8))
    return VM_FAULT_UNHANDLED;
  if (error_code & 1) {
    /* Seule faute de protection traitee : ecriture sur page copy-on-write. */
    if (!(error_code & 2)) return VM_FAULT_UNHANDLED;
    kprof_fault(KPROF_PF_COW);
    preempt_disable();
    uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
    int error = vmm_cow_break((page_directory_t *)process->pml4, address);
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    preempt_enable();
    if (error == -ENOMEM) KLOG_ERROR("VM", "Out of memory breaking copy-on-write page");
    return error == 0 ? VM_FAULT_HANDLED : VM_FAULT_UNHANDLED;
  }
  preempt_disable();
  uint64_t page = PAGE_ALIGN_DOWN(address);
  page_directory_t *dir = (page_directory_t *)process->pml4;
  vm_fault_result_t result = VM_FAULT_UNHANDLED;

  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  vm_area_t *area = find_area(process, address);
  if (!area || area->prot == PROT_NONE ||
      ((error_code & 2) && !(area->prot & PROT_WRITE)) ||
      ((error_code & 16) && !(area->prot & PROT_EXEC))) {
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    preempt_enable();
    kprof_fault(KPROF_PF_BAD);
    return VM_FAULT_UNHANDLED;
  }
  if (vmm_get_page_entry(dir, page) != 0) {
    /* Une autre unite a pu satisfaire la meme faute entre l'entree
     * exceptionnelle et la recherche de la region. */
    kprof_fault(KPROF_PF_RACE);
    invlpg(page);
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    preempt_enable();
    return VM_FAULT_HANDLED;
  }

  /* Copier les champs utiles et retenir les backings avant de relacher
   * vm_lock pour pouvoir effectuer les lectures VFS/page_cache hors verrou. */
  uint64_t area_start = area->start;
  uint64_t area_end = area->end;
  uint64_t area_offset = area->offset;
  int area_prot = area->prot;
  int area_flags = area->flags;
  uint64_t file_backing_end = area->file_backing_end;
  bool zero_fill_tail = area->zero_fill_tail;
  open_file_description_t *file = area->file;
  uint64_t image_read_size = 0;
  uint64_t read_base = page;
  /* Fichier privé (icudtl.dat, .pak, polices de Chromium) : même lecture
   * groupée, tant qu'aucune vue MAP_SHARED n'a de pages plus récentes que le
   * disque et seulement jusqu'à la fin du fichier (au-delà : SIGBUS). */
  bool private_file = file && !zero_fill_tail && !area->shared &&
                      !area->cache && (area_flags & MAP_PRIVATE) &&
                      !page_cache_exists(file->vfs_node);
  if (private_file) {
    uint64_t file_size = ((vfs_node_t *)file->vfs_node)->size;
    if (area_offset + page - area_start >= file_size) {
      private_file = false; /* faute au-delà de l'EOF : chemin page par page */
    } else {
      file_backing_end = file_size;
      uint64_t eof_end = area_start + PAGE_ALIGN_UP(file_size) - area_offset;
      if (eof_end < area_end) area_end = eof_end;
    }
  }
  if ((zero_fill_tail || private_file) && file) {
    /* Lecture autour de la faute (read-around de Linux, filemap_fault) :
     * fenêtre de 128 Kio alignée contenant la page, soit une rafale DMA ATA.
     * Le code d'un gros binaire (content_shell) est touché par sauts : lire
     * seulement vers l'avant laissait une faute, donc un aller-retour disque
     * servi par le BSP, toutes les 8 pages. */
    const uint64_t window = 32 * PAGE_SIZE;
    read_base = page & ~(window - 1);
    if (read_base < area_start) read_base = area_start;
    image_read_size = window - (read_base & (window - 1));
    if (image_read_size > area_end - read_base)
      image_read_size = area_end - read_base;
    area->image_read_ahead_end = read_base + image_read_size;
  }
  shm_object_t *shared = area->shared;
  page_cache_t *cache = area->cache;
  file_description_retain(file);
  shm_retain(shared);
  page_cache_retain(cache);
  spinlock_irqrestore(&process->vm_lock, vm_flags);

  void *allocation = NULL;
  kprof_fault(image_read_size ? KPROF_PF_READAROUND
              : cache ? KPROF_PF_CACHE
              : shared ? ((area_flags & MAP_SHARED) ? KPROF_PF_SHM
                                                    : KPROF_PF_SHM_PRIVATE)
              : file ? KPROF_PF_FILE : KPROF_PF_ANON);
  if (image_read_size) {
    uint64_t read_size = image_read_size;
    uint8_t *buffer = kmalloc(read_size);
    if (!buffer && read_size > PAGE_SIZE) {
      read_size = PAGE_SIZE;
      read_base = page;
      buffer = kmalloc(read_size);
    }
    if (!buffer) goto failure;
    uint64_t backing_offset = area_offset + read_base - area_start;
    uint64_t backing_bytes = 0;
    if (backing_offset < file_backing_end)
      backing_bytes = file_backing_end - backing_offset;
    if (backing_bytes > read_size) backing_bytes = read_size;
    if (backing_bytes) {
      int read = vfs_read(file->vfs_node, (uint32_t)backing_offset,
                          (uint32_t)backing_bytes, buffer);
      if (read != (int)backing_bytes && read_size > PAGE_SIZE) {
        /* Une erreur dans le préchargement laisse une chance à la page demandée. */
        read_size = PAGE_SIZE;
        read_base = page;
        backing_offset = area_offset + page - area_start;
        backing_bytes = backing_offset < file_backing_end
                            ? file_backing_end - backing_offset : 0;
        if (backing_bytes > PAGE_SIZE) backing_bytes = PAGE_SIZE;
        read = backing_bytes
                   ? vfs_read(file->vfs_node, (uint32_t)backing_offset,
                              (uint32_t)backing_bytes, buffer)
                   : 0;
      }
      if (read != (int)backing_bytes) {
        kfree(buffer);
        goto failure;
      }
    }
    memset(buffer + backing_bytes, 0, read_size - backing_bytes);
    uint64_t mapped = 0;
    for (uint64_t offset = 0; offset < read_size; offset += PAGE_SIZE) {
      uint64_t target = read_base + offset;
      void *page_alloc = pmm_alloc_block();
      if (!page_alloc) {
        if (target == page) {
          kfree(buffer);
          goto failure;
        }
        continue; /* la page fautive peut encore suivre dans la fenêtre */
      }
      memcpy(page_alloc, buffer + offset, PAGE_SIZE);
      uint64_t phys = pmm_virt_to_phys(page_alloc);
      vm_flags = spinlock_irqsave(&process->vm_lock);
      if (vmm_get_page_entry(dir, target) != 0) {
        spinlock_irqrestore(&process->vm_lock, vm_flags);
        pmm_free_block(page_alloc);
        if (target == page) mapped++;
        continue;
      }
      if (vmm_map_page_in_dir(dir, phys, target,
                              page_flags(area_prot) | PAGE_OWNED) != 0) {
        spinlock_irqrestore(&process->vm_lock, vm_flags);
        pmm_free_block(page_alloc);
        if (target == page) {
          kfree(buffer);
          goto failure;
        }
        continue;
      }
      process_note_resident_pages(process, 1);
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      mapped++;
    }
    kfree(buffer);
    if (!mapped) goto failure;
    result = VM_FAULT_HANDLED;
    goto done;
  }
  uint64_t backing_offset = area_offset + page - area_start;
  uint64_t flags = page_flags(area_prot);
  uint64_t phys;
  if (cache) {
    int error = page_cache_fault(cache, backing_offset / PAGE_SIZE, &phys);
    /* Au-dela de l'EOF ou lecture VFS courte/en erreur : comme le chemin
     * prive, la faute devient une erreur de backing (statut 135). */
    if (error == -EFAULT || error == -EIO) result = VM_FAULT_BACKING_ERROR;
    if (error == -EFAULT) goto done;
    if (error) goto failure;
  } else if (shared && (area_flags & MAP_SHARED)) {
    phys = shm_page_physical(shared, backing_offset / PAGE_SIZE);
    if (!phys) goto done;
  } else {
    allocation = pmm_alloc_block();
    if (!allocation) goto failure;
    memset(allocation, 0, PAGE_SIZE);
    if (shared) {
      uint64_t source =
          shm_page_physical(shared, backing_offset / PAGE_SIZE);
      if (!source) goto failure;
      memcpy(allocation, vmm_phys_to_virt(source), PAGE_SIZE);
    } else if (file) {
      vfs_node_t *node = file->vfs_node;
      result = VM_FAULT_BACKING_ERROR;
      uint64_t backing_end =
          file_backing_end ? file_backing_end : node->size;
      uint64_t bytes = 0;
      if (backing_offset >= backing_end) {
        if (!zero_fill_tail) goto failure;
      } else {
        bytes = backing_end - backing_offset;
        if (bytes > PAGE_SIZE) bytes = PAGE_SIZE;
      }
      if (bytes > 0) {
        /* Comme sous Linux, la copie privee part de la vue la plus recente du
         * fichier : la page du cache MAP_SHARED si elle est residente. */
        if (!page_cache_copy_resident(node, backing_offset / PAGE_SIZE,
                                      allocation, (uint32_t)bytes) &&
            vfs_read(node, (uint32_t)backing_offset, (uint32_t)bytes,
                     allocation) != (int)bytes) goto failure;
      }
      result = VM_FAULT_UNHANDLED;
    }
    phys = pmm_virt_to_phys(allocation);
    flags |= PAGE_OWNED;
  }
  vm_flags = spinlock_irqsave(&process->vm_lock);
  if (!file && !shared && !cache) {
    /* Un AP a pu changer la protection anonyme pendant l'allocation. */
    area = find_area(process, address);
    if (!area || area->prot == PROT_NONE ||
        ((error_code & 2) && !(area->prot & PROT_WRITE)) ||
        ((error_code & 16) && !(area->prot & PROT_EXEC))) {
      spinlock_irqrestore(&process->vm_lock, vm_flags);
      pmm_free_block(allocation);
      goto done;
    }
    flags = page_flags(area->prot) | PAGE_OWNED;
  }
  if (vmm_get_page_entry(dir, page) != 0) {
    /* Une autre unité a déjà installé la page. Seul ce CPU a signalé
     * cette faute de non-présence. */
    invlpg(page);
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    if (allocation) pmm_free_block(allocation);
    result = VM_FAULT_HANDLED;
    goto done;
  }
  if (vmm_map_page_in_dir(dir, phys, page, flags) != 0) {
    spinlock_irqrestore(&process->vm_lock, vm_flags);
    goto failure;
  }
  process_note_resident_pages(process, 1);
  spinlock_irqrestore(&process->vm_lock, vm_flags);
  result = VM_FAULT_HANDLED;
  goto done;
failure:
  if (allocation) pmm_free_block(allocation);
  KLOG_ERROR("VM", "Unable to populate mmap page");
done:
  page_cache_release(cache);
  file_description_release(file);
  shm_release(shared);
  preempt_enable();
  return result;
}

int vm_clone_areas(const process_t *parent, process_t *child) {
  process_t *p = (process_t *)parent;
  uint64_t vm_flags = spinlock_irqsave(&p->vm_lock);
  vm_area_t **link = &child->vm_areas;
  for (vm_area_t *area = p->vm_areas; area; area = area->next) {
    vm_area_t *copy = kmalloc(sizeof(*copy));
    if (!copy) {
      spinlock_irqrestore(&p->vm_lock, vm_flags);
      vm_cleanup(child);
      return -ENOMEM;
    }
    *copy = *area;
    copy->next = NULL;
    retain_backing(copy);
    *link = copy;
    link = &copy->next;
  }
  spinlock_irqrestore(&p->vm_lock, vm_flags);
  return 0;
}

void vm_cleanup(process_t *process) {
  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  vm_area_t *list = process->vm_areas;
  process->vm_areas = NULL;
  for (vm_area_t *area = list; area; area = area->next) {
    harvest_dirty(process, area, area->start, area->end, false);
  }
  spinlock_irqrestore(&process->vm_lock, vm_flags);
  free_area_list(list);
}

void vm_get_info(process_t *process, vm_info_t *info) {
  info->physical_total = pmm_get_total_blocks() * PAGE_SIZE;
  info->physical_free = pmm_get_free_blocks() * PAGE_SIZE;
  info->virtual_size = 0;
  info->resident_size = 0;
  uint64_t vm_flags = spinlock_irqsave(&process->vm_lock);
  for (vm_area_t *area = process->vm_areas; area; area = area->next) {
    info->virtual_size += area->end - area->start;
    info->resident_size +=
        vmm_resident_pages((page_directory_t *)process->pml4,
                           area->start, area->end) * PAGE_SIZE;
  }
  spinlock_irqrestore(&process->vm_lock, vm_flags);
}
