/* src/fs/ext4_meta.c - Metadonnees Ext2/3/4 : blocs, superblock, groupes,
 * inodes, sommes de controle et allocateurs de blocs/inodes.
 *
 * Toutes les ecritures de metadonnees passent par ext4_write_meta_block() :
 * avec un journal actif, le bloc est ajoute a la transaction courante et
 * epingle dans le cache jusqu'au commit (voir ext4_journal.c).
 */
#include "ext2.h"
#include "block_cache.h"
#include "../drivers/ata.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../kernel/timer.h"
#include "../mm/kheap.h"

/* ===========================================
 * Acces aux blocs
 * =========================================== */

static int ext4_block_valid(ext2_fs_t* fs, uint64_t block)
{
    return block < fs->blocks_count && block <= UINT32_MAX;
}

int ext2_read_block(ext2_fs_t* fs, uint64_t block, void* buffer)
{
    if (!ext4_block_valid(fs, block)) return -EIO;
    return block_cache_read(fs, (uint32_t)block, buffer) ? -EIO : 0;
}

int ext4_read_blocks(ext2_fs_t* fs, uint64_t block, uint32_t count, void* buffer)
{
    if (!count) return 0;
    if (!ext4_block_valid(fs, block) || !ext4_block_valid(fs, block + count - 1))
        return -EIO;
    return block_cache_read_contiguous(fs, (uint32_t)block, count, buffer) ? -EIO : 0;
}

int ext4_write_meta_block(ext2_fs_t* fs, uint64_t block, const void* buffer)
{
    if (fs->read_only) return -EROFS;
    if (!ext4_block_valid(fs, block)) return -EIO;
    if (ext4_journal_active(fs)) {
        int error = ext4_journal_add_block(fs, block);
        if (error) return error;
        return block_cache_write_pinned(fs, (uint32_t)block, buffer) ? -EIO : 0;
    }
    return block_cache_write(fs, (uint32_t)block, buffer) ? -EIO : 0;
}

int ext4_write_data_block(ext2_fs_t* fs, uint64_t block, const void* buffer)
{
    if (fs->read_only) return -EROFS;
    if (!ext4_block_valid(fs, block)) return -EIO;
    return block_cache_write(fs, (uint32_t)block, buffer) ? -EIO : 0;
}

/* ===========================================
 * Superblock
 * =========================================== */

uint64_t ext4_sb_blocks_count(const ext2_superblock_t* sb)
{
    uint64_t value = sb->s_blocks_count;
    if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
        value |= (uint64_t)sb->s_blocks_count_hi << 32;
    return value;
}

uint64_t ext4_sb_free_blocks(const ext2_superblock_t* sb)
{
    uint64_t value = sb->s_free_blocks_count;
    if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
        value |= (uint64_t)sb->s_free_blocks_count_hi << 32;
    return value;
}

uint64_t ext4_sb_r_blocks(const ext2_superblock_t* sb)
{
    uint64_t value = sb->s_r_blocks_count;
    if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
        value |= (uint64_t)sb->s_r_blocks_count_hi << 32;
    return value;
}

void ext4_sb_set_free_blocks(ext2_superblock_t* sb, uint64_t value)
{
    sb->s_free_blocks_count = (uint32_t)value;
    if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
        sb->s_free_blocks_count_hi = (uint32_t)(value >> 32);
}

uint32_t ext4_superblock_csum(const ext2_superblock_t* sb)
{
    return ext4_crc32c(~0u, sb, offsetof(ext2_superblock_t, s_checksum));
}

static uint64_t ext4_superblock_block(ext2_fs_t* fs)
{
    return fs->block_size == 1024 ? 1 : 0;
}

static int ext4_write_superblock(ext2_fs_t* fs)
{
    uint64_t now = timer_get_realtime_ms() / 1000;
    fs->superblock.s_wtime = (uint32_t)now;
    fs->superblock.s_wtime_hi = (uint8_t)(now >> 32);
    if (fs->metadata_csum)
        fs->superblock.s_checksum = ext4_superblock_csum(&fs->superblock);
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    uint64_t number = ext4_superblock_block(fs);
    int error = 0;
    if (fs->block_size == 1024) {
        memcpy(block, &fs->superblock, 1024);
    } else {
        error = ext2_read_block(fs, number, block);
        if (!error) memcpy(block + EXT2_SUPERBLOCK_OFFSET, &fs->superblock, 1024);
    }
    if (!error) error = ext4_write_meta_block(fs, number, block);
    kfree(block);
    if (!error) fs->sb_dirty = 0;
    return error;
}

/* Ecrit le superblock directement a sa place, hors journal, et vide le
 * cache disque. Sert au montage : needs_recovery doit etre sur disque avant
 * la premiere transaction (comme ext4_commit_super sous Linux). */
int ext4_write_superblock_direct(ext2_fs_t* fs)
{
    if (fs->read_only) return -EROFS;
    uint64_t now = timer_get_realtime_ms() / 1000;
    fs->superblock.s_wtime = (uint32_t)now;
    fs->superblock.s_wtime_hi = (uint8_t)(now >> 32);
    if (fs->metadata_csum)
        fs->superblock.s_checksum = ext4_superblock_csum(&fs->superblock);
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    uint64_t number = ext4_superblock_block(fs);
    int error = 0;
    if (fs->block_size == 1024) memcpy(block, &fs->superblock, 1024);
    else {
        error = ext2_read_block(fs, number, block);
        if (!error) memcpy(block + EXT2_SUPERBLOCK_OFFSET, &fs->superblock, 1024);
    }
    if (!error && block_cache_write_through(fs, (uint32_t)number, block)) error = -EIO;
    if (!error && ata_flush()) error = -EIO;
    kfree(block);
    return error;
}

