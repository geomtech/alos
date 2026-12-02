/* src/fs/ext4_extents.c - Mapping des blocs logiques d'un inode Ext2/3/4
 *
 * Deux representations coexistent :
 *   - arbre d'extents ext4 (EXT4_EXTENTS_FL) ;
 *   - pointeurs directs/indirects historiques d'ext2/ext3.
 *
 * Lecture : parcours direct de l'arbre. Ecriture : l'arbre d'extents est
 * charge sous forme de liste triee, modifie (allocation, conversion des
 * extents "unwritten", troncature) puis reconstruit en reutilisant ses
 * blocs internes. Les fichiers courants tiennent dans les 4 extents de
 * l'inode ou dans une seule feuille, ce qui garde la reconstruction bon
 * marche tout en restant simple a prouver correcte.
 */
#include "ext2.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../mm/kheap.h"

#define EXT_STATE_HOLE      0
#define EXT_STATE_MAPPED    1
#define EXT_STATE_UNWRITTEN 2

int ext4_inode_uses_extents(const ext2_inode_t* inode)
{
    return (inode->i_flags & EXT4_EXTENTS_FL) != 0;
}

void ext4_extent_init_root(ext2_inode_t* inode)
{
    memset(inode->i_block, 0, sizeof(inode->i_block));
    ext4_extent_header_t* header = (ext4_extent_header_t*)inode->i_block;
    header->eh_magic = EXT4_EXT_MAGIC;
    header->eh_entries = 0;
    header->eh_max = 4;
    header->eh_depth = 0;
    inode->i_flags |= EXT4_EXTENTS_FL;
}

static uint32_t ext4_extent_per_block(ext2_fs_t* fs)
{
    return (fs->block_size - sizeof(ext4_extent_header_t)) / sizeof(ext4_extent_t);
}

static uint64_t ext4_extent_pblk(const ext4_extent_t* extent)
{
    return extent->ee_start_lo | ((uint64_t)extent->ee_start_hi << 32);
}

static uint64_t ext4_idx_pblk(const ext4_extent_idx_t* index)
{
    return index->ei_leaf_lo | ((uint64_t)index->ei_leaf_hi << 32);
}

static uint32_t ext4_extent_len(const ext4_extent_t* extent, uint8_t* unwritten)
{
    uint32_t length = extent->ee_len;
    if (length > EXT4_EXT_INIT_MAX_LEN) {
        if (unwritten) *unwritten = 1;
        return length - EXT4_EXT_INIT_MAX_LEN;
    }
    if (unwritten) *unwritten = 0;
    return length;
}

static uint32_t ext4_extent_block_csum(ext2_fs_t* fs, uint32_t seed, const uint8_t* block)
{
    const ext4_extent_header_t* header = (const ext4_extent_header_t*)block;
    uint32_t size = sizeof(*header) + (uint32_t)header->eh_max * sizeof(ext4_extent_t);
    if (size + 4 > fs->block_size) size = fs->block_size - 4;
    return ext4_crc32c(seed, block, size);
}

static int ext4_header_valid(ext2_fs_t* fs, const ext4_extent_header_t* header,
                             uint32_t max_entries, int depth)
{
    (void)fs;
    if (header->eh_magic != EXT4_EXT_MAGIC) return 0;
    if (header->eh_entries > header->eh_max || header->eh_max > max_entries) return 0;
    if (header->eh_depth > EXT4_EXT_MAX_DEPTH) return 0;
    if (depth >= 0 && header->eh_depth != depth) return 0;
    return 1;
}

static int ext4_read_tree_block(ext2_fs_t* fs, uint32_t seed, uint64_t block,
                                int depth, uint8_t* buffer)
{
    if (ext2_read_block(fs, block, buffer)) return -EIO;
    ext4_extent_header_t* header = (ext4_extent_header_t*)buffer;
    if (!ext4_header_valid(fs, header, ext4_extent_per_block(fs), depth)) {
        KLOG_ERROR_DEC("EXT4", "Corrupted extent tree block: ", (uint32_t)block);
        return -EIO;
    }
    if (fs->metadata_csum) {
        uint32_t size = sizeof(*header) + (uint32_t)header->eh_max * sizeof(ext4_extent_t);
        if (size + 4 <= fs->block_size) {
            uint32_t stored;
            memcpy(&stored, buffer + size, 4);
            if (stored != ext4_extent_block_csum(fs, seed, buffer)) {
                static uint32_t reported;
                if (reported++ < 8)
                    KLOG_WARN_DEC("EXT4", "Extent block checksum mismatch: ", (uint32_t)block);
            }
        }
    }
    return 0;
}

/* ===========================================
 * Lecture du mapping (extents)
 * =========================================== */

