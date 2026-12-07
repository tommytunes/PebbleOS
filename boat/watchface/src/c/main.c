// SPDX-FileCopyrightText: 2026 Thomas Staples
// SPDX-License-Identifier: Apache-2.0

// Boat wind watchface. The firmware's boat link hands over the ESP32's packet as AppMessage key 0:
// TWS, TWD, then (TWS, TWD) for the 10/30/60 min averages, then heading; little-endian uint16,
// knots or degrees x100, 0xFFFF = no reading.

#include <pebble.h>

#define STALE_MS 5000
#define NONE 0xFFFF

enum { TWS, TWD, TWS10, TWD10, TWS30, TWD30, TWS60, TWD60, HDG, NVALS };

static Window *s_window;
static Layer *s_layer;
static AppTimer *s_stale_timer;
static uint16_t s_v[NVALS];
static bool s_live;

static void prv_clear(void) {
  for (int i = 0; i < NVALS; i++) {
    s_v[i] = NONE;
  }
}

static uint16_t prv_get(int i) {
  return s_live ? s_v[i] : NONE;
}

static void prv_fmt_dir(char *buf, size_t n, uint16_t raw) {
  if (raw == NONE) {
    snprintf(buf, n, "---");
  } else {
    snprintf(buf, n, "%03d", ((raw + 50) / 100) % 360);
  }
}

static void prv_fmt_speed(char *buf, size_t n, uint16_t raw) {
  if (raw == NONE) {
    snprintf(buf, n, "--");
  } else {
    int tenths = (raw + 5) / 10;
    snprintf(buf, n, "%d.%d", tenths / 10, tenths % 10);
  }
}

// TWD minus its 60 min average: R = veered (right shift), L = backed (left shift).
static void prv_fmt_shift(char *buf, size_t n, uint16_t now, uint16_t avg) {
  if (now == NONE || avg == NONE) {
    snprintf(buf, n, "--");
    return;
  }
  int d = ((int)now - (int)avg) % 36000;
  if (d > 18000) d -= 36000;
  if (d < -18000) d += 36000;
  d = (d >= 0 ? d + 50 : d - 50) / 100;
  if (d == 0) {
    snprintf(buf, n, "0");
  } else {
    snprintf(buf, n, "%c%d", d > 0 ? 'R' : 'L', d > 0 ? d : -d);
  }
}

static void prv_text(GContext *ctx, const char *s, const char *font, GRect r, GTextAlignment a) {
  graphics_draw_text(ctx, s, fonts_get_system_font(font), r, GTextOverflowModeFill, a, NULL);
}

