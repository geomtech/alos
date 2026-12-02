/* src/fs/ext2.c - Driver VFS de la famille Ext2/Ext3/Ext4
 *
 * Ce fichier relie les structures Ext (ext4_meta.c, ext4_extents.c,
 * ext4_dir.c, ext4_journal.c) aux callbacks du VFS ALOS. Chaque operation
 * VFS est une section critique du volume (mutex recursif) ; les operations
 * qui modifient le volume se terminent par la publication du superblock et
 * des descripteurs de groupe dans la transaction courante, puis par un
 * commit si la transaction est assez grosse ou assez ancienne.
 */
#include "ext2.h"
#include "block_cache.h"
#include "../drivers/ata.h"
#include "../include/errno.h"
#include "../include/fcntl.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../kernel/thread.h"
#include "../kernel/timer.h"
#include "../mm/kheap.h"

static vfs_filesystem_t ext2_fs_type;
static vfs_filesystem_t ext3_fs_type;
static vfs_filesystem_t ext4_fs_type;
static vfs_dirent_t ext2_dirent;   /* Dirent statique de l'ancienne API readdir */
#define EXT4_MAX_MOUNTED 4
static ext2_fs_t* ext4_mounted[EXT4_MAX_MOUNTED];
static int ext4_commit_thread_started;
static uint32_t ext4_generation_counter;

/* ===========================================
 * Noeuds VFS
 * =========================================== */

typedef struct ext2_node_data {
    ext2_fs_t* fs;
    uint32_t inode_num;
    ext2_inode_t inode;
    struct ext2_node_data* opened_next;
    unsigned open_refs;
} ext2_node_data_t;

static ext2_node_data_t* opened_nodes;

static int inode_is_open(ext2_fs_t* fs, uint32_t inode_num)
{
    for (ext2_node_data_t* d = opened_nodes; d; d = d->opened_next)
        if (d->fs == fs && d->inode_num == inode_num) return 1;
    return 0;
}

/* ===========================================
 * Verrouillage et transactions
 * =========================================== */

static void ext4_lock(ext2_fs_t* fs)
{
    if (thread_current()) mutex_lock(&fs->lock);
    fs->depth++;
}

static void ext4_unlock(ext2_fs_t* fs)
{
    fs->depth--;
    if (thread_current()) mutex_unlock(&fs->lock);
}

/* Debut d'une operation qui modifie le volume. */
static int ext4_begin_write(ext2_fs_t* fs)
{
    ext4_lock(fs);
    if (fs->depth > 1) {
        /* Ecriture reentrante depuis une operation en cours (typiquement
         * klog vers /system/logs pendant une allocation) : elle verrait des
         * bitmaps a moitie mis a jour et pourrait commiter une operation
         * incomplete. La ligne reste sur la console serie. */
        ext4_unlock(fs);
        return -EBUSY;
    }
    if (fs->read_only) {
        ext4_unlock(fs);
        return -EROFS;
    }
    /* Laisser de la place dans le journal pour l'operation complete. */
    int error = ext4_journal_need_space(fs, 64);
    if (error) {
        ext4_unlock(fs);
        return error;
    }
    return 0;
}

static int ext4_end_write(ext2_fs_t* fs, int result)
{
    int error = ext4_flush_sb_gdt(fs);
    if (!error) error = ext4_journal_maybe_commit(fs);
    if (error) KLOG_ERROR("EXT4", "Failed to publish metadata");
    ext4_unlock(fs);
    return result < 0 ? result : (error ? error : result);
}

/* ===========================================
 * Utilitaires inode
 * =========================================== */