static int ext4_extent_lookup(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                              uint32_t lblk, uint32_t max, uint64_t* pblk, int* state)
{
    const ext4_extent_header_t* header = (const ext4_extent_header_t*)inode->i_block;
    if (!ext4_header_valid(fs, header, 4, -1)) return -EIO;
    uint64_t bound = (uint64_t)lblk + max;  /* Limite superieure du trou */
    uint8_t* buffer = NULL;
    uint32_t seed = fs->metadata_csum ? ext4_inode_csum_seed(fs, inode_num, inode) : 0;
    int depth = header->eh_depth;
    int result;
    while (depth > 0) {
        const ext4_extent_idx_t* index = (const ext4_extent_idx_t*)(header + 1);
        uint32_t entries = header->eh_entries;
        if (!entries) { result = -EIO; goto out; }
        if (lblk < index[0].ei_block) {
            if (index[0].ei_block < bound) bound = index[0].ei_block;
            *pblk = 0;
            *state = EXT_STATE_HOLE;
            result = (int)(bound - lblk);
            goto out;
        }
        uint32_t i = 0;
        while (i + 1 < entries && index[i + 1].ei_block <= lblk) i++;
        if (i + 1 < entries && index[i + 1].ei_block < bound) bound = index[i + 1].ei_block;
        uint64_t child = ext4_idx_pblk(&index[i]);
        if (!buffer) {
            buffer = kmalloc(fs->block_size);
            if (!buffer) return -ENOMEM;
        }
        result = ext4_read_tree_block(fs, seed, child, depth - 1, buffer);
        if (result) goto out;
        header = (const ext4_extent_header_t*)buffer;
        depth--;
    }
    {
        const ext4_extent_t* extent = (const ext4_extent_t*)(header + 1);
        for (uint32_t i = 0; i < header->eh_entries; i++) {
            uint8_t unwritten;
            uint32_t length = ext4_extent_len(&extent[i], &unwritten);
            uint64_t start = extent[i].ee_block;
            if (lblk < start) {
                if (start < bound) bound = start;
                break;
            }
            if (lblk < start + length) {
                uint64_t end = start + length;
                if (end > (uint64_t)lblk + max) end = (uint64_t)lblk + max;
                *pblk = ext4_extent_pblk(&extent[i]) + (lblk - start);
                *state = unwritten ? EXT_STATE_UNWRITTEN : EXT_STATE_MAPPED;
                result = (int)(end - lblk);
                goto out;
            }
        }
        *pblk = 0;
        *state = EXT_STATE_HOLE;
        result = (int)(bound - lblk);
    }
out:
    if (buffer) kfree(buffer);
    return result;
}

/* ===========================================
 * Lecture du mapping (blocs indirects ext2/3)
 * =========================================== */

static int ext4_indirect_path(ext2_fs_t* fs, uint32_t lblk, uint32_t offsets[4])
{
    uint32_t per = fs->block_size / 4;
    uint64_t value = lblk;
    if (value < 12) { offsets[0] = (uint32_t)value; return 1; }
    value -= 12;
    if (value < per) { offsets[0] = 12; offsets[1] = (uint32_t)value; return 2; }
    value -= per;
    if (value < (uint64_t)per * per) {
        offsets[0] = 13;
        offsets[1] = (uint32_t)(value / per);
        offsets[2] = (uint32_t)(value % per);
        return 3;
    }
    value -= (uint64_t)per * per;
    if (value < (uint64_t)per * per * per) {
        offsets[0] = 14;
        offsets[1] = (uint32_t)(value / ((uint64_t)per * per));
        offsets[2] = (uint32_t)((value / per) % per);
        offsets[3] = (uint32_t)(value % per);
        return 4;
    }
    return -EFBIG;
}

static int ext4_indirect_lookup(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t lblk,
                                uint32_t max, uint64_t* pblk, int* state)
{
    uint32_t offsets[4];
    int levels = ext4_indirect_path(fs, lblk, offsets);
    if (levels < 0) return levels;
    uint32_t* table = NULL;
    uint32_t entry = inode->i_block[offsets[0]];
    const uint32_t* run_table = inode->i_block;
    uint32_t run_index = offsets[0], run_limit = levels == 1 ? 12 : 0;
    for (int level = 1; level < levels && entry; level++) {
        if (!table) {
            table = kmalloc(fs->block_size);
            if (!table) return -ENOMEM;
        }
        if (ext2_read_block(fs, entry, table)) { kfree(table); return -EIO; }
        entry = table[offsets[level]];
        run_table = table;
        run_index = offsets[level];
        run_limit = fs->block_size / 4;
    }
    int length = 1;
    if (entry) {
        while ((uint32_t)length < max && run_index + length < run_limit &&
               run_table[run_index + length] == entry + (uint32_t)length) length++;
    }
    if (table) kfree(table);
    *pblk = entry;
    *state = entry ? EXT_STATE_MAPPED : EXT_STATE_HOLE;
    return length;
}

