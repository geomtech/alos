/* src/fs/ext2.h - Driver de la famille Ext2/Ext3/Ext4
 *
 * Le meme driver monte les volumes ext2, ext3 et ext4 :
 *   - superblock et descripteurs de groupe 64 bits (feature 64bit) ;
 *   - fichiers mappes par extents (ext4) ou par blocs indirects (ext2/3) ;
 *   - sommes de controle metadata_csum (crc32c) ou gdt_csum (crc16) ;
 *   - groupes non initialises (BLOCK_UNINIT / INODE_UNINIT / itable_unused) ;
 *   - inodes etendus (horodatages en nanosecondes, crtime) ;
 *   - repertoires htree (lecture lineaire, desindexation avant ecriture) ;
 *   - journal JBD2 interne (rejeu au montage, transactions des metadonnees
 *     en mode "ordered") et liste d'orphelins.
 *
 * Les fonctions ext4_* declarees ici sont internes au driver (ext2.c,
 * ext4_*.c) ; le reste du noyau n'utilise que ext2_init() et le VFS.
 */
#ifndef EXT2_H
#define EXT2_H

#include <stdint.h>
#include <stddef.h>
#include "vfs.h"
#include "../kernel/sync.h"

/* ===========================================
 * Constantes generales
 * =========================================== */
#define EXT2_MAGIC              0xEF53
#define EXT2_ROOT_INODE         2
#define EXT4_JOURNAL_INODE      8
#define EXT2_SUPERBLOCK_OFFSET  1024
#define EXT4_GOOD_OLD_INODE_SIZE 128
#define EXT4_MIN_DESC_SIZE      32
#define EXT4_MIN_DESC_SIZE_64BIT 64
#define EXT4_LINK_MAX           65000
#define EXT4_NAME_LEN           255

/* s_state */
#define EXT2_VALID_FS           1
#define EXT2_ERROR_FS           2
#define EXT4_ORPHAN_FS          4

/* Types dans i_mode */
#define EXT2_S_IFSOCK   0xC000
#define EXT2_S_IFLNK    0xA000
#define EXT2_S_IFREG    0x8000
#define EXT2_S_IFBLK    0x6000
#define EXT2_S_IFDIR    0x4000
#define EXT2_S_IFCHR    0x2000
#define EXT2_S_IFIFO    0x1000
#define EXT2_S_IFMT     0xF000

/* Types dans les entrees de repertoire */
#define EXT2_FT_UNKNOWN     0
#define EXT2_FT_REG_FILE    1
#define EXT2_FT_DIR         2
#define EXT2_FT_CHRDEV      3
#define EXT2_FT_BLKDEV      4
#define EXT2_FT_FIFO        5
#define EXT2_FT_SOCK        6
#define EXT2_FT_SYMLINK     7
#define EXT4_FT_DIR_CSUM    0xDE

/* Features compat */
#define EXT4_FEATURE_COMPAT_DIR_PREALLOC    0x0001
#define EXT4_FEATURE_COMPAT_IMAGIC_INODES   0x0002
#define EXT4_FEATURE_COMPAT_HAS_JOURNAL     0x0004
#define EXT4_FEATURE_COMPAT_EXT_ATTR        0x0008
#define EXT4_FEATURE_COMPAT_RESIZE_INODE    0x0010
#define EXT4_FEATURE_COMPAT_DIR_INDEX       0x0020
#define EXT4_FEATURE_COMPAT_SPARSE_SUPER2   0x0200
#define EXT4_FEATURE_COMPAT_FAST_COMMIT     0x0400
#define EXT4_FEATURE_COMPAT_STABLE_INODES   0x0800
#define EXT4_FEATURE_COMPAT_ORPHAN_FILE     0x1000

