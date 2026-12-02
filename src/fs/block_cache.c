/* src/fs/block_cache.c - Cache de blocs LRU write-back en RAM pour Ext2
 *
 * Pool de 4096 entrées maximum (16 MiB max avec des pages PMM de 4 KiB
 * allouées à la demande), indexé par table de hachage sur (fs, block_num)
 * et géré par une liste doublement chaînée LRU.
 *
 * Cohérence et verrouillage :
 * - Un mutex sérialise les opérations du cache (bypassé pendant le boot
 *   précoce avant initialisation du scheduler, lorsque thread_current() == NULL).
 * - Ordre des verrous : file_io_lock -> g_bcache_lock -> g_ata_lock.
 * - Les blocs sales sont écrits sur disque lors d'une éviction LRU, d'un
 *   flush explicite (fsync/O_SYNC/msync via ext2_vfs_sync) ou du démontage.
 */
#include "block_cache.h"
#include "../drivers/ata.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../kernel/sync.h"
#include "../kernel/thread.h"
#include "../mm/pmm.h"

typedef struct block_cache_entry {
    ext2_fs_t *fs;
    uint32_t block_num;
    bool valid;
    bool dirty;
    bool pinned; /* Metadonnee de la transaction JBD2 courante : jamais ecrite
                  * a sa place definitive avant le commit du journal. */
    uint8_t *data; /* Page de 4 KiB allouée via pmm_alloc_block() (adresse HHDM) */
    struct block_cache_entry *hash_next;
    struct block_cache_entry *lru_prev;
    struct block_cache_entry *lru_next;
} block_cache_entry_t;

static block_cache_entry_t g_entries[BLOCK_CACHE_MAX_ENTRIES];
static block_cache_entry_t *g_buckets[BLOCK_CACHE_HASH_BUCKETS];
static block_cache_entry_t *g_lru_head; /* MRU */
static block_cache_entry_t *g_lru_tail; /* LRU */
static block_cache_entry_t *g_free_list;
static uint32_t g_allocated_count;
static uint32_t g_dirty_count;

static mutex_t g_bcache_lock = MUTEX_INIT;

static inline bool bcache_lock(void)
{
    if (thread_current() != NULL) {
        mutex_lock(&g_bcache_lock);
        return true;
    }
    return false;
}

static inline void bcache_unlock(bool locked)
{
    if (locked) {
        mutex_unlock(&g_bcache_lock);
    }
}

static inline bool bcache_valid_fs(const ext2_fs_t *fs)
{
    return fs != NULL &&
           fs->block_size >= ATA_SECTOR_SIZE &&
           fs->block_size <= PMM_BLOCK_SIZE &&
           (fs->block_size % ATA_SECTOR_SIZE) == 0;
}

static inline uint32_t bcache_hash(const ext2_fs_t *fs, uint32_t block_num)
{
    uint64_t key = ((uint64_t)(uintptr_t)fs >> 4) ^
                   ((uint64_t)block_num * 2654435761ULL);
    key ^= key >> 16;
    return (uint32_t)(key & (BLOCK_CACHE_HASH_BUCKETS - 1u));
}

static int bcache_ata_read_block(const ext2_fs_t *fs, uint32_t block_num,
                                 void *buffer)
{
    uint32_t sectors_per_block = fs->block_size / ATA_SECTOR_SIZE;
    uint64_t lba64 = (uint64_t)block_num * sectors_per_block;
    if (lba64 > UINT32_MAX) {
        return -EINVAL;
    }
    uint32_t lba = (uint32_t)lba64;

    if (sectors_per_block <= UINT8_MAX) {
        return ata_read_sectors(lba, (uint8_t)sectors_per_block,
                                (uint8_t *)buffer) == 0 ? 0 : -EIO;
    }

    for (uint32_t i = 0; i < sectors_per_block; i++) {
        if (ata_read_sectors(lba + i, 1,
                             (uint8_t *)buffer + i * ATA_SECTOR_SIZE) != 0) {
            return -EIO;
        }
    }
    return 0;
}

