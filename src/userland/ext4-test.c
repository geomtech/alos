/* ext4-test : regression native du driver Ext4 d'ALOS.
 *
 * Couvre les fichiers mappes par extents (gros fichiers, fichiers creux,
 * arbre d'extents profond par fragmentation), la troncature, les repertoires
 * multi-blocs, les renommages atomiques (remplacement, deplacement de
 * repertoire), les liens physiques, les orphelins (fichier supprime encore
 * ouvert), les liens symboliques longs et fsync. La coherence sur disque est
 * verifiee ensuite par e2fsck dans test-vm.ps1.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <unistd.h>

#define ROOT "/ext4-test"

#define CHECK(c) do { if (!(c)) { \
  printf("ext4-test: FAIL line=%d errno=%d\n", __LINE__, errno); return 1; \
} } while (0)

static uint8_t pattern(int file, uint64_t offset) {
  return (uint8_t)((offset * 7u + (uint64_t)file * 13u + (offset >> 12)) & 0xFF);
}

static int fill(int fd, int file, uint64_t offset, size_t length) {
  static uint8_t buffer[8192];
  while (length) {
    size_t chunk = length < 3001 ? length : 3001; /* tailles non alignees */
    for (size_t i = 0; i < chunk; i++) buffer[i] = pattern(file, offset + i);
    if (pwrite(fd, buffer, chunk, (off_t)offset) != (ssize_t)chunk) return -1;
    offset += chunk;
    length -= chunk;
  }
  return 0;
}

static int verify(int fd, int file, uint64_t offset, size_t length) {
  static uint8_t buffer[8192];
  while (length) {
    size_t chunk = length < sizeof(buffer) ? length : sizeof(buffer);
    if (pread(fd, buffer, chunk, (off_t)offset) != (ssize_t)chunk) return -1;
    for (size_t i = 0; i < chunk; i++)
      if (buffer[i] != pattern(file, offset + i)) {
        printf("ext4-test: mismatch file=%d offset=%llu\n", file,
               (unsigned long long)(offset + i));
        return -1;
      }
    offset += chunk;
    length -= chunk;
  }
  return 0;
}

static int all_zero(int fd, uint64_t offset, size_t length) {
  uint8_t buffer[4096];
  while (length) {
    size_t chunk = length < sizeof(buffer) ? length : sizeof(buffer);
    if (pread(fd, buffer, chunk, (off_t)offset) != (ssize_t)chunk) return 0;
    for (size_t i = 0; i < chunk; i++) if (buffer[i]) return 0;
    offset += chunk;
    length -= chunk;
  }
  return 1;
}

static int count_entries(const char* path) {
  DIR* directory = opendir(path);
  if (!directory) return -1;
  int count = 0;
  struct dirent* entry;
  while ((entry = readdir(directory)))
    if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) count++;
  closedir(directory);
  return count;
}

static unsigned long long free_blocks(void) {
  struct statvfs info;
  if (statvfs("/", &info)) return 0;
  return (unsigned long long)info.f_bfree;
}