/* Features incompat */
#define EXT4_FEATURE_INCOMPAT_COMPRESSION   0x0001
#define EXT4_FEATURE_INCOMPAT_FILETYPE      0x0002
#define EXT4_FEATURE_INCOMPAT_RECOVER       0x0004
#define EXT4_FEATURE_INCOMPAT_JOURNAL_DEV   0x0008
#define EXT4_FEATURE_INCOMPAT_META_BG       0x0010
#define EXT4_FEATURE_INCOMPAT_EXTENTS       0x0040
#define EXT4_FEATURE_INCOMPAT_64BIT         0x0080
#define EXT4_FEATURE_INCOMPAT_MMP           0x0100
#define EXT4_FEATURE_INCOMPAT_FLEX_BG       0x0200
#define EXT4_FEATURE_INCOMPAT_EA_INODE      0x0400
#define EXT4_FEATURE_INCOMPAT_DIRDATA       0x1000
#define EXT4_FEATURE_INCOMPAT_CSUM_SEED     0x2000
#define EXT4_FEATURE_INCOMPAT_LARGEDIR      0x4000
#define EXT4_FEATURE_INCOMPAT_INLINE_DATA   0x8000
#define EXT4_FEATURE_INCOMPAT_ENCRYPT       0x10000
#define EXT4_FEATURE_INCOMPAT_CASEFOLD      0x20000

/* Features ro_compat */
#define EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER  0x0001
#define EXT4_FEATURE_RO_COMPAT_LARGE_FILE    0x0002
#define EXT4_FEATURE_RO_COMPAT_BTREE_DIR     0x0004
#define EXT4_FEATURE_RO_COMPAT_HUGE_FILE     0x0008
#define EXT4_FEATURE_RO_COMPAT_GDT_CSUM      0x0010
#define EXT4_FEATURE_RO_COMPAT_DIR_NLINK     0x0020
#define EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE   0x0040
#define EXT4_FEATURE_RO_COMPAT_HAS_SNAPSHOT  0x0080
#define EXT4_FEATURE_RO_COMPAT_QUOTA         0x0100
#define EXT4_FEATURE_RO_COMPAT_BIGALLOC      0x0200
#define EXT4_FEATURE_RO_COMPAT_METADATA_CSUM 0x0400
#define EXT4_FEATURE_RO_COMPAT_REPLICA       0x0800
#define EXT4_FEATURE_RO_COMPAT_READONLY      0x1000
#define EXT4_FEATURE_RO_COMPAT_PROJECT       0x2000
#define EXT4_FEATURE_RO_COMPAT_SHARED_BLOCKS 0x4000
#define EXT4_FEATURE_RO_COMPAT_VERITY        0x8000
#define EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT 0x10000

/* Ce que le driver sait monter en lecture/ecriture. */
#define EXT4_SUPPORTED_INCOMPAT (EXT4_FEATURE_INCOMPAT_FILETYPE | \
    EXT4_FEATURE_INCOMPAT_RECOVER | EXT4_FEATURE_INCOMPAT_EXTENTS | \
    EXT4_FEATURE_INCOMPAT_64BIT | EXT4_FEATURE_INCOMPAT_FLEX_BG | \
    EXT4_FEATURE_INCOMPAT_CSUM_SEED | EXT4_FEATURE_INCOMPAT_LARGEDIR)
#define EXT4_SUPPORTED_RO_COMPAT (EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER | \
    EXT4_FEATURE_RO_COMPAT_LARGE_FILE | EXT4_FEATURE_RO_COMPAT_BTREE_DIR | \
    EXT4_FEATURE_RO_COMPAT_HUGE_FILE | EXT4_FEATURE_RO_COMPAT_GDT_CSUM | \
    EXT4_FEATURE_RO_COMPAT_DIR_NLINK | EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE | \
    EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)

/* bg_flags */
#define EXT4_BG_INODE_UNINIT    0x0001
#define EXT4_BG_BLOCK_UNINIT    0x0002
#define EXT4_BG_INODE_ZEROED    0x0004

/* i_flags */
#define EXT4_SECRM_FL           0x00000001
#define EXT4_INDEX_FL           0x00001000
#define EXT4_HUGE_FILE_FL       0x00040000
#define EXT4_EXTENTS_FL         0x00080000
#define EXT4_EA_INODE_FL        0x00200000
#define EXT4_INLINE_DATA_FL     0x10000000

/* s_flags */
#define EXT2_FLAGS_SIGNED_HASH   0x0001
#define EXT2_FLAGS_UNSIGNED_HASH 0x0002

/* ===========================================
 * Superblock (1024 octets a l'offset 1024)
 * =========================================== */
