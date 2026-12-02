/* src/fs/ext4_htree.c - Repertoires indexes (htree / dir_index)
 *
 * Format Linux : le bloc 0 porte "." et ".." puis dx_root_info et une
 * table (hachage -> bloc logique) ; avec un niveau indirect, la racine
 * pointe vers des noeuds (bloc commencant par une fausse entree vide) qui
 * pointent vers les feuilles. Les feuilles sont des blocs d'entrees
 * ordinaires. Hachages : legacy, half_md4 et tea, signes ou non selon
 * s_flags ; sommes de controle dx_tail avec metadata_csum.
 *
 * Operations : recherche par hachage, insertion avec decoupage de feuille,
 * ajout d'un niveau quand la racine deborde et decoupage de noeud, creation
 * de l'index quand un repertoire d'un bloc est plein. Les cas hors de ce
 * perimetre (plus d'un niveau indirect, hachage inconnu) renvoient
 * -EAGAIN : l'appelant revient au parcours lineaire / a la desindexation.
 */
#include "ext2.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../mm/kheap.h"

#define DX_HASH_LEGACY      0
#define DX_HASH_HALF_MD4    1
#define DX_HASH_TEA         2
#define DX_HASH_UNSIGNED    3
#define EXT4_HTREE_EOF_32   0x7FFFFFFFu
#define DX_TAIL_SIZE        8u
#define DX_MAX_LEVELS       2   /* racine + un niveau de noeuds */

/* ===========================================
 * Fonctions de hachage (fs/ext4/hash.c)
 * =========================================== */

static uint32_t rol32(uint32_t value, unsigned shift)
{
    return (value << shift) | (value >> (32 - shift));
}

static void half_md4_transform(uint32_t buf[4], const uint32_t in[8])
{
#define F(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define G(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define H(x, y, z) ((x) ^ (y) ^ (z))
#define ROUND(f, a, b, c, d, x, s) (a += f(b, c, d) + (x), a = rol32(a, s))
    const uint32_t K1 = 0, K2 = 013240474631u, K3 = 015666365641u;
    uint32_t a = buf[0], b = buf[1], c = buf[2], d = buf[3];
    ROUND(F, a, b, c, d, in[0] + K1, 3);
    ROUND(F, d, a, b, c, in[1] + K1, 7);
    ROUND(F, c, d, a, b, in[2] + K1, 11);
    ROUND(F, b, c, d, a, in[3] + K1, 19);
    ROUND(F, a, b, c, d, in[4] + K1, 3);
    ROUND(F, d, a, b, c, in[5] + K1, 7);
    ROUND(F, c, d, a, b, in[6] + K1, 11);
    ROUND(F, b, c, d, a, in[7] + K1, 19);
    ROUND(G, a, b, c, d, in[1] + K2, 3);
    ROUND(G, d, a, b, c, in[3] + K2, 5);
    ROUND(G, c, d, a, b, in[5] + K2, 9);
    ROUND(G, b, c, d, a, in[7] + K2, 13);
    ROUND(G, a, b, c, d, in[0] + K2, 3);
    ROUND(G, d, a, b, c, in[2] + K2, 5);
    ROUND(G, c, d, a, b, in[4] + K2, 9);
    ROUND(G, b, c, d, a, in[6] + K2, 13);
    ROUND(H, a, b, c, d, in[3] + K3, 3);
    ROUND(H, d, a, b, c, in[7] + K3, 9);
    ROUND(H, c, d, a, b, in[2] + K3, 11);
    ROUND(H, b, c, d, a, in[6] + K3, 15);
    ROUND(H, a, b, c, d, in[1] + K3, 3);
    ROUND(H, d, a, b, c, in[5] + K3, 9);
    ROUND(H, c, d, a, b, in[0] + K3, 11);
    ROUND(H, b, c, d, a, in[4] + K3, 15);
    buf[0] += a;
    buf[1] += b;
    buf[2] += c;
    buf[3] += d;
#undef F
#undef G
#undef H
#undef ROUND
}