static int ext4_is_fast_symlink(ext2_fs_t* fs, const ext2_inode_t* inode)
{
    if ((inode->i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) return 0;
    if (inode->i_flags & EXT4_INLINE_DATA_FL) return 0;
    uint64_t xattr_sectors = ext4_inode_file_acl(inode) ? fs->block_size / 512 : 0;
    return ext4_inode_sectors(fs, inode) == xattr_sectors;
}

static uint32_t ext4_new_generation(void)
{
    if (!ext4_generation_counter)
        ext4_generation_counter = (uint32_t)timer_get_realtime_ms() * 2654435761u;
    ext4_generation_counter = ext4_generation_counter * 1103515245u + 12345u;
    return ext4_generation_counter;
}

static void ext4_inode_prepare(ext2_fs_t* fs, ext2_inode_t* inode, uint16_t mode)
{
    memset(inode, 0, sizeof(*inode));
    inode->i_mode = mode;
    inode->i_generation = ext4_new_generation();
    if (fs->inode_size >= EXT4_GOOD_OLD_INODE_SIZE + EXT4_INODE_EXTRA_WANTED)
        inode->i_extra_isize = EXT4_INODE_EXTRA_WANTED;
    else if (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE)
        inode->i_extra_isize = (uint16_t)((fs->inode_size - EXT4_GOOD_OLD_INODE_SIZE) & ~3u);
    ext4_inode_init_times(inode);
}

static int ext4_dir_link_inc(ext2_fs_t* fs, ext2_inode_t* dir)
{
    if (dir->i_links_count == 1 && fs->dir_nlink) return 0;
    if (dir->i_links_count >= EXT4_LINK_MAX - 1) {
        if (!fs->dir_nlink) return -EMLINK;
        dir->i_links_count = 1;
        return 0;
    }
    dir->i_links_count++;
    return 0;
}

/* Un repertoire a 1 lien est en mode dir_nlink (compteur sature) : il y
 * reste ; a 2 liens il n'a plus de sous-repertoire a decompter. */
static void ext4_dir_link_dec(ext2_inode_t* dir)
{
    if (dir->i_links_count > 2) dir->i_links_count--;
}

/* Libere toutes les ressources d'un inode sans lien. */
static int ext4_delete_inode(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode)
{
    int directory = (inode->i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    int error = 0;
    if (ext4_is_fast_symlink(fs, inode)) {
        memset(inode->i_block, 0, sizeof(inode->i_block));
    } else if (!(inode->i_flags & EXT4_INLINE_DATA_FL)) {
        error = ext4_truncate_blocks(fs, inode, inode_num, 0);
    }
    if (!error) error = ext4_release_xattr_block(fs, inode);
    if (error) {
        ext2_write_inode(fs, inode_num, inode);
        return error;
    }
    ext4_inode_set_size(inode, 0);
    inode->i_links_count = 0;
    uint64_t now = timer_get_realtime_ms() / 1000;
    inode->i_dtime = now ? (uint32_t)now : 1;
    error = ext2_write_inode(fs, inode_num, inode);
    if (!error) error = ext4_free_inode(fs, inode_num, directory);
    return error;
}

/* Liste d'orphelins : inodes sans lien encore ouverts (s_last_orphan). */
static int ext4_orphan_add(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode)
{
    inode->i_dtime = fs->superblock.s_last_orphan;
    fs->superblock.s_last_orphan = inode_num;
    fs->sb_dirty = 1;
    return ext2_write_inode(fs, inode_num, inode);
}

static int ext4_orphan_remove(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode)
{
    uint32_t next = inode->i_dtime;
    if (fs->superblock.s_last_orphan == inode_num) {
        fs->superblock.s_last_orphan = next;
        fs->sb_dirty = 1;
        return 0;
    }
    uint32_t current = fs->superblock.s_last_orphan;
    for (uint32_t guard = 0; current && guard < fs->superblock.s_inodes_count; guard++) {
        ext2_inode_t other;
        int error = ext2_read_inode(fs, current, &other);
        if (error) return error;
        if (other.i_dtime == inode_num) {
            other.i_dtime = next;
            return ext2_write_inode(fs, current, &other);
        }
        current = other.i_dtime;
    }
    return 0;
}

static int ext4_process_orphans(ext2_fs_t* fs)
{
    uint32_t current = fs->superblock.s_last_orphan;
    uint32_t processed = 0;
    while (current && processed < fs->superblock.s_inodes_count) {
        ext2_inode_t inode;
        int error = ext2_read_inode(fs, current, &inode);
        if (error) return error;
        uint32_t next = inode.i_dtime;
        if (!inode.i_links_count) {
            error = ext4_delete_inode(fs, current, &inode);
        } else {
            /* Orphelin de troncature : liberer les blocs au-dela de i_size. */
            uint64_t keep = (ext4_inode_size(&inode) + fs->block_size - 1) >> fs->log_block_size;
            inode.i_dtime = 0;
            if (!ext4_is_fast_symlink(fs, &inode))
                error = ext4_truncate_blocks(fs, &inode, current, keep);
            if (!error) error = ext2_write_inode(fs, current, &inode);
        }
        if (error) return error;
        processed++;
        current = next;
    }
    if (fs->superblock.s_last_orphan) {
        fs->superblock.s_last_orphan = 0;
        fs->sb_dirty = 1;
        KLOG_INFO_DEC("EXT4", "Orphan inodes cleaned up: ", processed);
    }
    return 0;
}

/* ===========================================
 * Creation des noeuds VFS
 * =========================================== */

static uint32_t ext2_type_to_vfs(uint16_t mode)
{
    switch (mode & EXT2_S_IFMT) {
        case EXT2_S_IFREG: return VFS_FILE;
        case EXT2_S_IFDIR: return VFS_DIRECTORY;
        case EXT2_S_IFCHR: return VFS_CHARDEVICE;
        case EXT2_S_IFBLK: return VFS_BLOCKDEVICE;
        case EXT2_S_IFLNK: return VFS_SYMLINK;
        case EXT2_S_IFIFO: return VFS_PIPE;
        default: return VFS_FILE;
    }
}

static uint32_t ext2_ftype_to_vfs(uint8_t file_type)
{
    switch (file_type) {
        case EXT2_FT_REG_FILE: return VFS_FILE;
        case EXT2_FT_DIR: return VFS_DIRECTORY;
        case EXT2_FT_CHRDEV: return VFS_CHARDEVICE;
        case EXT2_FT_BLKDEV: return VFS_BLOCKDEVICE;
        case EXT2_FT_SYMLINK: return VFS_SYMLINK;
        case EXT2_FT_FIFO: return VFS_PIPE;
        default: return 0;
    }
}

static int ext2_vfs_read(vfs_node_t*, uint64_t, uint32_t, uint8_t*);
static int ext2_vfs_write(vfs_node_t*, uint64_t, uint32_t, const uint8_t*);
static int ext2_vfs_open(vfs_node_t*, uint32_t);
static int ext2_vfs_close(vfs_node_t*);
static int ext2_vfs_stat(vfs_node_t*, struct stat*);
static int ext2_vfs_statvfs(vfs_node_t*, struct statvfs*);
static int ext2_vfs_set_times(vfs_node_t*, uint32_t, uint32_t, uint32_t);
static void ext2_dispose_node(vfs_node_t*);
static int ext2_vfs_sync(vfs_node_t*);
static int ext2_vfs_truncate(vfs_node_t*);
static int ext2_vfs_resize(vfs_node_t*, uint64_t);
static int ext2_vfs_readlink(vfs_node_t*, char*, uint32_t);
static vfs_dirent_t* ext2_vfs_readdir(vfs_node_t*, uint32_t);
static vfs_node_t* ext2_vfs_finddir(vfs_node_t*, const char*);
static int ext2_readdir_checked(vfs_node_t*, uint32_t, vfs_dirent_t*);
static int ext2_lookup_checked(vfs_node_t*, const char*, vfs_node_t**);
static int ext2_vfs_mkdir(vfs_node_t*, const char*);
static int ext2_vfs_create(vfs_node_t*, const char*, uint32_t);
static int ext2_vfs_unlink(vfs_node_t*, const char*);
static int ext2_vfs_symlink(vfs_node_t*, const char*, const char*);
static int ext2_vfs_rename(vfs_node_t*, const char*, vfs_node_t*, const char*);
static int ext2_vfs_link(vfs_node_t*, const char*, vfs_node_t*);
static int ext2_vfs_xattr(vfs_node_t*, int, const char*, void*, uint32_t, int);
static int ext2_vfs_allocate(vfs_node_t*, int, uint64_t, uint64_t);

static void ext2_node_refresh(vfs_node_t* node, const ext2_inode_t* inode)
{
    node->type = ext2_type_to_vfs(inode->i_mode);
    node->permissions = inode->i_mode & 0x0FFF;
    node->uid = inode->i_uid | ((uint32_t)inode->i_uid_high << 16);
    node->gid = inode->i_gid | ((uint32_t)inode->i_gid_high << 16);
    uint64_t size = ext4_inode_size(inode);
    node->size = size;
    node->atime = inode->i_atime;
    node->mtime = inode->i_mtime;
    node->ctime = inode->i_ctime;
}

static int ext2_create_node_checked(ext2_fs_t* fs, uint32_t inode_num,
                                    const char* name, vfs_node_t** output)
{
    vfs_node_t* node = kmalloc(sizeof(vfs_node_t));
    if (!node) return -ENOMEM;
    memset(node, 0, sizeof(*node));
    ext2_node_data_t* data = kmalloc(sizeof(ext2_node_data_t));
    if (!data) {
        kfree(node);
        return -ENOMEM;
    }
    memset(data, 0, sizeof(*data));
    data->fs = fs;
    data->inode_num = inode_num;
    int error = ext2_read_inode(fs, inode_num, &data->inode);
    if (!error && !data->inode.i_mode) error = -EIO;
    if (error) {
        kfree(data);
        kfree(node);
        return error;
    }
    size_t i = 0;
    while (name[i] && i < VFS_MAX_NAME) {
        node->name[i] = name[i];
        i++;
    }
    node->name[i] = 0;
    node->inode = inode_num;
    ext2_node_refresh(node, &data->inode);
    node->fs_data = data;
    node->mount = fs->mount;
    node->read = ext2_vfs_read;
    node->write = ext2_vfs_write;
    node->open = ext2_vfs_open;
    node->close = ext2_vfs_close;
    node->stat = ext2_vfs_stat;
    node->statvfs = ext2_vfs_statvfs;
    node->set_times = ext2_vfs_set_times;
    node->dispose = ext2_dispose_node;
    node->sync = ext2_vfs_sync;
    node->truncate = ext2_vfs_truncate;
    node->resize = ext2_vfs_resize;
    node->readlink = ext2_vfs_readlink;
    node->xattr = ext2_vfs_xattr;
    node->allocate = ext2_vfs_allocate;
    if (node->type == VFS_DIRECTORY) {
        node->readdir = ext2_vfs_readdir;
        node->readdir_checked = ext2_readdir_checked;
        node->lookup_checked = ext2_lookup_checked;
        node->finddir = ext2_vfs_finddir;
        node->mkdir = ext2_vfs_mkdir;
        node->create = ext2_vfs_create;
        node->unlink = ext2_vfs_unlink;
        node->symlink = ext2_vfs_symlink;
        node->rename = ext2_vfs_rename;
        node->link = ext2_vfs_link;
    }
    *output = node;
    return 0;
}

static void ext2_dispose_node(vfs_node_t* node)
{
    kfree(node->fs_data);
    kfree(node);
}

/* ===========================================
 * Lecture / ecriture
 * =========================================== */

static int ext2_vfs_read(vfs_node_t* node, uint64_t offset, uint32_t size, uint8_t* buffer)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data) return -EIO;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    int result = ext2_read_inode(fs, data->inode_num, &data->inode);
    if (!result) {
        ext2_node_refresh(node, &data->inode);
        if (ext4_is_fast_symlink(fs, &data->inode)) {
            uint64_t length = ext4_inode_size(&data->inode);
            if (offset >= length) result = 0;
            else {
                uint32_t count = size < length - offset ? size : (uint32_t)(length - offset);
                memcpy(buffer, (uint8_t*)data->inode.i_block + offset, count);
                result = (int)count;
            }
        } else {
            result = ext4_read_inode_data(fs, &data->inode, data->inode_num, offset,
                                          size, buffer);
        }
    }
    ext4_unlock(fs);
    return result;
}

/* Remet a zero la fin du bloc contenant `from` (octets >= from). */
static int ext4_zero_block_tail(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                                uint64_t from)
{
    uint32_t inner = (uint32_t)(from & (fs->block_size - 1));
    if (!inner) return 0;
    uint64_t pblk;
    int run = ext4_map_blocks(fs, inode, inode_num, (uint32_t)(from >> fs->log_block_size),
                              1, &pblk);
    if (run < 0) return run;
    if (!pblk) return 0;
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    int error = ext2_read_block(fs, pblk, block);
    if (!error) {
        memset(block + inner, 0, fs->block_size - inner);
        error = ext4_write_data_block(fs, pblk, block);
    }
    kfree(block);
    return error;
}

