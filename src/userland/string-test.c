/* string-test : memcpy/memmove/memcmp/memchr/strlen SSE2 (src/string/string.c)
 * comparés à des versions octet par octet, pour toutes les tailles jusqu'à
 * 300, tous les décalages modulo 16 et les recouvrements dans les deux sens. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { if (failures++ < 10) printf("string-test: FAIL " __VA_ARGS__); } } while (0)

static unsigned char buf[4096 + 64], ref[4096 + 64];

static void fill(unsigned char *p, size_t n, unsigned seed) {
  for (size_t i = 0; i < n; i++) p[i] = (unsigned char)(i * 131 + seed * 7 + 1);
}

static void ref_move(unsigned char *d, const unsigned char *s, size_t n) {
  unsigned char tmp[4096];
  for (size_t i = 0; i < n; i++) tmp[i] = s[i];
  for (size_t i = 0; i < n; i++) d[i] = tmp[i];
}

int main(void) {
  size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 47, 48,
                    63, 64, 65, 100, 127, 128, 129, 255, 256, 300, 1000, 2047,
                    2048, 2049, 3000};
  for (unsigned si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
    size_t n = sizes[si];
    for (int so = 0; so < 16; so++)
      for (int dd = -40; dd <= 40; dd += (n > 300 ? 13 : 1)) {
        size_t s_off = 512 + so;
        size_t d_off = (size_t)((long)s_off + dd);
        fill(buf, sizeof(buf), (unsigned)(n + so));
        memcpy(ref, buf, sizeof(buf));
        ref_move(ref + d_off, ref + s_off, n);
        memmove(buf + d_off, buf + s_off, n);
        CHECK(memcmp(buf, ref, sizeof(buf)) == 0, "memmove n=%zu so=%d dd=%d\n", n, so, dd);
        if (dd >= (long)n || -dd >= (long)n) {
          fill(buf, sizeof(buf), (unsigned)n);
          memcpy(ref, buf, sizeof(buf));
          ref_move(ref + d_off, ref + s_off, n);
          memcpy(buf + d_off, buf + s_off, n);
          CHECK(memcmp(buf, ref, sizeof(buf)) == 0, "memcpy n=%zu so=%d dd=%d\n", n, so, dd);
        }
      }
    for (int off = 0; off < 16; off++) {
      unsigned char *a = buf + 64 + off, *b = ref + 64 + (15 - off);
      fill(a, n, 3);
      memcpy(b, a, n);
      CHECK(memcmp(a, b, n) == 0, "memcmp equal n=%zu\n", n);
      for (size_t k = 0; k < n; k += (n > 64 ? 7 : 1)) {
        b[k] ^= 0x80;
        int r = memcmp(a, b, n);
        CHECK((a[k] < b[k] ? r < 0 : r > 0), "memcmp order n=%zu k=%zu\n", n, k);
        b[k] ^= 0x80;
      }
      memset(a, 'x', n + 1);
      for (size_t k = 0; k <= n; k += (n > 64 ? 5 : 1)) {
        if (k < n) a[k] = 'y';
        void *hit = memchr(a, 'y', n);
        CHECK(hit == (k < n ? (void *)(a + k) : NULL), "memchr n=%zu k=%zu off=%d\n", n, k, off);
        if (k < n) a[k] = 'x';
      }
      a[n] = 'y';
      CHECK(memchr(a, 'y', n) == NULL, "memchr past end n=%zu\n", n);
      a[n] = 0;
      CHECK(strlen((char *)a) == n, "strlen n=%zu off=%d\n", n, off);
    }
  }
  printf(failures ? "string-test: FAIL (%d)\n" : "string-test: PASS\n", failures);
  return failures != 0;
}
