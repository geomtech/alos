/* src/userland/desktop/render.c - Compositeur logiciel du desktop */
#include "desktop.h"
#include "font.h"
#include <stdlib.h>
#include <string.h>

#define COLOR_DESKTOP_TOP 0xFF10263E
#define COLOR_DESKTOP_BOTTOM 0xFF1A4B5A
#define COLOR_RIBBON_TOP 0xFF1A394E
#define COLOR_RIBBON_BOTTOM 0xFF265F6C
#define COLOR_WINDOW 0xFFF1F5F7
#define COLOR_TITLE_ACTIVE 0xFF24445A
#define COLOR_TITLE_INACTIVE 0xFF344452
#define COLOR_BORDER_ACTIVE 0xFF72D8CB
#define COLOR_BORDER_INACTIVE 0xFF6A7E8C
#define COLOR_TASKBAR 0xFF101C2C
#define COLOR_TASK_ITEM 0xFF22384B
#define COLOR_TASK_ACTIVE 0xFF28576A
#define COLOR_LAUNCHER 0xFF15293A
#define COLOR_LAUNCHER_ITEM 0xFF244455
#define COLOR_ACCENT 0xFF72D8CB
#define COLOR_TEXT 0xFFF4F8FA
#define COLOR_TEXT_MUTED 0xFFCBD7DF

static void put_pixel(int32_t x, int32_t y, uint32_t color) {
  if (x < 0 || y < 0 || (uint32_t)x >= g_desktop.framebuffer.width ||
      (uint32_t)y >= g_desktop.framebuffer.height) {
    return;
  }
  g_desktop.backbuffer[(uint32_t)y * g_desktop.framebuffer.width +
                       (uint32_t)x] = color;
}

static void fill_rect(gui_rect_t rect, uint32_t color) {
  int32_t x0 = rect.x < 0 ? 0 : rect.x;
  int32_t y0 = rect.y < 0 ? 0 : rect.y;
  int32_t x1 = rect.x + (int32_t)rect.width;
  int32_t y1 = rect.y + (int32_t)rect.height;
  if (x1 > (int32_t)g_desktop.framebuffer.width)
    x1 = (int32_t)g_desktop.framebuffer.width;
  if (y1 > (int32_t)g_desktop.framebuffer.height)
    y1 = (int32_t)g_desktop.framebuffer.height;
  for (int32_t y = y0; y < y1; y++) {
    uint32_t *row = g_desktop.backbuffer +
                    (uint32_t)y * g_desktop.framebuffer.width;
    for (int32_t x = x0; x < x1; x++) {
      row[x] = color;
    }
  }
}

static void outline_rect(gui_rect_t rect, uint32_t color) {
  if (rect.width == 0 || rect.height == 0) return;
  fill_rect((gui_rect_t){rect.x, rect.y, rect.width, 1}, color);
  fill_rect((gui_rect_t){rect.x, rect.y + (int32_t)rect.height - 1,
                         rect.width, 1},
            color);
  fill_rect((gui_rect_t){rect.x, rect.y, 1, rect.height}, color);
  fill_rect((gui_rect_t){rect.x + (int32_t)rect.width - 1, rect.y, 1,
                         rect.height},
            color);
}

static void fill_rounded_rect(gui_rect_t rect, uint32_t color) {
  if (rect.width < 8 || rect.height < 8) {
    fill_rect(rect, color);
    return;
  }
  fill_rect((gui_rect_t){rect.x + 3, rect.y, rect.width - 6, 1}, color);
  fill_rect((gui_rect_t){rect.x + 1, rect.y + 1, rect.width - 2, 2}, color);
  fill_rect((gui_rect_t){rect.x, rect.y + 3, rect.width, rect.height - 6},
            color);
  fill_rect((gui_rect_t){rect.x + 1, rect.y + (int32_t)rect.height - 3,
                         rect.width - 2, 2},
            color);
  fill_rect((gui_rect_t){rect.x + 3, rect.y + (int32_t)rect.height - 1,
                         rect.width - 6, 1},
            color);
}