static int ext4_write_data(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                           uint64_t offset, uint32_t size, const uint8_t* buffer)
{
    uint64_t old_size = ext4_inode_size(inode);
    uint64_t end = offset + size;
    if ((end + fs->block_size - 1) >> fs->log_block_size > 0x100000000ull) return -EFBIG;
    if (!fs->large_file && end > INT32_MAX) return -EFBIG;
    int error = 0;
    if (offset > old_size) error = ext4_zero_block_tail(fs, inode, inode_num, old_size);
    if (error) return error;
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    uint32_t done = 0;
    /* Blocs fraichement alloues : [fresh_start, fresh_end). */
    uint64_t fresh_start = 0, fresh_end = 0;
    while (done < size) {
        uint64_t position = offset + done;
        uint32_t lblk = (uint32_t)(position >> fs->log_block_size);
        uint32_t inner = (uint32_t)(position & (fs->block_size - 1));
        uint32_t last = (uint32_t)((end - 1) >> fs->log_block_size);
        uint64_t pblk;
        int run = ext4_map_blocks(fs, inode, inode_num, lblk, last - lblk + 1, &pblk);
        if (run <= 0) { error = run < 0 ? run : -EIO; break; }
        if (!pblk) {
            error = ext4_allocate_range(fs, inode, inode_num, lblk, (uint32_t)run, 0);
            if (error) break;
            fresh_start = lblk;
            fresh_end = (uint64_t)lblk + (uint32_t)run;
            continue;
        }
        for (int i = 0; i < run && done < size; i++) {
            uint32_t chunk = fs->block_size - inner;
            if (chunk > size - done) chunk = size - done;
            uint64_t current = (uint64_t)lblk + (uint32_t)i;
            const uint8_t* source = buffer + done;
            if (chunk != fs->block_size) {
                if (current >= fresh_start && current < fresh_end) {
                    memset(block, 0, fs->block_size);
                } else if (ext2_read_block(fs, pblk + (uint32_t)i, block)) {
                    error = -EIO;
                    break;
                }
                memcpy(block + inner, buffer + done, chunk);
                source = block;
            }
            if (ext4_write_data_block(fs, pblk + (uint32_t)i, source)) { error = -EIO; break; }
            done += chunk;
            inner = 0;
        }
        if (error) break;
    }
    kfree(block);
    if (offset + done > old_size) ext4_inode_set_size(inode, offset + done);
    if (done) ext4_inode_touch(inode, 0, 1, 1);
    int written = ext2_write_inode(fs, inode_num, inode);
    if (done) return written ? written : (int)done;
    return error ? error : written;
}

static int ext2_vfs_write(vfs_node_t* node, uint64_t offset, uint32_t size,
                          const uint8_t* buffer)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data) return -EIO;
    if (node->type == VFS_DIRECTORY) return -EISDIR;
    if (!size) return 0;
    if (size > INT32_MAX) size = INT32_MAX;
    ext2_fs_t* fs = data->fs;
    int result = ext4_begin_write(fs);
    if (result) return result;
    result = ext2_read_inode(fs, data->inode_num, &data->inode);
    if (!result && (data->inode.i_flags & EXT4_INLINE_DATA_FL)) result = -ENOTSUP;
    if (!result)
        result = ext4_write_data(fs, &data->inode, data->inode_num, offset, size, buffer);
    if (result > 0) ext2_node_refresh(node, &data->inode);
    return ext4_end_write(fs, result);
}

static int ext4_resize_locked(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                              uint64_t length)
{
    uint64_t old_size = ext4_inode_size(inode);
    if (length == old_size) return 0;
    if (!fs->large_file && length > INT32_MAX) return -EFBIG;
    if (((length + fs->block_size - 1) >> fs->log_block_size) > 0x100000000ull) return -EFBIG;
    int error;
    if (length < old_size) {
        error = ext4_zero_block_tail(fs, inode, inode_num, length);
        if (!error) {
            uint64_t keep = (length + fs->block_size - 1) >> fs->log_block_size;
            error = ext4_truncate_blocks(fs, inode, inode_num, keep);
        }
    } else {
        /* Extension creuse : les octets entre l'ancienne fin et la fin du
         * bloc doivent se relire comme des zeros. */
        error = ext4_zero_block_tail(fs, inode, inode_num, old_size);
    }
    if (!error) ext4_inode_set_size(inode, length);
    ext4_inode_touch(inode, 0, 1, 1);
    int written = ext2_write_inode(fs, inode_num, inode);
    return error ? error : written;
}

static int ext2_vfs_resize(vfs_node_t* node, uint64_t length)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data || node->type != VFS_FILE) return -EINVAL;
    ext2_fs_t* fs = data->fs;
    int error = ext4_begin_write(fs);
    if (error) return error;
    error = ext2_read_inode(fs, data->inode_num, &data->inode);
    if (!error && (data->inode.i_flags & EXT4_INLINE_DATA_FL)) error = -ENOTSUP;
    if (!error) error = ext4_resize_locked(fs, &data->inode, data->inode_num, length);
    if (!error) ext2_node_refresh(node, &data->inode);
    return ext4_end_write(fs, error);
}

/* fallocate : reserve des extents "unwritten" (relus comme des zeros) ;
 * sans FALLOC_FL_KEEP_SIZE, la taille couvre la plage reservee. */
static int ext2_vfs_allocate(vfs_node_t* node, int mode, uint64_t offset, uint64_t length)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data || node->type != VFS_FILE) return -EINVAL;
    ext2_fs_t* fs = data->fs;
    if (!fs->has_extents) return -EOPNOTSUPP;
    uint64_t end = offset + length;
    if (!fs->large_file && end > INT32_MAX) return -EFBIG;
    uint64_t first = offset >> fs->log_block_size;
    uint64_t last = (end + fs->block_size - 1) >> fs->log_block_size;
    if (last > 0x100000000ull) return -EFBIG;
    int error = ext4_begin_write(fs);
    if (error) return error;
    error = ext2_read_inode(fs, data->inode_num, &data->inode);
    if (!error && !ext4_inode_uses_extents(&data->inode)) error = -EOPNOTSUPP;
    /* Par tranches pour garder chaque transaction bornee. */
    for (uint64_t lblk = first; !error && lblk < last;) {
        uint32_t chunk = last - lblk > 65536 ? 65536 : (uint32_t)(last - lblk);
        error = ext4_allocate_range_ex(fs, &data->inode, data->inode_num, (uint32_t)lblk,
                                       chunk, 0, 1);
        if (!error) error = ext2_write_inode(fs, data->inode_num, &data->inode);
        if (!error) error = ext4_flush_sb_gdt(fs);
        if (!error) error = ext4_journal_maybe_commit(fs);
        lblk += chunk;
    }
    if (!error && !(mode & FALLOC_FL_KEEP_SIZE) && end > ext4_inode_size(&data->inode))
        ext4_inode_set_size(&data->inode, end);
    if (!error) {
        ext4_inode_touch(&data->inode, 0, 1, 1);
        error = ext2_write_inode(fs, data->inode_num, &data->inode);
    }
    if (!error) ext2_node_refresh(node, &data->inode);
    return ext4_end_write(fs, error);
}

static int ext2_vfs_truncate(vfs_node_t* node)
{
    return ext2_vfs_resize(node, 0);
}

static int ext2_vfs_sync(vfs_node_t* node)
{
    enum { SLOW_SYNC_MS = 100 };
    ext2_node_data_t* data = node ? node->fs_data : NULL;
    if (!data || !data->fs) return -EIO;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    uint64_t start = timer_get_uptime_ms();
    int error = 0;
    if (!fs->read_only) {
        if (ext4_journal_active(fs)) {
            /* Commit + checkpoint : donnees, journal et metadonnees durables. */
            error = ext4_journal_commit(fs, 1);
        } else {
            error = ext4_flush_sb_gdt(fs);
            ext4_forget_freed(fs);
            if (!error && block_cache_flush_all(fs)) error = -EIO;
            if (!error && ata_flush()) error = -EIO;
        }
    }
    uint64_t elapsed = timer_get_uptime_ms() - start;
    if (elapsed >= SLOW_SYNC_MS) KLOG_WARN_DEC("EXT4", "Slow sync, ms: ", (uint32_t)elapsed);
    ext4_unlock(fs);
    return error;
}

/* ===========================================
 * Ouverture / fermeture
 * =========================================== */