/* ===========================================
 * Descripteurs de groupe
 * =========================================== */

ext2_group_desc_t* ext4_gd(ext2_fs_t* fs, uint32_t group)
{
    return (ext2_group_desc_t*)(fs->gdt + (size_t)group * fs->desc_size);
}

static int ext4_gd_wide(ext2_fs_t* fs)
{
    return fs->desc_size >= EXT4_MIN_DESC_SIZE_64BIT;
}

uint64_t ext4_gd_block_bitmap(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_block_bitmap |
        (ext4_gd_wide(fs) ? (uint64_t)d->bg_block_bitmap_hi << 32 : 0);
}

uint64_t ext4_gd_inode_bitmap(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_inode_bitmap |
        (ext4_gd_wide(fs) ? (uint64_t)d->bg_inode_bitmap_hi << 32 : 0);
}

uint64_t ext4_gd_inode_table(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_inode_table |
        (ext4_gd_wide(fs) ? (uint64_t)d->bg_inode_table_hi << 32 : 0);
}

uint32_t ext4_gd_free_blocks(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_free_blocks_count |
        (ext4_gd_wide(fs) ? (uint32_t)d->bg_free_blocks_count_hi << 16 : 0);
}

uint32_t ext4_gd_free_inodes(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_free_inodes_count |
        (ext4_gd_wide(fs) ? (uint32_t)d->bg_free_inodes_count_hi << 16 : 0);
}

uint32_t ext4_gd_used_dirs(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_used_dirs_count |
        (ext4_gd_wide(fs) ? (uint32_t)d->bg_used_dirs_count_hi << 16 : 0);
}

uint32_t ext4_gd_itable_unused(ext2_fs_t* fs, uint32_t group)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    return d->bg_itable_unused |
        (ext4_gd_wide(fs) ? (uint32_t)d->bg_itable_unused_hi << 16 : 0);
}

void ext4_gd_set_free_blocks(ext2_fs_t* fs, uint32_t group, uint32_t value)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    d->bg_free_blocks_count = (uint16_t)value;
    if (ext4_gd_wide(fs)) d->bg_free_blocks_count_hi = (uint16_t)(value >> 16);
}

void ext4_gd_set_free_inodes(ext2_fs_t* fs, uint32_t group, uint32_t value)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    d->bg_free_inodes_count = (uint16_t)value;
    if (ext4_gd_wide(fs)) d->bg_free_inodes_count_hi = (uint16_t)(value >> 16);
}

void ext4_gd_set_used_dirs(ext2_fs_t* fs, uint32_t group, uint32_t value)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    d->bg_used_dirs_count = (uint16_t)value;
    if (ext4_gd_wide(fs)) d->bg_used_dirs_count_hi = (uint16_t)(value >> 16);
}

void ext4_gd_set_itable_unused(ext2_fs_t* fs, uint32_t group, uint32_t value)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    d->bg_itable_unused = (uint16_t)value;
    if (ext4_gd_wide(fs)) d->bg_itable_unused_hi = (uint16_t)(value >> 16);
}

void ext4_gd_mark_dirty(ext2_fs_t* fs, uint32_t group)
{
    uint32_t per_block = fs->block_size / fs->desc_size;
    fs->gdt_dirty[group / per_block] = 1;
    fs->sb_dirty = 1;
}

uint16_t ext4_group_desc_csum(ext2_fs_t* fs, uint32_t group,
                              const ext2_group_desc_t* desc)
{
    uint32_t le_group = group;
    const uint32_t offset = offsetof(ext2_group_desc_t, bg_checksum);
    if (fs->metadata_csum) {
        uint16_t dummy = 0;
        uint32_t crc = ext4_crc32c(fs->csum_seed, &le_group, sizeof(le_group));
        crc = ext4_crc32c(crc, desc, offset);
        crc = ext4_crc32c(crc, &dummy, sizeof(dummy));
        if (offset + 2 < fs->desc_size)
            crc = ext4_crc32c(crc, (const uint8_t*)desc + offset + 2,
                              fs->desc_size - offset - 2);
        return (uint16_t)(crc & 0xFFFF);
    }
    if (!fs->gdt_csum) return 0;
    uint16_t crc = ext4_crc16(0xFFFF, fs->superblock.s_uuid, 16);
    crc = ext4_crc16(crc, &le_group, sizeof(le_group));
    crc = ext4_crc16(crc, desc, offset);
    if (fs->is_64bit && offset + 2 < fs->desc_size)
        crc = ext4_crc16(crc, (const uint8_t*)desc + offset + 2,
                         fs->desc_size - offset - 2);
    return crc;
}

static uint64_t ext4_gdt_first_block(ext2_fs_t* fs)
{
    return (uint64_t)fs->superblock.s_first_data_block + 1;
}

int ext4_load_gdt(ext2_fs_t* fs)
{
    uint64_t first = ext4_gdt_first_block(fs);
    for (uint32_t i = 0; i < fs->gdt_blocks; i++) {
        if (ext2_read_block(fs, first + i, fs->gdt + (size_t)i * fs->block_size))
            return -EIO;
        fs->gdt_dirty[i] = 0;
    }
    uint32_t bad = 0;
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        ext2_group_desc_t* d = ext4_gd(fs, g);
        if ((fs->metadata_csum || fs->gdt_csum) &&
            ext4_group_desc_csum(fs, g, d) != d->bg_checksum) {
            if (!bad) KLOG_WARN_DEC("EXT4", "Group descriptor checksum mismatch, group ", g);
            bad++;
        }
        uint64_t bb = ext4_gd_block_bitmap(fs, g);
        uint64_t ib = ext4_gd_inode_bitmap(fs, g);
        uint64_t it = ext4_gd_inode_table(fs, g);
        if (bb >= fs->blocks_count || ib >= fs->blocks_count ||
            it >= fs->blocks_count) {
            KLOG_ERROR_DEC("EXT4", "Group descriptor points outside the volume, group ", g);
            return -EIO;
        }
    }
    if (bad) KLOG_WARN_DEC("EXT4", "Group descriptors with bad checksum: ", bad);
    return 0;
}

