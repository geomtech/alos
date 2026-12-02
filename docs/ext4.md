# Système de fichiers Ext4

ALOS monte sa racine en **ext4** (`vfs_mount("/", "ext4", NULL)`). Le même
driver (`src/fs/ext2.c` et `src/fs/ext4_*.c`) monte aussi les volumes ext2 et
ext3 : le type est déduit des features du superblock et les noms `ext2`,
`ext3` et `ext4` sont tous enregistrés dans le VFS.

Les images de `make disk.img` et de `ports/chromium/scripts/test-vm.ps1` sont
créées par `mkfs.ext4` (e2fsprogs 1.47) avec ses valeurs par défaut :
`has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg
sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`.

## Organisation du code

| Fichier | Rôle |
| --- | --- |
| `src/fs/ext2.h` | Formats sur disque (superblock 1024 o, descripteurs 32/64 o, inode 160 o, extents, queues de checksum) et contexte de montage |
| `src/fs/ext2.c` | Glue VFS : montage, lecture/écriture, création, suppression, renommage, liens, orphelins, thread de commit |
| `src/fs/ext4_meta.c` | Superblock, descripteurs de groupe, inodes, sommes de contrôle, allocateurs de blocs et d'inodes |
| `src/fs/ext4_extents.c` | Mapping logique → physique (extents ext4 et blocs indirects ext2/3), allocation, troncature, lecture |
| `src/fs/ext4_dir.c` | Répertoires : parcours, ajout/suppression/remplacement d'entrées, queues de checksum |
| `src/fs/ext4_htree.c` | Répertoires indexés : hachages legacy/half_md4/tea, recherche, création d'index, découpage de feuilles et de nœuds |
| `src/fs/ext4_xattr.c` | Attributs étendus dans l'inode et en bloc partagé |
| `src/fs/ext4_journal.c` | Journal JBD2 : rejeu au montage, transactions, commit et checkpoint |
| `src/fs/ext4_crc.c` | CRC32C (Castagnoli) et CRC16 |
| `src/fs/block_cache.c` | Cache de blocs write-back, avec épinglage des métadonnées journalisées |

## Fonctionnalités

- **Extents** : lecture d'arbres de profondeur quelconque (≤ 5), extents
  *unwritten* lus comme des zéros et convertis à l'écriture. Les nouveaux
  fichiers, répertoires et liens symboliques longs utilisent des extents.
  L'arbre est reconstruit à partir d'une liste triée lors des allocations et
  des troncatures, en réutilisant ses blocs internes.
- **Fichiers ext2/ext3** : les inodes à blocs indirects (simple, double,
  triple) restent lisibles et modifiables.
- **Grands fichiers** : offsets VFS, positions de fichier, cache de pages et
  mmap en 64 bits ; un fichier ext4 peut dépasser 4 Gio (2³² blocs logiques).
- **64 bits** : descripteurs de groupe de 64 octets, numéros de blocs 48 bits
  dans les extents, `i_size_high`, `i_blocks_high` (`huge_file`). Le cache
  de blocs limite encore le volume à 2³² blocs.
- **metadata_csum** : crc32c du superblock, des descripteurs, des bitmaps,
  des inodes, des blocs d'extents, des blocs de répertoire et des blocs
  d'attributs étendus. Les sommes sont vérifiées à la lecture (avertissement
  rate-limité dans le journal noyau) et recalculées à chaque écriture.
  `gdt_csum` (crc16) est géré pour les volumes plus anciens.
- **Groupes non initialisés** : `BLOCK_UNINIT` (bitmap reconstruit comme le
  fait Linux, vérifié contre le compteur libre), `INODE_UNINIT` et
  `bg_itable_unused`.
- **Inodes étendus** : horodatages en nanosecondes (`*_extra`), `i_crtime`,
  `i_extra_isize`. Les attributs étendus stockés dans l'inode sont préservés.
- **Répertoires** : entrées de 255 octets, `filetype`, `dir_nlink`
  (compteur saturé à 1 au-delà de 65 000 sous-répertoires).