static int ext4_map_state(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                          uint32_t lblk, uint32_t max, uint64_t* pblk, int* state)
{
    if (!max) max = 1;
    if ((uint64_t)lblk + max > 0x100000000ull) max = (uint32_t)(0x100000000ull - lblk);
    if (ext4_inode_uses_extents(inode))
        return ext4_extent_lookup(fs, inode, inode_num, lblk, max, pblk, state);
    return ext4_indirect_lookup(fs, inode, lblk, max, pblk, state);
}

int ext4_map_blocks(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                    uint32_t lblk, uint32_t max, uint64_t* pblk)
{
    int state;
    int result = ext4_map_state(fs, inode, inode_num, lblk, max, pblk, &state);
    if (result > 0 && state != EXT_STATE_MAPPED) *pblk = 0;
    return result;
}

/* ===========================================
 * Lecture des donnees
 * =========================================== */

int ext4_read_inode_data(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                         uint64_t offset, uint32_t size, uint8_t* buffer)
{
    uint64_t file_size = ext4_inode_size(inode);
    if (offset >= file_size || !size) return 0;
    if (size > file_size - offset) size = (uint32_t)(file_size - offset);
    if (size > INT32_MAX) size = INT32_MAX;
    if (inode->i_flags & EXT4_INLINE_DATA_FL) return -EIO;
    uint8_t* scratch = NULL;
    uint32_t done = 0;
    int error = 0;
    while (done < size) {
        uint64_t position = offset + done;
        uint64_t lblk64 = position >> fs->log_block_size;
        if (lblk64 > UINT32_MAX) { error = -EFBIG; break; }
        uint32_t lblk = (uint32_t)lblk64;
        uint32_t inner = (uint32_t)(position & (fs->block_size - 1));
        uint32_t remaining = size - done;
        uint32_t span = (inner + remaining + fs->block_size - 1) >> fs->log_block_size;
        uint64_t pblk;
        int run = ext4_map_blocks(fs, inode, inode_num, lblk, span, &pblk);
        if (run <= 0) { error = run < 0 ? run : -EIO; break; }
        if (!pblk) {
            uint64_t bytes = ((uint64_t)run << fs->log_block_size) - inner;
            if (bytes > remaining) bytes = remaining;
            memset(buffer + done, 0, (size_t)bytes);
            done += (uint32_t)bytes;
            continue;
        }
        if (!inner && remaining >= fs->block_size) {
            uint32_t whole = remaining >> fs->log_block_size;
            if (whole > (uint32_t)run) whole = (uint32_t)run;
            if (ext4_read_blocks(fs, pblk, whole, buffer + done)) { error = -EIO; break; }
            done += whole << fs->log_block_size;
            continue;
        }
        if (!scratch) {
            scratch = kmalloc(fs->block_size);
            if (!scratch) { error = -ENOMEM; break; }
        }
        if (ext2_read_block(fs, pblk, scratch)) { error = -EIO; break; }
        uint32_t bytes = fs->block_size - inner;
        if (bytes > remaining) bytes = remaining;
        memcpy(buffer + done, scratch + inner, bytes);
        done += bytes;
    }
    if (scratch) kfree(scratch);
    return done ? (int)done : error;
}

/* ===========================================
 * Liste d'extents en memoire
 * =========================================== */

typedef struct {
    ext4_mapping_t* items;
    uint32_t count;
    uint32_t capacity;
    uint64_t* tree;         /* Blocs internes de l'arbre existant */
    uint32_t tree_count;
    uint32_t tree_capacity;
} ext4_extent_list_t;

static void ext4_list_free(ext4_extent_list_t* list)
{
    if (list->items) kfree(list->items);
    if (list->tree) kfree(list->tree);
    memset(list, 0, sizeof(*list));
}

static int ext4_list_reserve(ext4_extent_list_t* list, uint32_t needed)
{
    if (needed <= list->capacity) return 0;
    uint32_t capacity = list->capacity ? list->capacity : 8;
    while (capacity < needed) capacity *= 2;
    ext4_mapping_t* items = kmalloc(capacity * sizeof(*items));
    if (!items) return -ENOMEM;
    if (list->items) {
        memcpy(items, list->items, list->count * sizeof(*items));
        kfree(list->items);
    }
    list->items = items;
    list->capacity = capacity;
    return 0;
}

static int ext4_list_tree_add(ext4_extent_list_t* list, uint64_t block)
{
    if (list->tree_count == list->tree_capacity) {
        uint32_t capacity = list->tree_capacity ? list->tree_capacity * 2 : 4;
        uint64_t* tree = kmalloc(capacity * sizeof(*tree));
        if (!tree) return -ENOMEM;
        if (list->tree) {
            memcpy(tree, list->tree, list->tree_count * sizeof(*tree));
            kfree(list->tree);
        }
        list->tree = tree;
        list->tree_capacity = capacity;
    }
    list->tree[list->tree_count++] = block;
    return 0;
}

