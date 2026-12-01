/* src/userland/desktop/font.c - Polices du serveur de bureau */
#include "desktop.h"
#include "font.h"
#include "../gui/freetype_wrapper.h"
#include "../gui/render.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define REGULAR_FONT "/share/fonts/GeomTechSans-Regular.ttf"
#define SEMIBOLD_FONT "/share/fonts/GeomTechSans-Semibold.ttf"
#define MAX_FONT_BYTES (2U * 1024U * 1024U)

extern const uint8_t roboto_font_8x16[];

static uint8_t *regular_data;
static uint8_t *semibold_data;
static ft_font_t *regular_font;
static ft_font_t *semibold_font;
static ft_font_t *large_font;
static bool freetype_started;

static uint8_t *read_font(const char *path, size_t *length) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return NULL;
  struct stat info;
  if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
      (uint64_t)info.st_size > MAX_FONT_BYTES) {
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
  *length = size;
  return data;
}

void desktop_font_init(void) {
  if (ft_init() != 0) {
    printf("gui: FreeType unavailable, using bitmap font\n");
    return;
  }
  freetype_started = true;

  size_t regular_size = 0;
  regular_data = read_font(REGULAR_FONT, &regular_size);
  if (regular_data != NULL) {
    regular_font = ft_load_font_from_memory(regular_data, regular_size, 14);
    ft_set_hinting(regular_font, false);
  }
  if (regular_font == NULL) {
    printf("gui: GeomTech Sans Regular unavailable, using bitmap font\n");
    desktop_font_shutdown();
    return;
  }

  size_t semibold_size = 0;
  semibold_data = read_font(SEMIBOLD_FONT, &semibold_size);
  if (semibold_data != NULL) {
    semibold_font = ft_load_font_from_memory(semibold_data, semibold_size, 14);
    if (semibold_font != NULL) {
      ft_set_hinting(semibold_font, false);
      large_font = ft_load_font_from_memory(semibold_data, semibold_size, 24);
    }
  }
  if (large_font == NULL) {
    large_font = ft_load_font_from_memory(regular_data, regular_size, 24);
  }
  ft_set_hinting(large_font, false);
  printf("gui: GeomTech Sans Regular 14px loaded\n");
  if (semibold_font != NULL) {
    printf("gui: GeomTech Sans Semibold 14px loaded\n");
  } else {
    printf("gui: GeomTech Sans Semibold unavailable, using Regular\n");
  }
}

void desktop_font_shutdown(void) {
  ft_free_font(large_font);
  ft_free_font(semibold_font);
  ft_free_font(regular_font);
  large_font = NULL;
  semibold_font = NULL;
  regular_font = NULL;
  if (freetype_started) {
    ft_cleanup();
    freetype_started = false;
  }
  free(semibold_data);
  free(regular_data);
  semibold_data = NULL;
  regular_data = NULL;
}

static ft_font_t *font_for_style(desktop_font_style_t style) {
  if (style == DESKTOP_FONT_LARGE && large_font != NULL) return large_font;
  if (style != DESKTOP_FONT_REGULAR && semibold_font != NULL)
    return semibold_font;
  return regular_font;
}

static uint32_t next_character(const char *text, const char **next) {
  *next = text;
  uint32_t code = ft_decode_utf8(next);
  size_t bytes = (size_t)(*next - text);
  if (code == 0 || code > 0x10FFFFU ||
      (code >= 0xD800U && code <= 0xDFFFU) ||
      (bytes == 2 && code < 0x80U) ||
      (bytes == 3 && code < 0x800U) ||
      (bytes == 4 && code < 0x10000U)) {
    *next = text + 1;
    return 0;
  }
  return code;
}

static int32_t glyph_advance(ft_font_t *font, uint32_t code, int scale,
                             bool *available) {
  if (font == NULL) {
    *available = code >= 32 && code <= 126;
    return 8 * scale;
  }
  ft_glyph_metrics_t metrics;
  *available = ft_get_glyph_metrics(font, code, &metrics) == 0;
  if (!*available) return (int32_t)font->size / 2;
  return metrics.advance > 0 ? metrics.advance : 0;
}