static int bcache_ata_write_block(const ext2_fs_t *fs, uint32_t block_num,
                                  const void *buffer)
{
    uint32_t sectors_per_block = fs->block_size / ATA_SECTOR_SIZE;
    uint64_t lba64 = (uint64_t)block_num * sectors_per_block;
    if (lba64 > UINT32_MAX) {
        return -EINVAL;
    }
    uint32_t lba = (uint32_t)lba64;

    if (sectors_per_block <= UINT8_MAX) {
        return ata_write_sectors(lba, (uint8_t)sectors_per_block,
                                 (const uint8_t *)buffer) == 0 ? 0 : -EIO;
    }

    for (uint32_t i = 0; i < sectors_per_block; i++) {
        if (ata_write_sectors(lba + i, 1,
                              (const uint8_t *)buffer + i * ATA_SECTOR_SIZE) != 0) {
            return -EIO;
        }
    }
    return 0;
}

static block_cache_entry_t *bcache_lookup(const ext2_fs_t *fs,
                                          uint32_t block_num)
{
    uint32_t bucket = bcache_hash(fs, block_num);
    for (block_cache_entry_t *e = g_buckets[bucket]; e != NULL; e = e->hash_next) {
        if (e->valid && e->fs == fs && e->block_num == block_num) {
            return e;
        }
    }
    return NULL;
}

static void bcache_hash_insert(block_cache_entry_t *entry)
{
    uint32_t bucket = bcache_hash(entry->fs, entry->block_num);
    entry->hash_next = g_buckets[bucket];
    g_buckets[bucket] = entry;
}

static void bcache_hash_remove(block_cache_entry_t *entry)
{
    uint32_t bucket = bcache_hash(entry->fs, entry->block_num);
    block_cache_entry_t **link = &g_buckets[bucket];
    while (*link != NULL) {
        if (*link == entry) {
            *link = entry->hash_next;
            entry->hash_next = NULL;
            return;
        }
        link = &(*link)->hash_next;
    }
}

static void bcache_lru_push_front(block_cache_entry_t *entry)
{
    entry->lru_prev = NULL;
    entry->lru_next = g_lru_head;
    if (g_lru_head != NULL) {
        g_lru_head->lru_prev = entry;
    } else {
        g_lru_tail = entry;
    }
    g_lru_head = entry;
}

static void bcache_lru_remove(block_cache_entry_t *entry)
{
    if (entry->lru_prev != NULL) {
        entry->lru_prev->lru_next = entry->lru_next;
    } else {
        g_lru_head = entry->lru_next;
    }
    if (entry->lru_next != NULL) {
        entry->lru_next->lru_prev = entry->lru_prev;
    } else {
        g_lru_tail = entry->lru_prev;
    }
    entry->lru_prev = NULL;
    entry->lru_next = NULL;
}

static void bcache_lru_promote(block_cache_entry_t *entry)
{
    if (entry == g_lru_head) {
        return;
    }
    bcache_lru_remove(entry);
    bcache_lru_push_front(entry);
}

static void bcache_free_push(block_cache_entry_t *entry)
{
    entry->fs = NULL;
    entry->block_num = 0;
    entry->valid = false;
    entry->dirty = false;
    entry->pinned = false;
    entry->hash_next = NULL;
    entry->lru_prev = NULL;
    entry->lru_next = g_free_list;
    g_free_list = entry;
}

/**
 * Obtient un slot libre (avec page PMM déjà allouée), en allouant une nouvelle
 * page jusqu'à BLOCK_CACHE_MAX_ENTRIES ou en évinçant l'entrée LRU.
 * @return 0 si succès (*out peut être NULL uniquement en cas d'OOM total sans
 *         aucun slot existant), -EIO si le write-back du bloc évincé échoue.
 */
