/* src/fs/ext4_dir.c - Repertoires Ext2/3/4
 *
 * Les repertoires sont traites bloc par bloc : chaque modification ne
 * reecrit que le bloc concerne (metadonnee journalisee). Avec
 * metadata_csum, chaque bloc feuille se termine par une fausse entree de
 * 12 octets portant le crc32c du bloc.
 *
 * Les repertoires indexes (htree, EXT4_INDEX_FL) restent lisibles
 * lineairement : la racine et les noeuds internes ressemblent a des blocs
 * d'entrees vides. Avant d'y ajouter une entree, le driver les desindexe
 * (noeuds convertis en blocs vides, drapeau efface), forme valide que Linux
 * et e2fsck acceptent.
 */
#include "ext2.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../mm/kheap.h"

#define EXT4_DIR_TAIL_SIZE 12u

static uint32_t ext4_rec_len(uint32_t name_len)
{
    return (8 + name_len + 3) & ~3u;
}

uint8_t ext4_mode_to_ftype(uint16_t mode)
{
    switch (mode & EXT2_S_IFMT) {
        case EXT2_S_IFREG: return EXT2_FT_REG_FILE;
        case EXT2_S_IFDIR: return EXT2_FT_DIR;
        case EXT2_S_IFCHR: return EXT2_FT_CHRDEV;
        case EXT2_S_IFBLK: return EXT2_FT_BLKDEV;
        case EXT2_S_IFIFO: return EXT2_FT_FIFO;
        case EXT2_S_IFSOCK: return EXT2_FT_SOCK;
        case EXT2_S_IFLNK: return EXT2_FT_SYMLINK;
        default: return EXT2_FT_UNKNOWN;
    }
}

static int ext4_has_filetype(ext2_fs_t* fs)
{
    return (fs->superblock.s_feature_incompat & EXT4_FEATURE_INCOMPAT_FILETYPE) != 0;
}

static int ext4_block_has_tail(ext2_fs_t* fs, const uint8_t* block)
{
    if (!fs->metadata_csum) return 0;
    const ext4_dir_tail_t* tail =
        (const ext4_dir_tail_t*)(block + fs->block_size - EXT4_DIR_TAIL_SIZE);
    return tail->det_reserved_zero1 == 0 && tail->det_rec_len == EXT4_DIR_TAIL_SIZE &&
           tail->det_reserved_zero2 == 0 && tail->det_reserved_ft == EXT4_FT_DIR_CSUM;
}

static uint32_t ext4_dir_usable(ext2_fs_t* fs)
{
    return fs->block_size - (fs->metadata_csum ? EXT4_DIR_TAIL_SIZE : 0);
}

static void ext4_dir_put_tail(ext2_fs_t* fs, uint8_t* block)
{
    ext4_dir_tail_t* tail = (ext4_dir_tail_t*)(block + fs->block_size - EXT4_DIR_TAIL_SIZE);
    memset(tail, 0, sizeof(*tail));
    tail->det_rec_len = EXT4_DIR_TAIL_SIZE;
    tail->det_reserved_ft = EXT4_FT_DIR_CSUM;
}

static uint32_t ext4_dir_block_csum(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                                    const uint8_t* block)
{
    uint32_t seed = ext4_inode_csum_seed(fs, dir_num, dir);
    return ext4_crc32c(seed, block, fs->block_size - EXT4_DIR_TAIL_SIZE);
}

/* Ajoute une queue de checksum a un bloc qui n'en a pas (bloc ecrit par un
 * outil ou un driver sans metadata_csum) en prenant la place libre finale. */