typedef struct ext2_superblock {
    uint32_t s_inodes_count;            /* 0x00 */
    uint32_t s_blocks_count;            /* 0x04 (lo) */
    uint32_t s_r_blocks_count;          /* 0x08 (lo) */
    uint32_t s_free_blocks_count;       /* 0x0C (lo) */
    uint32_t s_free_inodes_count;       /* 0x10 */
    uint32_t s_first_data_block;        /* 0x14 */
    uint32_t s_log_block_size;          /* 0x18 */
    uint32_t s_log_cluster_size;        /* 0x1C */
    uint32_t s_blocks_per_group;        /* 0x20 */
    uint32_t s_clusters_per_group;      /* 0x24 */
    uint32_t s_inodes_per_group;        /* 0x28 */
    uint32_t s_mtime;                   /* 0x2C */
    uint32_t s_wtime;                   /* 0x30 */
    uint16_t s_mnt_count;               /* 0x34 */
    uint16_t s_max_mnt_count;           /* 0x36 */
    uint16_t s_magic;                   /* 0x38 */
    uint16_t s_state;                   /* 0x3A */
    uint16_t s_errors;                  /* 0x3C */
    uint16_t s_minor_rev_level;         /* 0x3E */
    uint32_t s_lastcheck;               /* 0x40 */
    uint32_t s_checkinterval;           /* 0x44 */
    uint32_t s_creator_os;              /* 0x48 */
    uint32_t s_rev_level;               /* 0x4C */
    uint16_t s_def_resuid;              /* 0x50 */
    uint16_t s_def_resgid;              /* 0x52 */
    uint32_t s_first_ino;               /* 0x54 */
    uint16_t s_inode_size;              /* 0x58 */
    uint16_t s_block_group_nr;          /* 0x5A */
    uint32_t s_feature_compat;          /* 0x5C */
    uint32_t s_feature_incompat;        /* 0x60 */
    uint32_t s_feature_ro_compat;       /* 0x64 */
    uint8_t  s_uuid[16];                /* 0x68 */
    char     s_volume_name[16];         /* 0x78 */
    char     s_last_mounted[64];        /* 0x88 */
    uint32_t s_algorithm_usage_bitmap;  /* 0xC8 */
    uint8_t  s_prealloc_blocks;         /* 0xCC */
    uint8_t  s_prealloc_dir_blocks;     /* 0xCD */
    uint16_t s_reserved_gdt_blocks;     /* 0xCE */
    uint8_t  s_journal_uuid[16];        /* 0xD0 */
    uint32_t s_journal_inum;            /* 0xE0 */
    uint32_t s_journal_dev;             /* 0xE4 */
    uint32_t s_last_orphan;             /* 0xE8 */
    uint32_t s_hash_seed[4];            /* 0xEC */
    uint8_t  s_def_hash_version;        /* 0xFC */
    uint8_t  s_jnl_backup_type;         /* 0xFD */
    uint16_t s_desc_size;               /* 0xFE */
    uint32_t s_default_mount_opts;      /* 0x100 */
    uint32_t s_first_meta_bg;           /* 0x104 */
    uint32_t s_mkfs_time;               /* 0x108 */
    uint32_t s_jnl_blocks[17];          /* 0x10C */
    uint32_t s_blocks_count_hi;         /* 0x150 */
    uint32_t s_r_blocks_count_hi;       /* 0x154 */
    uint32_t s_free_blocks_count_hi;    /* 0x158 */
    uint16_t s_min_extra_isize;         /* 0x15C */
    uint16_t s_want_extra_isize;        /* 0x15E */
    uint32_t s_flags;                   /* 0x160 */
    uint16_t s_raid_stride;             /* 0x164 */
    uint16_t s_mmp_interval;            /* 0x166 */
    uint64_t s_mmp_block;               /* 0x168 */
    uint32_t s_raid_stripe_width;       /* 0x170 */
    uint8_t  s_log_groups_per_flex;     /* 0x174 */
    uint8_t  s_checksum_type;           /* 0x175 */
    uint8_t  s_encryption_level;        /* 0x176 */
    uint8_t  s_reserved_pad;            /* 0x177 */
    uint64_t s_kbytes_written;          /* 0x178 */
    uint8_t  s_unused_snapshot_error[0x270 - 0x180]; /* 0x180 */
    uint32_t s_checksum_seed;           /* 0x270 */
    uint8_t  s_wtime_hi;                /* 0x274 */
    uint8_t  s_mtime_hi;                /* 0x275 */
    uint8_t  s_mkfs_time_hi;            /* 0x276 */
    uint8_t  s_lastcheck_hi;            /* 0x277 */
    uint8_t  s_first_error_time_hi;     /* 0x278 */
    uint8_t  s_last_error_time_hi;      /* 0x279 */
    uint8_t  s_first_error_errcode;     /* 0x27A */
    uint8_t  s_last_error_errcode;      /* 0x27B */
    uint16_t s_encoding;                /* 0x27C */
    uint16_t s_encoding_flags;          /* 0x27E */
    uint32_t s_orphan_file_inum;        /* 0x280 */
    uint32_t s_reserved[94];            /* 0x284 */
    uint32_t s_checksum;                /* 0x3FC */
} __attribute__((packed)) ext2_superblock_t;