int ext4_flush_sb_gdt(ext2_fs_t* fs)
{
    if (fs->read_only) return 0;
    uint32_t per_block = fs->block_size / fs->desc_size;
    uint64_t first = ext4_gdt_first_block(fs);
    for (uint32_t i = 0; i < fs->gdt_blocks; i++) {
        if (!fs->gdt_dirty[i]) continue;
        for (uint32_t k = 0; k < per_block; k++) {
            uint32_t g = i * per_block + k;
            if (g >= fs->num_groups) break;
            ext2_group_desc_t* d = ext4_gd(fs, g);
            if (fs->metadata_csum || fs->gdt_csum)
                d->bg_checksum = ext4_group_desc_csum(fs, g, d);
        }
        int error = ext4_write_meta_block(fs, first + i,
                                          fs->gdt + (size_t)i * fs->block_size);
        if (error) return error;
        fs->gdt_dirty[i] = 0;
    }
    if (fs->sb_dirty) return ext4_write_superblock(fs);
    return 0;
}

static int ext4_is_power_of(uint32_t value, uint32_t base)
{
    if (value < base) return value == 1;
    while (value % base == 0) value /= base;
    return value == 1;
}

int ext4_group_has_super(ext2_fs_t* fs, uint32_t group)
{
    if (group == 0) return 1;
    if (fs->superblock.s_feature_compat & EXT4_FEATURE_COMPAT_SPARSE_SUPER2) {
        /* s_backup_bgs[2] se trouve a l'offset 0x24C du superblock. */
        const uint32_t* backups = (const uint32_t*)
            ((const uint8_t*)&fs->superblock + 0x24C);
        return group == backups[0] || group == backups[1];
    }
    if (!fs->sparse_super) return 1;
    if (group == 1) return 1;
    return ext4_is_power_of(group, 3) || ext4_is_power_of(group, 5) ||
           ext4_is_power_of(group, 7);
}

/* ===========================================
 * Bitmaps
 * =========================================== */

static uint64_t ext4_group_first_block(ext2_fs_t* fs, uint32_t group)
{
    return (uint64_t)fs->superblock.s_first_data_block +
           (uint64_t)group * fs->blocks_per_group;
}

static uint32_t ext4_group_blocks(ext2_fs_t* fs, uint32_t group)
{
    uint64_t first = ext4_group_first_block(fs, group);
    uint64_t left = fs->blocks_count - first;
    return left < fs->blocks_per_group ? (uint32_t)left : fs->blocks_per_group;
}

static int test_bit(const uint8_t* bitmap, uint32_t bit)
{
    return (bitmap[bit >> 3] >> (bit & 7)) & 1;
}

static void set_bit(uint8_t* bitmap, uint32_t bit)
{
    bitmap[bit >> 3] |= (uint8_t)(1u << (bit & 7));
}

static void clear_bit(uint8_t* bitmap, uint32_t bit)
{
    bitmap[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
}

static void ext4_mark_bitmap_end(uint32_t start, uint32_t end, uint8_t* bitmap)
{
    for (uint32_t bit = start; bit < end; bit++) set_bit(bitmap, bit);
}

static void ext4_block_bitmap_csum_set(ext2_fs_t* fs, uint32_t group,
                                       const uint8_t* bitmap)
{
    if (!fs->metadata_csum) return;
    uint32_t crc = ext4_crc32c(fs->csum_seed, bitmap, fs->blocks_per_group / 8);
    ext2_group_desc_t* d = ext4_gd(fs, group);
    d->bg_block_bitmap_csum_lo = (uint16_t)crc;
    if (ext4_gd_wide(fs)) d->bg_block_bitmap_csum_hi = (uint16_t)(crc >> 16);
}

static void ext4_inode_bitmap_csum_set(ext2_fs_t* fs, uint32_t group,
                                       const uint8_t* bitmap)
{
    if (!fs->metadata_csum) return;
    uint32_t crc = ext4_crc32c(fs->csum_seed, bitmap, fs->inodes_per_group / 8);
    ext2_group_desc_t* d = ext4_gd(fs, group);
    d->bg_inode_bitmap_csum_lo = (uint16_t)crc;
    if (ext4_gd_wide(fs)) d->bg_inode_bitmap_csum_hi = (uint16_t)(crc >> 16);
}

static void ext4_mark_range_in_group(ext2_fs_t* fs, uint32_t group, uint8_t* bitmap,
                                     uint64_t start, uint64_t count)
{
    uint64_t first = ext4_group_first_block(fs, group);
    uint64_t end = first + ext4_group_blocks(fs, group);
    for (uint64_t b = start; b < start + count; b++)
        if (b >= first && b < end) set_bit(bitmap, (uint32_t)(b - first));
}

/* Reconstruit le bitmap d'un groupe BLOCK_UNINIT (meme regle que Linux). */
static void ext4_init_block_bitmap(ext2_fs_t* fs, uint32_t group, uint8_t* bitmap)
{
    memset(bitmap, 0, fs->block_size);
    uint64_t first = ext4_group_first_block(fs, group);
    if (ext4_group_has_super(fs, group)) {
        uint64_t meta = 1 + fs->gdt_blocks;
        if (fs->superblock.s_feature_compat & EXT4_FEATURE_COMPAT_RESIZE_INODE)
            meta += fs->superblock.s_reserved_gdt_blocks;
        /* Avec des blocs de 1 KiB, le groupe 0 commence au bloc 1. */
        ext4_mark_range_in_group(fs, group, bitmap, first, meta);
    }
    ext4_mark_range_in_group(fs, group, bitmap, ext4_gd_block_bitmap(fs, group), 1);
    ext4_mark_range_in_group(fs, group, bitmap, ext4_gd_inode_bitmap(fs, group), 1);
    uint32_t itable_blocks = (fs->inodes_per_group * fs->inode_size +
                              fs->block_size - 1) / fs->block_size;
    ext4_mark_range_in_group(fs, group, bitmap, ext4_gd_inode_table(fs, group),
                             itable_blocks);
    ext4_mark_bitmap_end(ext4_group_blocks(fs, group), fs->block_size * 8, bitmap);
}

static uint32_t ext4_count_zero_bits(const uint8_t* bitmap, uint32_t bits)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < bits; i++) if (!test_bit(bitmap, i)) count++;
    return count;
}