static int ext4_dir_make_tail(ext2_fs_t* fs, uint8_t* block)
{
    uint32_t offset = 0, last = UINT32_MAX;
    while (offset < fs->block_size) {
        ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block + offset);
        if (entry->rec_len < 8 || offset + entry->rec_len > fs->block_size) return -EIO;
        last = offset;
        offset += entry->rec_len;
    }
    if (last == UINT32_MAX) return -EIO;
    ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block + last);
    uint32_t used = entry->inode ? ext4_rec_len(entry->name_len) : 8;
    if (entry->rec_len < used + EXT4_DIR_TAIL_SIZE) return -ENOSPC;
    entry->rec_len -= EXT4_DIR_TAIL_SIZE;
    ext4_dir_put_tail(fs, block);
    return 0;
}

int ext4_dir_write_block(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                         uint64_t pblk, uint8_t* block)
{
    if (fs->metadata_csum) {
        if (!ext4_block_has_tail(fs, block)) {
            int error = ext4_dir_make_tail(fs, block);
            if (error) return error;
        }
        ext4_dir_tail_t* tail =
            (ext4_dir_tail_t*)(block + fs->block_size - EXT4_DIR_TAIL_SIZE);
        tail->det_checksum = ext4_dir_block_csum(fs, dir, dir_num, block);
    }
    return ext4_write_meta_block(fs, pblk, block);
}

int ext4_dir_init_block(ext2_fs_t* fs, uint8_t* block, uint32_t self, uint32_t parent)
{
    memset(block, 0, fs->block_size);
    uint32_t usable = ext4_dir_usable(fs);
    ext2_dir_entry_t* dot = (ext2_dir_entry_t*)block;
    dot->inode = self;
    dot->rec_len = 12;
    dot->name_len = 1;
    dot->file_type = ext4_has_filetype(fs) ? EXT2_FT_DIR : 0;
    dot->name[0] = '.';
    ext2_dir_entry_t* dotdot = (ext2_dir_entry_t*)(block + 12);
    dotdot->inode = parent;
    dotdot->rec_len = (uint16_t)(usable - 12);
    dotdot->name_len = 2;
    dotdot->file_type = dot->file_type;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    if (fs->metadata_csum) ext4_dir_put_tail(fs, block);
    return 0;
}

/* ===========================================
 * Parcours
 * =========================================== */

static int ext4_dir_blocks(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t* blocks)
{
    if ((dir->i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;
    if (dir->i_flags & EXT4_INLINE_DATA_FL) return -EIO;
    uint64_t size = ext4_inode_size(dir);
    if (size % fs->block_size) return -EIO;
    if ((size >> fs->log_block_size) > UINT32_MAX) return -EFBIG;
    *blocks = (uint32_t)(size >> fs->log_block_size);
    return 0;
}

static int ext4_entry_valid(ext2_fs_t* fs, const ext2_dir_entry_t* entry,
                            uint32_t offset, uint32_t limit)
{
    if (entry->rec_len < 8 || (entry->rec_len & 3) || offset + entry->rec_len > limit)
        return 0;
    if ((uint32_t)entry->name_len + 8 > entry->rec_len) return 0;
    if (entry->inode > fs->superblock.s_inodes_count) return 0;
    if (entry->inode) {
        if (!entry->name_len) return 0;
        for (uint32_t i = 0; i < entry->name_len; i++)
            if (!entry->name[i] || entry->name[i] == '/') return 0;
    }
    return 1;
}

/* Lit le bloc logique lblk (0 = trou). */
static int ext4_dir_read_block(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                               uint32_t lblk, uint8_t* block, uint64_t* pblk)
{
    int run = ext4_map_blocks(fs, dir, dir_num, lblk, 1, pblk);
    if (run <= 0) return run < 0 ? run : -EIO;
    if (!*pblk) return 0;
    if (ext2_read_block(fs, *pblk, block)) return -EIO;
    if (ext4_block_has_tail(fs, block)) {
        const ext4_dir_tail_t* tail =
            (const ext4_dir_tail_t*)(block + fs->block_size - EXT4_DIR_TAIL_SIZE);
        if (tail->det_checksum != ext4_dir_block_csum(fs, dir, dir_num, block)) {
            static uint32_t reported;
            if (reported++ < 8)
                KLOG_WARN_DEC("EXT4", "Directory block checksum mismatch, inode ", dir_num);
        }
    }
    return 1;
}

int ext4_dir_iterate(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                     ext4_dir_visit_fn visit, void* context)
{
    uint32_t blocks;
    int error = ext4_dir_blocks(fs, dir, &blocks);
    if (error) return error;
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    int result = 0;
    for (uint32_t lblk = 0; lblk < blocks && !result; lblk++) {
        uint64_t pblk;
        int present = ext4_dir_read_block(fs, dir, dir_num, lblk, block, &pblk);
        if (present < 0) { result = present; break; }
        if (!present) continue;
        uint32_t limit = ext4_block_has_tail(fs, block)
                             ? fs->block_size - EXT4_DIR_TAIL_SIZE : fs->block_size;
        uint32_t offset = 0;
        while (offset < limit) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block + offset);
            if (!ext4_entry_valid(fs, entry, offset, limit)) {
                /* Noeud htree d'un bloc de 64 KiB : rec_len 0 ; sinon corruption. */
                KLOG_ERROR_DEC("EXT4", "Corrupted directory entry, inode ", dir_num);
                result = -EIO;
                break;
            }
            if (entry->inode) {
                result = visit(context, entry, lblk, offset);
                if (result) break;
            }
            offset += entry->rec_len;
        }
    }
    kfree(block);
    return result;
}