static int ext2_vfs_open(vfs_node_t* node, uint32_t flags)
{
    (void)flags;
    ext2_node_data_t* data = node->fs_data;
    ext4_lock(data->fs);
    if (!data->open_refs++) {
        data->opened_next = opened_nodes;
        opened_nodes = data;
    }
    ext4_unlock(data->fs);
    return 0;
}

static int ext2_vfs_close(vfs_node_t* node)
{
    ext2_node_data_t* data = node->fs_data;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    if (!data->open_refs || --data->open_refs) {
        ext4_unlock(fs);
        return 0;
    }
    ext2_node_data_t** link = &opened_nodes;
    while (*link && *link != data) link = &(*link)->opened_next;
    if (*link) *link = data->opened_next;
    int still_open = inode_is_open(fs, data->inode_num);
    ext4_unlock(fs);
    if (still_open || fs->read_only) return 0;
    ext2_inode_t inode;
    int error = ext4_begin_write(fs);
    if (error) return error;
    error = ext2_read_inode(fs, data->inode_num, &inode);
    if (!error && !inode.i_links_count && inode.i_mode && !inode_is_open(fs, data->inode_num)) {
        error = ext4_orphan_remove(fs, data->inode_num, &inode);
        if (!error) error = ext4_delete_inode(fs, data->inode_num, &inode);
    }
    return ext4_end_write(fs, error);
}

/* ===========================================
 * Metadonnees
 * =========================================== */

static int ext2_vfs_stat(vfs_node_t* node, struct stat* metadata)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data) return -EIO;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    ext2_inode_t inode;
    int error = ext2_read_inode(fs, data->inode_num, &inode);
    if (!error) {
        uint64_t size = ext4_inode_size(&inode);
        if (size > INT64_MAX) error = -EOVERFLOW;
        else {
            memset(metadata, 0, sizeof(*metadata));
            metadata->st_ino = data->inode_num;
            metadata->st_nlink = inode.i_links_count;
            metadata->st_mode = inode.i_mode;
            metadata->st_uid = inode.i_uid | ((uint32_t)inode.i_uid_high << 16);
            metadata->st_gid = inode.i_gid | ((uint32_t)inode.i_gid_high << 16);
            uint16_t type = inode.i_mode & EXT2_S_IFMT;
            if (type == EXT2_S_IFCHR || type == EXT2_S_IFBLK)
                metadata->st_rdev = inode.i_block[0] ? inode.i_block[0] : inode.i_block[1];
            metadata->st_size = (int64_t)size;
            metadata->st_blksize = fs->block_size;
            metadata->st_blocks = (int64_t)ext4_inode_sectors(fs, &inode);
            metadata->st_atim.tv_sec = inode.i_atime;
            metadata->st_mtim.tv_sec = inode.i_mtime;
            metadata->st_ctim.tv_sec = inode.i_ctime;
            if (inode.i_extra_isize >= 16) metadata->st_atim.tv_nsec = inode.i_atime_extra >> 2;
            if (inode.i_extra_isize >= 12) metadata->st_mtim.tv_nsec = inode.i_mtime_extra >> 2;
            if (inode.i_extra_isize >= 8) metadata->st_ctim.tv_nsec = inode.i_ctime_extra >> 2;
            data->inode = inode;
            ext2_node_refresh(node, &inode);
        }
    }
    ext4_unlock(fs);
    return error;
}

static int ext2_vfs_statvfs(vfs_node_t* node, struct statvfs* information)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data || !data->fs) return -EIO;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    uint64_t free_blocks = ext4_sb_free_blocks(&fs->superblock);
    int error = 0;
    if (free_blocks > fs->blocks_count ||
        fs->superblock.s_free_inodes_count > fs->superblock.s_inodes_count) error = -EIO;
    if (!error) {
        memset(information, 0, sizeof(*information));
        information->f_bsize = information->f_frsize = fs->block_size;
        information->f_blocks = fs->blocks_count;
        information->f_bfree = free_blocks;
        /* ALOS n'applique pas la reserve root (pas d'identite) : tous les
         * blocs libres sont disponibles, comme l'allocateur le fait. */
        information->f_bavail = free_blocks;
        information->f_files = fs->superblock.s_inodes_count;
        information->f_ffree = fs->superblock.s_free_inodes_count;
        information->f_favail = information->f_ffree;
        information->f_flag = ST_NOSUID | (fs->read_only ? ST_RDONLY : 0);
        information->f_namemax = EXT4_NAME_LEN;
    }
    ext4_unlock(fs);
    return error;
}

static int ext2_vfs_set_times(vfs_node_t* node, uint32_t atime, uint32_t mtime,
                              uint32_t ctime)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data || !data->fs) return -EIO;
    ext2_fs_t* fs = data->fs;
    int error = ext4_begin_write(fs);
    if (error) return error;
    ext2_inode_t inode;
    error = ext2_read_inode(fs, data->inode_num, &inode);
    if (!error) {
        inode.i_atime = atime;
        inode.i_mtime = mtime;
        inode.i_ctime = ctime;
        if (inode.i_extra_isize >= 16) inode.i_atime_extra = 0;
        if (inode.i_extra_isize >= 12) inode.i_mtime_extra = 0;
        if (inode.i_extra_isize >= 8) inode.i_ctime_extra = 0;
        error = ext2_write_inode(fs, data->inode_num, &inode);
    }
    if (!error) {
        data->inode = inode;
        ext2_node_refresh(node, &inode);
    }
    return ext4_end_write(fs, error);
}

static int ext2_vfs_readlink(vfs_node_t* node, char* buffer, uint32_t size)
{
    ext2_node_data_t* data = node->fs_data;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    ext2_inode_t inode;
    int result = ext2_read_inode(fs, data->inode_num, &inode);
    if (!result) {
        uint64_t length = ext4_inode_size(&inode);
        if ((inode.i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) result = -EINVAL;
        else if (length >= VFS_MAX_PATH) result = -ENAMETOOLONG;
        else {
            uint32_t count = size < length ? size : (uint32_t)length;
            if (ext4_is_fast_symlink(fs, &inode)) {
                if (length > sizeof(inode.i_block)) result = -EIO;
                else {
                    memcpy(buffer, inode.i_block, count);
                    result = (int)count;
                }
            } else {
                result = ext4_read_inode_data(fs, &inode, data->inode_num, 0, count,
                                              (uint8_t*)buffer);
            }
        }
    }
    ext4_unlock(fs);
    return result;
}

static int ext2_vfs_xattr(vfs_node_t* node, int op, const char* name, void* buffer,
                          uint32_t size, int flags)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data) return -EIO;
    ext2_fs_t* fs = data->fs;
    int writing = op == EXT4_XATTR_SET || op == EXT4_XATTR_REMOVE;
    int error;
    if (writing) {
        if (!(fs->superblock.s_feature_compat & EXT4_FEATURE_COMPAT_EXT_ATTR)) return -ENOTSUP;
        error = ext4_begin_write(fs);
        if (error) return error;
    } else {
        ext4_lock(fs);
    }
    ext2_inode_t inode;
    error = ext2_read_inode(fs, data->inode_num, &inode);
    if (!error) error = ext4_xattr_op(fs, data->inode_num, &inode, op, name, buffer, size, flags);
    if (writing) {
        if (error >= 0) data->inode = inode;
        return ext4_end_write(fs, error);
    }
    ext4_unlock(fs);
    return error;
}

/* ===========================================
 * Repertoires : lecture
 * =========================================== */

typedef struct {
    uint32_t wanted;
    uint32_t current;
    vfs_dirent_t* output;
} ext4_readdir_ctx_t;

static int ext4_readdir_visit(void* context, ext2_dir_entry_t* entry, uint32_t lblk,
                              uint32_t offset)
{
    (void)lblk;
    (void)offset;
    ext4_readdir_ctx_t* readdir = context;
    if (readdir->current++ != readdir->wanted) return 0;
    memset(readdir->output, 0, sizeof(*readdir->output));
    readdir->output->inode = entry->inode;
    readdir->output->type = ext2_ftype_to_vfs(entry->file_type);
    memcpy(readdir->output->name, entry->name, entry->name_len);
    return 1;
}

static int ext2_readdir_checked(vfs_node_t* node, uint32_t index, vfs_dirent_t* output)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data) return -EIO;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    int result = ext2_read_inode(fs, data->inode_num, &data->inode);
    if (!result) {
        ext4_readdir_ctx_t readdir = {index, 0, output};
        result = ext4_dir_iterate(fs, &data->inode, data->inode_num,
                                  ext4_readdir_visit, &readdir);
    }
    ext4_unlock(fs);
    return result;
}