_Static_assert(sizeof(ext2_superblock_t) == 1024, "ext4 superblock size");
_Static_assert(offsetof(ext2_superblock_t, s_blocks_count_hi) == 0x150, "sb hi");
_Static_assert(offsetof(ext2_superblock_t, s_checksum_seed) == 0x270, "sb seed");

/* ===========================================
 * Descripteur de groupe (32 ou 64 octets)
 * =========================================== */
typedef struct ext2_group_desc {
    uint32_t bg_block_bitmap;           /* 0x00 (lo) */
    uint32_t bg_inode_bitmap;           /* 0x04 (lo) */
    uint32_t bg_inode_table;            /* 0x08 (lo) */
    uint16_t bg_free_blocks_count;      /* 0x0C (lo) */
    uint16_t bg_free_inodes_count;      /* 0x0E (lo) */
    uint16_t bg_used_dirs_count;        /* 0x10 (lo) */
    uint16_t bg_flags;                  /* 0x12 */
    uint32_t bg_exclude_bitmap_lo;      /* 0x14 */
    uint16_t bg_block_bitmap_csum_lo;   /* 0x18 */
    uint16_t bg_inode_bitmap_csum_lo;   /* 0x1A */
    uint16_t bg_itable_unused;          /* 0x1C (lo) */
    uint16_t bg_checksum;               /* 0x1E */
    uint32_t bg_block_bitmap_hi;        /* 0x20 */
    uint32_t bg_inode_bitmap_hi;        /* 0x24 */
    uint32_t bg_inode_table_hi;         /* 0x28 */
    uint16_t bg_free_blocks_count_hi;   /* 0x2C */
    uint16_t bg_free_inodes_count_hi;   /* 0x2E */
    uint16_t bg_used_dirs_count_hi;     /* 0x30 */
    uint16_t bg_itable_unused_hi;       /* 0x32 */
    uint32_t bg_exclude_bitmap_hi;      /* 0x34 */
    uint16_t bg_block_bitmap_csum_hi;   /* 0x38 */
    uint16_t bg_inode_bitmap_csum_hi;   /* 0x3A */
    uint32_t bg_reserved;               /* 0x3C */
} __attribute__((packed)) ext2_group_desc_t;

_Static_assert(sizeof(ext2_group_desc_t) == 64, "ext4 group desc size");

/* ===========================================
 * Inode (partie fixe 128 octets + extension ext4 jusqu'a 160 octets)
 * =========================================== */
typedef struct ext2_inode {
    uint16_t i_mode;                    /* 0x00 */
    uint16_t i_uid;                     /* 0x02 */
    uint32_t i_size;                    /* 0x04 (lo) */
    uint32_t i_atime;                   /* 0x08 */
    uint32_t i_ctime;                   /* 0x0C */
    uint32_t i_mtime;                   /* 0x10 */
    uint32_t i_dtime;                   /* 0x14 */
    uint16_t i_gid;                     /* 0x18 */
    uint16_t i_links_count;             /* 0x1A */
    uint32_t i_blocks;                  /* 0x1C (lo) */
    uint32_t i_flags;                   /* 0x20 */
    uint32_t i_version;                 /* 0x24 (osd1) */
    uint32_t i_block[15];               /* 0x28 */
    uint32_t i_generation;              /* 0x64 */
    uint32_t i_file_acl;                /* 0x68 (lo) */
    uint32_t i_size_high;               /* 0x6C */
    uint32_t i_faddr;                   /* 0x70 */
    uint16_t i_blocks_high;             /* 0x74 */
    uint16_t i_file_acl_high;           /* 0x76 */
    uint16_t i_uid_high;                /* 0x78 */
    uint16_t i_gid_high;                /* 0x7A */
    uint16_t i_checksum_lo;             /* 0x7C */
    uint16_t i_reserved;                /* 0x7E */
    /* Partie etendue (presente si inode_size > 128, bornee par i_extra_isize) */
    uint16_t i_extra_isize;             /* 0x80 */
    uint16_t i_checksum_hi;             /* 0x82 */
    uint32_t i_ctime_extra;             /* 0x84 */
    uint32_t i_mtime_extra;             /* 0x88 */
    uint32_t i_atime_extra;             /* 0x8C */
    uint32_t i_crtime;                  /* 0x90 */
    uint32_t i_crtime_extra;            /* 0x94 */
    uint32_t i_version_hi;              /* 0x98 */
    uint32_t i_projid;                  /* 0x9C */
} ext2_inode_t;  /* Champs naturellement alignes : pas besoin de packed. */

