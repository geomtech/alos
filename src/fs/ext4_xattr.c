/* src/fs/ext4_xattr.c - Attributs etendus Ext2/3/4
 *
 * Format Linux : une zone dans l'inode (apres i_extra_isize, magic
 * 0xEA020000) et un bloc externe (i_file_acl) partageable entre inodes
 * (h_refcount). Les attributs sont charges en liste, modifies, puis
 * reecrits : d'abord dans l'inode, le reste dans le bloc. Un bloc partage
 * est copie avant modification (copy-on-write) ; un bloc devenu inutile est
 * libere. Les hachages d'entree, de bloc et le crc32c (metadata_csum) sont
 * ceux verifies par e2fsck.
 *
 * Non gere : valeurs stockees dans des inodes dedies (ea_inode), la valeur
 * est alors signalee en -EIO sans etre modifiee.
 */
#include "ext2.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../mm/kheap.h"

#define EXT4_XATTR_MAGIC        0xEA020000u
#define EXT4_XATTR_HEADER_SIZE  32u
#define EXT4_XATTR_ENTRY_SIZE   16u
#define EXT4_XATTR_MAX_ITEMS    128u
#define EXT4_XATTR_ROUND(n)     (((n) + 3u) & ~3u)

typedef struct ext4_xattr_entry {
    uint8_t e_name_len;
    uint8_t e_name_index;
    uint16_t e_value_offs;
    uint32_t e_value_inum;
    uint32_t e_value_size;
    uint32_t e_hash;
    char e_name[];
} __attribute__((packed)) ext4_xattr_entry_t;

typedef struct {
    uint8_t index;
    uint8_t name_len;
    char name[256];
    uint32_t size;
    uint8_t* value;
} ext4_xattr_item_t;

typedef struct {
    ext4_xattr_item_t* items;
    uint32_t count;
} ext4_xattr_list_t;

static const struct { uint8_t index; const char* prefix; int exact; } ext4_xattr_prefixes[] = {
    {2, "system.posix_acl_access", 1},
    {3, "system.posix_acl_default", 1},
    {8, "system.richacl", 1},
    {1, "user.", 0},
    {4, "trusted.", 0},
    {6, "security.", 0},
    {7, "system.", 0},
};

static void ext4_xattr_list_free(ext4_xattr_list_t* list)
{
    for (uint32_t i = 0; i < list->count; i++)
        if (list->items[i].value) kfree(list->items[i].value);
    if (list->items) kfree(list->items);
    list->items = NULL;
    list->count = 0;
}

/* Nom complet -> (index, suffixe). */
static int ext4_xattr_split(const char* full, uint8_t* index, const char** suffix)
{
    for (unsigned i = 0; i < sizeof(ext4_xattr_prefixes) / sizeof(ext4_xattr_prefixes[0]); i++) {
        const char* prefix = ext4_xattr_prefixes[i].prefix;
        size_t length = strlen(prefix);
        if (strncmp(full, prefix, length)) continue;
        if (ext4_xattr_prefixes[i].exact && full[length]) continue;
        *index = ext4_xattr_prefixes[i].index;
        *suffix = full + length;
        if (!ext4_xattr_prefixes[i].exact && !**suffix) return -EINVAL;
        return strlen(*suffix) > 255 ? -ERANGE : 0;
    }
    return -ENOTSUP;
}

static const char* ext4_xattr_prefix(uint8_t index)
{
    for (unsigned i = 0; i < sizeof(ext4_xattr_prefixes) / sizeof(ext4_xattr_prefixes[0]); i++)
        if (ext4_xattr_prefixes[i].index == index) return ext4_xattr_prefixes[i].prefix;
    return NULL;
}

static uint32_t ext4_xattr_hash(const ext4_xattr_item_t* item)
{
    uint32_t hash = 0;
    for (uint32_t i = 0; i < item->name_len; i++)
        hash = (hash << 5) ^ (hash >> 27) ^ (uint32_t)(int32_t)(signed char)item->name[i];
    for (uint32_t offset = 0; offset < item->size; offset += 4) {
        uint32_t word = 0;
        uint32_t chunk = item->size - offset < 4 ? item->size - offset : 4;
        memcpy(&word, item->value + offset, chunk);
        hash = (hash << 16) ^ (hash >> 16) ^ word;
    }
    return hash;
}

