/* src/userland/libc/src/string/string.c - String utilities implementation */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>



int strcmp(const char *s1, const char *s2) {
  while (*s1 && (*s1 == *s2)) {
    s1++;
    s2++;
  }
  return *(unsigned char *)s1 - *(unsigned char *)s2;
}

int strncmp(const char *s1, const char *s2, size_t n) {
  while (n && *s1 && (*s1 == *s2)) {
    s1++;
    s2++;
    n--;
  }
  if (n == 0) {
    return 0;
  }
  return *(unsigned char *)s1 - *(unsigned char *)s2;
}

char *strcpy(char *dest, const char *src) {
  char *ret = dest;
  while ((*dest++ = *src++))
    ;
  return ret;
}

char *strncpy(char *dest, const char *src, size_t n) {
  /* Exactement n octets ecrits : la copie du NUL compte dans n. */
  size_t i = 0;
  for (; i < n && src[i]; i++) {
    dest[i] = src[i];
  }
  for (; i < n; i++) {
    dest[i] = '\0';
  }
  return dest;
}

char *strcat(char *dest, const char *src) {
  char *ret = dest;
  while (*dest) {
    dest++;
  }
  while ((*dest++ = *src++))
    ;
  return ret;
}

char *strncat(char *dest, const char *src, size_t n) {
  char *ret = dest;
  while (*dest)
    dest++;
  /* Au plus n octets de src puis un seul NUL. */
  while (n && *src) {
    *dest++ = *src++;
    n--;
  }
  *dest = '\0';
  return ret;
}

char *strtok_r(char *str, const char *delim, char **saveptr) {
  char *token_start;
  if (str == NULL) {
    str = *saveptr;
  }
  if (str == NULL) {
    return NULL;
  }
  while (*str) {
    if (strchr(delim, *str) == NULL) {
      break;
    }
    str++;
  }
  if (*str == '\0') {
    *saveptr = NULL;
    return NULL;
  }
  token_start = str;
  while (*str) {
    if (strchr(delim, *str) != NULL) {
      *str = '\0';
      *saveptr = str + 1;
      return token_start;
    }
    str++;
  }
  *saveptr = NULL;
  return token_start;
}

char *strtok(char *str, const char *delim) {
  static char *saveptr = NULL;
  return strtok_r(str, delim, &saveptr);
}

/* Cache CPU feature detection: ERMS = Enhanced REP MOVSB/STOSB. */
static int cpu_has_erms(void) {
  static int cached = -1;
  if (cached >= 0)
    return cached;

  uint32_t eax, ebx, ecx, edx;
  __asm__ volatile("cpuid"
                   : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(0), "c"(0));

  if (eax < 7) {
    cached = 0;
    return cached;
  }

  __asm__ volatile("cpuid"
                   : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                   : "a"(7), "c"(0));
  cached = (ebx & (1u << 9)) ? 1 : 0;
  return cached;
}

void *memset(void *ptr, int value, size_t n) {
  void *ret = ptr;
  uint8_t *dst = (uint8_t *)ptr;

  if (n >= 64 && cpu_has_erms()) {
    size_t count = n;
    __asm__ volatile("cld; rep stosb"
                     : "+D"(dst), "+c"(count)
                     : "a"((uint8_t)value)
                     : "memory", "cc");
    return ret;
  }

  if (n >= 16) {
    uint64_t byte = (uint8_t)value;
    uint64_t pattern = byte * 0x0101010101010101ULL;
    uint64_t *dst64 = (uint64_t *)dst;
    size_t qwords = n / 8;
    __asm__ volatile("cld; rep stosq"
                     : "+D"(dst64), "+c"(qwords)
                     : "a"(pattern)
                     : "memory", "cc");
    dst = (uint8_t *)dst64;
    n &= 7;
  }

  while (n--)
    *dst++ = (uint8_t)value;
  return ret;
}

/* Copies et recherches SSE2 (ligne de base x86-64), façon musl/glibc :
 * petites tailles par chargements chevauchants sans boucle, grandes par
 * blocs de 16 octets ou rep movsb (ERMS). Chromium passe une grande part de
 * son temps CPU dans memcpy/memmove (vecteurs WTF/std, tampons réseau). */
#include <emmintrin.h>

typedef uint64_t u64_unaligned __attribute__((may_alias, aligned(1)));
typedef uint32_t u32_unaligned __attribute__((may_alias, aligned(1)));
typedef uint16_t u16_unaligned __attribute__((may_alias, aligned(1)));

static inline __m128i load16(const unsigned char *p) {
  return _mm_loadu_si128((const __m128i *)p);
}
static inline void store16(unsigned char *p, __m128i v) {
  _mm_storeu_si128((__m128i *)p, v);
}

/* n <= 32 : tout est lu avant d'écrire, donc sûr même en recouvrement. */
static inline void copy_small(unsigned char *d, const unsigned char *s,
                              size_t n) {
  if (n >= 16) {
    __m128i a = load16(s), b = load16(s + n - 16);
    store16(d, a);
    store16(d + n - 16, b);
  } else if (n >= 8) {
    uint64_t a = *(const u64_unaligned *)s;
    uint64_t b = *(const u64_unaligned *)(s + n - 8);
    *(u64_unaligned *)d = a;
    *(u64_unaligned *)(d + n - 8) = b;
  } else if (n >= 4) {
    uint32_t a = *(const u32_unaligned *)s;
    uint32_t b = *(const u32_unaligned *)(s + n - 4);
    *(u32_unaligned *)d = a;
    *(u32_unaligned *)(d + n - 4) = b;
  } else if (n >= 2) {
    uint16_t a = *(const u16_unaligned *)s;
    uint16_t b = *(const u16_unaligned *)(s + n - 2);
    *(u16_unaligned *)d = a;
    *(u16_unaligned *)(d + n - 2) = b;
  } else if (n) {
    *d = *s;
  }
}