static int bcache_acquire_slot(block_cache_entry_t **out)
{
    *out = NULL;

    /* 1. Réutiliser un slot libéré (ex: après invalidation ou erreur de lecture). */
    if (g_free_list != NULL) {
        block_cache_entry_t *entry = g_free_list;
        g_free_list = entry->lru_next;
        entry->lru_next = NULL;
        *out = entry;
        return 0;
    }

    /* 2. Allouer une nouvelle page PMM à la demande jusqu'au plafond. */
    if (g_allocated_count < BLOCK_CACHE_MAX_ENTRIES) {
        void *page = pmm_alloc_block();
        if (page != NULL) {
            block_cache_entry_t *entry = &g_entries[g_allocated_count++];
            entry->fs = NULL;
            entry->block_num = 0;
            entry->valid = false;
            entry->dirty = false;
            entry->pinned = false;
            entry->data = (uint8_t *)page;
            entry->hash_next = NULL;
            entry->lru_prev = NULL;
            entry->lru_next = NULL;
            *out = entry;
            return 0;
        }
    }

    /* 3. Évincer le bloc le moins récemment utilisé (queue de la liste LRU),
     *    en sautant les métadonnées épinglées par la transaction courante. */
    block_cache_entry_t *victim = g_lru_tail;
    while (victim != NULL && victim->pinned) {
        victim = victim->lru_prev;
    }
    if (victim == NULL) {
        return g_lru_tail != NULL ? -ENOMEM : 0;
    }

    if (victim->valid && victim->dirty) {
        if (bcache_ata_write_block(victim->fs, victim->block_num,
                                   victim->data) != 0) {
            KLOG_ERROR("BCACHE", "Failed to write back dirty evicted block");
            return -EIO;
        }
        victim->dirty = false;
        if (g_dirty_count > 0) {
            g_dirty_count--;
        }
    }

    if (victim->valid) {
        bcache_hash_remove(victim);
    }
    bcache_lru_remove(victim);
    victim->fs = NULL;
    victim->block_num = 0;
    victim->valid = false;
    victim->dirty = false;
    victim->pinned = false;
    *out = victim;
    return 0;
}

int block_cache_read(ext2_fs_t *fs, uint32_t block_num, void *buffer)
{
    if (!bcache_valid_fs(fs) || buffer == NULL) {
        return -EINVAL;
    }

    bool locked = bcache_lock();

    block_cache_entry_t *entry = bcache_lookup(fs, block_num);
    if (entry != NULL) {
        memcpy(buffer, entry->data, fs->block_size);
        bcache_lru_promote(entry);
        bcache_unlock(locked);
        return 0;
    }

    block_cache_entry_t *slot = NULL;
    int err = bcache_acquire_slot(&slot);
    if (err != 0) {
        bcache_unlock(locked);
        return err;
    }

    if (slot == NULL) {
        /* Fallback direct si aucune page PMM n'est disponible. */
        err = bcache_ata_read_block(fs, block_num, buffer);
        bcache_unlock(locked);
        return err;
    }

    err = bcache_ata_read_block(fs, block_num, slot->data);
    if (err != 0) {
        bcache_free_push(slot);
        bcache_unlock(locked);
        return err;
    }

    slot->fs = fs;
    slot->block_num = block_num;
    slot->valid = true;
    slot->dirty = false;
    bcache_hash_insert(slot);
    bcache_lru_push_front(slot);

    memcpy(buffer, slot->data, fs->block_size);
    bcache_unlock(locked);
    return 0;
}

static int bcache_write(ext2_fs_t *fs, uint32_t block_num, const void *buffer,
                        bool pin)
{
    if (!bcache_valid_fs(fs) || buffer == NULL) {
        return -EINVAL;
    }

    bool locked = bcache_lock();

    block_cache_entry_t *entry = bcache_lookup(fs, block_num);
    if (entry != NULL) {
        memcpy(entry->data, buffer, fs->block_size);
        if (!entry->dirty) {
            entry->dirty = true;
            g_dirty_count++;
        }
        if (pin) {
            entry->pinned = true;
        }
        bcache_lru_promote(entry);
        bcache_unlock(locked);
        return 0;
    }

    block_cache_entry_t *slot = NULL;
    int err = bcache_acquire_slot(&slot);
    if (err != 0) {
        bcache_unlock(locked);
        return err;
    }

    if (slot == NULL) {
        /* Une métadonnée journalisée ne peut pas contourner le journal. */
        if (pin) {
            bcache_unlock(locked);
            return -ENOMEM;
        }
        /* Fallback direct en écriture si aucune page PMM n'est disponible. */
        err = bcache_ata_write_block(fs, block_num, buffer);
        bcache_unlock(locked);
        return err;
    }

    memcpy(slot->data, buffer, fs->block_size);
    slot->fs = fs;
    slot->block_num = block_num;
    slot->valid = true;
    slot->dirty = true;
    slot->pinned = pin;
    g_dirty_count++;
    bcache_hash_insert(slot);
    bcache_lru_push_front(slot);

    bcache_unlock(locked);
    return 0;
}