typedef struct {
    const char* name;
    uint32_t length;
    uint32_t inode;
    uint8_t type;
} ext4_lookup_ctx_t;

static int ext4_lookup_visit(void* context, ext2_dir_entry_t* entry, uint32_t lblk,
                             uint32_t offset)
{
    (void)lblk;
    (void)offset;
    ext4_lookup_ctx_t* lookup = context;
    if (entry->name_len != lookup->length) return 0;
    if (memcmp(entry->name, lookup->name, lookup->length)) return 0;
    lookup->inode = entry->inode;
    lookup->type = entry->file_type;
    return 1;
}

int ext4_dir_lookup(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                    const char* name, uint32_t* inode_num, uint8_t* file_type)
{
    ext4_lookup_ctx_t lookup = {name, (uint32_t)strlen(name), 0, 0};
    if (!lookup.length || lookup.length > EXT4_NAME_LEN) return -ENOENT;
    /* "." et ".." vivent dans la racine htree, pas dans les feuilles. */
    int dots = name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
    if ((dir->i_flags & EXT4_INDEX_FL) && !dots) {
        int indexed = ext4_htree_lookup(fs, dir, dir_num, name, inode_num, file_type);
        if (indexed != -EAGAIN) return indexed;
    }
    int result = ext4_dir_iterate(fs, dir, dir_num, ext4_lookup_visit, &lookup);
    if (result < 0) return result;
    if (!result) return -ENOENT;
    *inode_num = lookup.inode;
    if (file_type) *file_type = lookup.type;
    return 0;
}

static int ext4_empty_visit(void* context, ext2_dir_entry_t* entry, uint32_t lblk,
                            uint32_t offset)
{
    (void)context;
    (void)lblk;
    (void)offset;
    if (entry->name_len == 1 && entry->name[0] == '.') return 0;
    if (entry->name_len == 2 && entry->name[0] == '.' && entry->name[1] == '.') return 0;
    return 1;
}

int ext4_dir_is_empty(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num)
{
    int result = ext4_dir_iterate(fs, dir, dir_num, ext4_empty_visit, NULL);
    if (result < 0) return result;
    return result ? 0 : 1;
}

/* ===========================================
 * Desindexation htree
 * =========================================== */