static int ext4_list_append(ext4_extent_list_t* list, uint32_t lblk, uint32_t len,
                            uint64_t pblk, uint8_t unwritten)
{
    if (list->count) {
        ext4_mapping_t* last = &list->items[list->count - 1];
        if ((uint64_t)last->lblk + last->len > lblk) return -EIO;
    }
    int error = ext4_list_reserve(list, list->count + 1);
    if (error) return error;
    ext4_mapping_t* item = &list->items[list->count++];
    item->lblk = lblk;
    item->len = len;
    item->pblk = pblk;
    item->unwritten = unwritten;
    return 0;
}

static int ext4_load_node(ext2_fs_t* fs, uint32_t seed, const uint8_t* node,
                          uint32_t max_entries, int depth, ext4_extent_list_t* list,
                          uint8_t* scratch_levels)
{
    const ext4_extent_header_t* header = (const ext4_extent_header_t*)node;
    if (!ext4_header_valid(fs, header, max_entries, depth)) return -EIO;
    if (depth == 0) {
        const ext4_extent_t* extent = (const ext4_extent_t*)(header + 1);
        for (uint32_t i = 0; i < header->eh_entries; i++) {
            uint8_t unwritten;
            uint32_t length = ext4_extent_len(&extent[i], &unwritten);
            if (!length) continue;
            int error = ext4_list_append(list, extent[i].ee_block, length,
                                         ext4_extent_pblk(&extent[i]), unwritten);
            if (error) return error;
        }
        return 0;
    }
    const ext4_extent_idx_t* index = (const ext4_extent_idx_t*)(header + 1);
    uint8_t* child = scratch_levels + (size_t)(depth - 1) * fs->block_size;
    for (uint32_t i = 0; i < header->eh_entries; i++) {
        uint64_t block = ext4_idx_pblk(&index[i]);
        int error = ext4_list_tree_add(list, block);
        if (!error) error = ext4_read_tree_block(fs, seed, block, depth - 1, child);
        if (!error) error = ext4_load_node(fs, seed, child, ext4_extent_per_block(fs),
                                           depth - 1, list, scratch_levels);
        if (error) return error;
    }
    return 0;
}

static int ext4_list_load(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                          ext4_extent_list_t* list)
{
    memset(list, 0, sizeof(*list));
    const ext4_extent_header_t* header = (const ext4_extent_header_t*)inode->i_block;
    if (!ext4_header_valid(fs, header, 4, -1)) return -EIO;
    uint8_t* scratch = NULL;
    if (header->eh_depth) {
        scratch = kmalloc((size_t)header->eh_depth * fs->block_size);
        if (!scratch) return -ENOMEM;
    }
    uint32_t seed = fs->metadata_csum ? ext4_inode_csum_seed(fs, inode_num, inode) : 0;
    int error = ext4_load_node(fs, seed, (const uint8_t*)inode->i_block, 4,
                               header->eh_depth, list, scratch);
    if (scratch) kfree(scratch);
    if (error) ext4_list_free(list);
    return error;
}

/* Insere un extent ecrit en fusionnant avec ses voisins contigus. */
static int ext4_list_insert(ext4_extent_list_t* list, uint32_t lblk, uint32_t len,
                            uint64_t pblk, uint8_t unwritten)
{
    uint32_t max = unwritten ? EXT4_EXT_UNWRITTEN_MAX : EXT4_EXT_INIT_MAX_LEN;
    uint32_t position = 0;
    while (position < list->count && list->items[position].lblk < lblk) position++;
    if (position > 0) {
        ext4_mapping_t* previous = &list->items[position - 1];
        if (previous->unwritten == unwritten && previous->lblk + previous->len == lblk &&
            previous->pblk + previous->len == pblk &&
            previous->len + len <= max) {
            previous->len += len;
            if (position < list->count) {
                ext4_mapping_t* next = &list->items[position];
                if (next->unwritten == unwritten && previous->lblk + previous->len == next->lblk &&
                    previous->pblk + previous->len == next->pblk &&
                    previous->len + next->len <= max) {
                    previous->len += next->len;
                    memmove(next, next + 1,
                            (list->count - position - 1) * sizeof(*next));
                    list->count--;
                }
            }
            return 0;
        }
    }
    if (position < list->count) {
        ext4_mapping_t* next = &list->items[position];
        if (next->unwritten == unwritten && lblk + len == next->lblk && pblk + len == next->pblk &&
            next->len + len <= max) {
            next->lblk = lblk;
            next->pblk = pblk;
            next->len += len;
            return 0;
        }
    }
    int error = ext4_list_reserve(list, list->count + 1);
    if (error) return error;
    memmove(&list->items[position + 1], &list->items[position],
            (list->count - position) * sizeof(ext4_mapping_t));
    list->items[position].lblk = lblk;
    list->items[position].len = len;
    list->items[position].pblk = pblk;
    list->items[position].unwritten = unwritten;
    list->count++;
    return 0;
}