/* Lit les entrees d'une zone ; base = debut des valeurs. */
static int ext4_xattr_parse(const uint8_t* entries, const uint8_t* end, const uint8_t* base,
                            const uint8_t* limit, ext4_xattr_list_t* list)
{
    const uint8_t* cursor = entries;
    while (cursor + 4 <= end && *(const uint32_t*)cursor) {
        if (cursor + EXT4_XATTR_ENTRY_SIZE > end) return -EIO;
        const ext4_xattr_entry_t* entry = (const ext4_xattr_entry_t*)cursor;
        uint32_t span = EXT4_XATTR_ROUND(EXT4_XATTR_ENTRY_SIZE + entry->e_name_len);
        if (cursor + span > end) return -EIO;
        if (list->count >= EXT4_XATTR_MAX_ITEMS) return -E2BIG;
        if (entry->e_value_inum) return -EIO;
        if (base + entry->e_value_offs + entry->e_value_size > limit) return -EIO;
        ext4_xattr_item_t* item = &list->items[list->count];
        memset(item, 0, sizeof(*item));
        item->index = entry->e_name_index;
        item->name_len = entry->e_name_len;
        memcpy(item->name, entry->e_name, entry->e_name_len);
        item->size = entry->e_value_size;
        if (item->size) {
            item->value = kmalloc(item->size);
            if (!item->value) return -ENOMEM;
            memcpy(item->value, base + entry->e_value_offs, item->size);
        }
        list->count++;
        cursor += span;
    }
    return 0;
}

static uint32_t ext4_inode_xattr_start(ext2_fs_t* fs, const ext2_inode_t* inode)
{
    if (fs->inode_size <= EXT4_GOOD_OLD_INODE_SIZE) return fs->inode_size;
    return EXT4_GOOD_OLD_INODE_SIZE + inode->i_extra_isize;
}

static int ext4_xattr_load(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode,
                           uint8_t* raw, ext4_xattr_list_t* list, uint8_t* block)
{
    list->count = 0;
    list->items = kmalloc(EXT4_XATTR_MAX_ITEMS * sizeof(ext4_xattr_item_t));
    if (!list->items) return -ENOMEM;
    int error = ext4_read_raw_inode(fs, inode_num, raw);
    if (error) return error;
    uint32_t start = ext4_inode_xattr_start(fs, inode);
    if (start + 4 <= fs->inode_size && *(uint32_t*)(raw + start) == EXT4_XATTR_MAGIC) {
        const uint8_t* entries = raw + start + 4;
        error = ext4_xattr_parse(entries, raw + fs->inode_size, entries,
                                 raw + fs->inode_size, list);
        if (error) return error;
    }
    uint64_t acl = ext4_inode_file_acl(inode);
    if (acl) {
        if (ext2_read_block(fs, acl, block)) return -EIO;
        if (*(uint32_t*)block != EXT4_XATTR_MAGIC) return -EIO;
        error = ext4_xattr_parse(block + EXT4_XATTR_HEADER_SIZE, block + fs->block_size,
                                 block, block + fs->block_size, list);
        if (error) return error;
    }
    return 0;
}

/* Taille des entrees (sans valeurs) et des valeurs de items[from, to). */
static void ext4_xattr_measure(ext4_xattr_list_t* list, uint32_t from, uint32_t to,
                               uint32_t* entries, uint32_t* values)
{
    *entries = 0;
    *values = 0;
    for (uint32_t i = from; i < to; i++) {
        *entries += EXT4_XATTR_ROUND(EXT4_XATTR_ENTRY_SIZE + list->items[i].name_len);
        *values += EXT4_XATTR_ROUND(list->items[i].size);
    }
}

/* Ecrit items[from, to) : entrees a partir de `entries`, valeurs depuis la
 * fin `end` vers le bas ; offsets relatifs a `base`. */
static void ext4_xattr_emit(ext4_xattr_list_t* list, uint32_t from, uint32_t to,
                            uint8_t* entries, uint8_t* end, uint8_t* base, int hashed)
{
    uint8_t* cursor = entries;
    uint8_t* value_end = end;
    for (uint32_t i = from; i < to; i++) {
        ext4_xattr_item_t* item = &list->items[i];
        ext4_xattr_entry_t* entry = (ext4_xattr_entry_t*)cursor;
        memset(entry, 0, EXT4_XATTR_ROUND(EXT4_XATTR_ENTRY_SIZE + item->name_len));
        entry->e_name_len = item->name_len;
        entry->e_name_index = item->index;
        entry->e_value_size = item->size;
        memcpy(entry->e_name, item->name, item->name_len);
        if (item->size) {
            value_end -= EXT4_XATTR_ROUND(item->size);
            memset(value_end, 0, EXT4_XATTR_ROUND(item->size));
            memcpy(value_end, item->value, item->size);
            entry->e_value_offs = (uint16_t)(value_end - base);
        }
        entry->e_hash = hashed ? ext4_xattr_hash(item) : 0;
        cursor += EXT4_XATTR_ROUND(EXT4_XATTR_ENTRY_SIZE + item->name_len);
    }
    memset(cursor, 0, 4);  /* Fin des entrees */
}

