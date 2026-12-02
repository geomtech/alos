/* src/fs/ext4_journal.c - Journal JBD2 interne (ext3/ext4)
 *
 * Montage : si le journal n'est pas vide (s_start != 0), il est rejoue en
 * trois passes comme jbd2/e2fsck (scan, revoke, replay), y compris les
 * formats 64 bits et les sommes de controle v2/v3.
 *
 * Fonctionnement : une transaction courante regroupe les blocs de
 * metadonnees modifies (bitmaps, descripteurs, superblock, tables
 * d'inodes, repertoires, arbres d'extents). Ces blocs restent epingles dans
 * le cache tant que la transaction n'est pas validee. Le commit suit le
 * mode "ordered" d'ext4 :
 *   1. ecriture des donnees sales (non epinglees) a leur place ;
 *   2. ecriture du superblock du journal, des descripteurs et des copies
 *      des metadonnees dans le journal, puis vidage du cache disque ;
 *   3. ecriture du bloc de commit, puis vidage du cache disque ;
 *   4. checkpoint : metadonnees ecrites a leur place, vidage, journal vide.
 * Un crash avant (3) laisse l'ancien etat ; apres (3), le rejeu au montage
 * (ALOS, Linux ou e2fsck) applique la transaction entiere.
 *
 * Le checkpoint suit immediatement chaque commit : le journal ne contient
 * donc jamais plus d'une transaction, ce qui rend inutiles les
 * enregistrements de revocation en ecriture (ils sont geres en lecture).
 */
#include "ext2.h"
#include "block_cache.h"
#include "../drivers/ata.h"
#include "../include/errno.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../kernel/timer.h"
#include "../mm/kheap.h"
#include "../arch/x86_64/smp.h"

#define JBD2_MAGIC              0xC03B3998u
#define JBD2_DESCRIPTOR_BLOCK   1
#define JBD2_COMMIT_BLOCK       2
#define JBD2_SUPERBLOCK_V1      3
#define JBD2_SUPERBLOCK_V2      4
#define JBD2_REVOKE_BLOCK       5

#define JBD2_FEATURE_COMPAT_CHECKSUM        0x00000001
#define JBD2_FEATURE_INCOMPAT_REVOKE        0x00000001
#define JBD2_FEATURE_INCOMPAT_64BIT         0x00000002
#define JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT  0x00000004
#define JBD2_FEATURE_INCOMPAT_CSUM_V2       0x00000008
#define JBD2_FEATURE_INCOMPAT_CSUM_V3       0x00000010
#define JBD2_FEATURE_INCOMPAT_FAST_COMMIT   0x00000020
#define JBD2_KNOWN_INCOMPAT (JBD2_FEATURE_INCOMPAT_REVOKE | JBD2_FEATURE_INCOMPAT_64BIT | \
    JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT | JBD2_FEATURE_INCOMPAT_CSUM_V2 | \
    JBD2_FEATURE_INCOMPAT_CSUM_V3)

#define JBD2_FLAG_ESCAPE        1
#define JBD2_FLAG_SAME_UUID     2
#define JBD2_FLAG_DELETED       4
#define JBD2_FLAG_LAST_TAG      8

#define JBD2_CRC32C_CHKSUM      4

/* Superblock JBD2 (champs big-endian). */
#define JSB_BLOCKSIZE       0x0C
#define JSB_MAXLEN          0x10
#define JSB_FIRST           0x14
#define JSB_SEQUENCE        0x18
#define JSB_START           0x1C
#define JSB_ERRNO           0x20
#define JSB_COMPAT          0x24
#define JSB_INCOMPAT        0x28
#define JSB_RO_COMPAT       0x2C
#define JSB_UUID            0x30
#define JSB_CHECKSUM_TYPE   0x50
#define JSB_NUM_FC_BLKS     0x54
#define JSB_CHECKSUM        0xFC
#define JSB_SIZE            1024