static void prv_update_proc(Layer *layer, GContext *ctx) {
  const GRect b = layer_get_bounds(layer);
  const int w = b.size.w, h = b.size.h;
  char buf[16];

  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_context_set_stroke_color(ctx, GColorBlack);

  // TWD, big, with the shift against the 60 min average on the right.
  prv_text(ctx, "TWD", FONT_KEY_GOTHIC_14_BOLD, GRect(2, -3, 40, 16), GTextAlignmentLeft);
  prv_text(ctx, s_live ? "SHIFT" : "NO LINK", FONT_KEY_GOTHIC_14_BOLD, GRect(w - 62, -3, 60, 16),
           GTextAlignmentRight);
  prv_fmt_dir(buf, sizeof(buf), prv_get(TWD));
  prv_text(ctx, buf, FONT_KEY_LECO_42_NUMBERS, GRect(0, 8, w - 44, 46), GTextAlignmentCenter);
  prv_fmt_shift(buf, sizeof(buf), prv_get(TWD), prv_get(TWD60));
  prv_text(ctx, buf, FONT_KEY_GOTHIC_28_BOLD, GRect(w - 48, 14, 46, 32), GTextAlignmentRight);

  // TWS, big.
  prv_text(ctx, "TWS", FONT_KEY_GOTHIC_14_BOLD, GRect(2, 50, 40, 16), GTextAlignmentLeft);
  prv_text(ctx, "kn", FONT_KEY_GOTHIC_14_BOLD, GRect(w - 42, 50, 40, 16), GTextAlignmentRight);
  prv_fmt_speed(buf, sizeof(buf), prv_get(TWS));
  prv_text(ctx, buf, FONT_KEY_BITHAM_42_BOLD, GRect(0, 52, w, 46), GTextAlignmentCenter);

  // 10 / 30 / 60 min averages.
  graphics_draw_line(ctx, GPoint(0, 100), GPoint(w, 100));
  static const char *const labels[] = {"10m", "30m", "60m"};
  for (int i = 0; i < 3; i++) {
    const int x = i * w / 3, cw = w / 3;
    prv_text(ctx, labels[i], FONT_KEY_GOTHIC_14, GRect(x, 98, cw, 16), GTextAlignmentCenter);
    prv_fmt_dir(buf, sizeof(buf), prv_get(TWD10 + 2 * i));
    prv_text(ctx, buf, FONT_KEY_GOTHIC_18_BOLD, GRect(x, 109, cw, 20), GTextAlignmentCenter);
    prv_fmt_speed(buf, sizeof(buf), prv_get(TWS10 + 2 * i));
    prv_text(ctx, buf, FONT_KEY_GOTHIC_14, GRect(x, 126, cw, 16), GTextAlignmentCenter);
  }

  // Time at the bottom, heading beside it.
  graphics_draw_line(ctx, GPoint(0, h - 25), GPoint(w, h - 25));
  const time_t now = time(NULL);
  strftime(buf, sizeof(buf), clock_is_24h_style() ? "%H:%M" : "%I:%M", localtime(&now));
  prv_text(ctx, buf[0] == '0' && !clock_is_24h_style() ? buf + 1 : buf, FONT_KEY_GOTHIC_24_BOLD,
           GRect(0, h - 29, w, 28), GTextAlignmentCenter);
  const uint16_t hdg = prv_get(HDG);
  if (hdg == NONE) {
    snprintf(buf, sizeof(buf), "H---");
  } else {
    snprintf(buf, sizeof(buf), "H%03d", ((hdg + 50) / 100) % 360);
  }
  prv_text(ctx, buf, FONT_KEY_GOTHIC_14, GRect(2, h - 21, 40, 16), GTextAlignmentLeft);
}

static void prv_stale_cb(void *unused) {
  s_stale_timer = NULL;
  s_live = false;
  layer_mark_dirty(s_layer);
}

static void prv_inbox_cb(DictionaryIterator *iter, void *ctx) {
  const Tuple *t = dict_find(iter, 0);
  if (!t || t->type != TUPLE_BYTE_ARRAY) {
    return;
  }
  prv_clear();
  const uint8_t *d = (const uint8_t *)t->value;
  for (int i = 0; i < NVALS && 2 * i + 1 < t->length; i++) {
    s_v[i] = d[2 * i] | (d[2 * i + 1] << 8);
  }
  s_live = true;
  if (s_stale_timer) {
    app_timer_reschedule(s_stale_timer, STALE_MS);
  } else {
    s_stale_timer = app_timer_register(STALE_MS, prv_stale_cb, NULL);
  }
  layer_mark_dirty(s_layer);
}

static void prv_tick_cb(struct tm *tick_time, TimeUnits changed) {
  layer_mark_dirty(s_layer);
}

static void prv_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_layer, prv_update_proc);
  layer_add_child(root, s_layer);
}

static void prv_window_unload(Window *window) {
  layer_destroy(s_layer);
}

int main(void) {
  prv_clear();
#ifdef DEMO
  // Emulator preview with fixed data: add #define DEMO above the include.
  const uint16_t demo[NVALS] = {1420, 24700, 1380, 24500, 1310, 24200, 1290, 23900, 21200};
  memcpy(s_v, demo, sizeof(demo));
  s_live = true;
#endif
  s_window = window_create();
  window_set_window_handlers(s_window, (WindowHandlers){
    .load = prv_window_load,
    .unload = prv_window_unload,
  });
  window_stack_push(s_window, false);

  app_message_register_inbox_received(prv_inbox_cb);
  app_message_open(64, 0);
  tick_timer_service_subscribe(MINUTE_UNIT, prv_tick_cb);

  app_event_loop();

  tick_timer_service_unsubscribe();
  window_destroy(s_window);
}