static int ext4_read_block_bitmap(ext2_fs_t* fs, uint32_t group, uint8_t* bitmap,
                                  int* initialized)
{
    *initialized = 0;
    ext2_group_desc_t* d = ext4_gd(fs, group);
    if ((fs->metadata_csum || fs->gdt_csum) && (d->bg_flags & EXT4_BG_BLOCK_UNINIT)) {
        ext4_init_block_bitmap(fs, group, bitmap);
        uint32_t free = ext4_count_zero_bits(bitmap, ext4_group_blocks(fs, group));
        if (free != ext4_gd_free_blocks(fs, group)) {
            KLOG_ERROR_DEC("EXT4", "Uninitialized block group disagrees with its free count, group ", group);
            return -EIO;
        }
        *initialized = 1;
        return 0;
    }
    return ext2_read_block(fs, ext4_gd_block_bitmap(fs, group), bitmap);
}

static int ext4_write_block_bitmap(ext2_fs_t* fs, uint32_t group, const uint8_t* bitmap)
{
    ext4_block_bitmap_csum_set(fs, group, bitmap);
    ext4_gd(fs, group)->bg_flags &= (uint16_t)~EXT4_BG_BLOCK_UNINIT;
    ext4_gd_mark_dirty(fs, group);
    return ext4_write_meta_block(fs, ext4_gd_block_bitmap(fs, group), bitmap);
}

static int ext4_read_inode_bitmap(ext2_fs_t* fs, uint32_t group, uint8_t* bitmap)
{
    ext2_group_desc_t* d = ext4_gd(fs, group);
    if ((fs->metadata_csum || fs->gdt_csum) && (d->bg_flags & EXT4_BG_INODE_UNINIT)) {
        memset(bitmap, 0, fs->block_size);
        ext4_mark_bitmap_end(fs->inodes_per_group, fs->block_size * 8, bitmap);
        return 0;
    }
    return ext2_read_block(fs, ext4_gd_inode_bitmap(fs, group), bitmap);
}

static int ext4_write_inode_bitmap(ext2_fs_t* fs, uint32_t group, const uint8_t* bitmap)
{
    ext4_inode_bitmap_csum_set(fs, group, bitmap);
    ext4_gd(fs, group)->bg_flags &= (uint16_t)~EXT4_BG_INODE_UNINIT;
    ext4_gd_mark_dirty(fs, group);
    return ext4_write_meta_block(fs, ext4_gd_inode_bitmap(fs, group), bitmap);
}

/* ===========================================
 * Blocs liberes dans la transaction courante
 * =========================================== */

static int ext4_recently_freed(ext2_fs_t* fs, uint64_t block)
{
    for (uint32_t i = 0; i < fs->freed_count; i++) {
        if (block >= fs->freed[i].start &&
            block < fs->freed[i].start + fs->freed[i].count) return 1;
    }
    return 0;
}

static void ext4_remember_freed(ext2_fs_t* fs, uint64_t start, uint32_t count)
{
    if (!ext4_journal_active(fs) || !count) return;
    if (fs->freed_count) {
        ext4_freed_range_t* last = &fs->freed[fs->freed_count - 1];
        if (last->start + last->count == start && last->count + (uint64_t)count <= UINT32_MAX) {
            last->count += count;
            return;
        }
    }
    if (fs->freed_count == fs->freed_capacity) {
        uint32_t capacity = fs->freed_capacity ? fs->freed_capacity * 2 : 64;
        ext4_freed_range_t* grown = kmalloc(capacity * sizeof(*grown));
        if (!grown) {
            /* Sans memoire, forcer la protection par un commit immediat. */
            KLOG_WARN("EXT4", "Freed-block list allocation failed");
            return;
        }
        if (fs->freed) {
            memcpy(grown, fs->freed, fs->freed_count * sizeof(*grown));
            kfree(fs->freed);
        }
        fs->freed = grown;
        fs->freed_capacity = capacity;
    }
    fs->freed[fs->freed_count].start = start;
    fs->freed[fs->freed_count].count = count;
    fs->freed_count++;
}

void ext4_forget_freed(ext2_fs_t* fs)
{
    fs->freed_count = 0;
}

/* ===========================================
 * Allocation de blocs
 * =========================================== */

uint64_t ext4_inode_goal(ext2_fs_t* fs, uint32_t inode_num)
{
    uint32_t group = inode_num ? (inode_num - 1) / fs->inodes_per_group : 0;
    if (group >= fs->num_groups) group = 0;
    return ext4_group_first_block(fs, group);
}

