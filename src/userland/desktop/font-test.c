/* Regression native du rendu de texte du desktop. */
#include "desktop.h"
#include "font.h"
#include "../gui/freetype_wrapper.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WIDTH 240
#define HEIGHT 64
#define TEXT_X 10
#define TEXT_Y 10
#define BACKGROUND 0xFF22384BU

desktop_t g_desktop;
static uint32_t first[WIDTH * HEIGHT];
static uint32_t second[WIDTH * HEIGHT];
static int failures;

static void check(const char *name, bool condition) {
  printf("%s desktop-font: %s\n", condition ? "PASS" : "FAIL", name);
  if (!condition) failures++;
}

static void draw(uint32_t *buffer, const char *text, uint32_t max_width,
                 bool ellipsis) {
  for (size_t i = 0; i < WIDTH * HEIGHT; i++) buffer[i] = BACKGROUND;
  g_desktop.backbuffer = buffer;
  desktop_draw_text(TEXT_X, TEXT_Y, text, 0xFFF4F8FAU, max_width, ellipsis,
                    DESKTOP_FONT_REGULAR);
}

static bool same_output(const char *a, const char *b, uint32_t max_width,
                        bool ellipsis_a) {
  draw(first, a, max_width, ellipsis_a);
  draw(second, b, max_width, false);
  return memcmp(first, second, sizeof(first)) == 0;
}

static bool inside_clip(uint32_t max_width) {
  bool drawn = false;
  draw(first, "MMMMMMMMMMMMMMMM", max_width, true);
  for (uint32_t y = 0; y < HEIGHT; y++) {
    for (uint32_t x = 0; x < WIDTH; x++) {
      if (first[y * WIDTH + x] == BACKGROUND) continue;
      drawn = true;
      if (x < TEXT_X || x >= TEXT_X + max_width || y < TEXT_Y ||
          y >= TEXT_Y + 19) {
        return false;
      }
    }
  }
  return drawn;
}

static ft_font_t *load_reference(uint8_t **font_data) {
  int fd = open("/share/fonts/GeomTechSans-Regular.ttf", O_RDONLY);
  if (fd < 0) return NULL;
  struct stat info;
  if (fstat(fd, &info) != 0 || info.st_size <= 0 ||
      (uint64_t)info.st_size > 2U * 1024U * 1024U) {
    close(fd);
    return NULL;
  }
  size_t size = (size_t)info.st_size;
  uint8_t *data = (uint8_t *)malloc(size);
  if (data == NULL) {
    close(fd);
    return NULL;
  }
  size_t offset = 0;
  while (offset < size) {
    ssize_t count = read(fd, data + offset, size - offset);
    if (count <= 0) {
      free(data);
      close(fd);
      return NULL;
    }
    offset += (size_t)count;
  }
  close(fd);
  ft_font_t *font = ft_load_font_from_memory(data, size, 14);
  if (font == NULL) {
    free(data);
    return NULL;
  }
  ft_set_hinting(font, false);
  *font_data = data;
  return font;
}

int main(int argc, char **argv) {
  bool fallback = argc > 1 && strcmp(argv[1], "fallback") == 0;
  memset(&g_desktop, 0, sizeof(g_desktop));
  g_desktop.framebuffer.width = WIDTH;
  g_desktop.framebuffer.height = HEIGHT;
  desktop_font_init();

  check("UTF-8 valide ou repli bitmap",
        same_output("Caf\303\251", "Caf?", 160, false) == fallback);
  check("octet UTF-8 invalide", same_output("X\303Y", "X?Y", 160, false));
  check("UTF-8 tronque", same_output("X\342\202", "X??", 160, false));
  check("UTF-8 surlong", same_output("\300\200", "??", 160, false));
  check("glyphe absent", same_output("\364\217\277\277", "?", 160, false));

  int32_t accent_advance = 8;
  int32_t letter_advance = 8;
  int32_t dot_advance = 8;
  uint8_t *font_data = NULL;
  ft_font_t *font = fallback ? NULL : load_reference(&font_data);
  if (!fallback) {
    ft_glyph_metrics_t accent, letter, dot;
    bool metrics = font != NULL &&
                   ft_get_glyph_metrics(font, 0xE9, &accent) == 0 &&
                   ft_get_glyph_metrics(font, 'W', &letter) == 0 &&
                   ft_get_glyph_metrics(font, '.', &dot) == 0;
    check("metriques GeomTech Sans", metrics);
    if (metrics) {
      accent_advance = accent.advance;
      letter_advance = letter.advance;
      dot_advance = dot.advance;
    }
  }
  uint32_t max_width =
      (uint32_t)(accent_advance + letter_advance + 3 * dot_advance);
  check("ellipsis proportionnelle et UTF-8",
        same_output("\303\251WWWWWWWWWWWW", "\303\251W...", max_width, true));
  check("dessin borne au rectangle", inside_clip(max_width));

  ft_free_font(font);
  free(font_data);
  desktop_font_shutdown();
  printf("desktop-font-test: %s\n", failures ? "FAILED" : "OK");
  return failures ? 1 : 0;
}