- **htree (`dir_index`)** : recherche par hachage (legacy, half_md4, tea,
  signés ou non selon `s_flags`, graine `s_hash_seed`), suivi des collisions
  entre feuilles. Un répertoire d'un bloc plein devient indexé comme sous
  Linux ; l'insertion découpe les feuilles par hachage, fait descendre la
  racine dans un nœud quand elle déborde puis découpe les nœuds (racine + un
  niveau, soit des centaines de milliers d'entrées). Sommes `dx_tail` avec
  metadata_csum. Un index hors de ce périmètre (deux niveaux indirects,
  hachage inconnu) est relu linéairement et désindexé avant écriture.
- **Opérations** : création, `mkdir`, `unlink`/`rmdir`, `rename` atomique
  avec remplacement de la destination et déplacement de répertoires entre
  parents (mise à jour de `..`, refus de `EINVAL` pour un déplacement dans
  son propre sous-arbre), liens physiques (`link`, `linkat`), liens
  symboliques rapides (< 60 o) et longs (bloc de données), troncature et
  extension creuse, `fsync`, `statvfs`.
- **Préallocation** : `fallocate`/`posix_fallocate` (appel système 341)
  réservent des extents *unwritten*, relus comme des zéros et convertis à la
  première écriture ; `FALLOC_FL_KEEP_SIZE` réserve au-delà de la fin.
- **Orphelins** : un fichier supprimé encore ouvert est chaîné dans
  `s_last_orphan` ; sa dernière fermeture libère l'inode. Au montage, la
  liste est vidée (suppression, ou troncature à `i_size`).
- **Attributs étendus** : espaces `user.`, `trusted.`, `security.`,
  `system.` (dont les ACL POSIX stockées), zone dans l'inode puis bloc
  externe partagé (copie à l'écriture si `h_refcount` > 1, libération du
  bloc vide), hachages d'entrée et de bloc et crc32c vérifiés par e2fsck.
  API libc `<sys/xattr.h>` : `get/set/list/removexattr` et variantes `l*`
  et `f*`, `XATTR_CREATE`/`XATTR_REPLACE`, `ERANGE`, `ENODATA`. Les valeurs
  en inode dédié (`ea_inode`) ne sont pas gérées.

## Journal (JBD2)

Le journal interne (inode 8) suit le mode **ordered** d'ext4 :

1. Une transaction regroupe les blocs de métadonnées modifiés. Chaque bloc
   est **épinglé** dans le cache : il ne peut ni être évincé ni être écrit à
   sa place définitive avant le commit.
2. Au commit, les données sales (non épinglées) sont écrites d'abord, puis
   le superblock du journal, les descripteurs et les copies des
   métadonnées, suivis d'un vidage du cache disque (`ata_flush`).
3. Le bloc de commit est ensuite écrit et vidé : c'est le point de
   validation atomique.
4. Le checkpoint écrit les métadonnées à leur place, vide le cache disque et
   remet `s_start` à 0.

Le commit a lieu sur `fsync`/`msync`, au démontage, quand la transaction
dépasse un quart de sa capacité, et toutes les 5 secondes (fin d'opération
ou thread noyau `jbd2`). Les blocs libérés dans une transaction ne sont pas
réutilisés avant son commit. Avec `metadata_csum`, le journal est écrit au
format **csum v3** (crc32c des descripteurs, des blocs et du commit), comme
Linux.

Au montage, un journal non vide est rejoué en trois passes (scan, révocation,
rejeu), y compris les formats 64 bits et csum v2/v3 produits par Linux. Le
superblock et les descripteurs sont relus après le rejeu. Pendant le
montage, `needs_recovery` reste positionné comme sous Linux ; `e2fsck` le
traite normalement.

Un volume dont le journal est externe, ou porte des features JBD2 inconnues
avec des données, est monté en lecture seule.

## Limites connues

- Pas d'`inline_data`, de `bigalloc`, de `meta_bg`, de chiffrement ni de
  `casefold` : un volume avec une feature incompatible inconnue est refusé,
  une feature `ro_compat` inconnue (quota, `orphan_file`…) force la lecture
  seule.
- htree limité à un niveau indirect (pas de `largedir` à trois niveaux).
- Les ACL POSIX sont stockées comme attributs mais pas appliquées.
- `fallocate` ne gère que la réservation (mode 0 et `FALLOC_FL_KEEP_SIZE`) ;
  `PUNCH_HOLE`, `ZERO_RANGE` et `COLLAPSE_RANGE` renvoient `EOPNOTSUPP`, comme
  sur un inode sans extents. Pas de défragmentation ; l'arbre d'extents est
  reconstruit à chaque allocation.
- Une seule transaction dans le journal à la fois (checkpoint après chaque
  commit) ; pas de revoke en écriture ni de commit asynchrone.
- `chmod` reste refusé (`ENOTSUP`) par la couche VFS tant que les
  autorisations ne sont pas appliquées ; les bits de mode sont stockés à la
  création.
- Le cache disque n'utilise pas FUA : chaque étape du commit se termine par
  `ata_flush`.

## Validation

- `ext4-test` (suite par défaut de `test-vm.ps1`) couvre gros fichiers,
  fichiers creux, troncature, arbres d'extents à plusieurs feuilles,
  répertoires multi-blocs et indexés (4 000 entrées), renommages, liens
  physiques, orphelins, liens symboliques longs, fichiers de plus de 4 Gio,
  attributs étendus et `fallocate`.
- Après chaque exécution, `test-vm.ps1` rejoue le journal avec
  `e2fsck -E journal_only` puis vérifie le volume avec `e2fsck -fn`
  (journal `fsck.log` dans le répertoire de sortie).
- `-JournalReplayTest` crée `/.ext4-replay-test` : les commits laissent
  alors le journal plein jusqu'à l'arrêt brutal de QEMU, et `e2fsck` doit
  rejouer le format JBD2 écrit par ALOS.
- `-BlockSize 1024|2048|4096` force la taille de bloc de l'image de test.