int ext4_alloc_blocks(ext2_fs_t* fs, uint64_t goal, uint32_t wanted,
                      uint64_t* first, uint32_t* count)
{
    if (fs->read_only) return -EROFS;
    if (!wanted) return -EINVAL;
    if (!ext4_sb_free_blocks(&fs->superblock)) return -ENOSPC;
    uint64_t base = fs->superblock.s_first_data_block;
    if (goal < base || goal >= fs->blocks_count) goal = base;
    uint32_t goal_group = (uint32_t)((goal - base) / fs->blocks_per_group);
    uint8_t* bitmap = kmalloc(fs->block_size);
    if (!bitmap) return -ENOMEM;
    int result = -ENOSPC;
    for (uint32_t pass = 0; pass <= fs->num_groups; pass++) {
        uint32_t group = (goal_group + pass) % fs->num_groups;
        if (!ext4_gd_free_blocks(fs, group)) continue;
        int initialized;
        int error = ext4_read_block_bitmap(fs, group, bitmap, &initialized);
        if (error) { result = error; continue; }
        uint32_t limit = ext4_group_blocks(fs, group);
        uint64_t group_first = ext4_group_first_block(fs, group);
        uint32_t start_bit = 0;
        if (pass == 0 && goal >= group_first) start_bit = (uint32_t)(goal - group_first);
        if (pass == fs->num_groups) {
            /* Dernier passage : partie du groupe cible situee avant le but. */
            limit = start_bit = 0;
            limit = (uint32_t)(goal - ext4_group_first_block(fs, goal_group));
            if (group != goal_group || !limit) continue;
        }
        uint32_t found = UINT32_MAX;
        for (uint32_t bit = start_bit; bit < limit; bit++) {
            if ((bit & 7) == 0 && bit + 8 <= limit && bitmap[bit >> 3] == 0xFF) {
                bit += 7;
                continue;
            }
            if (test_bit(bitmap, bit)) continue;
            if (ext4_recently_freed(fs, group_first + bit)) continue;
            found = bit;
            break;
        }
        if (found == UINT32_MAX) continue;
        uint32_t run = 1;
        while (run < wanted && found + run < limit && !test_bit(bitmap, found + run) &&
               !ext4_recently_freed(fs, group_first + found + run)) run++;
        for (uint32_t i = 0; i < run; i++) set_bit(bitmap, found + i);
        uint32_t group_free = ext4_gd_free_blocks(fs, group);
        if (group_free < run) {
            KLOG_ERROR_DEC("EXT4", "Free block counter underflow, group ", group);
            result = -EIO;
            break;
        }
        ext4_gd_set_free_blocks(fs, group, group_free - run);
        ext4_sb_set_free_blocks(&fs->superblock, ext4_sb_free_blocks(&fs->superblock) - run);
        error = ext4_write_block_bitmap(fs, group, bitmap);
        if (error) { result = error; break; }
        (void)initialized;
        *first = group_first + found;
        *count = run;
        fs->alloc_rotor = group;
        result = 0;
        break;
    }
    kfree(bitmap);
    return result;
}

int ext4_free_blocks(ext2_fs_t* fs, uint64_t start, uint32_t count)
{
    if (fs->read_only) return -EROFS;
    if (!count) return 0;
    uint64_t base = fs->superblock.s_first_data_block;
    if (start < base || start + count > fs->blocks_count || start + count < start)
        return -EIO;
    uint8_t* bitmap = kmalloc(fs->block_size);
    if (!bitmap) return -ENOMEM;
    int result = 0;
    uint64_t block = start, end = start + count;
    while (block < end) {
        uint32_t group = (uint32_t)((block - base) / fs->blocks_per_group);
        uint64_t group_first = ext4_group_first_block(fs, group);
        uint64_t group_end = group_first + ext4_group_blocks(fs, group);
        uint64_t stop = end < group_end ? end : group_end;
        int initialized;
        int error = ext4_read_block_bitmap(fs, group, bitmap, &initialized);
        if (error) { result = error; break; }
        uint32_t released = 0;
        for (uint64_t b = block; b < stop; b++) {
            uint32_t bit = (uint32_t)(b - group_first);
            if (!test_bit(bitmap, bit)) {
                KLOG_ERROR_DEC("EXT4", "Freeing an already free block: ", (uint32_t)b);
                result = -EIO;
                continue;
            }
            clear_bit(bitmap, bit);
            released++;
        }
        ext4_gd_set_free_blocks(fs, group, ext4_gd_free_blocks(fs, group) + released);
        ext4_sb_set_free_blocks(&fs->superblock,
                                ext4_sb_free_blocks(&fs->superblock) + released);
        error = ext4_write_block_bitmap(fs, group, bitmap);
        if (error) { result = error; break; }
        ext4_remember_freed(fs, block, (uint32_t)(stop - block));
        block = stop;
    }
    kfree(bitmap);
    return result;
}

/* ===========================================
 * Allocation d'inodes
 * =========================================== */