int main(void) {
  struct statvfs info;
  CHECK(statvfs("/", &info) == 0);
  CHECK(info.f_bsize == 1024 || info.f_bsize == 2048 || info.f_bsize == 4096);
  CHECK(info.f_namemax == 255 && info.f_bfree <= info.f_blocks);
  CHECK(mkdir(ROOT, 0755) == 0);
  CHECK(mkdir(ROOT "/a", 0755) == 0 && mkdir(ROOT "/b", 0755) == 0);

  /* 1. Gros fichier (3 MiB) ecrit par morceaux non alignes. */
  int big = open(ROOT "/big", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(big >= 0);
  CHECK(fill(big, 1, 0, 3u << 20) == 0);
  CHECK(verify(big, 1, 0, 3u << 20) == 0);
  struct stat metadata;
  CHECK(fstat(big, &metadata) == 0 && metadata.st_size == (3 << 20));
  CHECK(metadata.st_blocks >= (3 << 20) / 512);
  CHECK(fsync(big) == 0);

  /* 2. Fichier creux : un trou de 10 MiB ne consomme pas de blocs. */
  int sparse = open(ROOT "/sparse", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(sparse >= 0);
  CHECK(fill(sparse, 2, 10u << 20, 5000) == 0);
  CHECK(fstat(sparse, &metadata) == 0 && metadata.st_size == (10 << 20) + 5000);
  CHECK(metadata.st_blocks < 64);
  CHECK(all_zero(sparse, 0, 1 << 20) && all_zero(sparse, (10u << 20) - 4096, 4096));
  CHECK(verify(sparse, 2, 10u << 20, 5000) == 0);
  CHECK(close(sparse) == 0);

  /* 3. Troncature : reduction puis extension creuse (zeros relus). */
  uint64_t cut = (1u << 20) + 123;
  CHECK(ftruncate(big, (off_t)cut) == 0);
  CHECK(fstat(big, &metadata) == 0 && (uint64_t)metadata.st_size == cut);
  CHECK(verify(big, 1, 0, (size_t)cut) == 0);
  CHECK(ftruncate(big, 2 << 20) == 0);
  CHECK(verify(big, 1, 0, (size_t)cut) == 0);
  CHECK(all_zero(big, cut, (2u << 20) - cut));
  CHECK(close(big) == 0);

  /* 4. Arbre d'extents profond : ecritures alternees entre deux fichiers. */
  int left = open(ROOT "/frag-left", O_CREAT | O_EXCL | O_RDWR, 0644);
  int right = open(ROOT "/frag-right", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(left >= 0 && right >= 0);
  const size_t piece = 4096;
  const int pieces = 400;
  for (int i = 0; i < pieces; i++) {
    CHECK(fill(left, 3, (uint64_t)i * piece, piece) == 0);
    CHECK(fill(right, 4, (uint64_t)i * piece, piece) == 0);
  }
  CHECK(verify(left, 3, 0, piece * pieces) == 0);
  CHECK(verify(right, 4, 0, piece * pieces) == 0);
  /* Couper au milieu d'un arbre a plusieurs feuilles puis tout relire. */
  CHECK(ftruncate(left, (off_t)(piece * pieces / 3 + 17)) == 0);
  CHECK(verify(left, 3, 0, piece * pieces / 3 + 17) == 0);
  CHECK(fill(left, 3, piece * pieces / 3 + 17, piece * 20) == 0);
  CHECK(verify(left, 3, 0, piece * pieces / 3 + 17 + piece * 20) == 0);
  CHECK(close(left) == 0 && close(right) == 0);
  CHECK(unlink(ROOT "/frag-right") == 0);

  /* 5. Repertoire de plusieurs blocs : 300 noms longs, suppression partielle. */
  char name[128];
  for (int i = 0; i < 300; i++) {
    snprintf(name, sizeof(name), ROOT "/a/entry-with-a-fairly-long-name-%04d", i);
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, name, 8) == 8 && close(fd) == 0);
  }
  CHECK(count_entries(ROOT "/a") == 300);
  for (int i = 0; i < 300; i += 2) {
    snprintf(name, sizeof(name), ROOT "/a/entry-with-a-fairly-long-name-%04d", i);
    CHECK(unlink(name) == 0);
  }
  CHECK(count_entries(ROOT "/a") == 150);
  for (int i = 1; i < 300; i += 2) {
    snprintf(name, sizeof(name), ROOT "/a/entry-with-a-fairly-long-name-%04d", i);
    CHECK(stat(name, &metadata) == 0 && metadata.st_size == 8);
  }
  CHECK(open(ROOT "/a/entry-with-a-fairly-long-name-0000", O_RDONLY) == -1 && errno == ENOENT);

  /* 6. Renommages : remplacement atomique, deplacement, repertoires. */
  int fd = open(ROOT "/b/target", O_CREAT | O_EXCL | O_WRONLY, 0644);
  CHECK(fd >= 0 && write(fd, "old", 3) == 3 && close(fd) == 0);
  fd = open(ROOT "/b/source", O_CREAT | O_EXCL | O_WRONLY, 0644);
  CHECK(fd >= 0 && write(fd, "new!", 4) == 4 && close(fd) == 0);
  struct stat source_metadata;
  CHECK(stat(ROOT "/b/source", &source_metadata) == 0);
  CHECK(rename(ROOT "/b/source", ROOT "/b/target") == 0);
  CHECK(stat(ROOT "/b/target", &metadata) == 0 && metadata.st_size == 4 &&
        metadata.st_ino == source_metadata.st_ino);
  CHECK(stat(ROOT "/b/source", &metadata) == -1 && errno == ENOENT);
  CHECK(rename(ROOT "/b/target", ROOT "/a/moved") == 0);
  CHECK(stat(ROOT "/a/moved", &metadata) == 0 && metadata.st_ino == source_metadata.st_ino);
  CHECK(mkdir(ROOT "/b/dir", 0755) == 0 && mkdir(ROOT "/b/dir/inner", 0755) == 0);
  struct stat a_metadata, b_metadata;
  CHECK(stat(ROOT "/a", &a_metadata) == 0 && stat(ROOT "/b", &b_metadata) == 0);
  CHECK(rename(ROOT "/b/dir", ROOT "/a/dir") == 0);
  CHECK(stat(ROOT "/a/dir/inner", &metadata) == 0 && S_ISDIR(metadata.st_mode));
  CHECK(stat(ROOT "/a/dir/..", &metadata) == 0 && metadata.st_ino == a_metadata.st_ino);
  CHECK(stat(ROOT "/a", &metadata) == 0 && metadata.st_nlink == a_metadata.st_nlink + 1);
  CHECK(stat(ROOT "/b", &metadata) == 0 && metadata.st_nlink == b_metadata.st_nlink - 1);
  CHECK(rename(ROOT "/a/dir", ROOT "/a/dir/inner/loop") == -1 && errno == EINVAL);
  CHECK(mkdir(ROOT "/b/full", 0755) == 0 && mkdir(ROOT "/b/full/x", 0755) == 0);
  CHECK(rename(ROOT "/a/dir", ROOT "/b/full") == -1 && errno == ENOTEMPTY);
  CHECK(rmdir(ROOT "/b/full/x") == 0);
  CHECK(rename(ROOT "/a/dir", ROOT "/b/full") == 0);
  CHECK(stat(ROOT "/b/full/inner", &metadata) == 0);
  CHECK(rename(ROOT "/a/moved", ROOT "/b/full") == -1 && errno == EISDIR);

  /* 7. Liens physiques. */
  CHECK(link(ROOT "/a/moved", ROOT "/b/hard") == 0);
  CHECK(stat(ROOT "/b/hard", &metadata) == 0 && metadata.st_nlink == 2 &&
        metadata.st_ino == source_metadata.st_ino);
  CHECK(unlink(ROOT "/a/moved") == 0);
  fd = open(ROOT "/b/hard", O_RDONLY);
  char bytes[8] = {0};
  CHECK(fd >= 0 && read(fd, bytes, 8) == 4 && !memcmp(bytes, "new!", 4) && close(fd) == 0);
  CHECK(stat(ROOT "/b/hard", &metadata) == 0 && metadata.st_nlink == 1);
  CHECK(link(ROOT "/b/full", ROOT "/b/dirlink") == -1 && errno == EPERM);

  /* 8. Orphelin : fichier supprime mais encore ouvert. */
  unsigned long long before = free_blocks();
  int orphan = open(ROOT "/orphan", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(orphan >= 0 && fill(orphan, 5, 0, 1 << 20) == 0);
  CHECK(unlink(ROOT "/orphan") == 0);
  CHECK(fstat(orphan, &metadata) == 0 && metadata.st_nlink == 0);
  CHECK(verify(orphan, 5, 0, 1 << 20) == 0);
  CHECK(fill(orphan, 5, 1 << 20, 4096) == 0);
  CHECK(close(orphan) == 0);
  CHECK(free_blocks() + 8 >= before);

  /* 9. Lien symbolique long (bloc de donnees) et court (dans l'inode). */
  char target[200];
  memset(target, 'x', 150);
  memcpy(target, "/ext4-test/", 11);
  target[150] = 0;
  CHECK(symlink(target, ROOT "/long-link") == 0);
  char read_back[256];
  CHECK(readlink(ROOT "/long-link", read_back, sizeof(read_back)) == 150 &&
        !memcmp(read_back, target, 150));
  CHECK(lstat(ROOT "/long-link", &metadata) == 0 && S_ISLNK(metadata.st_mode) &&
        metadata.st_size == 150 && metadata.st_blocks > 0);
  CHECK(symlink("short", ROOT "/short-link") == 0);
  CHECK(lstat(ROOT "/short-link", &metadata) == 0 && metadata.st_blocks == 0);
  CHECK(unlink(ROOT "/long-link") == 0 && unlink(ROOT "/short-link") == 0);

  /* 10. Horodatages a la nanoseconde (inodes etendus). */
  CHECK(stat(ROOT "/big", &metadata) == 0 && metadata.st_mtim.tv_sec > 0);
  CHECK(metadata.st_mtim.tv_nsec >= 0 && metadata.st_mtim.tv_nsec < 1000000000);

  /* 11. Fichier creux de plus de 4 Gio (offsets VFS 64 bits, i_size_high). */
  int huge = open(ROOT "/huge", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(huge >= 0);
  const uint64_t far = (5ull << 30) + 12345;
  CHECK(fill(huge, 6, far, 6000) == 0);
  CHECK(fstat(huge, &metadata) == 0 && (uint64_t)metadata.st_size == far + 6000);
  CHECK(metadata.st_blocks < 64);
  CHECK(verify(huge, 6, far, 6000) == 0);
  CHECK(all_zero(huge, (4ull << 30) - 4096, 8192));
  CHECK(lseek(huge, 0, SEEK_END) == (off_t)(far + 6000));
  CHECK(ftruncate(huge, (off_t)((4ull << 30) + 1)) == 0);
  CHECK(fstat(huge, &metadata) == 0 && (uint64_t)metadata.st_size == (4ull << 30) + 1);
  CHECK(close(huge) == 0 && unlink(ROOT "/huge") == 0);

  /* 12. Attributs etendus : dans l'inode, puis debordement dans un bloc. */
  fd = open(ROOT "/xattr", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(fd >= 0 && write(fd, "x", 1) == 1);
  CHECK(setxattr(ROOT "/xattr", "user.small", "abc", 3, 0) == 0);
  char value[512];
  CHECK(getxattr(ROOT "/xattr", "user.small", NULL, 0) == 3);
  CHECK(getxattr(ROOT "/xattr", "user.small", value, sizeof(value)) == 3 &&
        !memcmp(value, "abc", 3));
  CHECK(getxattr(ROOT "/xattr", "user.small", value, 2) == -1 && errno == ERANGE);
  CHECK(setxattr(ROOT "/xattr", "user.small", "z", 1, XATTR_CREATE) == -1 && errno == EEXIST);
  CHECK(setxattr(ROOT "/xattr", "user.none", "z", 1, XATTR_REPLACE) == -1 && errno == ENODATA);
  CHECK(setxattr(ROOT "/xattr", "bogus.name", "z", 1, 0) == -1 && errno == ENOTSUP);
  unsigned long long xattr_before = free_blocks();
  for (int i = 0; i < 3; i++) {
    char big_name[32];
    snprintf(big_name, sizeof(big_name), "user.big%d", i);
    memset(value, 'A' + i, 250);
    CHECK(fsetxattr(fd, big_name, value, 250, XATTR_CREATE) == 0);
  }
  CHECK(fstat(fd, &metadata) == 0 && metadata.st_blocks > 0);
  CHECK(free_blocks() + 1 == xattr_before);
  CHECK(fgetxattr(fd, "user.big1", value, sizeof(value)) == 250 && value[0] == 'B' &&
        value[249] == 'B');
  char names[256];
  ssize_t listed = listxattr(ROOT "/xattr", names, sizeof(names));
  CHECK(listed == (ssize_t)(sizeof("user.small") + 3 * sizeof("user.big0")));
  CHECK(listxattr(ROOT "/xattr", NULL, 0) == listed);
  CHECK(listxattr(ROOT "/xattr", names, 4) == -1 && errno == ERANGE);
  CHECK(setxattr(ROOT "/xattr", "user.small", "replaced", 8, XATTR_REPLACE) == 0);
  CHECK(getxattr(ROOT "/xattr", "user.small", value, sizeof(value)) == 8 &&
        !memcmp(value, "replaced", 8));
  CHECK(removexattr(ROOT "/xattr", "user.big0") == 0);
  CHECK(getxattr(ROOT "/xattr", "user.big0", value, sizeof(value)) == -1 && errno == ENODATA);
  CHECK(removexattr(ROOT "/xattr", "user.big0") == -1 && errno == ENODATA);
  CHECK(setxattr(ROOT "/a", "trusted.dir", "d", 1, 0) == 0);
  CHECK(getxattr(ROOT "/a", "trusted.dir", value, 1) == 1 && value[0] == 'd');
  CHECK(close(fd) == 0);
  /* Un fichier avec bloc d'attributs supprime rend ce bloc. */
  fd = open(ROOT "/xattr-gone", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(fd >= 0 && close(fd) == 0);
  memset(value, 'q', 400);
  unsigned long long gone_before = free_blocks();
  CHECK(setxattr(ROOT "/xattr-gone", "user.big", value, 400, 0) == 0);
  CHECK(free_blocks() + 1 == gone_before);
  CHECK(unlink(ROOT "/xattr-gone") == 0 && free_blocks() == gone_before);

  /* 13. Repertoire indexe (htree) : 4000 entrees, decoupages de feuilles et,
   * avec des blocs de 1 Kio, un niveau de noeuds sous la racine. */
  CHECK(mkdir(ROOT "/htree", 0755) == 0);
  for (int i = 0; i < 4000; i++) {
    snprintf(name, sizeof(name), ROOT "/htree/f%05d-%x", i, i * 2654435761u);
    fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && close(fd) == 0);
  }
  CHECK(count_entries(ROOT "/htree") == 4000);
  for (int i = 0; i < 4000; i += 7) {
    snprintf(name, sizeof(name), ROOT "/htree/f%05d-%x", i, i * 2654435761u);
    CHECK(stat(name, &metadata) == 0 && S_ISREG(metadata.st_mode));
  }
  for (int i = 0; i < 4000; i += 3) {
    snprintf(name, sizeof(name), ROOT "/htree/f%05d-%x", i, i * 2654435761u);
    CHECK(unlink(name) == 0);
  }
  for (int i = 0; i < 4000; i++) {
    snprintf(name, sizeof(name), ROOT "/htree/f%05d-%x", i, i * 2654435761u);
    int exists = stat(name, &metadata) == 0;
    CHECK(exists == (i % 3 != 0));
  }
  CHECK(open(ROOT "/htree/absent", O_RDONLY) == -1 && errno == ENOENT);
  CHECK(rename(ROOT "/htree/f00001-9e3779b1", ROOT "/htree/renamed") == 0);
  CHECK(stat(ROOT "/htree/renamed", &metadata) == 0);
  CHECK(mkdir(ROOT "/htree/sub", 0755) == 0 && rename(ROOT "/htree/sub", ROOT "/b/sub") == 0);
  CHECK(stat(ROOT "/b/sub/..", &metadata) == 0 && stat(ROOT "/b", &b_metadata) == 0 &&
        metadata.st_ino == b_metadata.st_ino);

  /* 14. fallocate : extents "unwritten" relus comme des zeros. */
  int prealloc = open(ROOT "/prealloc", O_CREAT | O_EXCL | O_RDWR, 0644);
  CHECK(prealloc >= 0);
  unsigned long long prealloc_before = free_blocks();
  CHECK(posix_fallocate(prealloc, 0, 1 << 20) == 0);
  CHECK(fstat(prealloc, &metadata) == 0 && metadata.st_size == (1 << 20) &&
        metadata.st_blocks >= (1 << 20) / 512);
  CHECK(free_blocks() + (1u << 20) / info.f_bsize <= prealloc_before);
  CHECK(all_zero(prealloc, 0, 1 << 20));
  CHECK(fill(prealloc, 7, 300000, 5000) == 0);
  CHECK(verify(prealloc, 7, 300000, 5000) == 0);
  CHECK(all_zero(prealloc, 290000, 10000) && all_zero(prealloc, 305000, 10000));
  int64_t blocks_before = metadata.st_blocks;
  CHECK(fallocate(prealloc, FALLOC_FL_KEEP_SIZE, 2 << 20, 1 << 20) == 0);
  CHECK(fstat(prealloc, &metadata) == 0 && metadata.st_size == (1 << 20) &&
        metadata.st_blocks >= blocks_before + (1 << 20) / 512);
  CHECK(fallocate(prealloc, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 4096) == -1 &&
        errno == EOPNOTSUPP);
  CHECK(fallocate(prealloc, 0, 0, 0) == -1 && errno == EINVAL);
  CHECK(ftruncate(prealloc, 4 << 20) == 0);
  CHECK(all_zero(prealloc, 2 << 20, 1 << 20) && verify(prealloc, 7, 300000, 5000) == 0);
  CHECK(close(prealloc) == 0);

  /* Nettoyage partiel : le reste est laisse pour e2fsck sur l'hote. */
  for (int i = 1; i < 300; i += 4) {
    snprintf(name, sizeof(name), ROOT "/a/entry-with-a-fairly-long-name-%04d", i);
    CHECK(unlink(name) == 0);
  }
  CHECK(rmdir(ROOT "/b/full/inner") == 0 && rmdir(ROOT "/b/full") == 0);
  fd = open(ROOT "/sync-marker", O_CREAT | O_EXCL | O_WRONLY, 0644);
  CHECK(fd >= 0 && write(fd, "ext4", 4) == 4 && fsync(fd) == 0 && close(fd) == 0);
  puts("ext4-test: PASS");
  return 0;
}