static int ext4_dx_collect(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                           const uint8_t* entries_base, uint32_t available,
                           int levels_left, uint32_t* nodes, uint32_t* node_count,
                           uint32_t node_capacity, uint32_t blocks, uint8_t* scratch)
{
    if (levels_left <= 0) return 0;
    if (available < 8) return -EIO;
    uint16_t limit, count;
    memcpy(&limit, entries_base, 2);
    memcpy(&count, entries_base + 2, 2);
    if (!count || count > limit || (uint32_t)count * 8 > available) return -EIO;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t child;
        memcpy(&child, entries_base + i * 8 + 4, 4);
        if (child >= blocks) return -EIO;
        if (*node_count >= node_capacity) return -EIO;
        nodes[(*node_count)++] = child;
        if (levels_left > 1) {
            uint64_t pblk;
            int present = ext4_dir_read_block(fs, dir, dir_num, child, scratch, &pblk);
            if (present <= 0) return present < 0 ? present : -EIO;
            /* Noeud : fausse entree de 8 octets puis count/limit. */
            uint8_t* copy = kmalloc(fs->block_size);
            if (!copy) return -ENOMEM;
            memcpy(copy, scratch, fs->block_size);
            int error = ext4_dx_collect(fs, dir, dir_num, copy + 8, fs->block_size - 8,
                                        levels_left - 1, nodes, node_count,
                                        node_capacity, blocks, scratch);
            kfree(copy);
            if (error) return error;
        }
    }
    return 0;
}

static int ext4_dir_deindex(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num)
{
    uint32_t blocks;
    int error = ext4_dir_blocks(fs, dir, &blocks);
    if (error) return error;
    uint8_t* root = kmalloc(fs->block_size);
    uint8_t* scratch = kmalloc(fs->block_size);
    uint32_t* nodes = kmalloc(blocks * sizeof(uint32_t) + 4);
    if (!root || !scratch || !nodes) {
        if (root) kfree(root);
        if (scratch) kfree(scratch);
        if (nodes) kfree(nodes);
        return -ENOMEM;
    }
    uint64_t root_pblk;
    uint32_t node_count = 0;
    int present = ext4_dir_read_block(fs, dir, dir_num, 0, root, &root_pblk);
    if (present <= 0) error = present < 0 ? present : -EIO;
    if (!error) {
        ext2_dir_entry_t* dot = (ext2_dir_entry_t*)root;
        ext2_dir_entry_t* dotdot = (ext2_dir_entry_t*)(root + 12);
        if (dot->rec_len != 12 || dot->name_len != 1 || dotdot->name_len != 2) error = -EIO;
    }
    if (!error) {
        uint8_t info_length = root[24 + 5];
        uint8_t levels = root[24 + 6];
        if (info_length < 8 || 24u + info_length >= fs->block_size) error = -EIO;
        else error = ext4_dx_collect(fs, dir, dir_num, root + 24 + info_length,
                                     fs->block_size - 24 - info_length, levels,
                                     nodes, &node_count, blocks, blocks, scratch);
    }
    if (!error) {
        /* Racine : garder "." et "..", liberer le reste du bloc. */
        uint32_t usable = ext4_dir_usable(fs);
        ext2_dir_entry_t* dotdot = (ext2_dir_entry_t*)(root + 12);
        memset(root + 24, 0, fs->block_size - 24);
        dotdot->rec_len = (uint16_t)(usable - 12);
        if (fs->metadata_csum) ext4_dir_put_tail(fs, root);
        error = ext4_dir_write_block(fs, dir, dir_num, root_pblk, root);
    }
    for (uint32_t i = 0; i < node_count && !error; i++) {
        uint64_t pblk;
        int run = ext4_map_blocks(fs, dir, dir_num, nodes[i], 1, &pblk);
        if (run <= 0 || !pblk) { error = -EIO; break; }
        memset(scratch, 0, fs->block_size);
        ext2_dir_entry_t* empty = (ext2_dir_entry_t*)scratch;
        empty->rec_len = (uint16_t)ext4_dir_usable(fs);
        if (fs->metadata_csum) ext4_dir_put_tail(fs, scratch);
        error = ext4_dir_write_block(fs, dir, dir_num, pblk, scratch);
    }
    if (!error) {
        dir->i_flags &= ~EXT4_INDEX_FL;
        error = ext2_write_inode(fs, dir_num, dir);
    }
    if (error) KLOG_ERROR_DEC("EXT4", "Failed to de-index htree directory, inode ", dir_num);
    kfree(root);
    kfree(scratch);
    kfree(nodes);
    return error;
}