_Static_assert(sizeof(ext2_inode_t) == 160, "ext4 inode size");
_Static_assert(offsetof(ext2_inode_t, i_block) == 0x28 &&
               offsetof(ext2_inode_t, i_extra_isize) == 0x80, "ext4 inode layout");
#define EXT4_INODE_EXTRA_WANTED (sizeof(ext2_inode_t) - EXT4_GOOD_OLD_INODE_SIZE)

/* ===========================================
 * Entree de repertoire
 * =========================================== */
typedef struct ext2_dir_entry {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed)) ext2_dir_entry_t;

/* Queue de somme de controle en fin de bloc de repertoire (metadata_csum). */
typedef struct ext4_dir_tail {
    uint32_t det_reserved_zero1;
    uint16_t det_rec_len;               /* 12 */
    uint8_t  det_reserved_zero2;
    uint8_t  det_reserved_ft;           /* 0xDE */
    uint32_t det_checksum;
} __attribute__((packed)) ext4_dir_tail_t;

/* ===========================================
 * Extents
 * =========================================== */
#define EXT4_EXT_MAGIC          0xF30A
#define EXT4_EXT_INIT_MAX_LEN   32768u
#define EXT4_EXT_UNWRITTEN_MAX  32767u
#define EXT4_EXT_MAX_DEPTH      5

typedef struct ext4_extent_header {
    uint16_t eh_magic;
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
} __attribute__((packed)) ext4_extent_header_t;

typedef struct ext4_extent_idx {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
} __attribute__((packed)) ext4_extent_idx_t;

typedef struct ext4_extent {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
} __attribute__((packed)) ext4_extent_t;

/* Extent normalise en memoire. */
typedef struct ext4_mapping {
    uint32_t lblk;
    uint32_t len;
    uint64_t pblk;
    uint8_t unwritten;
} ext4_mapping_t;

/* ===========================================
 * Contexte de montage
 * =========================================== */
struct ext4_journal;

typedef struct ext4_freed_range {
    uint64_t start;
    uint32_t count;
} ext4_freed_range_t;

typedef struct ext2_fs {
    vfs_mount_t* mount;
    ext2_superblock_t superblock;
    uint8_t* gdt;                       /* Descripteurs bruts (desc_size chacun) */
    uint32_t gdt_blocks;
    uint8_t* gdt_dirty;                 /* Un octet par bloc de GDT */
    uint32_t desc_size;
    uint32_t block_size;
    uint32_t log_block_size;            /* log2(block_size) */
    uint32_t inodes_per_group;
    uint32_t blocks_per_group;
    uint32_t num_groups;
    uint32_t inode_size;
    uint64_t blocks_count;
    uint32_t csum_seed;                 /* crc32c(uuid) ou s_checksum_seed */
    int sb_dirty;
    int read_only;
    int has_extents;
    int is_64bit;
    int metadata_csum;
    int gdt_csum;
    int has_journal;
    int large_file;
    int huge_file;
    int dir_nlink;
    int flex_bg;
    int sparse_super;
    struct ext4_journal* journal;
    /* Blocs liberes dans la transaction courante : jamais reutilises avant
     * le commit, sinon un crash pourrait exposer leurs nouvelles donnees a
     * l'ancien proprietaire encore reference par le journal. */
    ext4_freed_range_t* freed;
    uint32_t freed_count;
    uint32_t freed_capacity;
    uint32_t alloc_rotor;               /* Groupe de depart des allocations */
    mutex_t lock;
    uint32_t depth;                     /* Profondeur d'imbrication du verrou */
    void* device;
} ext2_fs_t;