static int ext4_xattr_compare(const ext4_xattr_item_t* a, const ext4_xattr_item_t* b)
{
    if (a->index != b->index) return a->index < b->index ? -1 : 1;
    if (a->name_len != b->name_len) return a->name_len < b->name_len ? -1 : 1;
    return memcmp(a->name, b->name, a->name_len);
}

static int ext4_xattr_store(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode,
                            uint8_t* raw, ext4_xattr_list_t* list, uint8_t* block)
{
    /* Tri par (index, longueur, nom), comme Linux pour le bloc. */
    for (uint32_t i = 1; i < list->count; i++) {
        ext4_xattr_item_t item = list->items[i];
        uint32_t j = i;
        while (j && ext4_xattr_compare(&list->items[j - 1], &item) > 0) {
            list->items[j] = list->items[j - 1];
            j--;
        }
        list->items[j] = item;
    }
    /* Plus long prefixe qui tient dans l'inode, le reste dans le bloc. */
    uint32_t start = ext4_inode_xattr_start(fs, inode);
    uint32_t room = start + 4 + 4 <= fs->inode_size ? fs->inode_size - start - 4 - 4 : 0;
    uint32_t in_inode = 0;
    while (in_inode < list->count) {
        uint32_t entries, values;
        ext4_xattr_measure(list, 0, in_inode + 1, &entries, &values);
        if (entries + values > room) break;
        in_inode++;
    }
    uint32_t block_entries = 0, block_values = 0;
    ext4_xattr_measure(list, in_inode, list->count, &block_entries, &block_values);
    if (EXT4_XATTR_HEADER_SIZE + block_entries + 4 + block_values > fs->block_size) return -ENOSPC;

    /* Zone dans l'inode. */
    if (start + 4 <= fs->inode_size) {
        memset(raw + start, 0, fs->inode_size - start);
        if (in_inode) {
            *(uint32_t*)(raw + start) = EXT4_XATTR_MAGIC;
            uint8_t* entries = raw + start + 4;
            ext4_xattr_emit(list, 0, in_inode, entries, raw + fs->inode_size, entries, 0);
        }
    }

    /* Bloc externe. */
    uint64_t old_block = ext4_inode_file_acl(inode);
    int error = 0;
    if (in_inode == list->count) {
        if (old_block) error = ext4_release_xattr_block(fs, inode);
    } else {
        uint64_t target = old_block;
        int fresh = 0;
        if (old_block) {
            uint32_t refcount = ((uint32_t*)block)[1];
            if (refcount > 1) {
                /* Bloc partage : copie privee pour cet inode. */
                error = ext4_release_xattr_block(fs, inode);
                target = 0;
            }
        }
        if (!error && !target) {
            uint32_t got;
            error = ext4_alloc_blocks(fs, ext4_inode_goal(fs, inode_num), 1, &target, &got);
            if (!error) {
                fresh = 1;
                ext4_inode_add_blocks(fs, inode, 1);
            }
        }
        if (!error) {
            memset(block, 0, fs->block_size);
            uint32_t* header = (uint32_t*)block;
            header[0] = EXT4_XATTR_MAGIC;
            header[1] = 1;   /* h_refcount */
            header[2] = 1;   /* h_blocks */
            ext4_xattr_emit(list, in_inode, list->count, block + EXT4_XATTR_HEADER_SIZE,
                            block + fs->block_size, block, 1);
            /* h_hash : combinaison des hachages d'entree. */
            uint32_t hash = 0;
            const uint8_t* cursor = block + EXT4_XATTR_HEADER_SIZE;
            for (uint32_t i = in_inode; i < list->count; i++) {
                const ext4_xattr_entry_t* entry = (const ext4_xattr_entry_t*)cursor;
                hash = (hash << 16) ^ (hash >> 16) ^ entry->e_hash;
                cursor += EXT4_XATTR_ROUND(EXT4_XATTR_ENTRY_SIZE + entry->e_name_len);
            }
            header[3] = hash;
            if (fs->metadata_csum) {
                uint64_t le_block = target;
                uint32_t crc = ext4_crc32c(fs->csum_seed, &le_block, 8);
                header[4] = ext4_crc32c(crc, block, fs->block_size);
            }
            error = ext4_write_meta_block(fs, target, block);
            if (!error) ext4_inode_set_file_acl(inode, target);
            else if (fresh) {
                ext4_free_blocks(fs, target, 1);
                ext4_inode_add_blocks(fs, inode, -1);
            }
        }
    }
    if (error) return error;
    /* La zone xattr de raw et les champs de base de l'inode partent ensemble. */
    ext4_inode_touch(inode, 0, 0, 1);
    memcpy(raw, inode, EXT4_GOOD_OLD_INODE_SIZE +
           (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE ? inode->i_extra_isize : 0));
    return ext4_write_raw_inode(fs, inode_num, raw);
}