/* Bloc de commit */
#define JCOMMIT_CHKSUM_TYPE 0x0C
#define JCOMMIT_CHKSUM_SIZE 0x0D
#define JCOMMIT_CHKSUM      0x10
#define JCOMMIT_SEC         0x30
#define JCOMMIT_NSEC        0x38

#define EXT4_COMMIT_INTERVAL_MS 5000u

typedef struct ext4_revoke {
    uint64_t block;
    uint32_t sequence;
} ext4_revoke_t;

typedef struct ext4_journal {
    uint32_t* map;              /* bloc logique du journal -> bloc physique */
    uint32_t length;            /* blocs du journal (s_maxlen) */
    uint32_t first;             /* premier bloc de log (s_first) */
    uint32_t sequence;          /* prochaine transaction */
    uint32_t incompat;
    int csum_v2;
    int csum_v3;
    int is_64bit;
    uint32_t seed;              /* crc32c(uuid du journal) */
    uint8_t* jsb;               /* copie du superblock (1 bloc) */
    uint64_t* tx;               /* blocs de la transaction courante */
    uint32_t tx_count;
    uint32_t tx_capacity;
    uint32_t tx_soft;
    uint32_t tx_hard;
    uint64_t tx_started;
    int active;
    int no_checkpoint;          /* Test de rejeu : commit sans checkpoint */
    int needs_checkpoint;       /* Transaction validee encore dans le log */
} ext4_journal_t;

/* ===========================================
 * Big-endian
 * =========================================== */

