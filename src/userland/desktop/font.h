#ifndef ALOS_DESKTOP_FONT_H
#define ALOS_DESKTOP_FONT_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
  DESKTOP_FONT_REGULAR,
  DESKTOP_FONT_SEMIBOLD,
  DESKTOP_FONT_LARGE
} desktop_font_style_t;

void desktop_font_init(void);
void desktop_font_shutdown(void);
void desktop_draw_text(int32_t x, int32_t y, const char *text, uint32_t color,
                       uint32_t max_width, bool ellipsis,
                       desktop_font_style_t style);
void desktop_draw_initial(int32_t x, int32_t y, const char *text,
                          uint32_t color);

#endif