static void shade_rect(gui_rect_t rect) {
  int32_t x0 = rect.x < 0 ? 0 : rect.x;
  int32_t y0 = rect.y < 0 ? 0 : rect.y;
  int32_t x1 = rect.x + (int32_t)rect.width;
  int32_t y1 = rect.y + (int32_t)rect.height;
  if (x1 > (int32_t)g_desktop.framebuffer.width)
    x1 = (int32_t)g_desktop.framebuffer.width;
  if (y1 > (int32_t)g_desktop.framebuffer.height)
    y1 = (int32_t)g_desktop.framebuffer.height;
  for (int32_t y = y0; y < y1; y++) {
    uint32_t *row = g_desktop.backbuffer +
                    (uint32_t)y * g_desktop.framebuffer.width;
    for (int32_t x = x0; x < x1; x++) {
      uint32_t quarter = (row[x] & 0x00FCFCFCU) >> 2;
      row[x] = 0xFF000000U | (quarter * 3U);
    }
  }
}

static void draw_shadow(gui_rect_t rect) {
  if (rect.width == 0 || rect.height <= 5) return;
  shade_rect((gui_rect_t){rect.x + 5, rect.y + (int32_t)rect.height,
                          rect.width, 5});
  shade_rect((gui_rect_t){rect.x + (int32_t)rect.width, rect.y + 5, 5,
                          rect.height - 5});
}

static uint32_t mix_color(uint32_t from, uint32_t to, uint32_t mix) {
  uint32_t r = (((from >> 16) & 0xFFU) * (255U - mix) +
                ((to >> 16) & 0xFFU) * mix) / 255U;
  uint32_t g = (((from >> 8) & 0xFFU) * (255U - mix) +
                ((to >> 8) & 0xFFU) * mix) / 255U;
  uint32_t b = ((from & 0xFFU) * (255U - mix) +
                (to & 0xFFU) * mix) / 255U;
  return 0xFF000000U | (r << 16) | (g << 8) | b;
}

static bool mouse_in_rect(gui_rect_t rect) {
  return g_desktop.mouse_x >= rect.x && g_desktop.mouse_y >= rect.y &&
         g_desktop.mouse_x < rect.x + (int32_t)rect.width &&
         g_desktop.mouse_y < rect.y + (int32_t)rect.height;
}

static void render_desktop_background(void) {
  uint32_t height = desktop_work_height();
  uint32_t width = g_desktop.framebuffer.width;
  for (uint32_t y = 0; y < height; y++) {
    uint32_t mix = height > 1 ? (uint32_t)((uint64_t)y * 255U / (height - 1))
                              : 0;
    uint32_t left = (uint32_t)((uint64_t)width * 45U / 100U) +
                    (height > 1
                         ? (uint32_t)((uint64_t)y * width * 35U /
                                      ((uint64_t)(height - 1) * 100U))
                         : 0);
    uint32_t ribbon_width = (uint32_t)((uint64_t)width * 44U / 100U);
    uint32_t ribbon = mix_color(COLOR_RIBBON_TOP, COLOR_RIBBON_BOTTOM, mix);
    fill_rect((gui_rect_t){0, (int32_t)y, width, 1},
              mix_color(COLOR_DESKTOP_TOP, COLOR_DESKTOP_BOTTOM, mix));
    fill_rect((gui_rect_t){(int32_t)left, (int32_t)y, ribbon_width, 1},
              ribbon);
    fill_rect((gui_rect_t){(int32_t)left, (int32_t)y, 2, 1},
              mix_color(ribbon, COLOR_ACCENT, 35));
  }
  if (width >= 240 && height >= 120) {
    int32_t x = (int32_t)width - 150;
    int32_t y = (int32_t)height - 80;
    fill_rect((gui_rect_t){x, y + 3, 4, 33}, COLOR_ACCENT);
    desktop_draw_text(x + 14, y, "ALOS", 0xFFCAE5E2, 120, false,
                      DESKTOP_FONT_LARGE);
    desktop_draw_text(x + 14, y + 36, "DESKTOP", COLOR_TEXT_MUTED, 100,
                      false, DESKTOP_FONT_REGULAR);
  }
}