/* ===========================================
 * Modification
 * =========================================== */

int ext4_dir_add(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                 const char* name, uint32_t inode_num, uint8_t file_type)
{
    uint32_t length = (uint32_t)strlen(name);
    if (!length) return -ENOENT;
    if (length > EXT4_NAME_LEN) return -ENAMETOOLONG;
    if (!ext4_has_filetype(fs)) file_type = 0;
    int error;
    if (dir->i_flags & EXT4_INDEX_FL) {
        error = ext4_htree_add(fs, dir, dir_num, name, inode_num, file_type);
        if (error != -EAGAIN) return error;
        /* Index hors du perimetre gere : revenir a un repertoire lineaire. */
        error = ext4_dir_deindex(fs, dir, dir_num);
        if (error) return error;
    }
    uint32_t blocks;
    error = ext4_dir_blocks(fs, dir, &blocks);
    if (error) return error;
    uint32_t needed = ext4_rec_len(length);
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    for (uint32_t lblk = 0; lblk < blocks; lblk++) {
        uint64_t pblk;
        int present = ext4_dir_read_block(fs, dir, dir_num, lblk, block, &pblk);
        if (present < 0) { kfree(block); return present; }
        if (!present) continue;
        int tail = ext4_block_has_tail(fs, block);
        uint32_t limit = tail ? fs->block_size - EXT4_DIR_TAIL_SIZE : fs->block_size;
        /* Sans queue sur un volume csum, la reservation doit rester possible. */
        uint32_t reserve = (fs->metadata_csum && !tail) ? EXT4_DIR_TAIL_SIZE : 0;
        uint32_t offset = 0;
        while (offset < limit) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block + offset);
            if (!ext4_entry_valid(fs, entry, offset, limit)) { kfree(block); return -EIO; }
            uint32_t used = entry->inode ? ext4_rec_len(entry->name_len) : 0;
            uint32_t slack = entry->rec_len - used;
            int last = offset + entry->rec_len == limit;
            if (slack >= needed + (last ? reserve : 0)) {
                ext2_dir_entry_t* target = entry;
                if (used) {
                    target = (ext2_dir_entry_t*)(block + offset + used);
                    target->rec_len = (uint16_t)slack;
                    entry->rec_len = (uint16_t)used;
                }
                target->inode = inode_num;
                target->name_len = (uint8_t)length;
                target->file_type = file_type;
                memcpy(target->name, name, length);
                /* Effacer les restes d'un ancien nom plus long. */
                if (target->rec_len > 8 + length)
                    memset(target->name + length, 0, target->rec_len - 8 - length);
                error = ext4_dir_write_block(fs, dir, dir_num, pblk, block);
                kfree(block);
                if (error) return error;
                ext4_inode_touch(dir, 0, 1, 1);
                return ext2_write_inode(fs, dir_num, dir);
            }
            offset += entry->rec_len;
        }
    }
    /* Aucun espace : un repertoire d'un bloc devient indexe (comme Linux),
     * sinon un bloc lineaire est ajoute. */
    if (blocks == 1) {
        error = ext4_htree_create(fs, dir, dir_num);
        if (!error) {
            kfree(block);
            return ext4_htree_add(fs, dir, dir_num, name, inode_num, file_type);
        }
        if (error != -EAGAIN) { kfree(block); return error; }
    }
    error = ext4_allocate_range(fs, dir, dir_num, blocks, 1, 0);
    uint64_t pblk = 0;
    if (!error) {
        int run = ext4_map_blocks(fs, dir, dir_num, blocks, 1, &pblk);
        if (run <= 0 || !pblk) error = -EIO;
    }
    if (!error) {
        memset(block, 0, fs->block_size);
        ext2_dir_entry_t* entry = (ext2_dir_entry_t*)block;
        entry->inode = inode_num;
        entry->rec_len = (uint16_t)ext4_dir_usable(fs);
        entry->name_len = (uint8_t)length;
        entry->file_type = file_type;
        memcpy(entry->name, name, length);
        if (fs->metadata_csum) ext4_dir_put_tail(fs, block);
        error = ext4_dir_write_block(fs, dir, dir_num, pblk, block);
    }
    kfree(block);
    if (!error) {
        ext4_inode_set_size(dir, ((uint64_t)blocks + 1) << fs->log_block_size);
        ext4_inode_touch(dir, 0, 1, 1);
    }
    /* L'inode reflete aussi un bloc alloue en cas d'erreur d'ecriture. */
    int written = ext2_write_inode(fs, dir_num, dir);
    return error ? error : written;
}

