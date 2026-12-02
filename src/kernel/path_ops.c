#include "path_ops.h"
#include "process.h"
#include "uaccess.h"
#include "native_network_cleanup.h"
#include "../fs/file.h"
#include "../fs/vfs.h"
#include "../include/errno.h"
#include "../include/fcntl.h"
#include "../include/path_abi.h"
#include "../include/string.h"
#include "../mm/kheap.h"

static int copy_path(char* output, const char* input) {
  int error = copy_string_from_user(output, input, VFS_MAX_PATH);
  if (error) return error;
  return *output ? 0 : -ENOENT;
}

/* Chemin canonique d'un chemin absolu : resout ".", ".." et les liens
 * symboliques composant par composant (au plus 40 liens). */
static int resolve_realpath(const char* raw, char* output) {
  char* work = kmalloc(3 * VFS_MAX_PATH);
  if (!work) return -ENOMEM;
  char* target = work + VFS_MAX_PATH;
  char* candidate = work + 2 * VFS_MAX_PATH;
  size_t raw_length = strlen(raw);
  if (raw_length >= VFS_MAX_PATH) { kfree(work); return -ENAMETOOLONG; }
  memcpy(work, raw, raw_length + 1);
  size_t used = 1;
  output[0] = '/';
  output[1] = 0;
  int links = 0, result = 0;
  const char* cursor = work;
  while (*cursor) {
    while (*cursor == '/') ++cursor;
    const char* start = cursor;
    while (*cursor && *cursor != '/') ++cursor;
    size_t size = (size_t)(cursor - start);
    if (!size || (size == 1 && start[0] == '.')) continue;
    if (size == 2 && start[0] == '.' && start[1] == '.') {
      while (used > 1 && output[used - 1] != '/') --used;
      if (used > 1) --used;
      output[used] = 0;
      continue;
    }
    if (used + 1 + size >= VFS_MAX_PATH) { result = -ENAMETOOLONG; break; }
    memcpy(candidate, output, used);
    size_t length = used;
    if (length > 1) candidate[length++] = '/';
    memcpy(candidate + length, start, size);
    length += size;
    candidate[length] = 0;
    struct stat metadata;
    result = vfs_stat_at(NULL, candidate, &metadata, ALOS_STAT_NOFOLLOW);
    if (result) break;
    if ((metadata.st_mode & 0xF000) == 0xA000) {
      if (++links > 40) { result = -ELOOP; break; }
      int count = vfs_readlink_at(NULL, candidate, target, VFS_MAX_PATH - 1);
      if (count < 0) { result = count; break; }
      if (!count) { result = -ENOENT; break; }
      size_t rest = strlen(cursor);
      if ((size_t)count + 1 + rest >= VFS_MAX_PATH) { result = -ENAMETOOLONG; break; }
      /* candidate sert de tampon pour le reste du chemin. */
      memcpy(candidate, cursor, rest + 1);
      memcpy(work, target, (size_t)count);
      work[count] = '/';
      memcpy(work + count + 1, candidate, rest + 1);
      if (work[0] == '/') { used = 1; output[1] = 0; }
      cursor = work;
      continue;
    }
    memcpy(output, candidate, length + 1);
    used = length;
  }
  kfree(work);
  return result;
}

/* Attributs etendus : copie de la requete, du nom et de la valeur. */
static int64_t xattr_call(vfs_node_t* anchor, const char* path, uint64_t flags,
                          uint64_t argument) {
  if (flags & ~(uint64_t)(ALOS_XATTR_NOFOLLOW | ALOS_XATTR_FD)) return -EINVAL;
  alos_xattr_request_t request;
  if (copy_from_user(&request, (const void*)argument, sizeof(request))) return -EFAULT;
  if (request.op < ALOS_XATTR_GET || request.op > ALOS_XATTR_REMOVE) return -EINVAL;
  if (request.flags & ~3u) return -EINVAL;
  if (request.op == ALOS_XATTR_SET && request.size > ALOS_XATTR_MAX_VALUE) return -E2BIG;
  uint32_t size = request.size > ALOS_XATTR_MAX_VALUE ? ALOS_XATTR_MAX_VALUE
                                                       : (uint32_t)request.size;
  if (request.op == ALOS_XATTR_REMOVE) size = 0;
  char name[288];
  name[0] = 0;
  if (request.op != ALOS_XATTR_LIST) {
    int error = copy_string_from_user(name, request.name, sizeof(name));
    if (error) return error == -ENAMETOOLONG ? -ERANGE : error;
    if (!name[0]) return -EINVAL;
  }
  uint8_t* buffer = kmalloc(size ? size : 1);
  if (!buffer) return -ENOMEM;
  int64_t result = 0;
  if (request.op == ALOS_XATTR_SET && size && copy_from_user(buffer, request.value, size))
    result = -EFAULT;
  if (!result)
    result = vfs_xattr_at(anchor, path, (flags & ALOS_XATTR_NOFOLLOW) != 0, (int)request.op,
                          name, buffer, size, (int)request.flags);
  if (result > 0 && size &&
      (request.op == ALOS_XATTR_GET || request.op == ALOS_XATTR_LIST) &&
      copy_to_user(request.value, buffer, (size_t)result)) result = -EFAULT;
  kfree(buffer);
  return result;
}