/* Decoupe l'element index pour isoler [lblk, lblk + len) et le marquer ecrit. */
static int ext4_list_mark_written(ext4_extent_list_t* list, uint32_t index,
                                  uint32_t lblk, uint32_t len)
{
    ext4_mapping_t item = list->items[index];
    uint32_t start = lblk > item.lblk ? lblk : item.lblk;
    uint64_t end = (uint64_t)lblk + len;
    uint64_t item_end = (uint64_t)item.lblk + item.len;
    if (end > item_end) end = item_end;
    ext4_mapping_t parts[3];
    uint32_t parts_count = 0;
    if (start > item.lblk) {
        parts[parts_count++] = (ext4_mapping_t){item.lblk, start - item.lblk, item.pblk, 1};
    }
    parts[parts_count++] = (ext4_mapping_t){start, (uint32_t)(end - start),
                                            item.pblk + (start - item.lblk), 0};
    if (end < item_end) {
        parts[parts_count++] = (ext4_mapping_t){(uint32_t)end, (uint32_t)(item_end - end),
                                                item.pblk + (end - item.lblk), 1};
    }
    int error = ext4_list_reserve(list, list->count + parts_count - 1);
    if (error) return error;
    memmove(&list->items[index + parts_count], &list->items[index + 1],
            (list->count - index - 1) * sizeof(ext4_mapping_t));
    for (uint32_t i = 0; i < parts_count; i++) list->items[index + i] = parts[i];
    list->count += parts_count - 1;
    return 0;
}

/* Fusion des voisins apres conversion (garde l'arbre compact). */
static void ext4_list_compact(ext4_extent_list_t* list)
{
    uint32_t out = 0;
    for (uint32_t i = 0; i < list->count; i++) {
        if (out) {
            ext4_mapping_t* previous = &list->items[out - 1];
            ext4_mapping_t* current = &list->items[i];
            uint32_t limit = current->unwritten ? EXT4_EXT_UNWRITTEN_MAX : EXT4_EXT_INIT_MAX_LEN;
            if (previous->unwritten == current->unwritten &&
                previous->lblk + previous->len == current->lblk &&
                previous->pblk + previous->len == current->pblk &&
                previous->len + current->len <= limit) {
                previous->len += current->len;
                continue;
            }
        }
        list->items[out++] = list->items[i];
    }
    list->count = out;
}

/* ===========================================
 * Reconstruction de l'arbre
 * =========================================== */

static void ext4_tree_block_finish(ext2_fs_t* fs, uint32_t seed, uint8_t* block)
{
    if (!fs->metadata_csum) return;
    ext4_extent_header_t* header = (ext4_extent_header_t*)block;
    uint32_t size = sizeof(*header) + (uint32_t)header->eh_max * sizeof(ext4_extent_t);
    if (size + 4 > fs->block_size) return;
    uint32_t crc = ext4_extent_block_csum(fs, seed, block);
    memcpy(block + size, &crc, 4);
}

static void ext4_put_extent(ext4_extent_t* extent, const ext4_mapping_t* item)
{
    extent->ee_block = item->lblk;
    extent->ee_len = (uint16_t)(item->unwritten ? item->len + EXT4_EXT_INIT_MAX_LEN
                                                : item->len);
    extent->ee_start_lo = (uint32_t)item->pblk;
    extent->ee_start_hi = (uint16_t)(item->pblk >> 32);
}