int ext4_alloc_inode(ext2_fs_t* fs, uint32_t parent_inode, int directory,
                     uint32_t* inode_num)
{
    if (fs->read_only) return -EROFS;
    if (!fs->superblock.s_free_inodes_count) return -ENOSPC;
    uint32_t start = parent_inode ? (parent_inode - 1) / fs->inodes_per_group : 0;
    if (start >= fs->num_groups) start = 0;
    if (directory) {
        /* Repartir les repertoires : groupe avec le plus d'inodes libres
         * parmi ceux qui ont encore de la place pour des donnees. */
        uint32_t best = start, best_free = 0;
        for (uint32_t g = 0; g < fs->num_groups; g++) {
            uint32_t free = ext4_gd_free_inodes(fs, g);
            if (free > best_free && ext4_gd_free_blocks(fs, g)) {
                best = g;
                best_free = free;
            }
        }
        start = best;
    }
    uint8_t* bitmap = kmalloc(fs->block_size);
    if (!bitmap) return -ENOMEM;
    int result = -ENOSPC;
    uint32_t first_ino = fs->superblock.s_rev_level ? fs->superblock.s_first_ino : 11;
    for (uint32_t pass = 0; pass < fs->num_groups; pass++) {
        uint32_t group = (start + pass) % fs->num_groups;
        if (!ext4_gd_free_inodes(fs, group)) continue;
        int error = ext4_read_inode_bitmap(fs, group, bitmap);
        if (error) { result = error; continue; }
        uint32_t found = UINT32_MAX;
        for (uint32_t bit = 0; bit < fs->inodes_per_group; bit++) {
            if ((bit & 7) == 0 && bit + 8 <= fs->inodes_per_group &&
                bitmap[bit >> 3] == 0xFF) {
                bit += 7;
                continue;
            }
            if (test_bit(bitmap, bit)) continue;
            uint32_t number = group * fs->inodes_per_group + bit + 1;
            if (number < first_ino) continue;
            found = bit;
            break;
        }
        if (found == UINT32_MAX) continue;
        ext2_group_desc_t* d = ext4_gd(fs, group);
        /* Linux initialise le bitmap de blocs avant d'utiliser un groupe. */
        if ((fs->metadata_csum || fs->gdt_csum) && (d->bg_flags & EXT4_BG_BLOCK_UNINIT)) {
            uint8_t* blocks = kmalloc(fs->block_size);
            if (!blocks) { result = -ENOMEM; break; }
            int initialized;
            error = ext4_read_block_bitmap(fs, group, blocks, &initialized);
            if (!error) error = ext4_write_block_bitmap(fs, group, blocks);
            kfree(blocks);
            if (error) { result = error; break; }
        }
        set_bit(bitmap, found);
        error = ext4_write_inode_bitmap(fs, group, bitmap);
        if (error) { result = error; break; }
        if (fs->metadata_csum || fs->gdt_csum) {
            uint32_t unused = ext4_gd_itable_unused(fs, group);
            uint32_t used = fs->inodes_per_group - unused;
            if (found >= used) ext4_gd_set_itable_unused(fs, group, fs->inodes_per_group - found - 1);
        }
        ext4_gd_set_free_inodes(fs, group, ext4_gd_free_inodes(fs, group) - 1);
        if (directory)
            ext4_gd_set_used_dirs(fs, group, ext4_gd_used_dirs(fs, group) + 1);
        ext4_gd_mark_dirty(fs, group);
        fs->superblock.s_free_inodes_count--;
        *inode_num = group * fs->inodes_per_group + found + 1;
        result = 0;
        break;
    }
    kfree(bitmap);
    return result;
}

int ext4_free_inode(ext2_fs_t* fs, uint32_t inode_num, int directory)
{
    if (fs->read_only) return -EROFS;
    if (!inode_num || inode_num > fs->superblock.s_inodes_count) return -EIO;
    uint32_t group = (inode_num - 1) / fs->inodes_per_group;
    uint32_t bit = (inode_num - 1) % fs->inodes_per_group;
    uint8_t* bitmap = kmalloc(fs->block_size);
    if (!bitmap) return -ENOMEM;
    int error = ext4_read_inode_bitmap(fs, group, bitmap);
    if (!error && !test_bit(bitmap, bit)) {
        KLOG_ERROR_DEC("EXT4", "Freeing an already free inode: ", inode_num);
        error = -EIO;
    }
    if (!error) {
        clear_bit(bitmap, bit);
        error = ext4_write_inode_bitmap(fs, group, bitmap);
    }
    if (!error) {
        ext4_gd_set_free_inodes(fs, group, ext4_gd_free_inodes(fs, group) + 1);
        if (directory && ext4_gd_used_dirs(fs, group))
            ext4_gd_set_used_dirs(fs, group, ext4_gd_used_dirs(fs, group) - 1);
        ext4_gd_mark_dirty(fs, group);
        fs->superblock.s_free_inodes_count++;
    }
    kfree(bitmap);
    return error;
}

/* ===========================================
 * Inodes
 * =========================================== */

static int ext4_inode_location(ext2_fs_t* fs, uint32_t inode_num, uint64_t* block,
                               uint32_t* offset)
{
    if (!inode_num || inode_num > fs->superblock.s_inodes_count) return -EINVAL;
    uint32_t index = inode_num - 1;
    uint32_t group = index / fs->inodes_per_group;
    if (group >= fs->num_groups) return -EIO;
    index %= fs->inodes_per_group;
    uint32_t per_block = fs->block_size / fs->inode_size;
    *block = ext4_gd_inode_table(fs, group) + index / per_block;
    *offset = (index % per_block) * fs->inode_size;
    return 0;
}

static uint32_t ext4_inode_extra(ext2_fs_t* fs, const ext2_inode_t* inode)
{
    if (fs->inode_size <= EXT4_GOOD_OLD_INODE_SIZE) return 0;
    uint32_t extra = inode->i_extra_isize;
    uint32_t room = fs->inode_size - EXT4_GOOD_OLD_INODE_SIZE;
    if (extra > room) extra = room;
    if (extra > EXT4_INODE_EXTRA_WANTED) extra = EXT4_INODE_EXTRA_WANTED;
    return extra & ~3u;
}

uint32_t ext4_inode_csum_seed(ext2_fs_t* fs, uint32_t inode_num,
                              const ext2_inode_t* inode)
{
    uint32_t le_number = inode_num, le_generation = inode->i_generation;
    uint32_t crc = ext4_crc32c(fs->csum_seed, &le_number, sizeof(le_number));
    return ext4_crc32c(crc, &le_generation, sizeof(le_generation));
}