static void draw_desktop(void) {
  if (g_desktop.wallpaper != NULL) {
    uint32_t height = desktop_work_height();
    memcpy(g_desktop.backbuffer, g_desktop.wallpaper,
           (size_t)g_desktop.framebuffer.width * height * sizeof(uint32_t));
    return;
  }
  render_desktop_background();
}

static void draw_title_control(desktop_window_t *window, int32_t right,
                               int offset, int kind, bool enabled) {
  int32_t x = right - offset + 2;
  int32_t y = window->bounds.y + 6;
  bool hover = window->focused &&
               mouse_in_rect((gui_rect_t){right - offset, window->bounds.y,
                                           20, DESKTOP_BORDER +
                                                   DESKTOP_TITLEBAR});
  uint32_t background = kind == 2 ? (hover ? 0xFFB64055 : 0xFF804456)
                                  : (hover && enabled ? 0xFF496C7C
                                                      : 0xFF375466);
  uint32_t icon = enabled ? COLOR_TEXT : 0xFFA4B5BF;
  fill_rounded_rect((gui_rect_t){x, y, 16, 18}, background);
  if (kind == 0) {
    fill_rect((gui_rect_t){x + 4, y + 10, 8, 2}, icon);
  } else if (kind == 1) {
    if (window->state == WINDOW_NORMAL) {
      outline_rect((gui_rect_t){x + 4, y + 5, 8, 8}, icon);
    } else {
      outline_rect((gui_rect_t){x + 6, y + 4, 7, 7}, icon);
      outline_rect((gui_rect_t){x + 3, y + 7, 7, 7}, icon);
    }
  } else {
    for (int i = 0; i < 8; i++) {
      put_pixel(x + 4 + i, y + 5 + i, icon);
      put_pixel(x + 11 - i, y + 5 + i, icon);
    }
  }
}