int64_t native_path_call(int op, int dirfd, const char* user_path, uint64_t flags,
                         uint64_t argument, uint64_t count) {
  if (op < ALOS_PATH_OPEN || op > ALOS_PATH_XATTR) return -EINVAL;
  if ((op == ALOS_PATH_OPEN || op == ALOS_PATH_STAT ||
       op == ALOS_PATH_UNLINK || op == ALOS_PATH_CHMOD) && flags > UINT32_MAX)
    return -EINVAL;
  process_t* process = process_current();
  if (!process) return -ESRCH;
  if (op == ALOS_PATH_XATTR && (flags & ALOS_XATTR_FD)) {
    /* f*xattr : le descripteur lui-meme, fichier ou repertoire. */
    open_file_description_t* file = file_table_acquire(process->fd_table, dirfd);
    if (!file) return -EBADF;
    int64_t result = file->type == FILE_TYPE_FILE && file->vfs_node
        ? xattr_call(file->vfs_node, NULL, flags, argument) : -ENOTSUP;
    file_description_release(file);
    return result;
  }
  char* storage = kmalloc(4 * VFS_MAX_PATH);
  if (!storage) return -ENOMEM;
  char* path = storage;
  char* second = storage + VFS_MAX_PATH;
  char* output = storage + 2 * VFS_MAX_PATH;
  char* cwd = storage + 3 * VFS_MAX_PATH;
  int64_t result = copy_path(path, user_path);
  open_file_description_t* directory = NULL;
  vfs_node_t* anchor = NULL;
  if (result) goto release;
  if (op == ALOS_PATH_RENAME || op == ALOS_PATH_SYMLINK || op == ALOS_PATH_LINK) {
    result = copy_path(second, (const char*)argument);
    if (result) goto release;
  }
  size_t cwd_length = 0;
  while (cwd_length < sizeof(process->cwd) && process->cwd[cwd_length]) ++cwd_length;
  if (cwd_length == sizeof(process->cwd)) { result = -EIO; goto release; }
  memcpy(cwd, process->cwd, cwd_length + 1);
  bool relative = path[0] != '/' ||
      ((op == ALOS_PATH_RENAME || op == ALOS_PATH_LINK) && second[0] != '/');
  if (relative) {
    if (dirfd == AT_FDCWD) {
      vfs_node_t* node = NULL;
      result = vfs_open_checked(cwd, O_RDONLY, &node);
      if (result) goto release;
      directory = file_description_create(FILE_TYPE_FILE, O_RDONLY, node);
      if (!directory) { vfs_close(node); result = -ENOMEM; goto release; }
    } else directory = file_table_acquire(process->fd_table, dirfd);
    if (!directory) { result = -EBADF; goto release; }
    if (directory->type != FILE_TYPE_FILE ||
        ((vfs_node_t*)directory->vfs_node)->type != VFS_DIRECTORY) {
      result = -ENOTDIR;
      goto release;
    }
    anchor = directory->vfs_node;
  }
  native_network_resources_t held = {.description = directory, .allocation1 = storage};
  native_network_resources_register(&held);
  switch (op) {
  case ALOS_PATH_OPEN:
    result = file_table_open_at_mode(process->fd_table, anchor, path,
                                     (uint32_t)flags, (uint32_t)argument);
    break;
  case ALOS_PATH_STAT: {
    if (flags & ~AT_SYMLINK_NOFOLLOW) { result = -EINVAL; break; }
    struct stat metadata;
    result = vfs_stat_at(anchor, path, &metadata,
                         (flags & AT_SYMLINK_NOFOLLOW) ? ALOS_STAT_NOFOLLOW : 0);
    if (!result && copy_to_user((void*)argument, &metadata, sizeof(metadata))) result = -EFAULT;
    break;
  }
  case ALOS_PATH_UNLINK:
    result = vfs_unlink_at(anchor, path, (int)flags);
    break;
  case ALOS_PATH_REALPATH: {
    struct stat metadata;
    result = vfs_stat_at(anchor, path, &metadata, 0);
    if (result) break;
    const char* raw = path;
    if (path[0] != '/') {
      size_t path_length = strlen(path);
      if (cwd_length + 1 + path_length >= VFS_MAX_PATH) { result = -ENAMETOOLONG; break; }
      memcpy(second, cwd, cwd_length);
      second[cwd_length] = '/';
      memcpy(second + cwd_length + 1, path, path_length + 1);
      raw = second;
    }
    /* ".." s'applique au chemin physique deja resolu, comme sous Linux. */
    result = resolve_realpath(raw, output);
    if (!result && copy_to_user((void*)argument, output, strlen(output) + 1)) result = -EFAULT;
    break;
  }
  case ALOS_PATH_CHMOD: {
    struct stat metadata;
    result = vfs_stat_at(anchor, path, &metadata, 0);
    /* L'identite et les autorisations ne sont pas enforcees : ne pas vendre
     * une protection POSIX en ne changeant que des bits sur disque. */
    if (!result) result = -ENOTSUP;
    break;
  }
  case ALOS_PATH_SYMLINK:
    result = vfs_symlink_at(anchor, path, second);
    break;
  case ALOS_PATH_READLINK:
    if (!count) { result = -EINVAL; break; }
    result = vfs_readlink_at(anchor, path, output,
                             count < VFS_MAX_PATH ? (uint32_t)count : VFS_MAX_PATH);
    if (result >= 0 && copy_to_user((void*)argument, output, (size_t)result)) result = -EFAULT;
    break;
  case ALOS_PATH_RENAME: {
    /* Les cwd sont des chemins : un repertoire renomme doit les entrainer.
     * Les chemins physiques ne sont connus que sans descripteur d'ancrage. */
    struct stat metadata;
    char* moved = NULL;
    bool directory = !vfs_stat_at(anchor, path, &metadata, ALOS_STAT_NOFOLLOW) &&
                     (metadata.st_mode & 0xF000) == 0x4000;
    bool absolute = (path[0] == '/' || dirfd == AT_FDCWD) &&
                    (second[0] == '/' || dirfd == AT_FDCWD);
    if (directory && absolute) {
      moved = kmalloc(2 * VFS_MAX_PATH);
      if (moved) {
        const char* raw = path;
        if (path[0] != '/') {
          size_t length = strlen(path);
          if (cwd_length + 1 + length >= VFS_MAX_PATH) { kfree(moved); moved = NULL; }
          else {
            memcpy(output, cwd, cwd_length);
            output[cwd_length] = '/';
            memcpy(output + cwd_length + 1, path, length + 1);
            raw = output;
          }
        }
        if (moved && resolve_realpath(raw, moved)) { kfree(moved); moved = NULL; }
      }
    }
    result = vfs_rename_at(anchor, path, second);
    if (!result && moved) {
      const char* raw = second;
      size_t length = strlen(second);
      if (second[0] != '/' && cwd_length + 1 + length < VFS_MAX_PATH) {
        memcpy(output, cwd, cwd_length);
        output[cwd_length] = '/';
        memcpy(output + cwd_length + 1, second, length + 1);
        raw = output;
      }
      if ((raw[0] == '/') && !resolve_realpath(raw, moved + VFS_MAX_PATH))
        process_rename_cwds(moved, moved + VFS_MAX_PATH);
    }
    if (moved) kfree(moved);
    break;
  }
  case ALOS_PATH_XATTR:
    result = xattr_call(anchor, path, flags, argument);
    break;
  case ALOS_PATH_LINK:
    /* Comme linkat sans AT_SYMLINK_FOLLOW : le lien vise l'entree elle-meme. */
    if (flags) { result = -EINVAL; break; }
    result = vfs_link_at(anchor, path, second);
    break;
  case ALOS_PATH_NAME_MAX: {
    struct stat metadata;
    result = vfs_stat_at(anchor, path, &metadata, 0);
    if (!result) result = VFS_MAX_NAME;
    break;
  }
  }
  native_network_resources_unregister(&held);
release:
  file_description_release(directory);
  kfree(storage);
  return result;
}