static int ext4_list_store(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                           ext4_extent_list_t* list, uint64_t goal)
{
    uint32_t per_block = ext4_extent_per_block(fs);
    uint32_t n = list->count;
    /* Nombre de blocs internes necessaires par niveau. */
    uint32_t level_counts[EXT4_EXT_MAX_DEPTH + 1];
    uint32_t levels = 0, total = 0, entries = n;
    while (entries > 4) {
        if (levels == EXT4_EXT_MAX_DEPTH) return -EFBIG;
        uint32_t blocks = (entries + per_block - 1) / per_block;
        level_counts[levels++] = blocks;
        total += blocks;
        entries = blocks;
    }
    /* Blocs internes : reutiliser l'ancien arbre, completer ou liberer. */
    uint64_t* blocks = NULL;
    if (total) {
        blocks = kmalloc(total * sizeof(*blocks));
        if (!blocks) return -ENOMEM;
    }
    uint32_t reused = list->tree_count < total ? list->tree_count : total;
    for (uint32_t i = 0; i < reused; i++) blocks[i] = list->tree[i];
    uint32_t have = reused;
    int error = 0;
    while (have < total) {
        uint64_t first;
        uint32_t count;
        error = ext4_alloc_blocks(fs, goal, total - have, &first, &count);
        if (error) break;
        for (uint32_t i = 0; i < count; i++) blocks[have + i] = first + i;
        ext4_inode_add_blocks(fs, inode, count);
        have += count;
        goal = first + count;
    }
    if (error) {
        for (uint32_t i = reused; i < have; i++) {
            ext4_free_blocks(fs, blocks[i], 1);
            ext4_inode_add_blocks(fs, inode, -1);
        }
        if (blocks) kfree(blocks);
        return error;
    }
    uint32_t seed = fs->metadata_csum ? ext4_inode_csum_seed(fs, inode_num, inode) : 0;
    uint8_t* buffer = total ? kmalloc(fs->block_size) : NULL;
    if (total && !buffer) { kfree(blocks); return -ENOMEM; }
    /* Premier lblk couvert par chaque noeud du niveau courant. */
    uint32_t* starts = NULL;
    uint32_t level_items = n;
    uint32_t block_base = 0;
    for (uint32_t level = 0; level < levels && !error; level++) {
        uint32_t count = level_counts[level];
        uint32_t* next_starts = kmalloc(count * sizeof(uint32_t));
        if (!next_starts) { error = -ENOMEM; break; }
        for (uint32_t b = 0; b < count; b++) {
            uint32_t first_item = b * per_block;
            uint32_t items = level_items - first_item;
            if (items > per_block) items = per_block;
            memset(buffer, 0, fs->block_size);
            ext4_extent_header_t* header = (ext4_extent_header_t*)buffer;
            header->eh_magic = EXT4_EXT_MAGIC;
            header->eh_entries = (uint16_t)items;
            header->eh_max = (uint16_t)per_block;
            header->eh_depth = (uint16_t)level;
            if (level == 0) {
                ext4_extent_t* extent = (ext4_extent_t*)(header + 1);
                for (uint32_t i = 0; i < items; i++)
                    ext4_put_extent(&extent[i], &list->items[first_item + i]);
                next_starts[b] = list->items[first_item].lblk;
            } else {
                ext4_extent_idx_t* index = (ext4_extent_idx_t*)(header + 1);
                uint32_t child_base = block_base - level_counts[level - 1];
                for (uint32_t i = 0; i < items; i++) {
                    uint64_t child = blocks[child_base + first_item + i];
                    index[i].ei_block = starts[first_item + i];
                    index[i].ei_leaf_lo = (uint32_t)child;
                    index[i].ei_leaf_hi = (uint16_t)(child >> 32);
                }
                next_starts[b] = starts[first_item];
            }
            ext4_tree_block_finish(fs, seed, buffer);
            error = ext4_write_meta_block(fs, blocks[block_base + b], buffer);
            if (error) break;
        }
        if (starts) kfree(starts);
        starts = next_starts;
        level_items = count;
        block_base += count;
    }
    if (!error) {
        /* Racine dans l'inode. */
        memset(inode->i_block, 0, sizeof(inode->i_block));
        ext4_extent_header_t* root = (ext4_extent_header_t*)inode->i_block;
        root->eh_magic = EXT4_EXT_MAGIC;
        root->eh_max = 4;
        root->eh_depth = (uint16_t)levels;
        if (!levels) {
            ext4_extent_t* extent = (ext4_extent_t*)(root + 1);
            for (uint32_t i = 0; i < n; i++) ext4_put_extent(&extent[i], &list->items[i]);
            root->eh_entries = (uint16_t)n;
        } else {
            ext4_extent_idx_t* index = (ext4_extent_idx_t*)(root + 1);
            uint32_t child_base = block_base - level_counts[levels - 1];
            for (uint32_t i = 0; i < level_items; i++) {
                uint64_t child = blocks[child_base + i];
                index[i].ei_block = starts[i];
                index[i].ei_leaf_lo = (uint32_t)child;
                index[i].ei_leaf_hi = (uint16_t)(child >> 32);
            }
            root->eh_entries = (uint16_t)level_items;
        }
        inode->i_flags |= EXT4_EXTENTS_FL;
        /* Liberer les anciens blocs internes devenus inutiles. */
        for (uint32_t i = reused; i < list->tree_count; i++) {
            int released = ext4_free_blocks(fs, list->tree[i], 1);
            if (!released) ext4_inode_add_blocks(fs, inode, -1);
            else if (!error) error = released;
        }
        list->tree_count = reused;
    }
    if (starts) kfree(starts);
    if (buffer) kfree(buffer);
    if (blocks) kfree(blocks);
    return error;
}

/* ===========================================
 * Allocation (blocs indirects historiques)
 * =========================================== */