static void draw_window(desktop_window_t *window) {
  if (window == NULL || !window->used || window->minimized) return;

  uint32_t border = window->focused ? COLOR_BORDER_ACTIVE
                                    : COLOR_BORDER_INACTIVE;
  uint32_t title = window->focused ? COLOR_TITLE_ACTIVE
                                   : COLOR_TITLE_INACTIVE;
  draw_shadow(window->bounds);
  fill_rect(window->bounds, COLOR_WINDOW);
  outline_rect(window->bounds, border);
  fill_rect((gui_rect_t){window->bounds.x + DESKTOP_BORDER,
                         window->bounds.y + DESKTOP_BORDER,
                         window->bounds.width - DESKTOP_BORDER * 2,
                         DESKTOP_TITLEBAR},
            title);
  fill_rect((gui_rect_t){window->bounds.x + DESKTOP_BORDER,
                         window->bounds.y + DESKTOP_BORDER,
                         window->bounds.width - DESKTOP_BORDER * 2, 2},
            window->focused ? COLOR_ACCENT : 0xFF607887);
  uint32_t title_width = window->bounds.width > 78
                             ? window->bounds.width - 78
                             : 0;
  desktop_draw_text(window->bounds.x + 12, window->bounds.y + 7,
                    window->title,
                    window->focused ? COLOR_TEXT : COLOR_TEXT_MUTED,
                    title_width, true, DESKTOP_FONT_SEMIBOLD);

  int32_t right =
      window->bounds.x + (int32_t)window->bounds.width - DESKTOP_BORDER;
  draw_title_control(window, right, 60, 0,
                     (window->flags & GUI_WINDOW_MINIMIZABLE) != 0);
  draw_title_control(window, right, 40, 1,
                     (window->flags & GUI_WINDOW_MAXIMIZABLE) != 0);
  draw_title_control(window, right, 20, 2, true);

  gui_rect_t client = desktop_client_rect(window);
  if (window->surface == NULL || !window->surface_presented) {
    fill_rect(client, 0xFFE2E7EC);
    uint32_t waiting_width = client.width > 24 ? client.width - 24 : 0;
    if (waiting_width > 240) waiting_width = 240;
    desktop_draw_text(client.x + 12, client.y + 12,
                      window->owner_pid > 0 ? "Lancement..."
                                            : "Chargement...",
                      0xFF34404A,
                      waiting_width, true, DESKTOP_FONT_REGULAR);
    return;
  }

  uint32_t copy_width = client.width < window->surface_width
                            ? client.width
                            : window->surface_width;
  uint32_t copy_height = client.height < window->surface_height
                             ? client.height
                             : window->surface_height;
  int32_t src_x0 = client.x < 0 ? -client.x : 0;
  int32_t dst_x0 = client.x + src_x0;
  int32_t span = (int32_t)copy_width - src_x0;
  if (dst_x0 + span > (int32_t)g_desktop.framebuffer.width)
    span = (int32_t)g_desktop.framebuffer.width - dst_x0;
  if (span > 0) {
    for (uint32_t y = 0; y < copy_height; y++) {
      int32_t destination_y = client.y + (int32_t)y;
      if (destination_y < 0 ||
          (uint32_t)destination_y >= g_desktop.framebuffer.height) {
        continue;
      }
      memcpy(g_desktop.backbuffer +
                 (uint32_t)destination_y * g_desktop.framebuffer.width +
                 (uint32_t)dst_x0,
             window->surface + y * window->surface_stride + (uint32_t)src_x0,
             (size_t)span * sizeof(uint32_t));
    }
  }
}

static void draw_taskbar(void) {
  int32_t y =
      (int32_t)g_desktop.framebuffer.height - DESKTOP_TASKBAR;
  fill_rect((gui_rect_t){0, y, g_desktop.framebuffer.width, DESKTOP_TASKBAR},
            COLOR_TASKBAR);
  fill_rect((gui_rect_t){0, y, g_desktop.framebuffer.width, 1}, 0xFF3A596A);
  gui_rect_t apps = {8, y + 6, 82, DESKTOP_TASKBAR - 12};
  uint32_t apps_color = g_desktop.launcher_open
                            ? COLOR_TASK_ACTIVE
                            : (mouse_in_rect(apps) ? 0xFF304B5D
                                                   : COLOR_TASK_ITEM);
  fill_rounded_rect(apps, apps_color);
  for (int row = 0; row < 2; row++) {
    for (int column = 0; column < 2; column++) {
      fill_rect((gui_rect_t){18 + column * 6, y + 15 + row * 6, 4, 4},
                COLOR_ACCENT);
    }
  }
  desktop_draw_text(34, y + 13, "Apps", COLOR_TEXT, 52, false,
                    DESKTOP_FONT_SEMIBOLD);
  if (g_desktop.launcher_open) {
    fill_rect((gui_rect_t){17, y + 33, 64, 2}, COLOR_ACCENT);
  }

  int32_t x = 100;
  for (uint32_t i = 0; i < g_desktop.z_count && x < (int32_t)g_desktop.framebuffer.width - 100;
       i++) {
    desktop_window_t *window = g_desktop.z_order[i];
    if (window == NULL || !window->used) continue;
    bool active = window == g_desktop.active && !window->minimized;
    gui_rect_t item = {x, y + 6, 120, DESKTOP_TASKBAR - 12};
    uint32_t color = active ? COLOR_TASK_ACTIVE
                            : (mouse_in_rect(item) ? 0xFF304B5D
                                                   : COLOR_TASK_ITEM);
    fill_rounded_rect(item, color);
    desktop_draw_text(x + 12, y + 13, window->title,
                      window->minimized ? COLOR_TEXT_MUTED : COLOR_TEXT,
                      96, true, DESKTOP_FONT_REGULAR);
    if (active) {
      fill_rect((gui_rect_t){x + 12, y + 33, 96, 2}, COLOR_ACCENT);
    }
    x += 126;
  }
}

