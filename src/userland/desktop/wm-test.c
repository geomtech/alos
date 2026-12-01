/* Regression native des commandes de fenetre desactivees. */
#include "desktop.h"
#include <stdio.h>
#include <string.h>

desktop_t g_desktop;
static int failures;

bool desktop_handle_shell_click(int32_t x, int32_t y) {
  (void)x;
  (void)y;
  return false;
}

static void check(const char *name, bool condition) {
  printf("%s desktop-wm: %s\n", condition ? "PASS" : "FAIL", name);
  if (!condition) failures++;
}

static desktop_window_t *window_with_flags(uint32_t flags) {
  memset(&g_desktop, 0, sizeof(g_desktop));
  g_desktop.framebuffer.width = 1280;
  g_desktop.framebuffer.height = 800;
  desktop_window_t *window = &g_desktop.windows[0];
  window->used = true;
  window->focused = true;
  window->flags = flags;
  window->bounds = (gui_rect_t){40, 30, 484, 332};
  window->restore_bounds = window->bounds;
  g_desktop.active = window;
  g_desktop.z_order[0] = window;
  g_desktop.z_count = 1;
  return window;
}

static void move(int32_t x, int32_t y) {
  input_event_t event;
  memset(&event, 0, sizeof(event));
  event.type = INPUT_EVENT_MOUSE_MOVE;
  event.data.mouse.x = x;
  event.data.mouse.y = y;
  desktop_handle_mouse(&event);
}

static void button(bool down) {
  input_event_t event;
  memset(&event, 0, sizeof(event));
  event.type = INPUT_EVENT_MOUSE_BUTTON;
  event.data.mouse.buttons = down ? 1U : 0U;
  desktop_handle_mouse(&event);
}

static void click(int32_t x, int32_t y) {
  move(x, y);
  button(true);
  button(false);
}

int main(void) {
  desktop_window_t *window = window_with_flags(GUI_WINDOW_MINIMIZABLE);
  click(492, 44);
  check("maximisation indisponible ne minimise pas",
        !window->minimized && window->state == WINDOW_NORMAL &&
            !g_desktop.dragging);
  click(472, 44);
  check("minimisation disponible", window->minimized);

  window = window_with_flags(GUI_WINDOW_MAXIMIZABLE);
  move(472, 44);
  button(true);
  move(600, 170);
  button(false);
  check("minimisation indisponible ne deplace pas",
        !window->minimized && !g_desktop.dragging && window->bounds.x == 40 &&
            window->bounds.y == 30);
  click(492, 44);
  check("maximisation disponible", window->state == WINDOW_MAXIMIZED);
  click(1248, 14);
  check("restauration disponible",
        window->state == WINDOW_NORMAL && window->bounds.x == 40 &&
            window->bounds.y == 30);

  window = window_with_flags(0);
  click(512, 44);
  check("fermeture reste disponible", !window->used);

  memset(&g_desktop, 0, sizeof(g_desktop));
  g_desktop.framebuffer.width = 1280;
  g_desktop.framebuffer.height = 800;
  window = desktop_create_pending_window("Chromium", 42);
  check("fenetre de lancement immediate",
        window != NULL && window->owner_pid == 42 &&
            window->used && g_desktop.active == window);
  desktop_client_t client = {.used = true, .fd = -1};
  gui_wire_message_t message;
  memset(&message, 0, sizeof(message));
  message.body.create.width = 800;
  message.body.create.height = 600;
  message.body.create.flags = GUI_WINDOW_RESIZABLE;
  strcpy(message.body.create.title, "Chromium");
  desktop_window_t *connected =
      desktop_create_window(&client, &message);
  check("fenetre reelle remplace le lancement",
        connected == window && window->owner_pid == 0 &&
            window->client == &client && window->focused &&
            g_desktop.active == window &&
            strcmp(window->title, "Chromium") == 0);
  printf("desktop-wm-test: %s\n", failures ? "FAILED" : "OK");
  return failures ? 1 : 0;
}