typedef struct {
    const char* name;
    uint32_t length;
    uint32_t new_inode;     /* 0 : supprimer l'entree */
    uint8_t new_type;
    uint32_t old_inode;
} ext4_edit_ctx_t;

static int ext4_dir_edit(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                         ext4_edit_ctx_t* edit)
{
    uint32_t blocks;
    int error = ext4_dir_blocks(fs, dir, &blocks);
    if (error) return error;
    uint8_t* block = kmalloc(fs->block_size);
    if (!block) return -ENOMEM;
    int found = 0;
    for (uint32_t lblk = 0; lblk < blocks && !found && !error; lblk++) {
        uint64_t pblk;
        int present = ext4_dir_read_block(fs, dir, dir_num, lblk, block, &pblk);
        if (present < 0) { error = present; break; }
        if (!present) continue;
        uint32_t limit = ext4_block_has_tail(fs, block)
                             ? fs->block_size - EXT4_DIR_TAIL_SIZE : fs->block_size;
        uint32_t offset = 0;
        ext2_dir_entry_t* previous = NULL;
        while (offset < limit) {
            ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block + offset);
            if (!ext4_entry_valid(fs, entry, offset, limit)) { error = -EIO; break; }
            if (entry->inode && entry->name_len == edit->length &&
                !memcmp(entry->name, edit->name, edit->length)) {
                edit->old_inode = entry->inode;
                if (edit->new_inode) {
                    entry->inode = edit->new_inode;
                    entry->file_type = ext4_has_filetype(fs) ? edit->new_type : 0;
                } else if (previous) {
                    previous->rec_len = (uint16_t)(previous->rec_len + entry->rec_len);
                } else {
                    entry->inode = 0;
                }
                /* La racine htree (bloc 0) porte une somme dx, pas une queue. */
                error = (dir->i_flags & EXT4_INDEX_FL) && lblk == 0
                    ? ext4_htree_write_root(fs, dir, dir_num, pblk, block)
                    : ext4_dir_write_block(fs, dir, dir_num, pblk, block);
                found = 1;
                break;
            }
            previous = entry;
            offset += entry->rec_len;
        }
    }
    kfree(block);
    if (error) return error;
    if (!found) return -ENOENT;
    ext4_inode_touch(dir, 0, 1, 1);
    return ext2_write_inode(fs, dir_num, dir);
}

int ext4_dir_remove(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                    const char* name, uint32_t* inode_num)
{
    ext4_edit_ctx_t edit = {name, (uint32_t)strlen(name), 0, 0, 0};
    int error = ext4_dir_edit(fs, dir, dir_num, &edit);
    if (!error && inode_num) *inode_num = edit.old_inode;
    return error;
}

int ext4_dir_set_entry(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                       const char* name, uint32_t inode_num, uint8_t file_type)
{
    if (!inode_num) return -EINVAL;
    ext4_edit_ctx_t edit = {name, (uint32_t)strlen(name), inode_num, file_type, 0};
    return ext4_dir_edit(fs, dir, dir_num, &edit);
}