static gui_rect_t launcher_rect(void) {
  uint32_t item_height = 32;
  uint32_t height = 48 + g_desktop.app_count * item_height;
  if (height < 80) height = 80;
  return (gui_rect_t){8,
                      (int32_t)g_desktop.framebuffer.height -
                          DESKTOP_TASKBAR - (int32_t)height - 4,
                      300, height};
}

static void draw_launcher(void) {
  if (!g_desktop.launcher_open) return;
  gui_rect_t panel = launcher_rect();
  draw_shadow(panel);
  fill_rounded_rect(panel, 0xFF587181);
  fill_rounded_rect((gui_rect_t){panel.x + 1, panel.y + 1, panel.width - 2,
                                 panel.height - 2},
                    COLOR_LAUNCHER);
  fill_rect((gui_rect_t){panel.x + 14, panel.y + 12, 3, 15}, COLOR_ACCENT);
  desktop_draw_text(panel.x + 24, panel.y + 12, "Applications", COLOR_TEXT,
                    240, false, DESKTOP_FONT_SEMIBOLD);
  for (uint32_t i = 0; i < g_desktop.app_count; i++) {
    int32_t y = panel.y + 42 + (int32_t)i * 32;
    gui_rect_t item = {panel.x + 8, y, panel.width - 16, 27};
    fill_rounded_rect(item, mouse_in_rect(item) ? 0xFF32627A
                                                : COLOR_LAUNCHER_ITEM);
    fill_rounded_rect((gui_rect_t){panel.x + 14, y + 4, 19, 19}, 0xFF32677B);
    desktop_draw_initial(panel.x + 19, y + 6, g_desktop.apps[i].name,
                         COLOR_TEXT);
    desktop_draw_text(panel.x + 42, y + 6, g_desktop.apps[i].name,
                      COLOR_TEXT, 240, true, DESKTOP_FONT_REGULAR);
  }
  if (g_desktop.app_count == 0) {
    desktop_draw_text(panel.x + 14, panel.y + 48, "No applications installed",
                      COLOR_TEXT_MUTED, 272, false, DESKTOP_FONT_REGULAR);
  }
}

static const char *const kCursorShape[17] = {
    "X...........", "XX..........", "XOX.........", "XOOX........",
    "XOOOX.......", "XOOOOX......", "XOOOOOX.....", "XOOOOOOX....",
    "XOOOOOOOX...", "XOOOOOOOOX..", "XOOOOOXXXXX.", "XOOXOOX.....",
    "XOX.XOOX....", "XX..XOOX....", "X....XOOX...", ".....XOOX...",
    "......XX...."};