int block_cache_write(ext2_fs_t *fs, uint32_t block_num, const void *buffer)
{
    return bcache_write(fs, block_num, buffer, false);
}

int block_cache_write_pinned(ext2_fs_t *fs, uint32_t block_num,
                             const void *buffer)
{
    return bcache_write(fs, block_num, buffer, true);
}

int block_cache_write_through(ext2_fs_t *fs, uint32_t block_num,
                              const void *buffer)
{
    if (!bcache_valid_fs(fs) || buffer == NULL) {
        return -EINVAL;
    }
    bool locked = bcache_lock();
    block_cache_entry_t *entry = bcache_lookup(fs, block_num);
    if (entry != NULL) {
        memcpy(entry->data, buffer, fs->block_size);
        if (entry->dirty && !entry->pinned) {
            entry->dirty = false;
            if (g_dirty_count > 0) {
                g_dirty_count--;
            }
        }
    }
    int err = bcache_ata_write_block(fs, block_num, buffer);
    bcache_unlock(locked);
    return err;
}

void block_cache_unpin_all(ext2_fs_t *fs)
{
    bool locked = bcache_lock();
    for (uint32_t i = 0; i < g_allocated_count; i++) {
        if (g_entries[i].fs == fs) {
            g_entries[i].pinned = false;
        }
    }
    bcache_unlock(locked);
}

uint32_t block_cache_pinned_count(ext2_fs_t *fs)
{
    uint32_t count = 0;
    bool locked = bcache_lock();
    for (uint32_t i = 0; i < g_allocated_count; i++) {
        if (g_entries[i].valid && g_entries[i].fs == fs && g_entries[i].pinned) {
            count++;
        }
    }
    bcache_unlock(locked);
    return count;
}

int block_cache_read_contiguous(ext2_fs_t *fs, uint32_t start_block,
                                uint32_t count, void *buffer)
{
    if (!bcache_valid_fs(fs) || (count > 0 && buffer == NULL)) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }

    uint32_t sectors_per_block = fs->block_size / ATA_SECTOR_SIZE;
    uint32_t max_run = 256u / sectors_per_block;
    uint64_t end_block64 = (uint64_t)start_block + count;
    if (end_block64 > (uint64_t)UINT32_MAX + 1ULL ||
        end_block64 * sectors_per_block > (uint64_t)UINT32_MAX + 1ULL) {
        return -EINVAL;
    }

    uint8_t *dst = (uint8_t *)buffer;
    bool locked = bcache_lock();

    uint32_t i = 0;
    while (i < count) {
        block_cache_entry_t *entry = bcache_lookup(fs, start_block + i);
        if (entry != NULL) {
            /* Hit : servir directement depuis le cache (incluant les blocs sales). */
            memcpy(dst + (size_t)i * fs->block_size, entry->data, fs->block_size);
            bcache_lru_promote(entry);
            i++;
            continue;
        }

        /* Regrouper la sous-plage contiguë de blocs absents du cache. */
        uint32_t j = i + 1;
        while (j < count && bcache_lookup(fs, start_block + j) == NULL) {
            j++;
        }

        /* Lire les blocs froids en rafales ATA DMA contiguës. */
        uint32_t cur = i;
        while (cur < j) {
            uint32_t chunk = j - cur;
            if (chunk > max_run) {
                chunk = max_run;
            }
            uint32_t lba = (start_block + cur) * sectors_per_block;
            uint8_t sector_count = (uint8_t)(chunk * sectors_per_block);
            if (ata_read_sectors(lba, sector_count,
                                 dst + (size_t)cur * fs->block_size) != 0) {
                bcache_unlock(locked);
                return -EIO;
            }
            cur += chunk;
        }

        /* Peupler le cache avec les blocs fraîchement lus. */
        for (uint32_t k = i; k < j; k++) {
            block_cache_entry_t *slot = NULL;
            if (bcache_acquire_slot(&slot) != 0 || slot == NULL) {
                /* Les données sont déjà dans dst : on arrête le peuplement
                 * sans perdre le bloc sale qui a échoué à s'évincer. */
                break;
            }
            memcpy(slot->data, dst + (size_t)k * fs->block_size, fs->block_size);
            slot->fs = fs;
            slot->block_num = start_block + k;
            slot->valid = true;
            slot->dirty = false;
            bcache_hash_insert(slot);
            bcache_lru_push_front(slot);
        }

        i = j;
    }

    bcache_unlock(locked);
    return 0;
}