/* Copie vers le haut, sûre si d <= s (le dernier bloc est lu en premier). */
__attribute__((optimize("no-tree-loop-distribute-patterns"))) static void copy_forward(unsigned char *d, const unsigned char *s,
                              size_t n) {
  if (n >= 2048 && cpu_has_erms()) {
    __asm__ volatile("cld; rep movsb"
                     : "+D"(d), "+S"(s), "+c"(n)
                     :
                     : "memory", "cc");
    return;
  }
  __m128i tail = load16(s + n - 16);
  unsigned char *end = d + n - 16;
  while (d < end) {
    __m128i a = load16(s);
    store16(d, a);
    d += 16;
    s += 16;
  }
  store16(end, tail);
}

/* Copie vers le bas, sûre si d > s (le premier bloc est lu en premier). */
__attribute__((optimize("no-tree-loop-distribute-patterns"))) static void copy_backward(unsigned char *d, const unsigned char *s,
                               size_t n) {
  __m128i head = load16(s);
  unsigned char *start = d;
  d += n;
  s += n;
  while (d > start + 16) {
    d -= 16;
    s -= 16;
    __m128i a = load16(s);
    store16(d, a);
  }
  store16(start, head);
}

__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memcpy(void *dest, const void *src, size_t n) {
  if (n <= 32) copy_small(dest, src, n);
  else copy_forward(dest, src, n);
  return dest;
}

__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memmove(void *dest, const void *src, size_t n) {
  unsigned char *d = dest;
  const unsigned char *s = src;
  if (n <= 32) copy_small(d, s, n);
  else if ((uintptr_t)d - (uintptr_t)s >= n) copy_forward(d, s, n);
  else copy_backward(d, s, n);
  return dest;
}

__attribute__((optimize("no-tree-loop-distribute-patterns"))) int memcmp(const void *s1, const void *s2, size_t n) {
  const unsigned char *a = s1, *b = s2;
  while (n >= 16) {
    unsigned mask = (unsigned)_mm_movemask_epi8(
        _mm_cmpeq_epi8(load16(a), load16(b)));
    if (mask != 0xFFFF) {
      unsigned i = (unsigned)__builtin_ctz(~mask);
      return a[i] - b[i];
    }
    a += 16;
    b += 16;
    n -= 16;
  }
  while (n--) {
    if (*a != *b) return *a - *b;
    a++;
    b++;
  }
  return 0;
}

/* Lectures alignées sur 16 octets : jamais à cheval sur une page. */
__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memchr(const void *ptr, int c, size_t n) {
  const unsigned char *p = ptr;
  if (!n) return NULL;
  __m128i needle = _mm_set1_epi8((char)c);
  uintptr_t offset = (uintptr_t)p & 15;
  const unsigned char *block = p - offset;
  unsigned mask = (unsigned)_mm_movemask_epi8(
                      _mm_cmpeq_epi8(_mm_load_si128((const __m128i *)block), needle))
                  >> offset;
  size_t avail = 16 - offset;
  for (;;) {
    if (mask) {
      size_t i = (size_t)__builtin_ctz(mask);
      return i < n ? (void *)(p + i) : NULL;
    }
    if (n <= avail) return NULL;
    n -= avail;
    p += avail;
    avail = 16;
    mask = (unsigned)_mm_movemask_epi8(
        _mm_cmpeq_epi8(_mm_load_si128((const __m128i *)p), needle));
  }
}

__attribute__((optimize("no-tree-loop-distribute-patterns"))) size_t strlen(const char *str) {
  const __m128i zero = _mm_setzero_si128();
  uintptr_t offset = (uintptr_t)str & 15;
  const char *block = str - offset;
  unsigned mask = (unsigned)_mm_movemask_epi8(
                      _mm_cmpeq_epi8(_mm_load_si128((const __m128i *)block), zero))
                  >> offset;
  if (mask) return (size_t)__builtin_ctz(mask);
  for (;;) {
    block += 16;
    mask = (unsigned)_mm_movemask_epi8(
        _mm_cmpeq_epi8(_mm_load_si128((const __m128i *)block), zero));
    if (mask) return (size_t)(block - str) + (size_t)__builtin_ctz(mask);
  }
}






char *strchr(const char *str, int c) {
  while (*str != (char)c) {
    if (*str == '\0')
      return NULL;
    str++;
  }
  return (char *)str;
}

char *strrchr(const char *str, int c) {
  char *last = NULL;
  while (*str != '\0') {
    if (*str == (char)c) {
      last = (char *)str;
    }
    str++;
  }
  if ((char)c == '\0') {
    return (char *)str;
  }
  return last;
}

char *strstr(const char *haystack, const char *needle) {
  if (*needle == '\0')
    return (char *)haystack;
  while (*haystack != '\0') {
    const char *h = haystack;
    const char *n = needle;
    while (*n != '\0' && *h == *n) {
      h++;
      n++;
    }
    if (*n == '\0')
      return (char *)haystack;
    haystack++;
  }
  return NULL;
}

char *strdup(const char *str) {
  size_t len = strlen(str) + 1;
  char *new_str = malloc(len);
  if (new_str) {
    memcpy(new_str, str, len);
  }
  return new_str;
}