static void blit_scene_rect_to_front(int32_t rx, int32_t ry,
                                     int32_t rw, int32_t rh, bool flush) {
  int32_t x0 = rx < 0 ? 0 : rx;
  int32_t y0 = ry < 0 ? 0 : ry;
  int32_t x1 = rx + rw;
  int32_t y1 = ry + rh;
  if (x1 > (int32_t)g_desktop.framebuffer.width)
    x1 = (int32_t)g_desktop.framebuffer.width;
  if (y1 > (int32_t)g_desktop.framebuffer.height)
    y1 = (int32_t)g_desktop.framebuffer.height;
  if (x0 >= x1 || y0 >= y1) return;

  uint32_t *front = (uint32_t *)(uintptr_t)g_desktop.framebuffer.addr;
  uint32_t front_stride = g_desktop.framebuffer.pitch / sizeof(uint32_t);
  size_t bytes = (size_t)(x1 - x0) * sizeof(uint32_t);
  for (int32_t y = y0; y < y1; y++) {
    memcpy(front + (uint32_t)y * front_stride + (uint32_t)x0,
           g_desktop.backbuffer + (uint32_t)y * g_desktop.framebuffer.width +
               (uint32_t)x0,
           bytes);
  }
  if (flush && g_desktop.use_gpu) {
    (void)gpu_flush((uint32_t)x0, (uint32_t)y0,
                    (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
  }
}

static void draw_cursor_to_front(int32_t x, int32_t y, bool flush) {
  int32_t x0 = x < 0 ? 0 : x;
  int32_t y0 = y < 0 ? 0 : y;
  int32_t x1 = x + 12;
  int32_t y1 = y + 17;
  if (x1 > (int32_t)g_desktop.framebuffer.width)
    x1 = (int32_t)g_desktop.framebuffer.width;
  if (y1 > (int32_t)g_desktop.framebuffer.height)
    y1 = (int32_t)g_desktop.framebuffer.height;
  if (x0 >= x1 || y0 >= y1) return;

  uint32_t *front = (uint32_t *)(uintptr_t)g_desktop.framebuffer.addr;
  uint32_t front_stride = g_desktop.framebuffer.pitch / sizeof(uint32_t);
  uint32_t row_buf[12];
  int32_t count = x1 - x0;
  for (int32_t py = y0; py < y1; py++) {
    int row = py - y;
    memcpy(row_buf,
           g_desktop.backbuffer + (uint32_t)py * g_desktop.framebuffer.width +
               (uint32_t)x0,
           (size_t)count * sizeof(uint32_t));
    for (int32_t px = x0; px < x1; px++) {
      char glyph = kCursorShape[row][px - x];
      if (glyph == 'X') row_buf[px - x0] = 0xFF000000U;
      else if (glyph == 'O') row_buf[px - x0] = 0xFFFFFFFFU;
    }
    memcpy(front + (uint32_t)py * front_stride + (uint32_t)x0,
           row_buf, (size_t)count * sizeof(uint32_t));
  }
  if (flush && g_desktop.use_gpu) {
    (void)gpu_flush((uint32_t)x0, (uint32_t)y0,
                    (uint32_t)count, (uint32_t)(y1 - y0));
  }
}

void desktop_present_window_rect(desktop_window_t *window, gui_rect_t damage) {
  if (window == NULL || !window->used || window->minimized ||
      window->surface == NULL || g_desktop.backbuffer == NULL ||
      g_desktop.dirty || g_desktop.launcher_open ||
      g_desktop.z_count == 0 ||
      g_desktop.z_order[g_desktop.z_count - 1] != window) {
    desktop_mark_dirty();
    return;
  }

  gui_rect_t client = desktop_client_rect(window);
  uint32_t copy_width = client.width < window->surface_width
                            ? client.width
                            : window->surface_width;
  uint32_t copy_height = client.height < window->surface_height
                             ? client.height
                             : window->surface_height;
  int32_t dx0 = damage.x < 0 ? 0 : damage.x;
  int32_t dy0 = damage.y < 0 ? 0 : damage.y;
  int32_t dx1 = damage.x + (int32_t)damage.width;
  int32_t dy1 = damage.y + (int32_t)damage.height;
  if (dx1 > (int32_t)copy_width) dx1 = (int32_t)copy_width;
  if (dy1 > (int32_t)copy_height) dy1 = (int32_t)copy_height;

  int32_t sx0 = client.x + dx0;
  int32_t sy0 = client.y + dy0;
  int32_t sx1 = client.x + dx1;
  int32_t sy1 = client.y + dy1;
  if (sx0 < 0) { dx0 -= sx0; sx0 = 0; }
  if (sy0 < 0) { dy0 -= sy0; sy0 = 0; }
  if (sx1 > (int32_t)g_desktop.framebuffer.width)
    sx1 = (int32_t)g_desktop.framebuffer.width;
  if (sy1 > (int32_t)g_desktop.framebuffer.height)
    sy1 = (int32_t)g_desktop.framebuffer.height;
  if (sx0 >= sx1 || sy0 >= sy1) return;

  size_t bytes = (size_t)(sx1 - sx0) * sizeof(uint32_t);
  for (int32_t y = sy0; y < sy1; y++) {
    uint32_t src_y = (uint32_t)(y - client.y);
    memcpy(g_desktop.backbuffer + (uint32_t)y * g_desktop.framebuffer.width +
               (uint32_t)sx0,
           window->surface + src_y * window->surface_stride + (uint32_t)dx0,
           bytes);
  }
  blit_scene_rect_to_front(sx0, sy0, sx1 - sx0, sy1 - sy0, true);
  if (g_desktop.cursor_drawn &&
      g_desktop.last_cursor_x < sx1 && g_desktop.last_cursor_x + 12 > sx0 &&
      g_desktop.last_cursor_y < sy1 && g_desktop.last_cursor_y + 17 > sy0) {
    draw_cursor_to_front(g_desktop.last_cursor_x, g_desktop.last_cursor_y, true);
  }
}

int desktop_render_init(const framebuffer_info_t *framebuffer) {
  if (framebuffer == NULL || framebuffer->addr == 0 ||
      framebuffer->width == 0 || framebuffer->height == 0) {
    return -1;
  }
  g_desktop.framebuffer = *framebuffer;
  size_t pixels = (size_t)framebuffer->width * framebuffer->height;
  g_desktop.backbuffer = (uint32_t *)malloc(pixels * sizeof(uint32_t));
  if (g_desktop.backbuffer == NULL) return -1;
  desktop_font_init();
  size_t bg_pixels = (size_t)framebuffer->width * desktop_work_height();
  g_desktop.wallpaper = (uint32_t *)malloc(bg_pixels * sizeof(uint32_t));
  if (g_desktop.wallpaper != NULL) {
    render_desktop_background();
    memcpy(g_desktop.wallpaper, g_desktop.backbuffer,
           bg_pixels * sizeof(uint32_t));
  }
  return 0;
}

void desktop_render(void) {
  if (g_desktop.backbuffer == NULL) return;
  if (!g_desktop.dirty) {
    if (!g_desktop.cursor_dirty) return;
    if (g_desktop.cursor_drawn) {
      blit_scene_rect_to_front(g_desktop.last_cursor_x,
                               g_desktop.last_cursor_y, 12, 17, true);
    }
    draw_cursor_to_front(g_desktop.mouse_x, g_desktop.mouse_y, true);
    g_desktop.last_cursor_x = g_desktop.mouse_x;
    g_desktop.last_cursor_y = g_desktop.mouse_y;
    g_desktop.cursor_drawn = true;
    g_desktop.cursor_dirty = false;
    return;
  }

  draw_desktop();
  for (uint32_t i = 0; i < g_desktop.z_count; i++) {
    draw_window(g_desktop.z_order[i]);
  }
  draw_taskbar();
  draw_launcher();

  blit_scene_rect_to_front(0, 0, (int32_t)g_desktop.framebuffer.width,
                           (int32_t)g_desktop.framebuffer.height, false);
  draw_cursor_to_front(g_desktop.mouse_x, g_desktop.mouse_y, false);
  if (g_desktop.use_gpu) {
    (void)gpu_flush(0, 0, g_desktop.framebuffer.width, g_desktop.framebuffer.height);
  }
  g_desktop.last_cursor_x = g_desktop.mouse_x;
  g_desktop.last_cursor_y = g_desktop.mouse_y;
  g_desktop.cursor_drawn = true;
  g_desktop.dirty = false;
  g_desktop.cursor_dirty = false;
}

void desktop_render_shutdown(void) {
  desktop_font_shutdown();
  free(g_desktop.wallpaper);
  g_desktop.wallpaper = NULL;
  free(g_desktop.backbuffer);
  g_desktop.backbuffer = NULL;
}