static int ext4_indirect_alloc_one(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t lblk,
                                   uint64_t* goal)
{
    uint32_t offsets[4];
    int levels = ext4_indirect_path(fs, lblk, offsets);
    if (levels < 0) return levels;
    uint32_t* table = kmalloc(fs->block_size);
    if (!table) return -ENOMEM;
    uint32_t* slot = &inode->i_block[offsets[0]];
    uint64_t holder = 0;  /* Bloc contenant *slot (0 = inode) */
    int error = 0;
    for (int level = 0; level < levels && !error; level++) {
        if (!*slot) {
            uint64_t block;
            uint32_t count;
            error = ext4_alloc_blocks(fs, *goal, 1, &block, &count);
            if (error) break;
            if (block > UINT32_MAX) { ext4_free_blocks(fs, block, 1); error = -EFBIG; break; }
            *goal = block + 1;
            ext4_inode_add_blocks(fs, inode, 1);
            if (level + 1 < levels) {
                uint8_t* zero = kmalloc(fs->block_size);
                if (!zero) { error = -ENOMEM; break; }
                memset(zero, 0, fs->block_size);
                error = ext4_write_meta_block(fs, block, zero);
                kfree(zero);
                if (error) break;
            }
            *slot = (uint32_t)block;
            if (holder) {
                error = ext4_write_meta_block(fs, holder, table);
                if (error) break;
            }
        }
        if (level + 1 < levels) {
            holder = *slot;
            if (ext2_read_block(fs, holder, table)) { error = -EIO; break; }
            slot = &table[offsets[level + 1]];
        }
    }
    kfree(table);
    return error;
}

static int ext4_indirect_free_tree(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t* slot,
                                   int depth, uint64_t first, uint64_t keep,
                                   uint8_t* scratch)
{
    if (!*slot) return 0;
    uint32_t per = fs->block_size / 4;
    if (!depth) {
        if (first < keep) return 0;
        int error = ext4_free_blocks(fs, *slot, 1);
        if (error) return error;
        ext4_inode_add_blocks(fs, inode, -1);
        *slot = 0;
        return 0;
    }
    uint32_t* table = (uint32_t*)(scratch + (size_t)(depth - 1) * fs->block_size);
    if (ext2_read_block(fs, *slot, table)) return -EIO;
    uint64_t span = 1;
    for (int i = 1; i < depth; i++) span *= per;
    int error = 0, changed = 0, occupied = 0;
    for (uint32_t i = 0; i < per; i++) {
        if (!table[i]) continue;
        if (first + (uint64_t)(i + 1) * span <= keep) { occupied = 1; continue; }
        uint32_t before = table[i];
        error = ext4_indirect_free_tree(fs, inode, &table[i], depth - 1,
                                        first + (uint64_t)i * span, keep, scratch);
        if (before != table[i]) changed = 1;
        if (table[i]) occupied = 1;
        if (error) break;
    }
    if (error || occupied) {
        if (changed) {
            int written = ext4_write_meta_block(fs, *slot, table);
            if (!error) error = written;
        }
        return error;
    }
    error = ext4_free_blocks(fs, *slot, 1);
    if (!error) {
        ext4_inode_add_blocks(fs, inode, -1);
        *slot = 0;
    }
    return error;
}

static int ext4_indirect_truncate(ext2_fs_t* fs, ext2_inode_t* inode, uint64_t keep)
{
    uint8_t* scratch = kmalloc(3 * (size_t)fs->block_size);
    if (!scratch) return -ENOMEM;
    int error = 0;
    for (uint32_t i = 0; i < 12 && !error; i++)
        error = ext4_indirect_free_tree(fs, inode, &inode->i_block[i], 0, i, keep, scratch);
    uint64_t first = 12, span = fs->block_size / 4;
    for (int depth = 1; depth <= 3 && !error; depth++) {
        error = ext4_indirect_free_tree(fs, inode, &inode->i_block[11 + depth], depth,
                                        first, keep, scratch);
        first += span;
        span *= fs->block_size / 4;
    }
    kfree(scratch);
    return error;
}

/* ===========================================
 * API d'allocation / troncature
 * =========================================== */

int ext4_allocate_range(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                        uint32_t lblk, uint32_t count, uint64_t goal)
{
    return ext4_allocate_range_ex(fs, inode, inode_num, lblk, count, goal, 0);
}

/* unwritten : reservation (fallocate) en extents "unwritten", lus comme des
 * zeros ; les extents deja presents dans la plage sont laisses tels quels. */