static uint32_t be32_get(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t be16_get(const uint8_t* p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void be32_put(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void be16_put(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void be64_put(uint8_t* p, uint64_t v)
{
    be32_put(p, (uint32_t)(v >> 32));
    be32_put(p + 4, (uint32_t)v);
}

/* ===========================================
 * Acces aux blocs du journal
 * =========================================== */

static int jread(ext2_fs_t* fs, ext4_journal_t* j, uint32_t lblk, uint8_t* buffer)
{
    if (lblk >= j->length) return -EIO;
    return ext2_read_block(fs, j->map[lblk], buffer);
}

static int jwrite(ext2_fs_t* fs, ext4_journal_t* j, uint32_t lblk, const uint8_t* buffer)
{
    if (lblk >= j->length) return -EIO;
    return block_cache_write_through(fs, j->map[lblk], buffer) ? -EIO : 0;
}

static uint32_t jnext(ext4_journal_t* j, uint32_t lblk)
{
    lblk++;
    return lblk >= j->length ? j->first : lblk;
}

static uint32_t jsb_csum(const uint8_t* jsb)
{
    uint8_t copy[JSB_SIZE];
    memcpy(copy, jsb, JSB_SIZE);
    memset(copy + JSB_CHECKSUM, 0, 4);
    return ext4_crc32c(~0u, copy, JSB_SIZE);
}

static int jsb_write(ext2_fs_t* fs, ext4_journal_t* j)
{
    if (j->csum_v2 || j->csum_v3) be32_put(j->jsb + JSB_CHECKSUM, jsb_csum(j->jsb));
    return jwrite(fs, j, 0, j->jsb);
}

static uint32_t jtag_bytes(ext4_journal_t* j)
{
    if (j->csum_v3) return 16;
    uint32_t size = 12;
    if (j->csum_v2) size += 2;
    return j->is_64bit ? size : size - 4;
}

static uint32_t jblock_tail_bytes(ext4_journal_t* j)
{
    return (j->csum_v2 || j->csum_v3) ? 4 : 0;
}

static uint32_t jblock_csum(ext4_journal_t* j, const uint8_t* block, uint32_t size)
{
    return ext4_crc32c(j->seed, block, size);
}

/* ===========================================
 * Rejeu
 * =========================================== */

typedef struct {
    ext4_revoke_t* items;
    uint32_t count;
    uint32_t capacity;
} ext4_revoke_table_t;

static int revoke_add(ext4_revoke_table_t* table, uint64_t block, uint32_t sequence)
{
    for (uint32_t i = 0; i < table->count; i++) {
        if (table->items[i].block == block) {
            if ((int32_t)(sequence - table->items[i].sequence) > 0)
                table->items[i].sequence = sequence;
            return 0;
        }
    }
    if (table->count == table->capacity) {
        uint32_t capacity = table->capacity ? table->capacity * 2 : 64;
        ext4_revoke_t* items = kmalloc(capacity * sizeof(*items));
        if (!items) return -ENOMEM;
        if (table->items) {
            memcpy(items, table->items, table->count * sizeof(*items));
            kfree(table->items);
        }
        table->items = items;
        table->capacity = capacity;
    }
    table->items[table->count].block = block;
    table->items[table->count].sequence = sequence;
    table->count++;
    return 0;
}

static int revoked(ext4_revoke_table_t* table, uint64_t block, uint32_t sequence)
{
    for (uint32_t i = 0; i < table->count; i++)
        if (table->items[i].block == block &&
            (int32_t)(table->items[i].sequence - sequence) >= 0) return 1;
    return 0;
}

enum { PASS_SCAN, PASS_REVOKE, PASS_REPLAY };

static int ext4_journal_pass(ext2_fs_t* fs, ext4_journal_t* j, int pass,
                             uint32_t start, uint32_t first_sequence,
                             uint32_t* end_sequence, ext4_revoke_table_t* revokes,
                             uint32_t* replayed)
{
    uint8_t* block = kmalloc(fs->block_size);
    uint8_t* data = kmalloc(fs->block_size);
    if (!block || !data) {
        if (block) kfree(block);
        if (data) kfree(data);
        return -ENOMEM;
    }
    uint32_t position = start, sequence = first_sequence;
    uint32_t tag_size = jtag_bytes(j);
    uint32_t steps = 0;
    int error = 0;
    while (steps++ < 2 * j->length) {
        if (pass != PASS_SCAN && sequence == *end_sequence) break;
        if (jread(fs, j, position, block)) { error = -EIO; break; }
        if (be32_get(block) != JBD2_MAGIC || be32_get(block + 8) != sequence) break;
        uint32_t type = be32_get(block + 4);
        if (type == JBD2_DESCRIPTOR_BLOCK) {
            uint32_t usable = fs->block_size - jblock_tail_bytes(j);
            if (pass == PASS_SCAN && (j->csum_v2 || j->csum_v3)) {
                uint32_t stored = be32_get(block + usable);
                uint8_t saved[4];
                memcpy(saved, block + usable, 4);
                memset(block + usable, 0, 4);
                uint32_t crc = jblock_csum(j, block, fs->block_size);
                memcpy(block + usable, saved, 4);
                if (crc != stored) {
                    KLOG_WARN("JBD2", "Descriptor checksum mismatch, stopping scan");
                    break;
                }
            }
            uint32_t offset = 12;
            position = jnext(j, position);
            while (offset + tag_size <= usable) {
                const uint8_t* tag = block + offset;
                uint64_t target = be32_get(tag);
                uint32_t flags = j->csum_v3 ? be32_get(tag + 4) : be16_get(tag + 6);
                if (j->is_64bit) target |= (uint64_t)be32_get(tag + 8) << 32;
                if (pass == PASS_REPLAY && !revoked(revokes, target, sequence)) {
                    if (jread(fs, j, position, data)) { error = -EIO; break; }
                    if (j->csum_v3 || j->csum_v2) {
                        uint32_t be_sequence;
                        be32_put((uint8_t*)&be_sequence, sequence);
                        uint32_t crc = ext4_crc32c(j->seed, &be_sequence, 4);
                        crc = ext4_crc32c(crc, data, fs->block_size);
                        uint32_t stored = j->csum_v3 ? be32_get(tag + 12) : be16_get(tag + 4);
                        if (!j->csum_v3) crc &= 0xFFFF;
                        if (crc != stored)
                            KLOG_WARN_DEC("JBD2", "Journal block checksum mismatch, target ",
                                          (uint32_t)target);
                    }
                    if (flags & JBD2_FLAG_ESCAPE) be32_put(data, JBD2_MAGIC);
                    if (target >= fs->blocks_count || target > UINT32_MAX) {
                        KLOG_ERROR("JBD2", "Journal targets a block outside the volume");
                        error = -EIO;
                        break;
                    }
                    if (block_cache_write(fs, (uint32_t)target, data)) { error = -EIO; break; }
                    (*replayed)++;
                }
                position = jnext(j, position);
                offset += tag_size;
                if (!(flags & JBD2_FLAG_SAME_UUID)) offset += 16;
                if (flags & JBD2_FLAG_LAST_TAG) break;
            }
            if (error) break;
            continue;
        }
        if (type == JBD2_COMMIT_BLOCK) {
            if (pass == PASS_SCAN && (j->csum_v2 || j->csum_v3)) {
                uint32_t stored = be32_get(block + JCOMMIT_CHKSUM);
                memset(block + JCOMMIT_CHKSUM, 0, 4);
                if (jblock_csum(j, block, fs->block_size) != stored) {
                    KLOG_WARN("JBD2", "Commit block checksum mismatch, stopping scan");
                    break;
                }
            }
            sequence++;
            position = jnext(j, position);
            continue;
        }
        if (type == JBD2_REVOKE_BLOCK) {
            if (pass == PASS_REVOKE) {
                uint32_t used = be32_get(block + 12);
                uint32_t record = j->is_64bit ? 8 : 4;
                if (used > fs->block_size) used = fs->block_size;
                for (uint32_t offset = 16; offset + record <= used; offset += record) {
                    uint64_t target = j->is_64bit
                        ? ((uint64_t)be32_get(block + offset) << 32) | be32_get(block + offset + 4)
                        : be32_get(block + offset);
                    if (revoke_add(revokes, target, sequence)) { error = -ENOMEM; break; }
                }
            }
            position = jnext(j, position);
            if (error) break;
            continue;
        }
        break;
    }
    if (pass == PASS_SCAN) *end_sequence = sequence;
    kfree(block);
    kfree(data);
    return error;
}

static int ext4_journal_recover(ext2_fs_t* fs, ext4_journal_t* j)
{
    uint32_t start = be32_get(j->jsb + JSB_START);
    uint32_t first_sequence = be32_get(j->jsb + JSB_SEQUENCE);
    uint32_t end_sequence = first_sequence, replayed = 0;
    ext4_revoke_table_t revokes = {0};
    KLOG_INFO("JBD2", "Journal needs recovery, replaying");
    int error = ext4_journal_pass(fs, j, PASS_SCAN, start, first_sequence,
                                  &end_sequence, &revokes, &replayed);
    if (!error) error = ext4_journal_pass(fs, j, PASS_REVOKE, start, first_sequence,
                                          &end_sequence, &revokes, &replayed);
    if (!error) error = ext4_journal_pass(fs, j, PASS_REPLAY, start, first_sequence,
                                          &end_sequence, &revokes, &replayed);
    if (revokes.items) kfree(revokes.items);
    if (error) return error;
    /* Les blocs rejoues doivent etre durables avant de vider le journal. */
    if (block_cache_flush_all(fs) || ata_flush()) return -EIO;
    be32_put(j->jsb + JSB_START, 0);
    be32_put(j->jsb + JSB_SEQUENCE, end_sequence);
    if (jsb_write(fs, j) || ata_flush()) return -EIO;
    j->sequence = end_sequence;
    KLOG_INFO_DEC("JBD2", "Committed transactions replayed: ", end_sequence - first_sequence);
    KLOG_INFO_DEC("JBD2", "Journal blocks replayed: ", replayed);
    return 1;
}

/* ===========================================
 * Chargement
 * =========================================== */

int ext4_journal_active(ext2_fs_t* fs)
{
    return fs->journal && fs->journal->active;
}

void ext4_journal_test_mode(ext2_fs_t* fs)
{
    if (fs->journal && fs->journal->active) {
        fs->journal->no_checkpoint = 1;
        KLOG_WARN("JBD2", "Replay test mode: commits leave the journal full");
    }
}

void ext4_journal_deactivate(ext2_fs_t* fs)
{
    if (fs->journal) fs->journal->active = 0;
}

void ext4_journal_destroy(ext2_fs_t* fs)
{
    ext4_journal_t* j = fs->journal;
    if (!j) return;
    if (j->map) kfree(j->map);
    if (j->jsb) kfree(j->jsb);
    if (j->tx) kfree(j->tx);
    kfree(j);
    fs->journal = NULL;
}

/* Retourne 1 si un rejeu a modifie le volume, 0 sinon, <0 en cas d'erreur. */
int ext4_journal_load(ext2_fs_t* fs)
{
    ext2_superblock_t* sb = &fs->superblock;
    if (!(sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL)) return 0;
    if ((sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_JOURNAL_DEV) ||
        !sb->s_journal_inum || sb->s_journal_dev) {
        KLOG_WARN("JBD2", "External journal unsupported, mounting read-only");
        fs->read_only = 1;
        return 0;
    }
    ext4_journal_t* j = kmalloc(sizeof(*j));
    if (!j) return -ENOMEM;
    memset(j, 0, sizeof(*j));
    fs->journal = j;
    ext2_inode_t inode;
    int error = ext2_read_inode(fs, sb->s_journal_inum, &inode);
    if (error) return error;
    uint64_t blocks = ext4_inode_size(&inode) >> fs->log_block_size;
    if (blocks < 1024 || blocks > 0x10000000u) {
        KLOG_ERROR("JBD2", "Unexpected journal size");
        return -EIO;
    }
    j->map = kmalloc((size_t)blocks * sizeof(uint32_t));
    j->jsb = kmalloc(fs->block_size);
    if (!j->map || !j->jsb) return -ENOMEM;
    for (uint32_t lblk = 0; lblk < blocks;) {
        uint64_t pblk;
        int run = ext4_map_blocks(fs, &inode, sb->s_journal_inum, lblk,
                                  (uint32_t)(blocks - lblk), &pblk);
        if (run <= 0 || !pblk) {
            KLOG_ERROR("JBD2", "Journal inode has holes");
            return -EIO;
        }
        for (int i = 0; i < run; i++) j->map[lblk + i] = (uint32_t)(pblk + i);
        lblk += (uint32_t)run;
    }
    j->length = (uint32_t)blocks;
    if (jread(fs, j, 0, j->jsb)) return -EIO;
    uint32_t type = be32_get(j->jsb + 4);
    if (be32_get(j->jsb) != JBD2_MAGIC ||
        (type != JBD2_SUPERBLOCK_V1 && type != JBD2_SUPERBLOCK_V2) ||
        be32_get(j->jsb + JSB_BLOCKSIZE) != fs->block_size) {
        KLOG_ERROR("JBD2", "Invalid journal superblock");
        return -EIO;
    }
    uint32_t maxlen = be32_get(j->jsb + JSB_MAXLEN);
    uint32_t first = be32_get(j->jsb + JSB_FIRST);
    if (maxlen > j->length || maxlen < 1024 || !first || first >= maxlen) {
        KLOG_ERROR("JBD2", "Invalid journal geometry");
        return -EIO;
    }
    j->length = maxlen;
    j->first = first;
    if (type == JBD2_SUPERBLOCK_V2) {
        j->incompat = be32_get(j->jsb + JSB_INCOMPAT);
        if (j->incompat & ~JBD2_KNOWN_INCOMPAT &&
            !(j->incompat == (j->incompat & (JBD2_KNOWN_INCOMPAT | JBD2_FEATURE_INCOMPAT_FAST_COMMIT)) &&
              !be32_get(j->jsb + JSB_START))) {
            KLOG_ERROR_HEX("JBD2", "Unsupported journal features: ", j->incompat);
            fs->read_only = 1;
            return 0;
        }
    }
    j->csum_v2 = (j->incompat & JBD2_FEATURE_INCOMPAT_CSUM_V2) != 0;
    j->csum_v3 = (j->incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
    j->is_64bit = (j->incompat & JBD2_FEATURE_INCOMPAT_64BIT) != 0;
    j->seed = ext4_crc32c(~0u, j->jsb + JSB_UUID, 16);
    if ((j->csum_v2 || j->csum_v3) &&
        be32_get(j->jsb + JSB_CHECKSUM) != jsb_csum(j->jsb))
        KLOG_WARN("JBD2", "Journal superblock checksum mismatch");
    j->sequence = be32_get(j->jsb + JSB_SEQUENCE);

    int replayed = 0;
    if (be32_get(j->jsb + JSB_START)) {
        if (fs->read_only) {
            KLOG_WARN("JBD2", "Journal needs recovery on a read-only mount");
            return 0;
        }
        replayed = ext4_journal_recover(fs, j);
        if (replayed < 0) return replayed;
    }
    if (fs->read_only) return replayed;

    /* Format d'ecriture : v3 avec metadata_csum (comme Linux), 64 bits si
     * le volume l'est ; pas d'async commit ni de fast commit. */
    j->incompat &= JBD2_FEATURE_INCOMPAT_REVOKE;
    if (fs->is_64bit) j->incompat |= JBD2_FEATURE_INCOMPAT_64BIT;
    if (fs->metadata_csum) j->incompat |= JBD2_FEATURE_INCOMPAT_CSUM_V3;
    j->csum_v2 = 0;
    j->csum_v3 = fs->metadata_csum;
    j->is_64bit = fs->is_64bit;
    be32_put(j->jsb + 4, JBD2_SUPERBLOCK_V2);
    be32_put(j->jsb + JSB_COMPAT, be32_get(j->jsb + JSB_COMPAT) & ~JBD2_FEATURE_COMPAT_CHECKSUM);
    be32_put(j->jsb + JSB_INCOMPAT, j->incompat);
    be32_put(j->jsb + JSB_NUM_FC_BLKS, 0);
    j->jsb[JSB_CHECKSUM_TYPE] = j->csum_v3 ? JBD2_CRC32C_CHKSUM : 0;
    be32_put(j->jsb + JSB_START, 0);
    be32_put(j->jsb + JSB_SEQUENCE, j->sequence);
    if (jsb_write(fs, j)) return -EIO;

    uint32_t tags = (fs->block_size - 12 - jblock_tail_bytes(j)) / jtag_bytes(j);
    uint32_t log_room = j->length - j->first - 2;
    /* Chaque bloc journalise coute un bloc de log plus une fraction de
     * descripteur ; garder aussi une marge dans le cache de blocs. */
    j->tx_hard = log_room - log_room / tags - 2;
    if (j->tx_hard > BLOCK_CACHE_MAX_ENTRIES / 2) j->tx_hard = BLOCK_CACHE_MAX_ENTRIES / 2;
    j->tx_soft = j->tx_hard / 4;
    j->no_checkpoint = smp_cmdline_has("ext4nockpt");
    j->active = 1;
    KLOG_INFO_DEC("JBD2", "Journal ready, blocks: ", j->length);
    if (j->csum_v3) KLOG_INFO("JBD2", "Journal checksums: v3 (crc32c)");
    return replayed;
}

/* ===========================================
 * Transactions
 * =========================================== */

int ext4_journal_add_block(ext2_fs_t* fs, uint64_t block)
{
    ext4_journal_t* j = fs->journal;
    for (uint32_t i = j->tx_count; i > 0; i--)
        if (j->tx[i - 1] == block) return 0;
    if (j->tx_count >= j->tx_hard) {
        KLOG_ERROR("JBD2", "Transaction exceeds journal capacity");
        return -ENOSPC;
    }
    if (j->tx_count == j->tx_capacity) {
        uint32_t capacity = j->tx_capacity ? j->tx_capacity * 2 : 64;
        uint64_t* tx = kmalloc(capacity * sizeof(*tx));
        if (!tx) return -ENOMEM;
        if (j->tx) {
            memcpy(tx, j->tx, j->tx_count * sizeof(*tx));
            kfree(j->tx);
        }
        j->tx = tx;
        j->tx_capacity = capacity;
    }
    if (!j->tx_count) j->tx_started = timer_get_uptime_ms();
    j->tx[j->tx_count++] = block;
    return 0;
}

static int ext4_journal_checkpoint(ext2_fs_t* fs, ext4_journal_t* j)
{
    if (block_cache_flush_all(fs) || ata_flush()) return -EIO;
    be32_put(j->jsb + JSB_START, 0);
    be32_put(j->jsb + JSB_SEQUENCE, j->sequence);
    if (jsb_write(fs, j) || ata_flush()) return -EIO;
    j->needs_checkpoint = 0;
    return 0;
}

/* checkpoint : 0 = selon le mode, 1 = durable (fsync), 2 = journal vide
 * (demontage, y compris en mode test de rejeu). */
int ext4_journal_commit(ext2_fs_t* fs, int checkpoint)
{
    ext4_journal_t* j = fs->journal;
    if (!j || !j->active) return 0;
    int error = ext4_flush_sb_gdt(fs);
    if (error) return error;
    if (!j->tx_count) {
        ext4_forget_freed(fs);
        if (checkpoint && j->needs_checkpoint &&
            (!j->no_checkpoint || checkpoint > 1)) return ext4_journal_checkpoint(fs, j);
        return 0;
    }
    /* Le log redemarre a s_first : la transaction precedente doit d'abord
     * avoir rejoint sa place definitive. */
    if (j->needs_checkpoint) {
        error = ext4_journal_checkpoint(fs, j);
        if (error) return error;
    }
    uint8_t* descriptor = kmalloc(fs->block_size);
    uint8_t* data = kmalloc(fs->block_size);
    if (!descriptor || !data) {
        if (descriptor) kfree(descriptor);
        if (data) kfree(data);
        return -ENOMEM;
    }
    uint32_t sequence = j->sequence;
    uint32_t tag_size = jtag_bytes(j);
    uint32_t usable = fs->block_size - jblock_tail_bytes(j);

    /* 1. Mode ordered : donnees a leur place avant le commit. */
    if (block_cache_flush_all(fs)) error = -EIO;

    /* 2. Superblock du journal : la transaction commence a s_first. */
    if (!error) {
        be32_put(j->jsb + JSB_START, j->first);
        be32_put(j->jsb + JSB_SEQUENCE, sequence);
        error = jsb_write(fs, j);
    }

    /* 3. Descripteurs et copies des blocs. */
    uint32_t position = j->first;
    uint32_t index = 0;
    while (!error && index < j->tx_count) {
        memset(descriptor, 0, fs->block_size);
        be32_put(descriptor, JBD2_MAGIC);
        be32_put(descriptor + 4, JBD2_DESCRIPTOR_BLOCK);
        be32_put(descriptor + 8, sequence);
        uint32_t descriptor_position = position;
        position = jnext(j, position);
        uint32_t offset = 12;
        uint8_t* last_tag = NULL;
        while (index < j->tx_count && offset + tag_size <= usable) {
            uint64_t target = j->tx[index];
            if (block_cache_read(fs, (uint32_t)target, data)) { error = -EIO; break; }
            uint32_t flags = JBD2_FLAG_SAME_UUID;
            if (be32_get(data) == JBD2_MAGIC) {
                flags |= JBD2_FLAG_ESCAPE;
                memset(data, 0, 4);
            }
            uint8_t* tag = descriptor + offset;
            be32_put(tag, (uint32_t)target);
            if (j->csum_v3) {
                be32_put(tag + 4, flags);
                be32_put(tag + 8, (uint32_t)(target >> 32));
                uint32_t be_sequence;
                be32_put((uint8_t*)&be_sequence, sequence);
                uint32_t crc = ext4_crc32c(j->seed, &be_sequence, 4);
                be32_put(tag + 12, ext4_crc32c(crc, data, fs->block_size));
            } else {
                be16_put(tag + 6, (uint16_t)flags);
                if (j->is_64bit) be32_put(tag + 8, (uint32_t)(target >> 32));
            }
            last_tag = tag;
            if (jwrite(fs, j, position, data)) { error = -EIO; break; }
            position = jnext(j, position);
            offset += tag_size;
            index++;
        }
        if (error) break;
        if (last_tag) {
            if (j->csum_v3) be32_put(last_tag + 4, be32_get(last_tag + 4) | JBD2_FLAG_LAST_TAG);
            else be16_put(last_tag + 6, (uint16_t)(be16_get(last_tag + 6) | JBD2_FLAG_LAST_TAG));
        }
        if (j->csum_v3) be32_put(descriptor + usable, jblock_csum(j, descriptor, fs->block_size));
        if (jwrite(fs, j, descriptor_position, descriptor)) error = -EIO;
    }
    if (!error && ata_flush()) error = -EIO;

    /* 4. Bloc de commit : point de validation atomique. */
    if (!error) {
        memset(descriptor, 0, fs->block_size);
        be32_put(descriptor, JBD2_MAGIC);
        be32_put(descriptor + 4, JBD2_COMMIT_BLOCK);
        be32_put(descriptor + 8, sequence);
        uint64_t now = timer_get_realtime_ms();
        be64_put(descriptor + JCOMMIT_SEC, now / 1000);
        be32_put(descriptor + JCOMMIT_NSEC, (uint32_t)(now % 1000) * 1000000u);
        if (j->csum_v3) be32_put(descriptor + JCOMMIT_CHKSUM, jblock_csum(j, descriptor, fs->block_size));
        if (jwrite(fs, j, position, descriptor) || ata_flush()) error = -EIO;
    }
    kfree(descriptor);
    kfree(data);
    if (error) {
        /* Le journal n'est pas valide : les blocs epingles restent en memoire
         * et la transaction sera retentee au prochain commit. */
        KLOG_ERROR("JBD2", "Journal commit failed");
        return error;
    }

    /* 5. Les metadonnees peuvent rejoindre leur place definitive. */
    j->sequence = sequence + 1;
    j->tx_count = 0;
    block_cache_unpin_all(fs);
    ext4_forget_freed(fs);
    if (j->no_checkpoint && checkpoint < 2) {
        /* Mode test (cmdline ext4nockpt) : le journal garde la transaction
         * validee et ses blocs restent sales en memoire jusqu'au prochain
         * commit, ce qui permet de verifier le rejeu apres un arret brutal. */
        j->needs_checkpoint = 1;
        return 0;
    }
    return ext4_journal_checkpoint(fs, j);
}

int ext4_journal_need_space(ext2_fs_t* fs, uint32_t blocks)
{
    ext4_journal_t* j = fs->journal;
    if (!j || !j->active) return 0;
    if (j->tx_count + blocks > j->tx_soft) return ext4_journal_commit(fs, 0);
    return 0;
}

int ext4_journal_maybe_commit(ext2_fs_t* fs)
{
    ext4_journal_t* j = fs->journal;
    if (!j || !j->active) {
        ext4_forget_freed(fs);
        return 0;
    }
    if (!j->tx_count) return 0;
    if (j->tx_count >= j->tx_soft ||
        timer_get_uptime_ms() - j->tx_started >= EXT4_COMMIT_INTERVAL_MS)
        return ext4_journal_commit(fs, 0);
    return 0;
}