/* ===========================================
 * API publique
 * =========================================== */
void ext2_init(void);
int ext2_mount(vfs_mount_t* mount, void* device);
int ext2_unmount(vfs_mount_t* mount);
vfs_node_t* ext2_get_root(vfs_mount_t* mount);
void ext2_start_commit_thread(void);

/* ===========================================
 * API interne du driver
 * =========================================== */

/* ext4_crc.c */
uint32_t ext4_crc32c(uint32_t crc, const void* data, size_t length);
uint16_t ext4_crc16(uint16_t crc, const void* data, size_t length);

/* ext4_meta.c : blocs, superblock, groupes, inodes, allocation */
int ext2_read_block(ext2_fs_t* fs, uint64_t block, void* buffer);
int ext4_write_meta_block(ext2_fs_t* fs, uint64_t block, const void* buffer);
int ext4_write_data_block(ext2_fs_t* fs, uint64_t block, const void* buffer);
int ext4_read_blocks(ext2_fs_t* fs, uint64_t block, uint32_t count, void* buffer);

ext2_group_desc_t* ext4_gd(ext2_fs_t* fs, uint32_t group);
uint64_t ext4_gd_block_bitmap(ext2_fs_t* fs, uint32_t group);
uint64_t ext4_gd_inode_bitmap(ext2_fs_t* fs, uint32_t group);
uint64_t ext4_gd_inode_table(ext2_fs_t* fs, uint32_t group);
uint32_t ext4_gd_free_blocks(ext2_fs_t* fs, uint32_t group);
uint32_t ext4_gd_free_inodes(ext2_fs_t* fs, uint32_t group);
uint32_t ext4_gd_used_dirs(ext2_fs_t* fs, uint32_t group);
uint32_t ext4_gd_itable_unused(ext2_fs_t* fs, uint32_t group);
void ext4_gd_set_free_blocks(ext2_fs_t* fs, uint32_t group, uint32_t value);
void ext4_gd_set_free_inodes(ext2_fs_t* fs, uint32_t group, uint32_t value);
void ext4_gd_set_used_dirs(ext2_fs_t* fs, uint32_t group, uint32_t value);
void ext4_gd_set_itable_unused(ext2_fs_t* fs, uint32_t group, uint32_t value);
void ext4_gd_mark_dirty(ext2_fs_t* fs, uint32_t group);
uint16_t ext4_group_desc_csum(ext2_fs_t* fs, uint32_t group, const ext2_group_desc_t* desc);

uint64_t ext4_sb_blocks_count(const ext2_superblock_t* sb);
uint64_t ext4_sb_free_blocks(const ext2_superblock_t* sb);
uint64_t ext4_sb_r_blocks(const ext2_superblock_t* sb);
void ext4_sb_set_free_blocks(ext2_superblock_t* sb, uint64_t value);
uint32_t ext4_superblock_csum(const ext2_superblock_t* sb);
int ext4_flush_sb_gdt(ext2_fs_t* fs);
int ext4_write_superblock_direct(ext2_fs_t* fs);
int ext4_load_gdt(ext2_fs_t* fs);
int ext4_group_has_super(ext2_fs_t* fs, uint32_t group);

int ext2_read_inode(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode);
int ext2_write_inode(ext2_fs_t* fs, uint32_t inode_num, const ext2_inode_t* inode);
int ext4_write_new_inode(ext2_fs_t* fs, uint32_t inode_num, const ext2_inode_t* inode);
int ext4_read_raw_inode(ext2_fs_t* fs, uint32_t inode_num, uint8_t* raw);
int ext4_write_raw_inode(ext2_fs_t* fs, uint32_t inode_num, uint8_t* raw);
uint32_t ext4_inode_csum_seed(ext2_fs_t* fs, uint32_t inode_num, const ext2_inode_t* inode);
uint64_t ext4_inode_size(const ext2_inode_t* inode);
void ext4_inode_set_size(ext2_inode_t* inode, uint64_t size);
uint64_t ext4_inode_sectors(ext2_fs_t* fs, const ext2_inode_t* inode);
int ext4_inode_add_blocks(ext2_fs_t* fs, ext2_inode_t* inode, int64_t blocks);
uint64_t ext4_inode_file_acl(const ext2_inode_t* inode);
void ext4_inode_set_file_acl(ext2_inode_t* inode, uint64_t block);
void ext4_inode_touch(ext2_inode_t* inode, int atime, int mtime, int ctime);
void ext4_inode_init_times(ext2_inode_t* inode);