int ext4_allocate_range_ex(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                           uint32_t lblk, uint32_t count, uint64_t goal, int unwritten)
{
    if (!count) return 0;
    if ((uint64_t)lblk + count > 0x100000000ull) return -EFBIG;
    if (!goal) goal = ext4_inode_goal(fs, inode_num);
    if (!ext4_inode_uses_extents(inode)) {
        if (unwritten) return -EOPNOTSUPP;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t pblk;
            int state;
            int mapped = ext4_map_state(fs, inode, inode_num, lblk + i, 1, &pblk, &state);
            if (mapped < 0) return mapped;
            if (state == EXT_STATE_MAPPED) { goal = pblk + 1; continue; }
            int error = ext4_indirect_alloc_one(fs, inode, lblk + i, &goal);
            if (error) return error;
        }
        return 0;
    }
    ext4_extent_list_t list;
    int error = ext4_list_load(fs, inode, inode_num, &list);
    if (error) return error;
    uint64_t end = (uint64_t)lblk + count;
    /* Convertir les extents "unwritten" recouverts par l'ecriture. */
    for (uint32_t i = 0; i < list.count && !error && !unwritten; i++) {
        ext4_mapping_t* item = &list.items[i];
        if (!item->unwritten) continue;
        if ((uint64_t)item->lblk >= end || (uint64_t)item->lblk + item->len <= lblk) continue;
        error = ext4_list_mark_written(&list, i, lblk, count);
    }
    if (!error) ext4_list_compact(&list);
    /* Trous a allouer dans [lblk, end). */
    uint64_t* new_starts = NULL;
    uint32_t* new_counts = NULL;
    uint32_t new_runs = 0, new_capacity = 0;
    uint64_t cursor = lblk;
    while (!error && cursor < end) {
        uint64_t hole_end = end;
        int inside = 0;
        uint64_t local_goal = goal;
        for (uint32_t i = 0; i < list.count; i++) {
            ext4_mapping_t* item = &list.items[i];
            uint64_t item_end = (uint64_t)item->lblk + item->len;
            if (item_end <= cursor) {
                local_goal = item->pblk + (cursor - item->lblk);
                continue;
            }
            if (item->lblk <= cursor) { inside = 1; cursor = item_end; break; }
            if (item->lblk < hole_end) hole_end = item->lblk;
            break;
        }
        if (inside) continue;
        if (cursor >= end) break;
        uint32_t wanted = (uint32_t)(hole_end - cursor);
        uint32_t cap = unwritten ? EXT4_EXT_UNWRITTEN_MAX : EXT4_EXT_INIT_MAX_LEN;
        if (wanted > cap) wanted = cap;
        uint64_t first;
        uint32_t got;
        error = ext4_alloc_blocks(fs, local_goal, wanted, &first, &got);
        if (error) break;
        if (new_runs == new_capacity) {
            uint32_t capacity = new_capacity ? new_capacity * 2 : 8;
            uint64_t* starts = kmalloc(capacity * sizeof(*starts));
            uint32_t* counts = kmalloc(capacity * sizeof(*counts));
            if (!starts || !counts) {
                if (starts) kfree(starts);
                if (counts) kfree(counts);
                ext4_free_blocks(fs, first, got);
                error = -ENOMEM;
                break;
            }
            if (new_starts) {
                memcpy(starts, new_starts, new_runs * sizeof(*starts));
                memcpy(counts, new_counts, new_runs * sizeof(*counts));
                kfree(new_starts);
                kfree(new_counts);
            }
            new_starts = starts;
            new_counts = counts;
            new_capacity = capacity;
        }
        new_starts[new_runs] = first;
        new_counts[new_runs] = got;
        new_runs++;
        error = ext4_list_insert(&list, (uint32_t)cursor, got, first, (uint8_t)unwritten);
        if (error) break;
        ext4_inode_add_blocks(fs, inode, got);
        cursor += got;
        goal = first + got;
    }
    if (!error) error = ext4_list_store(fs, inode, inode_num, &list, goal);
    if (error) {
        /* Rendre les blocs alloues mais jamais publies dans l'arbre. */
        for (uint32_t i = 0; i < new_runs; i++) {
            ext4_free_blocks(fs, new_starts[i], new_counts[i]);
            ext4_inode_add_blocks(fs, inode, -(int64_t)new_counts[i]);
        }
    }
    if (new_starts) kfree(new_starts);
    if (new_counts) kfree(new_counts);
    ext4_list_free(&list);
    return error;
}

int ext4_truncate_blocks(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                         uint64_t keep_blocks)
{
    if (!ext4_inode_uses_extents(inode)) return ext4_indirect_truncate(fs, inode, keep_blocks);
    ext4_extent_list_t list;
    int error = ext4_list_load(fs, inode, inode_num, &list);
    if (error) return error;
    uint32_t out = 0, i = 0;
    for (; i < list.count && !error; i++) {
        ext4_mapping_t item = list.items[i];
        if (item.lblk >= keep_blocks) {
            error = ext4_free_blocks(fs, item.pblk, item.len);
            if (!error) ext4_inode_add_blocks(fs, inode, -(int64_t)item.len);
            else list.items[out++] = item;
            continue;
        }
        if ((uint64_t)item.lblk + item.len > keep_blocks) {
            uint32_t kept = (uint32_t)(keep_blocks - item.lblk);
            error = ext4_free_blocks(fs, item.pblk + kept, item.len - kept);
            if (!error) {
                ext4_inode_add_blocks(fs, inode, -(int64_t)(item.len - kept));
                item.len = kept;
            }
        }
        list.items[out++] = item;
    }
    /* Conserver dans la liste les extents non liberes en cas d'erreur. */
    for (; i < list.count; i++) list.items[out++] = list.items[i];
    list.count = out;
    int stored = ext4_list_store(fs, inode, inode_num, &list, ext4_inode_goal(fs, inode_num));
    if (!error) error = stored;
    ext4_list_free(&list);
    return error;
}