/* Somme de controle d'un inode brut (inode_size octets). */
static uint32_t ext4_raw_inode_csum(ext2_fs_t* fs, uint32_t inode_num,
                                    const uint8_t* raw)
{
    const ext2_inode_t* inode = (const ext2_inode_t*)raw;
    uint16_t dummy = 0;
    uint32_t offset = offsetof(ext2_inode_t, i_checksum_lo);
    uint32_t crc = ext4_inode_csum_seed(fs, inode_num, inode);
    crc = ext4_crc32c(crc, raw, offset);
    crc = ext4_crc32c(crc, &dummy, 2);
    offset += 2;
    crc = ext4_crc32c(crc, raw + offset, EXT4_GOOD_OLD_INODE_SIZE - offset);
    if (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE) {
        offset = offsetof(ext2_inode_t, i_checksum_hi);
        crc = ext4_crc32c(crc, raw + EXT4_GOOD_OLD_INODE_SIZE,
                          offset - EXT4_GOOD_OLD_INODE_SIZE);
        if (inode->i_extra_isize >= 4) {
            crc = ext4_crc32c(crc, &dummy, 2);
            offset += 2;
        }
        crc = ext4_crc32c(crc, raw + offset, fs->inode_size - offset);
    }
    return crc;
}

static void ext4_raw_inode_csum_set(ext2_fs_t* fs, uint32_t inode_num, uint8_t* raw)
{
    if (!fs->metadata_csum) return;
    ext2_inode_t* inode = (ext2_inode_t*)raw;
    uint32_t crc = ext4_raw_inode_csum(fs, inode_num, raw);
    inode->i_checksum_lo = (uint16_t)crc;
    if (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE && inode->i_extra_isize >= 4)
        inode->i_checksum_hi = (uint16_t)(crc >> 16);
}

static int ext4_raw_inode_csum_ok(ext2_fs_t* fs, uint32_t inode_num, const uint8_t* raw)
{
    if (!fs->metadata_csum) return 1;
    const ext2_inode_t* inode = (const ext2_inode_t*)raw;
    uint32_t crc = ext4_raw_inode_csum(fs, inode_num, raw);
    uint32_t stored = inode->i_checksum_lo;
    if (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE && inode->i_extra_isize >= 4) {
        stored |= (uint32_t)inode->i_checksum_hi << 16;
    } else {
        crc &= 0xFFFF;
    }
    return crc == stored;
}

int ext2_read_inode(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode)
{
    if (!fs || !inode) return -EINVAL;
    uint64_t block;
    uint32_t offset;
    int error = ext4_inode_location(fs, inode_num, &block, &offset);
    if (error) return error;
    uint8_t* buffer = kmalloc(fs->block_size);
    if (!buffer) return -ENOMEM;
    error = ext2_read_block(fs, block, buffer);
    if (!error) {
        uint8_t* raw = buffer + offset;
        memset(inode, 0, sizeof(*inode));
        uint32_t copy = fs->inode_size < sizeof(*inode) ? fs->inode_size : sizeof(*inode);
        memcpy(inode, raw, copy);
        /* Les champs au-dela de i_extra_isize appartiennent aux xattrs. */
        uint32_t extra = ext4_inode_extra(fs, inode);
        if (EXT4_GOOD_OLD_INODE_SIZE + extra < sizeof(*inode))
            memset((uint8_t*)inode + EXT4_GOOD_OLD_INODE_SIZE + extra, 0,
                   sizeof(*inode) - EXT4_GOOD_OLD_INODE_SIZE - extra);
        if (fs->inode_size <= EXT4_GOOD_OLD_INODE_SIZE) inode->i_extra_isize = 0;
        if (inode->i_mode && !ext4_raw_inode_csum_ok(fs, inode_num, raw)) {
            static uint32_t reported;
            if (reported++ < 8)
                KLOG_WARN_DEC("EXT4", "Inode checksum mismatch, inode ", inode_num);
        }
    }
    kfree(buffer);
    return error;
}

static int ext4_store_inode(ext2_fs_t* fs, uint32_t inode_num,
                            const ext2_inode_t* inode, int fresh)
{
    if (fs->read_only) return -EROFS;
    uint64_t block;
    uint32_t offset;
    int error = ext4_inode_location(fs, inode_num, &block, &offset);
    if (error) return error;
    uint8_t* buffer = kmalloc(fs->block_size);
    if (!buffer) return -ENOMEM;
    error = ext2_read_block(fs, block, buffer);
    if (!error) {
        uint8_t* raw = buffer + offset;
        if (fresh) memset(raw, 0, fs->inode_size);
        uint32_t extra = ext4_inode_extra(fs, inode);
        memcpy(raw, inode, EXT4_GOOD_OLD_INODE_SIZE + extra);
        if (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE)
            ((ext2_inode_t*)raw)->i_extra_isize = (uint16_t)extra;
        ext4_raw_inode_csum_set(fs, inode_num, raw);
        error = ext4_write_meta_block(fs, block, buffer);
    }
    kfree(buffer);
    return error;
}

/* Copie integrale de l'emplacement d'inode (inode_size octets, xattrs inclus). */
int ext4_read_raw_inode(ext2_fs_t* fs, uint32_t inode_num, uint8_t* raw)
{
    uint64_t block;
    uint32_t offset;
    int error = ext4_inode_location(fs, inode_num, &block, &offset);
    if (error) return error;
    uint8_t* buffer = kmalloc(fs->block_size);
    if (!buffer) return -ENOMEM;
    error = ext2_read_block(fs, block, buffer);
    if (!error) memcpy(raw, buffer + offset, fs->inode_size);
    kfree(buffer);
    return error;
}