static int ext2_lookup_checked(vfs_node_t* node, const char* name, vfs_node_t** output)
{
    ext2_node_data_t* data = node->fs_data;
    if (!data) return -EIO;
    ext2_fs_t* fs = data->fs;
    ext4_lock(fs);
    int error = ext2_read_inode(fs, data->inode_num, &data->inode);
    uint32_t inode_num = 0;
    if (!error) error = ext4_dir_lookup(fs, &data->inode, data->inode_num, name,
                                        &inode_num, NULL);
    if (!error) error = ext2_create_node_checked(fs, inode_num, name, output);
    ext4_unlock(fs);
    return error;
}

static vfs_dirent_t* ext2_vfs_readdir(vfs_node_t* node, uint32_t index)
{
    if (!node || node->type != VFS_DIRECTORY) return NULL;
    return ext2_readdir_checked(node, index, &ext2_dirent) == 1 ? &ext2_dirent : NULL;
}

static vfs_node_t* ext2_vfs_finddir(vfs_node_t* node, const char* name)
{
    vfs_node_t* found = NULL;
    if (!node || !name || node->type != VFS_DIRECTORY) return NULL;
    return ext2_lookup_checked(node, name, &found) ? NULL : found;
}

/* ===========================================
 * Repertoires : creation
 * =========================================== */