static void tea_transform(uint32_t buf[4], const uint32_t in[4])
{
    uint32_t sum = 0, b0 = buf[0], b1 = buf[1];
    uint32_t a = in[0], b = in[1], c = in[2], d = in[3];
    for (int n = 0; n < 16; n++) {
        sum += 0x9E3779B9u;
        b0 += ((b1 << 4) + a) ^ (b1 + sum) ^ ((b1 >> 5) + b);
        b1 += ((b0 << 4) + c) ^ (b0 + sum) ^ ((b0 >> 5) + d);
    }
    buf[0] += b0;
    buf[1] += b1;
}

static void str2hashbuf(const char* message, int length, uint32_t* buf, int count,
                        int is_unsigned)
{
    uint32_t pad = (uint32_t)length | ((uint32_t)length << 8);
    pad |= pad << 16;
    uint32_t value = pad;
    if (length > count * 4) length = count * 4;
    for (int i = 0; i < length; i++) {
        int c = is_unsigned ? (int)(unsigned char)message[i] : (int)(signed char)message[i];
        value = (uint32_t)c + (value << 8);
        if ((i % 4) == 3) {
            *buf++ = value;
            value = pad;
            count--;
        }
    }
    if (--count >= 0) *buf++ = value;
    while (--count >= 0) *buf++ = pad;
}

static uint32_t dx_hack_hash(const char* name, int length, int is_unsigned)
{
    uint32_t hash, hash0 = 0x12a3fe2d, hash1 = 0x37abe8f9;
    for (int i = 0; i < length; i++) {
        int c = is_unsigned ? (int)(unsigned char)name[i] : (int)(signed char)name[i];
        hash = hash1 + (hash0 ^ (uint32_t)(c * 7152373));
        if (hash & 0x80000000u) hash -= 0x7fffffff;
        hash1 = hash0;
        hash0 = hash;
    }
    return hash0 << 1;
}

/* Version effective (avec decalage "unsigned") pour une racine donnee. */
static int ext4_dx_version(ext2_fs_t* fs, uint8_t stored)
{
    if (stored > DX_HASH_TEA) return -1;
    if (fs->superblock.s_flags & EXT2_FLAGS_UNSIGNED_HASH) return stored + DX_HASH_UNSIGNED;
    return stored;
}

