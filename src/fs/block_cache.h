/* src/fs/block_cache.h - Cache de blocs LRU write-back en RAM pour Ext2 */
#ifndef BLOCK_CACHE_H
#define BLOCK_CACHE_H

#include <stdint.h>
#include "ext2.h"

/* Capacité maximale du cache : 4096 blocs (16 MiB max pour des blocs de 4 KiB). */
#define BLOCK_CACHE_MAX_ENTRIES   4096u
#define BLOCK_CACHE_HASH_BUCKETS  4096u

/**
 * Lit un bloc Ext2 via le cache (hit en RAM ou chargement depuis ATA).
 * @return 0 si succès, -EINVAL ou -EIO en cas d'erreur.
 */
int block_cache_read(ext2_fs_t *fs, uint32_t block_num, void *buffer);

/**
 * Écrit un bloc Ext2 dans le cache en mode write-back (marqué dirty).
 * @return 0 si succès, -EINVAL ou -EIO en cas d'erreur.
 */
int block_cache_write(ext2_fs_t *fs, uint32_t block_num, const void *buffer);

/**
 * Écrit une métadonnée journalisée : le bloc est marqué sale et épinglé
 * jusqu'au commit (jamais évincé ni écrit à sa place avant).
 * @return 0, -ENOMEM si aucun slot n'est disponible, -EINVAL.
 */
int block_cache_write_pinned(ext2_fs_t *fs, uint32_t block_num,
                             const void *buffer);

/**
 * Écrit immédiatement le bloc sur le disque (journal) en gardant le cache
 * cohérent.
 */
int block_cache_write_through(ext2_fs_t *fs, uint32_t block_num,
                              const void *buffer);

/** Désépingle toutes les métadonnées de fs (après commit du journal). */
void block_cache_unpin_all(ext2_fs_t *fs);

/** Nombre de blocs épinglés pour fs. */
uint32_t block_cache_pinned_count(ext2_fs_t *fs);

/**
 * Lit une plage contiguë de blocs en préservant la cohérence avec les blocs
 * sales en cache et en regroupant les défauts froids en lectures ATA contiguës.
 * @return 0 si succès, -EINVAL ou -EIO en cas d'erreur.
 */
int block_cache_read_contiguous(ext2_fs_t *fs, uint32_t start_block,
                                uint32_t count, void *buffer);

/**
 * Écrit sur le disque tous les blocs sales non épinglés appartenant à fs.
 * @return 0 si succès, -EIO si au moins une écriture ATA échoue.
 */
int block_cache_flush_all(ext2_fs_t *fs);

/**
 * Invalide une plage de blocs [start_block, start_block + count) pour fs.
 * Les blocs sales de la plage sont écrits sur le disque avant invalidation.
 * @return 0 si succès, -EINVAL ou -EIO en cas d'erreur.
 */
int block_cache_invalidate_range(ext2_fs_t *fs, uint32_t start_block,
                                 uint32_t count);

/**
 * Flush et invalide toutes les entrées associées à fs (appelé au démontage).
 */
void block_cache_invalidate_fs(ext2_fs_t *fs);

#endif /* BLOCK_CACHE_H */