static int ext4_xattr_find(ext4_xattr_list_t* list, uint8_t index, const char* suffix)
{
    size_t length = strlen(suffix);
    for (uint32_t i = 0; i < list->count; i++)
        if (list->items[i].index == index && list->items[i].name_len == length &&
            !memcmp(list->items[i].name, suffix, length)) return (int)i;
    return -1;
}

int ext4_xattr_op(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode, int op,
                  const char* name, void* buffer, uint32_t size, int flags)
{
    uint8_t index = 0;
    const char* suffix = "";
    if (op != EXT4_XATTR_LIST) {
        int error = ext4_xattr_split(name, &index, &suffix);
        if (error) return error;
    }
    if (op == EXT4_XATTR_SET && size > fs->block_size) return -E2BIG;
    uint8_t* raw = kmalloc(fs->inode_size);
    uint8_t* block = kmalloc(fs->block_size);
    ext4_xattr_list_t list = {0};
    int result = (!raw || !block) ? -ENOMEM : 0;
    if (!result) result = ext4_xattr_load(fs, inode_num, inode, raw, &list, block);
    if (!result) {
        int found = op == EXT4_XATTR_LIST ? -1 : ext4_xattr_find(&list, index, suffix);
        switch (op) {
        case EXT4_XATTR_GET:
            if (found < 0) { result = -ENODATA; break; }
            result = (int)list.items[found].size;
            if (size) {
                if (size < list.items[found].size) result = -ERANGE;
                else memcpy(buffer, list.items[found].value, list.items[found].size);
            }
            break;
        case EXT4_XATTR_LIST: {
            uint32_t total = 0;
            for (uint32_t i = 0; i < list.count; i++) {
                const char* prefix = ext4_xattr_prefix(list.items[i].index);
                if (!prefix) continue;
                uint32_t length = (uint32_t)strlen(prefix) + list.items[i].name_len + 1;
                if (size) {
                    if (total + length > size) { result = -ERANGE; break; }
                    char* out = (char*)buffer + total;
                    size_t prefix_length = strlen(prefix);
                    memcpy(out, prefix, prefix_length);
                    memcpy(out + prefix_length, list.items[i].name, list.items[i].name_len);
                    out[length - 1] = 0;
                }
                total += length;
            }
            if (!result) result = (int)total;
            break;
        }
        case EXT4_XATTR_REMOVE:
            if (found < 0) { result = -ENODATA; break; }
            if (list.items[found].value) kfree(list.items[found].value);
            list.items[found] = list.items[--list.count];
            result = ext4_xattr_store(fs, inode_num, inode, raw, &list, block);
            break;
        case EXT4_XATTR_SET:
            if ((flags & EXT4_XATTR_CREATE) && found >= 0) { result = -EEXIST; break; }
            if ((flags & EXT4_XATTR_REPLACE) && found < 0) { result = -ENODATA; break; }
            if (found < 0) {
                if (list.count >= EXT4_XATTR_MAX_ITEMS) { result = -ENOSPC; break; }
                found = (int)list.count++;
                memset(&list.items[found], 0, sizeof(list.items[found]));
                list.items[found].index = index;
                list.items[found].name_len = (uint8_t)strlen(suffix);
                memcpy(list.items[found].name, suffix, strlen(suffix));
            }
            if (list.items[found].value) kfree(list.items[found].value);
            list.items[found].value = NULL;
            list.items[found].size = size;
            if (size) {
                list.items[found].value = kmalloc(size);
                if (!list.items[found].value) { result = -ENOMEM; break; }
                memcpy(list.items[found].value, buffer, size);
            }
            result = ext4_xattr_store(fs, inode_num, inode, raw, &list, block);
            break;
        default:
            result = -EINVAL;
        }
    }
    ext4_xattr_list_free(&list);
    if (raw) kfree(raw);
    if (block) kfree(block);
    return result;
}