int ext4_alloc_blocks(ext2_fs_t* fs, uint64_t goal, uint32_t wanted,
                      uint64_t* first, uint32_t* count);
int ext4_free_blocks(ext2_fs_t* fs, uint64_t start, uint32_t count);
int ext4_alloc_inode(ext2_fs_t* fs, uint32_t parent_inode, int directory,
                     uint32_t* inode_num);
int ext4_free_inode(ext2_fs_t* fs, uint32_t inode_num, int directory);
void ext4_forget_freed(ext2_fs_t* fs);
uint64_t ext4_inode_goal(ext2_fs_t* fs, uint32_t inode_num);
int ext4_release_xattr_block(ext2_fs_t* fs, ext2_inode_t* inode);

/* ext4_extents.c : mapping logique -> physique et allocation */
int ext4_map_blocks(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                    uint32_t lblk, uint32_t max, uint64_t* pblk);
int ext4_allocate_range(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                        uint32_t lblk, uint32_t count, uint64_t goal);
int ext4_allocate_range_ex(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                           uint32_t lblk, uint32_t count, uint64_t goal, int unwritten);
int ext4_truncate_blocks(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                         uint64_t keep_blocks);
void ext4_extent_init_root(ext2_inode_t* inode);
int ext4_inode_uses_extents(const ext2_inode_t* inode);
int ext4_read_inode_data(ext2_fs_t* fs, ext2_inode_t* inode, uint32_t inode_num,
                         uint64_t offset, uint32_t size, uint8_t* buffer);

/* ext4_dir.c : repertoires */
typedef int (*ext4_dir_visit_fn)(void* context, ext2_dir_entry_t* entry,
                                 uint32_t lblk, uint32_t offset);
int ext4_dir_iterate(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                     ext4_dir_visit_fn visit, void* context);
int ext4_dir_lookup(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                    const char* name, uint32_t* inode_num, uint8_t* file_type);
int ext4_dir_add(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                 const char* name, uint32_t inode_num, uint8_t file_type);
int ext4_dir_remove(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                    const char* name, uint32_t* inode_num);
int ext4_dir_set_entry(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                       const char* name, uint32_t inode_num, uint8_t file_type);
int ext4_dir_init_block(ext2_fs_t* fs, uint8_t* block, uint32_t self,
                        uint32_t parent);
int ext4_dir_is_empty(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num);
int ext4_dir_write_block(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num,
                         uint64_t pblk, uint8_t* block);
uint8_t ext4_mode_to_ftype(uint16_t mode);

/* ext4_htree.c : repertoires indexes (-EAGAIN : revenir au lineaire) */
int ext4_htree_lookup(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, const char* name,
                      uint32_t* inode_num, uint8_t* file_type);
int ext4_htree_add(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, const char* name,
                   uint32_t inode_num, uint8_t file_type);
int ext4_htree_create(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num);
int ext4_htree_write_root(ext2_fs_t* fs, ext2_inode_t* dir, uint32_t dir_num, uint64_t pblk,
                          uint8_t* block);

/* ext4_xattr.c : attributs etendus */
#define EXT4_XATTR_GET      1
#define EXT4_XATTR_SET      2
#define EXT4_XATTR_LIST     3
#define EXT4_XATTR_REMOVE   4
#define EXT4_XATTR_CREATE   1
#define EXT4_XATTR_REPLACE  2
int ext4_xattr_op(ext2_fs_t* fs, uint32_t inode_num, ext2_inode_t* inode, int op,
                  const char* name, void* buffer, uint32_t size, int flags);

/* ext4_journal.c : JBD2 */
int ext4_journal_load(ext2_fs_t* fs);
int ext4_journal_commit(ext2_fs_t* fs, int checkpoint);
int ext4_journal_maybe_commit(ext2_fs_t* fs);
int ext4_journal_need_space(ext2_fs_t* fs, uint32_t blocks);
int ext4_journal_active(ext2_fs_t* fs);
int ext4_journal_add_block(ext2_fs_t* fs, uint64_t block);
void ext4_journal_deactivate(ext2_fs_t* fs);
void ext4_journal_test_mode(ext2_fs_t* fs);
void ext4_journal_destroy(ext2_fs_t* fs);

#endif /* EXT2_H */