static int ext4_name_check(const char* name)
{
    size_t length = strlen(name);
    if (!length) return -ENOENT;
    if (length > EXT4_NAME_LEN) return -ENAMETOOLONG;
    if ((length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.'))
        return -EEXIST;
    for (size_t i = 0; i < length; i++) if (name[i] == '/') return -EINVAL;
    return 0;
}

/* Prepare une creation dans `parent` : relit le repertoire et verifie le nom. */
static int ext4_creation_prologue(ext2_fs_t* fs, ext2_node_data_t* parent, const char* name)
{
    int error = ext4_name_check(name);
    if (error) return error;
    error = ext2_read_inode(fs, parent->inode_num, &parent->inode);
    if (error) return error;
    if (!parent->inode.i_links_count) return -ENOENT;
    uint32_t existing;
    error = ext4_dir_lookup(fs, &parent->inode, parent->inode_num, name, &existing, NULL);
    if (!error) return -EEXIST;
    return error == -ENOENT ? 0 : error;
}

static int ext4_mkdir_locked(ext2_fs_t* fs, ext2_node_data_t* parent, const char* name,
                             uint32_t mode)
{
    int error = ext4_creation_prologue(fs, parent, name);
    if (error) return error;
    uint32_t inode_num;
    error = ext4_alloc_inode(fs, parent->inode_num, 1, &inode_num);
    if (error) return error;
    ext2_inode_t inode;
    ext4_inode_prepare(fs, &inode, (uint16_t)(EXT2_S_IFDIR | (mode & 07777)));
    inode.i_links_count = 2;
    if (fs->has_extents) ext4_extent_init_root(&inode);
    error = ext4_allocate_range(fs, &inode, inode_num, 0, 1, ext4_inode_goal(fs, inode_num));
    uint64_t pblk = 0;
    if (!error) {
        int run = ext4_map_blocks(fs, &inode, inode_num, 0, 1, &pblk);
        if (run <= 0 || !pblk) error = -EIO;
    }
    uint8_t* block = NULL;
    if (!error) {
        block = kmalloc(fs->block_size);
        if (!block) error = -ENOMEM;
    }
    if (!error) {
        ext4_inode_set_size(&inode, fs->block_size);
        error = ext4_write_new_inode(fs, inode_num, &inode);
    }
    if (!error) {
        ext4_dir_init_block(fs, block, inode_num, parent->inode_num);
        error = ext4_dir_write_block(fs, &inode, inode_num, pblk, block);
    }
    if (block) kfree(block);
    if (!error) error = ext4_dir_link_inc(fs, &parent->inode);
    if (!error) error = ext4_dir_add(fs, &parent->inode, parent->inode_num, name,
                                     inode_num, EXT2_FT_DIR);
    if (error) {
        /* Annuler : l'inode n'est reference par aucune entree. */
        ext4_truncate_blocks(fs, &inode, inode_num, 0);
        inode.i_links_count = 0;
        inode.i_dtime = 1;
        ext4_write_new_inode(fs, inode_num, &inode);
        ext4_free_inode(fs, inode_num, 1);
        ext2_read_inode(fs, parent->inode_num, &parent->inode);
        return error;
    }
    return 0;
}

static int ext2_vfs_mkdir(vfs_node_t* parent, const char* name)
{
    return ext2_vfs_create(parent, name, VFS_DIRECTORY | (0755u << 16));
}

static int ext2_vfs_create(vfs_node_t* parent, const char* name, uint32_t type)
{
    if (!parent || !parent->fs_data || !name) return -EINVAL;
    if (parent->type != VFS_DIRECTORY) return -ENOTDIR;
    ext2_node_data_t* parent_data = parent->fs_data;
    ext2_fs_t* fs = parent_data->fs;
    uint32_t mode = type >> 16;
    int error = ext4_begin_write(fs);
    if (error) return error;
    if ((type & 0xFFFF) == VFS_DIRECTORY) {
        error = ext4_mkdir_locked(fs, parent_data, name, mode);
        return ext4_end_write(fs, error);
    }
    error = ext4_creation_prologue(fs, parent_data, name);
    uint32_t inode_num = 0;
    if (!error) error = ext4_alloc_inode(fs, parent_data->inode_num, 0, &inode_num);
    if (!error) {
        ext2_inode_t inode;
        ext4_inode_prepare(fs, &inode, (uint16_t)(EXT2_S_IFREG | (mode & 07777)));
        inode.i_links_count = 1;
        if (fs->has_extents) ext4_extent_init_root(&inode);
        error = ext4_write_new_inode(fs, inode_num, &inode);
        if (!error) error = ext4_dir_add(fs, &parent_data->inode, parent_data->inode_num,
                                         name, inode_num, EXT2_FT_REG_FILE);
        if (error) ext4_free_inode(fs, inode_num, 0);
    }
    return ext4_end_write(fs, error);
}

static int ext2_vfs_symlink(vfs_node_t* parent, const char* name, const char* target)
{
    ext2_node_data_t* parent_data = parent->fs_data;
    ext2_fs_t* fs = parent_data->fs;
    size_t length = strlen(target);
    if (!length) return -ENOENT;
    if (length >= fs->block_size || length >= VFS_MAX_PATH) return -ENAMETOOLONG;
    int error = ext4_begin_write(fs);
    if (error) return error;
    error = ext4_creation_prologue(fs, parent_data, name);
    uint32_t inode_num = 0;
    if (!error) error = ext4_alloc_inode(fs, parent_data->inode_num, 0, &inode_num);
    if (!error) {
        ext2_inode_t inode;
        ext4_inode_prepare(fs, &inode, EXT2_S_IFLNK | 0777);
        inode.i_links_count = 1;
        ext4_inode_set_size(&inode, length);
        if (length < sizeof(inode.i_block)) {
            /* Lien rapide : la cible tient dans i_block. */
            memcpy(inode.i_block, target, length);
        } else {
            if (fs->has_extents) ext4_extent_init_root(&inode);
            error = ext4_allocate_range(fs, &inode, inode_num, 0, 1,
                                        ext4_inode_goal(fs, inode_num));
            uint64_t pblk = 0;
            if (!error) {
                int run = ext4_map_blocks(fs, &inode, inode_num, 0, 1, &pblk);
                if (run <= 0 || !pblk) error = -EIO;
            }
            uint8_t* block = error ? NULL : kmalloc(fs->block_size);
            if (!error && !block) error = -ENOMEM;
            if (!error) {
                memset(block, 0, fs->block_size);
                memcpy(block, target, length);
                error = ext4_write_data_block(fs, pblk, block);
            }
            if (block) kfree(block);
        }
        if (!error) error = ext4_write_new_inode(fs, inode_num, &inode);
        if (!error) error = ext4_dir_add(fs, &parent_data->inode, parent_data->inode_num,
                                         name, inode_num, EXT2_FT_SYMLINK);
        if (error) {
            if (!ext4_is_fast_symlink(fs, &inode)) ext4_truncate_blocks(fs, &inode, inode_num, 0);
            inode.i_links_count = 0;
            inode.i_dtime = 1;
            ext4_write_new_inode(fs, inode_num, &inode);
            ext4_free_inode(fs, inode_num, 0);
        }
    }
    return ext4_end_write(fs, error);
}

static int ext2_vfs_link(vfs_node_t* parent, const char* name, vfs_node_t* target)
{
    ext2_node_data_t* parent_data = parent->fs_data;
    ext2_node_data_t* target_data = target->fs_data;
    ext2_fs_t* fs = parent_data->fs;
    if (!target_data || target->mount != parent->mount || target_data->fs != fs) return -EXDEV;
    if (target->type == VFS_DIRECTORY) return -EPERM;
    int error = ext4_begin_write(fs);
    if (error) return error;
    error = ext4_creation_prologue(fs, parent_data, name);
    ext2_inode_t inode;
    if (!error) error = ext2_read_inode(fs, target_data->inode_num, &inode);
    if (!error && !inode.i_links_count) error = -ENOENT;
    if (!error && inode.i_links_count >= EXT4_LINK_MAX) error = -EMLINK;
    if (!error) {
        error = ext4_dir_add(fs, &parent_data->inode, parent_data->inode_num, name,
                             target_data->inode_num, ext4_mode_to_ftype(inode.i_mode));
    }
    if (!error) {
        inode.i_links_count++;
        ext4_inode_touch(&inode, 0, 0, 1);
        error = ext2_write_inode(fs, target_data->inode_num, &inode);
        if (!error) target_data->inode = inode;
    }
    return ext4_end_write(fs, error);
}

/* ===========================================
 * Suppression
 * =========================================== */

/* Retire un lien vers `inode_num` (deja enleve du repertoire). */
static int ext4_drop_link(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode)
{
    int directory = (inode->i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (directory) inode->i_links_count = 0;
    else if (inode->i_links_count) inode->i_links_count--;
    ext4_inode_touch(inode, 0, 0, 1);
    if (inode->i_links_count) return ext2_write_inode(fs, inode_num, inode);
    if (inode_is_open(fs, inode_num)) return ext4_orphan_add(fs, inode_num, inode);
    return ext4_delete_inode(fs, inode_num, inode);
}

static int ext2_vfs_unlink(vfs_node_t* parent, const char* name)
{
    if (!parent || !name || !parent->fs_data) return -EINVAL;
    if ((name[0] == '.' && !name[1]) || (name[0] == '.' && name[1] == '.' && !name[2]))
        return -EINVAL;
    ext2_node_data_t* parent_data = parent->fs_data;
    ext2_fs_t* fs = parent_data->fs;
    int error = ext4_begin_write(fs);
    if (error) return error;
    uint32_t inode_num = 0;
    ext2_inode_t inode;
    error = ext2_read_inode(fs, parent_data->inode_num, &parent_data->inode);
    if (!error) error = ext4_dir_lookup(fs, &parent_data->inode, parent_data->inode_num,
                                        name, &inode_num, NULL);
    if (!error) error = ext2_read_inode(fs, inode_num, &inode);
    int directory = !error && (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (!error && directory) {
        int empty = ext4_dir_is_empty(fs, &inode, inode_num);
        if (empty < 0) error = empty;
        else if (!empty) error = -ENOTEMPTY;
    }
    if (!error) error = ext4_dir_remove(fs, &parent_data->inode, parent_data->inode_num,
                                        name, NULL);
    if (!error && directory) {
        ext4_dir_link_dec(&parent_data->inode);
        error = ext2_write_inode(fs, parent_data->inode_num, &parent_data->inode);
    }
    if (!error) error = ext4_drop_link(fs, inode_num, &inode);
    return ext4_end_write(fs, error);
}

/* ===========================================
 * Renommage
 * =========================================== */

/* Verifie que `ancestor` n'est pas `dir_num` ni un de ses ancetres. */
static int ext4_is_ancestor(ext2_fs_t* fs, uint32_t ancestor, uint32_t dir_num)
{
    uint32_t current = dir_num;
    for (uint32_t depth = 0; depth < 4096; depth++) {
        if (current == ancestor) return 1;
        if (current == EXT2_ROOT_INODE) return 0;
        ext2_inode_t inode;
        int error = ext2_read_inode(fs, current, &inode);
        if (error) return error;
        uint32_t parent;
        error = ext4_dir_lookup(fs, &inode, current, "..", &parent, NULL);
        if (error) return error;
        if (parent == current) return 0;
        current = parent;
    }
    return -ELOOP;
}

static int ext4_rename_locked(ext2_fs_t* fs, ext2_node_data_t* old_parent, const char* from,
                              ext2_node_data_t* new_parent, const char* to)
{
    int error = ext4_name_check(to);
    if (error == -EEXIST) return -EINVAL;
    if (error) return error;
    if (!strcmp(from, ".") || !strcmp(from, "..")) return -EINVAL;
    ext2_inode_t old_dir, new_dir_storage;
    uint32_t old_num = old_parent->inode_num, new_num = new_parent->inode_num;
    int same_dir = old_num == new_num;
    ext2_inode_t* new_dir = same_dir ? &old_dir : &new_dir_storage;
    error = ext2_read_inode(fs, old_num, &old_dir);
    if (!error && !same_dir) error = ext2_read_inode(fs, new_num, new_dir);
    if (error) return error;
    if (!new_dir->i_links_count) return -ENOENT;
    uint32_t source_num;
    error = ext4_dir_lookup(fs, &old_dir, old_num, from, &source_num, NULL);
    if (error) return error;
    ext2_inode_t source;
    error = ext2_read_inode(fs, source_num, &source);
    if (error) return error;
    int source_dir = (source.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (same_dir && !strcmp(from, to)) return 0;
    uint32_t target_num = 0;
    ext2_inode_t target;
    error = ext4_dir_lookup(fs, new_dir, new_num, to, &target_num, NULL);
    if (error && error != -ENOENT) return error;
    int replace = !error;
    int target_dir = 0;
    if (replace) {
        if (target_num == source_num) return 0;
        error = ext2_read_inode(fs, target_num, &target);
        if (error) return error;
        target_dir = (target.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
        if (source_dir && !target_dir) return -ENOTDIR;
        if (!source_dir && target_dir) return -EISDIR;
        if (target_dir) {
            int empty = ext4_dir_is_empty(fs, &target, target_num);
            if (empty < 0) return empty;
            if (!empty) return -ENOTEMPTY;
        }
    }
    if (source_dir && !same_dir) {
        int loop = ext4_is_ancestor(fs, source_num, new_num);
        if (loop < 0) return loop;
        if (loop) return -EINVAL;
    }
    if (source_dir && !same_dir && !replace) {
        error = ext4_dir_link_inc(fs, new_dir);
        if (error) return error;
    }
    uint8_t file_type = ext4_mode_to_ftype(source.i_mode);
    /* 1. Publier le nouveau nom. */
    if (replace) error = ext4_dir_set_entry(fs, new_dir, new_num, to, source_num, file_type);
    else error = ext4_dir_add(fs, new_dir, new_num, to, source_num, file_type);
    if (error) return error;
    /* 2. Retirer l'ancien nom (le repertoire peut avoir ete relu). */
    if (!same_dir) {
        error = ext2_read_inode(fs, old_num, &old_dir);
        if (error) return error;
    }
    error = ext4_dir_remove(fs, &old_dir, old_num, from, NULL);
    if (error) return error;
    /* 3. Repertoire deplace : ".." et compteurs de liens. */
    if (source_dir && !same_dir) {
        error = ext4_dir_set_entry(fs, &source, source_num, "..", new_num, EXT2_FT_DIR);
        if (error) return error;
        ext4_dir_link_dec(&old_dir);
        error = ext2_write_inode(fs, old_num, &old_dir);
        if (error) return error;
    }
    if (replace && target_dir && same_dir) {
        /* Le ".." du repertoire remplace ne compte plus dans new_dir ; entre
         * deux repertoires, le ".." de la source compense exactement. */
        error = ext2_read_inode(fs, new_num, new_dir);
        if (!error) {
            ext4_dir_link_dec(new_dir);
            error = ext2_write_inode(fs, new_num, new_dir);
        }
        if (error) return error;
    }
    ext4_inode_touch(&source, 0, 0, 1);
    error = ext2_write_inode(fs, source_num, &source);
    if (error) return error;
    if (replace) error = ext4_drop_link(fs, target_num, &target);
    return error;
}

static int ext2_vfs_rename(vfs_node_t* parent, const char* from,
                           vfs_node_t* destination, const char* to)
{
    ext2_node_data_t* old_parent = parent->fs_data;
    ext2_node_data_t* new_parent = destination->fs_data;
    if (!old_parent || !new_parent) return -EIO;
    if (old_parent->fs != new_parent->fs) return -EXDEV;
    ext2_fs_t* fs = old_parent->fs;
    int error = ext4_begin_write(fs);
    if (error) return error;
    error = ext4_rename_locked(fs, old_parent, from, new_parent, to);
    ext2_read_inode(fs, old_parent->inode_num, &old_parent->inode);
    ext2_read_inode(fs, new_parent->inode_num, &new_parent->inode);
    return ext4_end_write(fs, error);
}

/* ===========================================
 * Montage / demontage
 * =========================================== */

static int ext4_read_superblock(ext2_fs_t* fs, int through_cache)
{
    uint8_t* buffer = kmalloc(4096);
    if (!buffer) return -ENOMEM;
    int error;
    if (through_cache) {
        uint64_t block = fs->block_size == 1024 ? 1 : 0;
        error = ext2_read_block(fs, block, buffer);
        if (!error) memcpy(&fs->superblock, buffer + (fs->block_size == 1024 ? 0 : 1024), 1024);
    } else {
        error = ata_read_sectors(2, 2, buffer) ? -EIO : 0;
        if (!error) memcpy(&fs->superblock, buffer, 1024);
    }
    kfree(buffer);
    return error;
}

static int ext4_setup_geometry(ext2_fs_t* fs)
{
    ext2_superblock_t* sb = &fs->superblock;
    if (sb->s_magic != EXT2_MAGIC) {
        KLOG_ERROR_HEX("EXT4", "Invalid magic number: ", sb->s_magic);
        return -EINVAL;
    }
    if (sb->s_log_block_size > 2) {
        KLOG_ERROR("EXT4", "Block sizes above 4 KiB are not supported");
        return -EINVAL;
    }
    fs->log_block_size = 10 + sb->s_log_block_size;
    fs->block_size = 1u << fs->log_block_size;
    fs->inodes_per_group = sb->s_inodes_per_group;
    fs->blocks_per_group = sb->s_blocks_per_group;
    fs->inode_size = sb->s_rev_level ? sb->s_inode_size : EXT4_GOOD_OLD_INODE_SIZE;
    uint32_t incompat = sb->s_rev_level ? sb->s_feature_incompat : 0;
    uint32_t ro_compat = sb->s_rev_level ? sb->s_feature_ro_compat : 0;
    fs->is_64bit = (incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
    fs->has_extents = (incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) != 0;
    fs->flex_bg = (incompat & EXT4_FEATURE_INCOMPAT_FLEX_BG) != 0;
    fs->metadata_csum = (ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;
    fs->gdt_csum = !fs->metadata_csum && (ro_compat & EXT4_FEATURE_RO_COMPAT_GDT_CSUM);
    fs->large_file = (ro_compat & EXT4_FEATURE_RO_COMPAT_LARGE_FILE) != 0;
    fs->huge_file = (ro_compat & EXT4_FEATURE_RO_COMPAT_HUGE_FILE) != 0;
    fs->dir_nlink = (ro_compat & EXT4_FEATURE_RO_COMPAT_DIR_NLINK) != 0;
    fs->sparse_super = (ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER) != 0;
    fs->has_journal = (sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) != 0;
    fs->blocks_count = ext4_sb_blocks_count(sb);
    if (!fs->blocks_per_group || !fs->inodes_per_group ||
        fs->inode_size < EXT4_GOOD_OLD_INODE_SIZE || fs->inode_size > fs->block_size ||
        (fs->inode_size & (fs->inode_size - 1)) ||
        fs->blocks_count <= sb->s_first_data_block ||
        fs->blocks_per_group > fs->block_size * 8 ||
        fs->inodes_per_group > fs->block_size * 8) {
        KLOG_ERROR("EXT4", "Invalid filesystem geometry");
        return -EINVAL;
    }
    if (fs->blocks_count > UINT32_MAX) {
        KLOG_ERROR("EXT4", "Volumes above 2^32 blocks are not supported by the block cache");
        return -EINVAL;
    }
    fs->num_groups = (uint32_t)((fs->blocks_count - sb->s_first_data_block +
                                 fs->blocks_per_group - 1) / fs->blocks_per_group);
    fs->desc_size = fs->is_64bit ? sb->s_desc_size : EXT4_MIN_DESC_SIZE;
    if (fs->desc_size < EXT4_MIN_DESC_SIZE || fs->desc_size > fs->block_size ||
        (fs->is_64bit && fs->desc_size < EXT4_MIN_DESC_SIZE_64BIT) ||
        (fs->desc_size & (fs->desc_size - 1))) {
        KLOG_ERROR("EXT4", "Invalid group descriptor size");
        return -EINVAL;
    }
    uint32_t unknown_incompat = incompat & ~EXT4_SUPPORTED_INCOMPAT;
    if (unknown_incompat) {
        KLOG_ERROR_HEX("EXT4", "Unsupported incompatible features: ", unknown_incompat);
        return -EINVAL;
    }
    uint32_t unknown_ro = ro_compat & ~EXT4_SUPPORTED_RO_COMPAT;
    if (unknown_ro) {
        KLOG_WARN_HEX("EXT4", "Unsupported ro_compat features, mounting read-only: ", unknown_ro);
        fs->read_only = 1;
    }
    if (sb->s_feature_compat & EXT4_FEATURE_COMPAT_ORPHAN_FILE) {
        KLOG_WARN("EXT4", "orphan_file feature unsupported, mounting read-only");
        fs->read_only = 1;
    }
    if (fs->metadata_csum) {
        if (sb->s_checksum_type != 1) {
            KLOG_ERROR("EXT4", "Unknown metadata checksum type");
            return -EINVAL;
        }
        if (sb->s_checksum != ext4_superblock_csum(sb))
            KLOG_WARN("EXT4", "Superblock checksum mismatch");
        fs->csum_seed = (incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED)
                            ? sb->s_checksum_seed : ext4_crc32c(~0u, sb->s_uuid, 16);
    }
    return 0;
}

static int ext4_setup_gdt(ext2_fs_t* fs)
{
    if (fs->gdt) kfree(fs->gdt);
    if (fs->gdt_dirty) kfree(fs->gdt_dirty);
    fs->gdt = NULL;
    fs->gdt_dirty = NULL;
    uint64_t bytes = (uint64_t)fs->num_groups * fs->desc_size;
    fs->gdt_blocks = (uint32_t)((bytes + fs->block_size - 1) / fs->block_size);
    fs->gdt = kmalloc((size_t)fs->gdt_blocks * fs->block_size);
    fs->gdt_dirty = kmalloc(fs->gdt_blocks);
    if (!fs->gdt || !fs->gdt_dirty) return -ENOMEM;
    return ext4_load_gdt(fs);
}

/* Linux recalcule les compteurs globaux depuis les groupes au montage. */
static void ext4_recount_free(ext2_fs_t* fs)
{
    uint64_t blocks = 0, inodes = 0;
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        blocks += ext4_gd_free_blocks(fs, g);
        inodes += ext4_gd_free_inodes(fs, g);
    }
    if (blocks != ext4_sb_free_blocks(&fs->superblock) ||
        inodes != fs->superblock.s_free_inodes_count) {
        ext4_sb_set_free_blocks(&fs->superblock, blocks);
        fs->superblock.s_free_inodes_count = (uint32_t)inodes;
        fs->sb_dirty = 1;
    }
}

static void ext4_free_fs(ext2_fs_t* fs)
{
    ext4_journal_destroy(fs);
    block_cache_invalidate_fs(fs);
    if (fs->gdt) kfree(fs->gdt);
    if (fs->gdt_dirty) kfree(fs->gdt_dirty);
    if (fs->freed) kfree(fs->freed);
    kfree(fs);
}

int ext2_mount(vfs_mount_t* mount, void* device)
{
    KLOG_INFO("EXT4", "Mounting filesystem...");
    ext2_fs_t* fs = kmalloc(sizeof(ext2_fs_t));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(*fs));
    mutex_init(&fs->lock, MUTEX_TYPE_RECURSIVE);
    fs->device = device;
    fs->mount = mount;
    int error = ext4_read_superblock(fs, 0);
    if (!error) error = ext4_setup_geometry(fs);
    if (!error) error = ext4_setup_gdt(fs);
    if (error) {
        KLOG_ERROR("EXT4", "Mount failed");
        ext4_free_fs(fs);
        return -1;
    }
    if (fs->has_journal) {
        int replayed = ext4_journal_load(fs);
        if (replayed < 0) {
            KLOG_ERROR("EXT4", "Journal unusable, mounting read-only");
            ext4_journal_destroy(fs);
            fs->read_only = 1;
        } else if (replayed > 0) {
            /* Le rejeu a pu reecrire le superblock et les descripteurs. */
            error = ext4_read_superblock(fs, 1);
            if (!error) error = ext4_setup_geometry(fs);
            if (!error) error = ext4_setup_gdt(fs);
            if (error) {
                KLOG_ERROR("EXT4", "Failed to reload metadata after journal replay");
                ext4_free_fs(fs);
                return -1;
            }
        }
    } else if (!(fs->superblock.s_state & EXT2_VALID_FS)) {
        KLOG_WARN("EXT4", "Filesystem was not cleanly unmounted (no journal); run e2fsck");
    }
    if (fs->superblock.s_state & EXT2_ERROR_FS)
        KLOG_WARN("EXT4", "Filesystem has recorded errors; run e2fsck");
    mount->fs_specific = fs;
    for (int i = 0; i < EXT4_MAX_MOUNTED; i++) {
        if (!ext4_mounted[i]) { ext4_mounted[i] = fs; break; }
    }
    ext4_recount_free(fs);
    if (ext4_journal_active(fs)) {
        /* Fichier marqueur /.ext4-replay-test : mode de test du rejeu. */
        ext2_inode_t root;
        uint32_t marker;
        if (!ext2_read_inode(fs, EXT2_ROOT_INODE, &root) &&
            !ext4_dir_lookup(fs, &root, EXT2_ROOT_INODE, ".ext4-replay-test", &marker, NULL))
            ext4_journal_test_mode(fs);
    }
    if (!fs->read_only) {
        ext4_lock(fs);
        error = ext4_process_orphans(fs);
        if (error) KLOG_ERROR("EXT4", "Orphan cleanup failed");
        uint64_t now = timer_get_realtime_ms() / 1000;
        fs->superblock.s_mnt_count++;
        fs->superblock.s_mtime = (uint32_t)now;
        fs->superblock.s_mtime_hi = (uint8_t)(now >> 32);
        if (ext4_journal_active(fs)) {
            fs->superblock.s_feature_incompat |= EXT4_FEATURE_INCOMPAT_RECOVER;
            fs->superblock.s_state &= (uint16_t)~EXT2_ERROR_FS;
            fs->superblock.s_state |= EXT2_VALID_FS;
        } else {
            fs->superblock.s_state &= (uint16_t)~EXT2_VALID_FS;
        }
        fs->sb_dirty = 1;
        /* needs_recovery doit atteindre le disque avant toute transaction. */
        error = ext4_write_superblock_direct(fs);
        if (!error) error = ext4_flush_sb_gdt(fs);
        if (!error && ext4_journal_active(fs)) error = ext4_journal_commit(fs, 1);
        else if (!error) {
            if (block_cache_flush_all(fs) || ata_flush()) error = -EIO;
        }
        ext4_unlock(fs);
        if (error) KLOG_ERROR("EXT4", "Failed to record mount state");
    }
    KLOG_INFO_DEC("EXT4", "Block size: ", fs->block_size);
    KLOG_INFO_DEC("EXT4", "Total blocks: ", (uint32_t)fs->blocks_count);
    KLOG_INFO_DEC("EXT4", "Total inodes: ", fs->superblock.s_inodes_count);
    KLOG_INFO_DEC("EXT4", "Block groups: ", fs->num_groups);
    KLOG_INFO_DEC("EXT4", "Inode size: ", fs->inode_size);
    const char* flavor = fs->has_extents ? "ext4" : (fs->has_journal ? "ext3" : "ext2");
    klog_text(LOG_INFO, "EXT4", "Filesystem flavor: ", flavor);
    if (fs->has_extents) KLOG_INFO("EXT4", "Features: extents");
    if (fs->is_64bit) KLOG_INFO("EXT4", "Features: 64bit");
    if (fs->metadata_csum) KLOG_INFO("EXT4", "Features: metadata_csum (crc32c)");
    if (fs->flex_bg) KLOG_INFO("EXT4", "Features: flex_bg");
    if (ext4_journal_active(fs)) KLOG_INFO("EXT4", "Journal: ordered mode");
    if (fs->read_only) KLOG_WARN("EXT4", "Mounted read-only");
    return 0;
}

int ext2_unmount(vfs_mount_t* mount)
{
    ext2_fs_t* fs = mount->fs_specific;
    if (!fs) return 0;
    ext4_lock(fs);
    if (!fs->read_only) {
        int error = 0;
        if (ext4_journal_active(fs)) {
            error = ext4_journal_commit(fs, 2);
            if (!error) {
                /* Journal vide : le volume n'a plus besoin de rejeu. */
                ext4_journal_deactivate(fs);
                fs->superblock.s_feature_incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER;
            }
        } else {
            fs->superblock.s_state |= EXT2_VALID_FS;
        }
        fs->sb_dirty = 1;
        if (!error) error = ext4_flush_sb_gdt(fs);
        if (!error && (block_cache_flush_all(fs) || ata_flush())) error = -EIO;
        if (error) KLOG_ERROR("EXT4", "Unclean unmount");
    }
    ext4_unlock(fs);
    for (int i = 0; i < EXT4_MAX_MOUNTED; i++)
        if (ext4_mounted[i] == fs) ext4_mounted[i] = NULL;
    mount->fs_specific = NULL;
    ext4_free_fs(fs);
    return 0;
}

/* Thread de commit periodique (equivalent du kjournald/jbd2 de Linux) :
 * une transaction ne reste jamais plus de ~5 s en memoire, meme quand plus
 * aucune operation ne vient declencher ext4_journal_maybe_commit. */
static void ext4_commit_thread(void* argument)
{
    (void)argument;
    for (;;) {
        thread_sleep_ms(1000);
        for (int i = 0; i < EXT4_MAX_MOUNTED; i++) {
            ext2_fs_t* fs = ext4_mounted[i];
            if (!fs || !ext4_journal_active(fs)) continue;
            ext4_lock(fs);
            if (ext4_journal_maybe_commit(fs))
                KLOG_ERROR("JBD2", "Periodic commit failed");
            ext4_unlock(fs);
        }
    }
}

void ext2_start_commit_thread(void)
{
    if (ext4_commit_thread_started) return;
    int any = 0;
    for (int i = 0; i < EXT4_MAX_MOUNTED; i++) if (ext4_mounted[i]) any = 1;
    if (!any) return;
    if (thread_create("jbd2", ext4_commit_thread, NULL, THREAD_DEFAULT_STACK_SIZE,
                      THREAD_PRIORITY_NORMAL))
        ext4_commit_thread_started = 1;
    else
        KLOG_WARN("JBD2", "Failed to start the periodic commit thread");
}

vfs_node_t* ext2_get_root(vfs_mount_t* mount)
{
    ext2_fs_t* fs = mount->fs_specific;
    if (!fs) return NULL;
    fs->mount = mount;
    vfs_node_t* node = NULL;
    if (ext2_create_node_checked(fs, EXT2_ROOT_INODE, "/", &node)) return NULL;
    return node;
}

/* ===========================================
 * Enregistrement
 * =========================================== */

static void ext4_register(vfs_filesystem_t* type, const char* name)
{
    memset(type, 0, sizeof(*type));
    size_t i = 0;
    while (name[i] && i + 1 < sizeof(type->name)) {
        type->name[i] = name[i];
        i++;
    }
    type->name[i] = 0;
    type->mount = ext2_mount;
    type->unmount = ext2_unmount;
    type->get_root = ext2_get_root;
    vfs_register_fs(type);
}

void ext2_init(void)
{
    ext4_register(&ext2_fs_type, "ext2");
    ext4_register(&ext3_fs_type, "ext3");
    ext4_register(&ext4_fs_type, "ext4");
}