static int ext4_dirhash(ext2_fs_t* fs, int version, const char* name, int length,
                        uint32_t* output)
{
    uint32_t buf[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint32_t in[8];
    uint32_t seed[4];
    memcpy(seed, (const uint8_t*)&fs->superblock + offsetof(ext2_superblock_t, s_hash_seed),
           sizeof(seed));
    if (seed[0] || seed[1] || seed[2] || seed[3])
        for (int i = 0; i < 4; i++) buf[i] = seed[i];
    int is_unsigned = version >= DX_HASH_UNSIGNED;
    uint32_t hash;
    switch (version % DX_HASH_UNSIGNED) {
    case DX_HASH_LEGACY:
        hash = dx_hack_hash(name, length, is_unsigned);
        break;
    case DX_HASH_HALF_MD4: {
        const char* p = name;
        for (int left = length; left > 0; left -= 32, p += 32) {
            str2hashbuf(p, left, in, 8, is_unsigned);
            half_md4_transform(buf, in);
        }
        if (length <= 0) {
            str2hashbuf(p, 0, in, 8, is_unsigned);
            half_md4_transform(buf, in);
        }
        hash = buf[1];
        break;
    }
    case DX_HASH_TEA: {
        const char* p = name;
        for (int left = length; left > 0; left -= 16, p += 16) {
            str2hashbuf(p, left, in, 4, is_unsigned);
            tea_transform(buf, in);
        }
        hash = buf[0];
        break;
    }
    default:
        return -EAGAIN;
    }
    hash &= ~1u;
    if (hash == (EXT4_HTREE_EOF_32 << 1)) hash = (EXT4_HTREE_EOF_32 - 1) << 1;
    *output = hash;
    return 0;
}

/* ===========================================
 * Acces aux structures dx
 * =========================================== */

static uint16_t dx_get16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t dx_get32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void dx_put16(uint8_t* p, uint16_t v) { memcpy(p, &v, 2); }
static void dx_put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

#define DX_LIMIT(e)     dx_get16(e)
#define DX_COUNT(e)     dx_get16((e) + 2)
#define DX_HASH(e, i)   ((i) ? dx_get32((e) + 8 * (i)) : 0)
#define DX_BLOCK(e, i)  dx_get32((e) + 8 * (i) + 4)

static uint32_t dx_tail_bytes(ext2_fs_t* fs)
{
    return fs->metadata_csum ? DX_TAIL_SIZE : 0;
}

static uint32_t dx_root_limit(ext2_fs_t* fs, uint32_t offset)
{
    return (fs->block_size - offset - dx_tail_bytes(fs)) / 8;
}

static void dx_set_csum(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, uint8_t* block,
                        uint32_t offset)
{
    if (!fs->metadata_csum) return;
    uint8_t* entries = block + offset;
    uint32_t limit = DX_LIMIT(entries), count = DX_COUNT(entries);
    uint8_t* tail = entries + 8 * limit;
    if (offset + 8 * limit + DX_TAIL_SIZE > fs->block_size) return;
    uint32_t zero = 0;
    uint32_t crc = ext4_crc32c(ext4_inode_csum_seed(fs, dir_num, dir), block,
                               offset + 8 * count);
    crc = ext4_crc32c(crc, tail, 4);
    crc = ext4_crc32c(crc, &zero, 4);
    dx_put32(tail, 0);
    dx_put32(tail + 4, crc);
}

/* Une trame du chemin racine -> feuille. */
typedef struct {
    uint32_t lblk;
    uint64_t pblk;
    uint8_t* block;
    uint32_t offset;   /* debut de count/limit dans le bloc */
    uint32_t index;    /* entree choisie */
} dx_frame_t;

typedef struct {
    dx_frame_t frames[DX_MAX_LEVELS];
    int levels;        /* nombre de trames valides */
    int version;
    uint32_t hash;
} dx_path_t;

static void dx_path_free(dx_path_t* path)
{
    for (int i = 0; i < DX_MAX_LEVELS; i++)
        if (path->frames[i].block) kfree(path->frames[i].block);
    memset(path, 0, sizeof(*path));
}

static int dx_read(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, uint32_t lblk,
                   uint8_t* block, uint64_t* pblk)
{
    int run = ext4_map_blocks(fs, dir, dir_num, lblk, 1, pblk);
    if (run <= 0 || !*pblk) return -EIO;
    return ext2_read_block(fs, *pblk, block) ? -EIO : 0;
}

static int dx_valid_entries(ext2_fs_t* fs, const uint8_t* entries, uint32_t offset,
                            uint32_t blocks)
{
    uint32_t limit = DX_LIMIT(entries), count = DX_COUNT(entries);
    if (!count || count > limit || offset + 8 * limit > fs->block_size) return 0;
    for (uint32_t i = 0; i < count; i++)
        if (DX_BLOCK(entries, i) >= blocks) return 0;
    return 1;
}

/* Choisit, dans une table triee, la derniere entree de hachage <= hash. */
static uint32_t dx_search(const uint8_t* entries, uint32_t hash)
{
    uint32_t count = DX_COUNT(entries), low = 1, high = count;
    while (low < high) {
        uint32_t middle = (low + high) / 2;
        if (DX_HASH(entries, middle) > hash) high = middle;
        else low = middle + 1;
    }
    return low - 1;
}

static int dx_probe(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, const char* name,
                    int length, dx_path_t* path)
{
    memset(path, 0, sizeof(*path));
    uint64_t size = ext4_inode_size(dir);
    uint32_t blocks = (uint32_t)(size >> fs->log_block_size);
    dx_frame_t* root = &path->frames[0];
    root->block = kmalloc(fs->block_size);
    if (!root->block) return -ENOMEM;
    int error = dx_read(fs, dir, dir_num, 0, root->block, &root->pblk);
    if (error) return error;
    uint8_t* b = root->block;
    const ext2_dir_entry_t* dot = (const ext2_dir_entry_t*)b;
    const ext2_dir_entry_t* dotdot = (const ext2_dir_entry_t*)(b + 12);
    uint8_t info_length = b[24 + 5], indirect = b[24 + 6];
    if (dot->rec_len != 12 || dotdot->rec_len != fs->block_size - 12 ||
        dx_get32(b + 24) != 0 || info_length != 8 || indirect >= DX_MAX_LEVELS) return -EAGAIN;
    path->version = ext4_dx_version(fs, b[24 + 4]);
    if (path->version < 0) return -EAGAIN;
    error = ext4_dirhash(fs, path->version, name, length, &path->hash);
    if (error) return error;
    root->offset = 24 + info_length;
    if (!dx_valid_entries(fs, b + root->offset, root->offset, blocks)) return -EAGAIN;
    root->index = dx_search(b + root->offset, path->hash);
    path->levels = 1;
    if (indirect) {
        dx_frame_t* node = &path->frames[1];
        node->lblk = DX_BLOCK(b + root->offset, root->index);
        node->block = kmalloc(fs->block_size);
        if (!node->block) return -ENOMEM;
        error = dx_read(fs, dir, dir_num, node->lblk, node->block, &node->pblk);
        if (error) return error;
        const ext2_dir_entry_t* fake = (const ext2_dir_entry_t*)node->block;
        node->offset = 8;
        if (fake->inode || fake->rec_len != fs->block_size ||
            !dx_valid_entries(fs, node->block + 8, 8, blocks)) return -EAGAIN;
        node->index = dx_search(node->block + 8, path->hash);
        path->levels = 2;
    }
    return 0;
}

static uint32_t dx_leaf(dx_path_t* path)
{
    dx_frame_t* frame = &path->frames[path->levels - 1];
    return DX_BLOCK(frame->block + frame->offset, frame->index);
}

/* Avance vers la feuille suivante si elle continue le meme hachage
 * (collision : bit 0 de son hachage d'index). Retourne 1 si avance. */
static int dx_next_leaf(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, dx_path_t* path)
{
    int level = path->levels - 1;
    while (level >= 0) {
        dx_frame_t* frame = &path->frames[level];
        if (frame->index + 1 < DX_COUNT(frame->block + frame->offset)) break;
        level--;
    }
    if (level < 0) return 0;
    dx_frame_t* frame = &path->frames[level];
    frame->index++;
    uint32_t next = DX_HASH(frame->block + frame->offset, frame->index);
    if (!(next & 1) || (next & ~1u) != path->hash) return 0;
    for (int down = level + 1; down < path->levels; down++) {
        dx_frame_t* child = &path->frames[down];
        child->lblk = DX_BLOCK(path->frames[down - 1].block + path->frames[down - 1].offset,
                               path->frames[down - 1].index);
        if (dx_read(fs, dir, dir_num, child->lblk, child->block, &child->pblk)) return 0;
        child->index = 0;
    }
    return 1;
}

/* ===========================================
 * Feuilles
 * =========================================== */

static uint32_t rec_size(uint32_t name_length)
{
    return (8 + name_length + 3) & ~3u;
}

static uint32_t leaf_usable(ext2_fs_t* fs)
{
    return fs->block_size - (fs->metadata_csum ? 12 : 0);
}

static int leaf_find(ext2_fs_t* fs, const uint8_t* block, const char* name, int length,
                     uint32_t* inode_num, uint8_t* file_type)
{
    uint32_t limit = leaf_usable(fs), offset = 0;
    while (offset < limit) {
        const ext2_dir_entry_t* entry = (const ext2_dir_entry_t*)(block + offset);
        if (entry->rec_len < 8 || offset + entry->rec_len > fs->block_size) return -EIO;
        if (entry->inode && entry->name_len == length && !memcmp(entry->name, name, length)) {
            *inode_num = entry->inode;
            if (file_type) *file_type = entry->file_type;
            return 0;
        }
        offset += entry->rec_len;
    }
    return -ENOENT;
}

/* Insere dans un bloc feuille s'il reste la place. */
static int leaf_insert(ext2_fs_t* fs, uint8_t* block, const char* name, int length,
                       uint32_t inode_num, uint8_t file_type)
{
    uint32_t needed = rec_size((uint32_t)length), limit = leaf_usable(fs), offset = 0;
    while (offset < limit) {
        ext2_dir_entry_t* entry = (ext2_dir_entry_t*)(block + offset);
        if (entry->rec_len < 8 || offset + entry->rec_len > limit) return -EIO;
        uint32_t used = entry->inode ? rec_size(entry->name_len) : 0;
        if (entry->rec_len - used >= needed) {
            ext2_dir_entry_t* target = entry;
            if (used) {
                target = (ext2_dir_entry_t*)(block + offset + used);
                target->rec_len = (uint16_t)(entry->rec_len - used);
                entry->rec_len = (uint16_t)used;
            }
            target->inode = inode_num;
            target->name_len = (uint8_t)length;
            target->file_type = file_type;
            memcpy(target->name, name, (size_t)length);
            if (target->rec_len > 8 + (uint32_t)length)
                memset(target->name + length, 0, target->rec_len - 8 - (uint32_t)length);
            return 0;
        }
        offset += entry->rec_len;
    }
    return -ENOSPC;
}

typedef struct {
    uint32_t hash;
    uint16_t offset;
    uint16_t size;
} dx_map_t;

/* Reconstruit un bloc feuille a partir d'entrees (copiees de source). */
static void leaf_build(ext2_fs_t* fs, uint8_t* output, const uint8_t* source,
                       const dx_map_t* map, uint32_t from, uint32_t to)
{
    memset(output, 0, fs->block_size);
    uint32_t offset = 0, limit = leaf_usable(fs);
    ext2_dir_entry_t* last = NULL;
    for (uint32_t i = from; i < to; i++) {
        const ext2_dir_entry_t* entry = (const ext2_dir_entry_t*)(source + map[i].offset);
        ext2_dir_entry_t* copy = (ext2_dir_entry_t*)(output + offset);
        uint32_t size = rec_size(entry->name_len);
        memcpy(copy, entry, 8 + entry->name_len);
        copy->rec_len = (uint16_t)size;
        last = copy;
        offset += size;
    }
    if (last) last->rec_len = (uint16_t)(last->rec_len + (limit - offset));
    else {
        ext2_dir_entry_t* empty = (ext2_dir_entry_t*)output;
        empty->rec_len = (uint16_t)limit;
    }
    if (fs->metadata_csum) {
        /* Queue de checksum (remplie par ext4_dir_write_block). */
        ext4_dir_tail_t* tail = (ext4_dir_tail_t*)(output + limit);
        tail->det_rec_len = 12;
        tail->det_reserved_ft = EXT4_FT_DIR_CSUM;
    }
}

/* ===========================================
 * Recherche
 * =========================================== */

int ext4_htree_lookup(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, const char* name,
                      uint32_t* inode_num, uint8_t* file_type)
{
    int length = (int)strlen(name);
    dx_path_t path;
    int error = dx_probe(fs, dir, dir_num, name, length, &path);
    uint8_t* leaf = error ? NULL : kmalloc(fs->block_size);
    if (!error && !leaf) error = -ENOMEM;
    while (!error) {
        uint64_t pblk;
        error = dx_read(fs, dir, dir_num, dx_leaf(&path), leaf, &pblk);
        if (error) break;
        error = leaf_find(fs, leaf, name, length, inode_num, file_type);
        if (error != -ENOENT) break;
        if (!dx_next_leaf(fs, dir, dir_num, &path)) break;
        error = 0;
    }
    if (leaf) kfree(leaf);
    dx_path_free(&path);
    return error;
}

/* ===========================================
 * Insertion
 * =========================================== */

/* Ajoute un bloc logique au repertoire et retourne son numero physique. */
static int dx_append_block(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                           uint32_t* lblk, uint64_t* pblk)
{
    *lblk = (uint32_t)(ext4_inode_size(dir) >> fs->log_block_size);
    int error = ext4_allocate_range(fs, dir, dir_num, *lblk, 1, 0);
    if (error) return error;
    int run = ext4_map_blocks(fs, dir, dir_num, *lblk, 1, pblk);
    if (run <= 0 || !*pblk) return -EIO;
    ext4_inode_set_size(dir, ((uint64_t)*lblk + 1) << fs->log_block_size);
    return 0;
}

static void dx_insert_entry(uint8_t* entries, uint32_t after, uint32_t hash, uint32_t block)
{
    uint32_t count = DX_COUNT(entries);
    uint8_t* slot = entries + 8 * (after + 1);
    memmove(slot + 8, slot, 8 * (count - after - 1));
    dx_put32(slot, hash);
    dx_put32(slot + 4, block);
    dx_put16(entries + 2, (uint16_t)(count + 1));
}

static int dx_write_frame(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, dx_frame_t* frame)
{
    dx_set_csum(fs, dir, dir_num, frame->block, frame->offset);
    return ext4_write_meta_block(fs, frame->pblk, frame->block);
}

/* Fait de la place dans la derniere trame pour une nouvelle entree d'index. */
static int dx_make_room(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, dx_path_t* path)
{
    dx_frame_t* last = &path->frames[path->levels - 1];
    uint8_t* entries = last->block + last->offset;
    if (DX_COUNT(entries) < DX_LIMIT(entries)) return 0;
    uint32_t node_limit = (fs->block_size - 8 - dx_tail_bytes(fs)) / 8;
    if (path->levels == 1) {
        /* Racine pleine : ses entrees descendent dans un nouveau noeud. */
        uint32_t lblk;
        uint64_t pblk;
        int error = dx_append_block(fs, dir, dir_num, &lblk, &pblk);
        if (error) return error;
        dx_frame_t* node = &path->frames[1];
        node->block = kmalloc(fs->block_size);
        if (!node->block) return -ENOMEM;
        memset(node->block, 0, fs->block_size);
        ext2_dir_entry_t* fake = (ext2_dir_entry_t*)node->block;
        fake->rec_len = (uint16_t)fs->block_size;
        uint32_t count = DX_COUNT(entries);
        memcpy(node->block + 8, entries, 8 * count);
        dx_put16(node->block + 8, (uint16_t)node_limit);
        dx_put16(node->block + 10, (uint16_t)count);
        node->lblk = lblk;
        node->pblk = pblk;
        node->offset = 8;
        node->index = last->index;
        /* Racine : une seule entree vers le noeud, un niveau indirect. */
        dx_put16(entries + 2, 1);
        dx_put32(entries + 4, lblk);
        last->block[24 + 6] = 1;
        last->index = 0;
        path->levels = 2;
        error = dx_write_frame(fs, dir, dir_num, node);
        if (!error) error = dx_write_frame(fs, dir, dir_num, last);
        return error;
    }
    /* Noeud plein : le couper en deux, si la racine a encore de la place. */
    dx_frame_t* root = &path->frames[0];
    uint8_t* root_entries = root->block + root->offset;
    if (DX_COUNT(root_entries) >= DX_LIMIT(root_entries)) return -EAGAIN;
    uint32_t lblk;
    uint64_t pblk;
    int error = dx_append_block(fs, dir, dir_num, &lblk, &pblk);
    if (error) return error;
    uint8_t* sibling = kmalloc(fs->block_size);
    if (!sibling) return -ENOMEM;
    memset(sibling, 0, fs->block_size);
    ((ext2_dir_entry_t*)sibling)->rec_len = (uint16_t)fs->block_size;
    uint32_t count = DX_COUNT(entries), keep = count / 2, moved = count - keep;
    uint32_t split_hash = DX_HASH(entries, keep);
    memcpy(sibling + 8, entries + 8 * keep, 8 * moved);
    dx_put16(sibling + 8, (uint16_t)node_limit);
    dx_put16(sibling + 10, (uint16_t)moved);
    dx_put16(entries + 2, (uint16_t)keep);
    dx_insert_entry(root_entries, root->index, split_hash, lblk);
    if (last->index >= keep) {
        /* L'entree a modifier est passee dans le nouveau noeud. */
        error = dx_write_frame(fs, dir, dir_num, last);
        if (error) { kfree(sibling); return error; }
        kfree(last->block);
        last->block = sibling;
        last->lblk = lblk;
        last->pblk = pblk;
        last->index -= keep;
        root->index++;
    } else {
        dx_frame_t other = {lblk, pblk, sibling, 8, 0};
        error = dx_write_frame(fs, dir, dir_num, &other);
        kfree(sibling);
        if (error) return error;
    }
    return dx_write_frame(fs, dir, dir_num, root);
}

int ext4_htree_add(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, const char* name,
                   uint32_t inode_num, uint8_t file_type)
{
    int length = (int)strlen(name);
    dx_path_t path;
    int error = dx_probe(fs, dir, dir_num, name, length, &path);
    uint8_t* leaf = NULL;
    uint8_t* left = NULL;
    uint8_t* right = NULL;
    dx_map_t* map = NULL;
    uint64_t leaf_pblk = 0;
    if (!error) {
        leaf = kmalloc(fs->block_size);
        if (!leaf) error = -ENOMEM;
    }
    if (!error) error = dx_read(fs, dir, dir_num, dx_leaf(&path), leaf, &leaf_pblk);
    if (!error) {
        error = leaf_insert(fs, leaf, name, length, inode_num, file_type);
        if (!error) {
            error = ext4_dir_write_block(fs, dir, dir_num, leaf_pblk, leaf);
            goto done;
        }
        if (error == -ENOSPC) error = 0;
        else goto done;
    }
    if (error) goto done;
    /* Feuille pleine : place pour une entree d'index, puis decoupage. */
    error = dx_make_room(fs, dir, dir_num, &path);
    if (error) goto done;
    left = kmalloc(fs->block_size);
    right = kmalloc(fs->block_size);
    map = kmalloc((fs->block_size / 12 + 1) * sizeof(dx_map_t));
    if (!left || !right || !map) { error = -ENOMEM; goto done; }
    uint32_t count = 0, offset = 0, limit = leaf_usable(fs);
    while (offset < limit) {
        const ext2_dir_entry_t* entry = (const ext2_dir_entry_t*)(leaf + offset);
        if (entry->rec_len < 8 || offset + entry->rec_len > limit) { error = -EIO; goto done; }
        if (entry->inode) {
            uint32_t hash;
            error = ext4_dirhash(fs, path.version, entry->name, entry->name_len, &hash);
            if (error) goto done;
            /* Insertion triee par hachage. */
            uint32_t position = count;
            while (position && map[position - 1].hash > hash) {
                map[position] = map[position - 1];
                position--;
            }
            map[position].hash = hash;
            map[position].offset = (uint16_t)offset;
            map[position].size = (uint16_t)rec_size(entry->name_len);
            count++;
        }
        offset += entry->rec_len;
    }
    if (count < 2) { error = -ENOSPC; goto done; }
    /* Comme Linux : deplacer la moitie superieure (en octets). */
    uint32_t moved_size = 0, moved = 0;
    for (int i = (int)count - 1; i > 0; i--) {
        if (moved_size + map[i].size / 2 > fs->block_size / 2) break;
        moved_size += map[i].size;
        moved++;
    }
    if (!moved) moved = 1;
    uint32_t split = count - moved;
    uint32_t split_hash = map[split].hash;
    int continued = split_hash == map[split - 1].hash;
    uint32_t new_lblk;
    uint64_t new_pblk;
    error = dx_append_block(fs, dir, dir_num, &new_lblk, &new_pblk);
    if (error) goto done;
    leaf_build(fs, left, leaf, map, 0, split);
    leaf_build(fs, right, leaf, map, split, count);
    uint8_t* target = path.hash >= split_hash ? right : left;
    error = leaf_insert(fs, target, name, length, inode_num, file_type);
    if (!error) error = ext4_dir_write_block(fs, dir, dir_num, leaf_pblk, left);
    if (!error) error = ext4_dir_write_block(fs, dir, dir_num, new_pblk, right);
    if (!error) {
        dx_frame_t* last = &path.frames[path.levels - 1];
        dx_insert_entry(last->block + last->offset, last->index,
                        split_hash + (continued ? 1u : 0u), new_lblk);
        error = dx_write_frame(fs, dir, dir_num, last);
    }
done:
    if (!error) {
        ext4_inode_touch(dir, 0, 1, 1);
        error = ext2_write_inode(fs, dir_num, dir);
    }
    if (leaf) kfree(leaf);
    if (left) kfree(left);
    if (right) kfree(right);
    if (map) kfree(map);
    dx_path_free(&path);
    return error;
}

/* ===========================================
 * Creation de l'index
 * =========================================== */

/* Transforme un repertoire lineaire d'un bloc en repertoire indexe :
 * les entrees passent dans le bloc 1, le bloc 0 devient la racine. */
int ext4_htree_create(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num)
{
    if (!(fs->superblock.s_feature_compat & EXT4_FEATURE_COMPAT_DIR_INDEX)) return -EAGAIN;
    if (dir->i_flags & (EXT4_INDEX_FL | EXT4_INLINE_DATA_FL)) return -EAGAIN;
    if (ext4_inode_size(dir) != fs->block_size) return -EAGAIN;
    if (ext4_dx_version(fs, fs->superblock.s_def_hash_version) < 0) return -EAGAIN;
    uint8_t* root = kmalloc(fs->block_size);
    uint8_t* data = kmalloc(fs->block_size);
    dx_map_t* map = kmalloc((fs->block_size / 12 + 1) * sizeof(dx_map_t));
    int error = (!root || !data || !map) ? -ENOMEM : 0;
    uint64_t root_pblk = 0;
    if (!error) error = dx_read(fs, dir, dir_num, 0, root, &root_pblk);
    const ext2_dir_entry_t* dot = (const ext2_dir_entry_t*)root;
    const ext2_dir_entry_t* dotdot = (const ext2_dir_entry_t*)(root + 12);
    if (!error && (dot->rec_len != 12 || dot->name_len != 1 || dotdot->name_len != 2 ||
                   dotdot->rec_len < 12)) error = -EAGAIN;
    uint32_t count = 0;
    if (!error) {
        uint32_t offset = 12 + dotdot->rec_len, limit = leaf_usable(fs);
        while (offset < limit) {
            const ext2_dir_entry_t* entry = (const ext2_dir_entry_t*)(root + offset);
            if (entry->rec_len < 8 || offset + entry->rec_len > limit) { error = -EIO; break; }
            if (entry->inode) {
                map[count].hash = 0;
                map[count].offset = (uint16_t)offset;
                map[count].size = (uint16_t)rec_size(entry->name_len);
                count++;
            }
            offset += entry->rec_len;
        }
    }
    uint32_t data_lblk = 0;
    uint64_t data_pblk = 0;
    if (!error) error = dx_append_block(fs, dir, dir_num, &data_lblk, &data_pblk);
    if (!error) {
        leaf_build(fs, data, root, map, 0, count);
        error = ext4_dir_write_block(fs, dir, dir_num, data_pblk, data);
    }
    if (!error) {
        /* Racine : "." puis ".." couvrant le reste, info et table. */
        uint32_t dotdot_inode = dotdot->inode;
        uint8_t type = dotdot->file_type;
        memset(root + 12, 0, fs->block_size - 12);
        ext2_dir_entry_t* parent = (ext2_dir_entry_t*)(root + 12);
        parent->inode = dotdot_inode;
        parent->rec_len = (uint16_t)(fs->block_size - 12);
        parent->name_len = 2;
        parent->file_type = type;
        parent->name[0] = '.';
        parent->name[1] = '.';
        root[24 + 4] = fs->superblock.s_def_hash_version;
        root[24 + 5] = 8;
        root[24 + 6] = 0;
        uint8_t* entries = root + 32;
        dx_put16(entries, (uint16_t)dx_root_limit(fs, 32));
        dx_put16(entries + 2, 1);
        dx_put32(entries + 4, data_lblk);
        dx_set_csum(fs, dir, dir_num, root, 32);
        error = ext4_write_meta_block(fs, root_pblk, root);
    }
    if (!error) {
        dir->i_flags |= EXT4_INDEX_FL;
        error = ext2_write_inode(fs, dir_num, dir);
    } else if (data_lblk) {
        /* Annuler l'ajout du bloc : le repertoire reste lineaire. */
        ext4_truncate_blocks(fs, dir, dir_num, 1);
        ext4_inode_set_size(dir, fs->block_size);
        ext2_write_inode(fs, dir_num, dir);
    }
    if (root) kfree(root);
    if (data) kfree(data);
    if (map) kfree(map);
    return error;
}

/* Ecrit la racine d'un repertoire indexe modifiee hors index (ex. ".."). */
int ext4_htree_write_root(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, uint64_t pblk,
                          uint8_t* block)
{
    uint32_t offset = 24 + block[24 + 5];
    if (offset + 4 > fs->block_size) return -EIO;
    dx_set_csum(fs, dir, dir_num, block, offset);
    return ext4_write_meta_block(fs, pblk, block);
}