int ext4_write_raw_inode(ext2_fs_t* fs, uint32_t inode_num, uint8_t* raw)
{
    if (fs->read_only) return -EROFS;
    uint64_t block;
    uint32_t offset;
    int error = ext4_inode_location(fs, inode_num, &block, &offset);
    if (error) return error;
    uint8_t* buffer = kmalloc(fs->block_size);
    if (!buffer) return -ENOMEM;
    error = ext2_read_block(fs, block, buffer);
    if (!error) {
        ext4_raw_inode_csum_set(fs, inode_num, raw);
        memcpy(buffer + offset, raw, fs->inode_size);
        error = ext4_write_meta_block(fs, block, buffer);
    }
    kfree(buffer);
    return error;
}

int ext2_write_inode(ext2_fs_t* fs, uint32_t inode_num, const ext2_inode_t* inode)
{
    return ext4_store_inode(fs, inode_num, inode, 0);
}

int ext4_write_new_inode(ext2_fs_t* fs, uint32_t inode_num, const ext2_inode_t* inode)
{
    return ext4_store_inode(fs, inode_num, inode, 1);
}

uint64_t ext4_inode_size(const ext2_inode_t* inode)
{
    return inode->i_size | ((uint64_t)inode->i_size_high << 32);
}

void ext4_inode_set_size(ext2_inode_t* inode, uint64_t size)
{
    inode->i_size = (uint32_t)size;
    inode->i_size_high = (uint32_t)(size >> 32);
}

uint64_t ext4_inode_sectors(ext2_fs_t* fs, const ext2_inode_t* inode)
{
    uint64_t value = inode->i_blocks;
    if (fs->huge_file) {
        value |= (uint64_t)inode->i_blocks_high << 32;
        if (inode->i_flags & EXT4_HUGE_FILE_FL) value *= fs->block_size / 512;
    }
    return value;
}

int ext4_inode_add_blocks(ext2_fs_t* fs, ext2_inode_t* inode, int64_t blocks)
{
    uint64_t unit = (fs->huge_file && (inode->i_flags & EXT4_HUGE_FILE_FL))
                        ? 1 : fs->block_size / 512;
    uint64_t value = inode->i_blocks;
    if (fs->huge_file) value |= (uint64_t)inode->i_blocks_high << 32;
    int64_t delta = blocks * (int64_t)unit;
    if (delta < 0 && (uint64_t)(-delta) > value) {
        value = 0;
    } else {
        value = (uint64_t)((int64_t)value + delta);
    }
    uint64_t limit = fs->huge_file ? 0xFFFFFFFFFFFFull : 0xFFFFFFFFull;
    if (value > limit) return -EFBIG;
    inode->i_blocks = (uint32_t)value;
    if (fs->huge_file) inode->i_blocks_high = (uint16_t)(value >> 32);
    return 0;
}

uint64_t ext4_inode_file_acl(const ext2_inode_t* inode)
{
    return inode->i_file_acl | ((uint64_t)inode->i_file_acl_high << 32);
}

void ext4_inode_set_file_acl(ext2_inode_t* inode, uint64_t block)
{
    inode->i_file_acl = (uint32_t)block;
    inode->i_file_acl_high = (uint16_t)(block >> 32);
}

static uint32_t ext4_encode_extra(uint64_t seconds, uint32_t nanoseconds)
{
    return (uint32_t)((seconds >> 32) & 3) | (nanoseconds << 2);
}

void ext4_inode_touch(ext2_inode_t* inode, int atime, int mtime, int ctime)
{
    uint64_t now_ms = timer_get_realtime_ms();
    uint64_t seconds = now_ms / 1000;
    uint32_t nanoseconds = (uint32_t)(now_ms % 1000) * 1000000u;
    uint32_t extra = ext4_encode_extra(seconds, nanoseconds);
    uint32_t extra_size = inode->i_extra_isize;
    if (atime) {
        inode->i_atime = (uint32_t)seconds;
        if (extra_size >= 16) inode->i_atime_extra = extra;
    }
    if (mtime) {
        inode->i_mtime = (uint32_t)seconds;
        if (extra_size >= 12) inode->i_mtime_extra = extra;
    }
    if (ctime) {
        inode->i_ctime = (uint32_t)seconds;
        if (extra_size >= 8) inode->i_ctime_extra = extra;
    }
}

void ext4_inode_init_times(ext2_inode_t* inode)
{
    ext4_inode_touch(inode, 1, 1, 1);
    if (inode->i_extra_isize >= 24) {
        inode->i_crtime = inode->i_ctime;
        inode->i_crtime_extra = inode->i_ctime_extra;
    }
}

/* ===========================================
 * Bloc d'attributs etendus partage
 * =========================================== */

#define EXT4_XATTR_MAGIC 0xEA020000u

int ext4_release_xattr_block(ext2_fs_t* fs, ext2_inode_t* inode)
{
    uint64_t block = ext4_inode_file_acl(inode);
    if (!block) return 0;
    uint8_t* buffer = kmalloc(fs->block_size);
    if (!buffer) return -ENOMEM;
    int error = ext2_read_block(fs, block, buffer);
    if (!error) {
        uint32_t* header = (uint32_t*)buffer;
        if (header[0] != EXT4_XATTR_MAGIC) {
            KLOG_ERROR_DEC("EXT4", "Invalid xattr block: ", (uint32_t)block);
            error = -EIO;
        } else if (header[1] <= 1) {
            error = ext4_free_blocks(fs, block, 1);
            if (!error) ext4_inode_add_blocks(fs, inode, -1);
        } else {
            header[1]--;
            if (fs->metadata_csum) {
                uint64_t le_block = block;
                header[4] = 0;
                uint32_t crc = ext4_crc32c(fs->csum_seed, &le_block, 8);
                header[4] = ext4_crc32c(crc, buffer, fs->block_size);
            }
            error = ext4_write_meta_block(fs, block, buffer);
            if (!error) ext4_inode_add_blocks(fs, inode, -1);
        }
    }
    kfree(buffer);
    if (!error) ext4_inode_set_file_acl(inode, 0);
    return error;
}
