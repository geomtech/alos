#ifndef ALOS_PATH_ABI_H
#define ALOS_PATH_ABI_H
#define ALOS_PATH_OPEN 1
#define ALOS_PATH_STAT 2
#define ALOS_PATH_UNLINK 3
#define ALOS_PATH_REALPATH 4
#define ALOS_PATH_CHMOD 5
#define ALOS_PATH_SYMLINK 6
#define ALOS_PATH_READLINK 7
#define ALOS_PATH_RENAME 8
#define ALOS_PATH_NAME_MAX 9
#define ALOS_PATH_LINK 10
#define ALOS_PATH_XATTR 11
/* flags de ALOS_PATH_XATTR */
#define ALOS_XATTR_NOFOLLOW 1
#define ALOS_XATTR_FD 2       /* chemin ignore : agit sur dirfd */
#define ALOS_XATTR_GET 1
#define ALOS_XATTR_SET 2
#define ALOS_XATTR_LIST 3
#define ALOS_XATTR_REMOVE 4
#define ALOS_XATTR_MAX_VALUE 65536
typedef struct {
  const char* name;
  void* value;
  unsigned long long size;
  unsigned int op;
  unsigned int flags;   /* XATTR_CREATE / XATTR_REPLACE */
} alos_xattr_request_t;
#endif