int block_cache_flush_all(ext2_fs_t *fs)
{
    if (!bcache_valid_fs(fs)) {
        return -EINVAL;
    }

    bool locked = bcache_lock();
    if (g_dirty_count == 0) {
        bcache_unlock(locked);
        return 0;
    }

    int result = 0;
    /* Écrire du plus ancien (LRU) au plus récent (MRU). */
    for (block_cache_entry_t *e = g_lru_tail; e != NULL; e = e->lru_prev) {
        if (!e->valid || !e->dirty || e->fs != fs || e->pinned) {
            continue;
        }
        if (bcache_ata_write_block(fs, e->block_num, e->data) != 0) {
            KLOG_ERROR("BCACHE", "Failed to flush dirty block to ATA");
            result = -EIO;
            continue;
        }
        e->dirty = false;
        if (g_dirty_count > 0) {
            g_dirty_count--;
        }
    }

    bcache_unlock(locked);
    return result;
}

int block_cache_invalidate_range(ext2_fs_t *fs, uint32_t start_block,
                                 uint32_t count)
{
    if (!bcache_valid_fs(fs)) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    if ((uint64_t)start_block + count > (uint64_t)UINT32_MAX + 1ULL) {
        return -EINVAL;
    }

    bool locked = bcache_lock();
    int result = 0;

    for (uint32_t i = 0; i < count; i++) {
        block_cache_entry_t *entry = bcache_lookup(fs, start_block + i);
        if (entry == NULL || entry->pinned) {
            continue;
        }
        if (entry->dirty) {
            if (bcache_ata_write_block(fs, entry->block_num, entry->data) != 0) {
                KLOG_ERROR("BCACHE", "Failed to flush dirty block during invalidation");
                result = -EIO;
                continue;
            }
            entry->dirty = false;
            if (g_dirty_count > 0) {
                g_dirty_count--;
            }
        }
        bcache_hash_remove(entry);
        bcache_lru_remove(entry);
        bcache_free_push(entry);
    }

    bcache_unlock(locked);
    return result;
}

void block_cache_invalidate_fs(ext2_fs_t *fs)
{
    if (fs == NULL) {
        return;
    }

    bool locked = bcache_lock();
    block_cache_entry_t *e = g_lru_tail;
    while (e != NULL) {
        block_cache_entry_t *prev = e->lru_prev;
        if (e->valid && e->fs == fs) {
            e->pinned = false;
            if (e->dirty) {
                if (bcache_ata_write_block(fs, e->block_num, e->data) != 0) {
                    KLOG_ERROR("BCACHE", "Failed to flush dirty block on unmount");
                }
                e->dirty = false;
                if (g_dirty_count > 0) {
                    g_dirty_count--;
                }
            }
            bcache_hash_remove(e);
            bcache_lru_remove(e);
            bcache_free_push(e);
        }
        e = prev;
    }
    bcache_unlock(locked);
}