static void draw_bitmap_text(int32_t x, int32_t y, const char *text,
                             uint32_t color, int scale) {
  for (uint32_t i = 0; text[i] != '\0'; i++) {
    unsigned char c = (unsigned char)text[i];
    if (c < 32 || c > 126) c = '?';
    const uint8_t *glyph = &roboto_font_8x16[(c - 32) * 16];
    for (int row = 0; row < 16; row++) {
      for (int column = 0; column < 8; column++) {
        if ((glyph[row] & (0x80U >> column)) == 0) continue;
        for (int sy = 0; sy < scale; sy++) {
          for (int sx = 0; sx < scale; sx++) {
            int32_t px = x + (int32_t)i * 8 * scale + column * scale + sx;
            int32_t py = y + row * scale + sy;
            if (px >= 0 && py >= 0 &&
                (uint32_t)px < g_desktop.framebuffer.width &&
                (uint32_t)py < g_desktop.framebuffer.height) {
              g_desktop.backbuffer[(uint32_t)py * g_desktop.framebuffer.width +
                                   (uint32_t)px] = color;
            }
          }
        }
      }
    }
  }
}

void desktop_draw_text(int32_t x, int32_t y, const char *text, uint32_t color,
                       uint32_t max_width, bool ellipsis,
                       desktop_font_style_t style) {
  if (text == NULL || max_width == 0) return;
  ft_font_t *font = font_for_style(style);
  int scale = style == DESKTOP_FONT_LARGE ? 2 : 1;
  char line[GUI_TITLE_MAX + 4];
  uint8_t offsets[GUI_TITLE_MAX + 1];
  uint16_t advances[GUI_TITLE_MAX + 1];
  uint32_t used = 0;
  uint32_t count = 0;
  uint32_t width = 0;
  const char *cursor = text;

  while (*cursor != '\0' && count < GUI_TITLE_MAX) {
    const char *next;
    uint32_t code = next_character(cursor, &next);
    const char *bytes = cursor;
    size_t byte_count = (size_t)(next - cursor);
    char replacement = '?';
    if (code == 0 || code < 32 || code == 127) {
      code = '?';
      bytes = &replacement;
      byte_count = 1;
    }
    bool available;
    int32_t advance = glyph_advance(font, code, scale, &available);
    if (!available) {
      code = '?';
      bytes = &replacement;
      byte_count = 1;
      advance = glyph_advance(font, code, scale, &available);
    }
    if ((uint32_t)advance > max_width - width ||
        used + byte_count > GUI_TITLE_MAX) {
      break;
    }
    offsets[count] = (uint8_t)used;
    advances[count] = (uint16_t)advance;
    memcpy(line + used, bytes, byte_count);
    used += (uint32_t)byte_count;
    width += (uint32_t)advance;
    count++;
    cursor = next;
  }

  if (ellipsis && *cursor != '\0') {
    bool available;
    uint32_t dots = (uint32_t)glyph_advance(font, '.', scale, &available) * 3U;
    if (dots <= max_width) {
      while (count != 0 && width > max_width - dots) {
        count--;
        width -= advances[count];
        used = offsets[count];
      }
      memcpy(line + used, "...", 3);
      used += 3;
    }
  }
  line[used] = '\0';

  if (font == NULL) {
    draw_bitmap_text(x, y, line, color, scale);
    return;
  }
  framebuffer_t framebuffer = {
      g_desktop.backbuffer, g_desktop.framebuffer.width,
      g_desktop.framebuffer.height, g_desktop.framebuffer.width * 4U, false};
  rect_t clip = {x, y, max_width, font->size + 5U};
  render_set_clip(&clip);
  ft_render_text(font, line, x, y + (int32_t)font->size, u32_to_rgba(color),
                 &framebuffer);
  render_set_clip(NULL);
}

void desktop_draw_initial(int32_t x, int32_t y, const char *text,
                          uint32_t color) {
  if (text == NULL || *text == '\0') return;
  const char *next;
  uint32_t code = next_character(text, &next);
  char initial[5] = {0};
  if (code == 0 || code < 32 || code == 127) {
    initial[0] = '?';
  } else {
    size_t length = (size_t)(next - text);
    memcpy(initial, text, length);
    if (initial[0] >= 'a' && initial[0] <= 'z') {
      initial[0] = (char)(initial[0] - 'a' + 'A');
    }
  }
  desktop_draw_text(x, y, initial, color, 14, false, DESKTOP_FONT_SEMIBOLD);
}
