// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display.h"
#include "playback_events.h"

#include "u8g2.h"
#include "u8g2_esp32_hal.h"
#include "vn_nfc_table.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>

static const char *TAG = "display";

// ============================================================================
// Display state (protected by copy-on-event, read by render task)
// ============================================================================

typedef enum {
  DISPLAY_STATE_STANDBY,
  DISPLAY_STATE_CONNECTED,
  DISPLAY_STATE_PLAYING,
  DISPLAY_STATE_PAUSED,
} display_state_t;

static u8g2_t s_u8g2;

// Written from whichever task emits the RTSP event (RTSP server, Bluedroid
// AVRCP callback, button action task, DACP client), read by the render task.
static portMUX_TYPE s_display_mux = portMUX_INITIALIZER_UNLOCKED;

static struct {
  char title[METADATA_STRING_MAX];
  char artist[METADATA_STRING_MAX];
  char album[METADATA_STRING_MAX];
  uint32_t duration_secs;
  uint32_t position_secs;
  display_state_t state;
  bool dirty;           // set by event callback, cleared by render
  int64_t sync_time_us; // esp_timer_get_time() when position was last synced
  int64_t standby_since_us; // esp_timer_get_time() when STANDBY was entered
} s_display;

// Transient overlay drawn on top of the current state for a few seconds.
// kind: 0 = none, 1 = volume, 2 = codec, 3 = wifi
static struct {
  int kind;
  int64_t until_us;
  int vol_pct;
  uint32_t codec_rate;
  char codec[24];
  bool wifi_ok;
  char ip[20];
} s_overlay;
static bool s_ready = false;

void display_show_volume(int percent) {
  if (!s_ready)
    return;
  s_overlay.vol_pct = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
  s_overlay.until_us = esp_timer_get_time() + 2000000; // 2 s
  s_overlay.kind = 1; // publish last so the render task never sees a half-filled overlay
}

void display_show_codec(const char *codec, uint32_t sample_rate) {
  if (!s_ready)
    return;
  snprintf(s_overlay.codec, sizeof(s_overlay.codec), "%s",
           (codec && codec[0]) ? codec : "AirPlay");
  s_overlay.codec_rate = sample_rate;
  s_overlay.until_us = esp_timer_get_time() + 3000000; // 3 s
  s_overlay.kind = 2;
}

void display_show_wifi(bool connected, const char *ip) {
  if (!s_ready)
    return;
  s_overlay.wifi_ok = connected;
  snprintf(s_overlay.ip, sizeof(s_overlay.ip), "%s",
           (connected && ip) ? ip : "");
  s_overlay.until_us = esp_timer_get_time() + (connected ? 5000000 : 8000000);
  s_overlay.kind = 3;
}

// Consistent copy of s_display taken once per frame, so widths measured for a
// string always match the string that then gets drawn.
typedef struct {
  char title[METADATA_STRING_MAX];
  char artist[METADATA_STRING_MAX];
  char album[METADATA_STRING_MAX];
  uint32_t duration_secs;
  uint32_t position_secs;
  display_state_t state;
} display_snapshot_t;

// Scroll configuration. The interval is picked so the step lands on a whole
// pixel; a fractional step quantises and reads as jitter.
#define SCROLL_PX_PER_SEC  25  // 25 px/s: 2 px per frame at 80 ms -> smooth
#define SCROLL_GAP_PX      30  // pixel gap before text wraps
#define SCROLL_PAUSE_TICKS 3   // pause before scrolling restarts
#define SCROLL_INTERVAL_MS 120 // 2 px/frame — slower repaint keeps I2C off the audio core
#define PAUSE_INDICATOR_W  14  // reserved width for "||" + gap

#if defined(CONFIG_DISPLAY_HEIGHT_32)
#define NUM_SCROLL_LINES 1
#else
#define NUM_SCROLL_LINES 3
#endif

static struct {
  int offset[NUM_SCROLL_LINES];
  int pause_ticks[NUM_SCROLL_LINES];
  int step;    // pixels to advance this frame
  bool active; // true if any line is scrolling
} s_scroll;
// Deferred scroll command from event callbacks (0 none, 1 reset, 2 restart),
// applied by the display task so the callback never touches s_scroll while the
// renderer is mid-frame.
static volatile int s_scroll_cmd;

// Advance on elapsed time, not per frame, so a late frame steps further rather
// than scrolling slower.
static void scroll_tick(void) {
  static int64_t last_us;
  static int carry_subpx;

  const int64_t now = esp_timer_get_time();
  const int64_t interval_us = (int64_t)SCROLL_INTERVAL_MS * 1000;
  int64_t dt = (last_us == 0) ? interval_us : (now - last_us);
  last_us = now;
  if (dt > interval_us) {
    dt = interval_us; // never step more than one frame: no start-of-scroll jump
  }
  carry_subpx += (int)((dt * SCROLL_PX_PER_SEC * 256) / 1000000);
  s_scroll.step = carry_subpx / 256;
  carry_subpx -= s_scroll.step * 256;
}

static void scroll_reset(void) {
  memset(&s_scroll, 0, sizeof(s_scroll));
}

static void scroll_restart(void) {
  for (int i = 0; i < NUM_SCROLL_LINES; i++) {
    s_scroll.offset[i] = 0;
    s_scroll.pause_ticks[i] = SCROLL_PAUSE_TICKS;
  }
}

// ============================================================================
// Helpers
// ============================================================================

/**
 * Draw a separator bar in the gap between wrapped copies of the text.
 */
static void draw_scroll_separator(u8g2_t *u8g2, int x, int y) {
  int ascent = u8g2_GetAscent(u8g2);
  int h = ascent;
  u8g2_DrawVLine(u8g2, x, y - h + 1, h);
}

/**
 * Draw a text line with continuous horizontal scrolling when content exceeds
 * max_w.  The text wraps seamlessly: a vertical bar separator and the text's
 * beginning scroll in from the right before the end scrolls off the left,
 * creating a smooth loop with no snap-back.
 */
static void draw_scrolling_line(u8g2_t *u8g2, int idx, int y, const char *str,
                                int max_w) {
  if (!str || !str[0]) {
    return;
  }

  int text_w = u8g2_GetUTF8Width(u8g2, str);

  if (text_w <= max_w) {
    u8g2_DrawUTF8(u8g2, 0, y, str);
    s_scroll.offset[idx] = 0;
    return;
  }

  // Total loop length: text + gap (the gap holds the separator bar)
  int loop_w = text_w + SCROLL_GAP_PX;

  s_scroll.active = true;
  // Clip full display height so Vietnamese diacritics above ascent are not cut.
  u8g2_SetClipWindow(u8g2, 0, 0, max_w, u8g2_GetDisplayHeight(u8g2));

  int off = s_scroll.offset[idx];

  // Draw the primary copy
  u8g2_DrawUTF8(u8g2, -off, y, str);
  // Draw separator bar in the gap
  draw_scroll_separator(u8g2, text_w + SCROLL_GAP_PX / 2 - off, y);
  // Draw the wrapped copy (appears from the right)
  u8g2_DrawUTF8(u8g2, loop_w - off, y, str);

  u8g2_SetMaxClipWindow(u8g2);

  if (s_scroll.pause_ticks[idx] > 0) {
    s_scroll.pause_ticks[idx]--;
  } else {
    s_scroll.offset[idx] += s_scroll.step;
    if (s_scroll.offset[idx] >= loop_w) {
      s_scroll.offset[idx] -= loop_w;
    }
  }
}

/**
 * Draw the progress bar: [====>          ] with time on each side.
 */
/**
 * Get the estimated playback position based on wall-clock interpolation.
 * Caller must hold s_display_mux.
 */
static uint32_t estimated_position_locked(void) {
  uint32_t pos = s_display.position_secs;
  if (s_display.state == DISPLAY_STATE_PLAYING && s_display.sync_time_us > 0) {
    int64_t elapsed_us = esp_timer_get_time() - s_display.sync_time_us;
    uint32_t elapsed_secs = (uint32_t)(elapsed_us / 1000000);
    pos += elapsed_secs;
    if (s_display.duration_secs > 0 && pos > s_display.duration_secs) {
      pos = s_display.duration_secs;
    }
  }
  return pos;
}

static void draw_progress(u8g2_t *u8g2, int y, uint32_t pos, uint32_t dur) {
  char pos_str[8], dur_str[8];
  playback_format_time_mmss(pos, pos_str, sizeof(pos_str));
  playback_format_time_mmss(dur, dur_str, sizeof(dur_str));

  // Measure time string widths
  int pos_w = u8g2_GetUTF8Width(u8g2, pos_str);
  int dur_w = u8g2_GetUTF8Width(u8g2, dur_str);

  // Draw position time on the left
  u8g2_DrawUTF8(u8g2, 0, y, pos_str);
  // Draw duration time on the right
  u8g2_DrawUTF8(u8g2, 128 - dur_w, y, dur_str);

  // Progress bar between the time strings
  int bar_x = pos_w + 3;
  int bar_w = 128 - dur_w - 3 - bar_x;
  int bar_y = y - 5; // bar height ~5px, top-aligned to text baseline
  int bar_h = 5;

  if (bar_w > 0) {
    // Outline
    u8g2_DrawFrame(u8g2, bar_x, bar_y, bar_w, bar_h);
    // Fill proportional to position
    if (dur > 0 && pos <= dur) {
      int fill = (int)((uint64_t)(bar_w - 2) * pos / dur);
      if (fill > 0) {
        u8g2_DrawBox(u8g2, bar_x + 1, bar_y + 1, fill, bar_h - 2);
      }
    }
  }
}

// ============================================================================
// Rendering
// ============================================================================

static uint8_t s_shadow[1024];
static bool s_shadow_valid;

// Each tile row is a separate blocking I2C transfer, and waiting for those is
// most of a frame, so resend only the rows whose pixels moved.
static void send_dirty_rows(void) {
  const uint8_t *buf = u8g2_GetBufferPtr(&s_u8g2);
  const uint8_t tiles_w = u8g2_GetBufferTileWidth(&s_u8g2);
  const uint8_t tiles_h = u8g2_GetBufferTileHeight(&s_u8g2);
  const size_t row_bytes = (size_t)tiles_w * 8;
  const size_t total = row_bytes * tiles_h;
  const uint32_t errors_before = u8g2_esp32_i2c_error_count();

  if (total > sizeof(s_shadow)) {
    u8g2_SendBuffer(&s_u8g2);
    return;
  }

  if (!s_shadow_valid) {
    u8g2_SendBuffer(&s_u8g2);
  } else {
    uint8_t row = 0;
    while (row < tiles_h) {
      const size_t off = (size_t)row * row_bytes;
      if (memcmp(buf + off, s_shadow + off, row_bytes) == 0) {
        row++;
        continue;
      }
      const uint8_t first = row;
      while (row < tiles_h) {
        const size_t run = (size_t)row * row_bytes;
        if (memcmp(buf + run, s_shadow + run, row_bytes) == 0) {
          break;
        }
        row++;
      }
      u8g2_UpdateDisplayArea(&s_u8g2, 0, first, tiles_w,
                             (uint8_t)(row - first));
    }
  }

  // A dropped transfer leaves the panel showing something other than what was
  // sent, so keep the shadow invalid and repaint in full next frame rather
  // than recording rows that never landed as clean.
  if (u8g2_esp32_i2c_error_count() != errors_before) {
    s_shadow_valid = false;
    return;
  }

  memcpy(s_shadow, buf, total);
  s_shadow_valid = true;
}

static void clock_shift(int *dx, int *dy) {
  // Burn-in protection: nudge the clock every 5 minutes through a small
  // cycle of offsets so no pixel stays lit for long.
  static const int pat[6][2] = {{0, 0},  {2, 0},  {-2, 0},
                                {0, 1},  {2, 1},  {-2, 1}};
  time_t t = time(NULL);
  struct tm tv;
  localtime_r(&t, &tv);
  int idx = ((tv.tm_hour * 60 + tv.tm_min) / 5) % 6;
  *dx = pat[idx][0];
  *dy = pat[idx][1];
}

static bool draw_clock(void) {
  time_t tnow = time(NULL);
  struct tm tv;
  localtime_r(&tnow, &tv);
  if (tv.tm_year + 1900 < 2024) {
    return false; // not synced yet
  }
  int dx, dy;
  clock_shift(&dx, &dy);
  int disp_w = u8g2_GetDisplayWidth(&s_u8g2);
  char hhmm[16];
  snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tv.tm_hour, tv.tm_min);
  u8g2_SetFont(&s_u8g2, u8g2_font_logisoso22_tf);
  int w = u8g2_GetStrWidth(&s_u8g2, hhmm);
  u8g2_DrawStr(&s_u8g2, (disp_w - w) / 2 + dx, 22 + dy, hhmm);
  static const char *kDow[] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
  const char *dow = kDow[(tv.tm_wday >= 0 && tv.tm_wday <= 6) ? tv.tm_wday : 0];
  char dd[16];
  snprintf(dd, sizeof(dd), "%02d/%02d", tv.tm_mday, tv.tm_mon + 1);
  u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
  int w1 = u8g2_GetStrWidth(&s_u8g2, dow);
  int w2 = u8g2_GetStrWidth(&s_u8g2, dd);
  int sp = 4;
  int x = (disp_w - (w1 + sp + w2)) / 2;
  u8g2_DrawStr(&s_u8g2, x + dx, 30 + dy, dow);
  u8g2_DrawStr(&s_u8g2, x + w1 + sp + dx, 30 + dy, dd);
  return true;
}

static void draw_overlay(void) {
  int disp_h = u8g2_GetDisplayHeight(&s_u8g2);
  int disp_w = u8g2_GetDisplayWidth(&s_u8g2);

  if (s_overlay.kind == 1) { // volume
    u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
    u8g2_DrawStr(&s_u8g2, 2, 8, "VOL");
    char v[8];
    snprintf(v, sizeof(v), "%d%%", s_overlay.vol_pct);
    u8g2_SetFont(&s_u8g2, u8g2_font_logisoso20_tf);
    int w = u8g2_GetStrWidth(&s_u8g2, v);
    u8g2_DrawStr(&s_u8g2, (disp_w - w) / 2, 21, v);
    int y = disp_h - 4;
    u8g2_DrawFrame(&s_u8g2, 4, y, disp_w - 8, 3);
    int fill = (disp_w - 10) * s_overlay.vol_pct / 100;
    if (fill > 0)
      u8g2_DrawBox(&s_u8g2, 5, y + 1, fill, 1);
    return;
  }

  if (s_overlay.kind == 2) { // codec
    char buf[40];
    if (s_overlay.codec_rate)
      snprintf(buf, sizeof(buf), "%s %u.%uk", s_overlay.codec,
               (unsigned)(s_overlay.codec_rate / 1000),
               (unsigned)((s_overlay.codec_rate % 1000) / 100));
    else
      snprintf(buf, sizeof(buf), "%s", s_overlay.codec);
    u8g2_SetFont(&s_u8g2, u8g2_font_6x13_tf);
    int w = u8g2_GetStrWidth(&s_u8g2, buf);
    u8g2_DrawStr(&s_u8g2, (disp_w - w) / 2, 13, buf);
    u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
    const char *sub = "AirPlay stream";
    int w2 = u8g2_GetStrWidth(&s_u8g2, sub);
    u8g2_DrawStr(&s_u8g2, (disp_w - w2) / 2, 28, sub);
    return;
  }

  if (s_overlay.kind == 3) { // wifi
    if (s_overlay.wifi_ok) {
      u8g2_SetFont(&s_u8g2, u8g2_font_7x14_tf);
      u8g2_DrawStr(&s_u8g2, 2, 12, "WiFi OK");
      int bx = disp_w - 4;
      for (int i = 0; i < 4; i++) {
        int bh = 3 + i * 2;
        int x = bx - (3 - i) * 5;
        u8g2_DrawBox(&s_u8g2, x, 12 - bh, 3, bh);
      }
      u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
      u8g2_DrawStr(&s_u8g2, 2, 30, s_overlay.ip);
    } else {
      u8g2_SetFont(&s_u8g2, u8g2_font_unifont_t_vietnamese2);
      const char *l1 = "Mất WiFi!";
      int w = u8g2_GetUTF8Width(&s_u8g2, l1);
      u8g2_DrawUTF8(&s_u8g2, (disp_w - w) / 2, 14, l1);
      const char *l2 = "kết nối lại...";
      int w2 = u8g2_GetUTF8Width(&s_u8g2, l2);
      u8g2_DrawUTF8(&s_u8g2, (disp_w - w2) / 2, 30, l2);
    }
    return;
  }
}

static void display_render(void) {
  display_snapshot_t snap;

  taskENTER_CRITICAL(&s_display_mux);
  memcpy(snap.title, s_display.title, sizeof(snap.title));
  memcpy(snap.artist, s_display.artist, sizeof(snap.artist));
  memcpy(snap.album, s_display.album, sizeof(snap.album));
  snap.duration_secs = s_display.duration_secs;
  snap.position_secs = estimated_position_locked();
  snap.state = s_display.state;
  taskEXIT_CRITICAL(&s_display_mux);

  // Apply a scroll command requested by an event callback.
  int scroll_cmd = s_scroll_cmd;
  if (scroll_cmd) {
    s_scroll_cmd = 0;
    if (scroll_cmd == 1) {
      scroll_reset();
    } else {
      scroll_restart();
    }
  }

  u8g2_ClearBuffer(&s_u8g2);
  s_scroll.active = false;
  scroll_tick();

  if (s_overlay.kind != 0 && esp_timer_get_time() < s_overlay.until_us) {
    draw_overlay();
    send_dirty_rows();
    return;
  }
  if (s_overlay.kind != 0) {
    s_overlay.kind = 0; // expired -> fall back to normal state
  }

  switch (snap.state) {
  case DISPLAY_STATE_STANDBY:
  case DISPLAY_STATE_CONNECTED:
#if defined(CONFIG_DISPLAY_HEIGHT_32)
    if (!draw_clock()) {
      u8g2_SetFont(&s_u8g2, u8g2_font_7x14_tf);
      const char *l = (snap.state == DISPLAY_STATE_CONNECTED) ? "Connected"
                                                              : "AirPlay Ready";
      int disp_w = u8g2_GetDisplayWidth(&s_u8g2);
      int w = u8g2_GetStrWidth(&s_u8g2, l);
      u8g2_DrawStr(&s_u8g2, (disp_w - w) / 2, 20, l);
    }
#else
    u8g2_SetFont(&s_u8g2, u8g2_font_7x14_tf);
    u8g2_DrawUTF8(&s_u8g2, 0, 32,
                  snap.state == DISPLAY_STATE_CONNECTED ? "Connected"
                                                        : "AirPlay Ready");
#endif
    break;

  case DISPLAY_STATE_PLAYING:
  case DISPLAY_STATE_PAUSED: {
    bool paused = (snap.state == DISPLAY_STATE_PAUSED);
    int disp_w = u8g2_GetDisplayWidth(&s_u8g2);
    int top_max_w = paused ? disp_w - PAUSE_INDICATOR_W : disp_w;

#if defined(CONFIG_DISPLAY_HEIGHT_32)
    if (snap.title[0] == '\0') { // paired but no track yet -> show clock
      if (draw_clock()) {
        break;
      }
    }
    // Compact 2-line layout: "Title - Artist" (scrolling) + progress bar
    char line[METADATA_STRING_MAX * 2 + 4];
    const char *title = snap.title[0] ? snap.title : "---";
    const char *artist = snap.artist[0] ? snap.artist : "";
    if (artist[0]) {
      snprintf(line, sizeof(line), "%s - %s", title, artist);
    } else {
      snprintf(line, sizeof(line), "%s", title);
    }

    // Metric-based vertical layout (no clipping, no jump):
    // stack = text line + gap + progress line, centred on the panel.
    int disp_h = u8g2_GetDisplayHeight(&s_u8g2);
    u8g2_SetFont(&s_u8g2, u8g2_font_unifont_t_vietnamese2);
    int asc1 = u8g2_GetAscent(&s_u8g2);
    int desc1 = u8g2_GetDescent(&s_u8g2); /* negative */
    int text_h = asc1 - desc1;
    u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
    int asc2 = u8g2_GetAscent(&s_u8g2);
    int desc2 = u8g2_GetDescent(&s_u8g2);
    int prog_h = asc2 - desc2;
    int gap = 2;
    int total_h = text_h + gap + prog_h;
    int top = (disp_h - total_h) / 2;
    if (top < 0) top = 0;

    u8g2_SetFont(&s_u8g2, u8g2_font_unifont_t_vietnamese2);
    draw_scrolling_line(&s_u8g2, 0, top + asc1, line, top_max_w);

    // Line 2: Progress bar
    u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
    draw_progress(&s_u8g2, top + text_h + gap + asc2, snap.position_secs,
                  snap.duration_secs);
#else
    // Full 4-line layout for 128x64 displays
    // Line 1: Title (larger font, clipped for pause indicator)
    u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
    draw_scrolling_line(&s_u8g2, 0, 13, snap.title[0] ? snap.title : "---",
                        top_max_w);

    // Line 2: Artist
    u8g2_SetFont(&s_u8g2, u8g2_font_6x13_tf);
    draw_scrolling_line(&s_u8g2, 1, 28, snap.artist[0] ? snap.artist : "",
                        disp_w);

    // Line 3: Album
    draw_scrolling_line(&s_u8g2, 2, 42, snap.album[0] ? snap.album : "",
                        disp_w);

    // Line 4: Progress bar with times
    u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
    draw_progress(&s_u8g2, 62, snap.position_secs, snap.duration_secs);
#endif

    // Paused indicator (top-right)
    if (paused) {
      u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
      const char *paused_str = "||";
      int w = u8g2_GetUTF8Width(&s_u8g2, paused_str);
      u8g2_DrawUTF8(&s_u8g2, disp_w - w, 8, paused_str);
    }
    break;
  }
  }

  send_dirty_rows();
}

// ============================================================================
// Playback event callback
// ============================================================================

static void on_playback_event(playback_source_t source, playback_event_t event,
                              const playback_event_data_t *data,
                              void *user_data) {
  (void)source;
  (void)user_data;

  // Metadata strings are normalised OUTSIDE the critical section: the NFC
  // table walk is CPU-heavy and must never run with interrupts disabled, or it
  // delays the I2S DMA ISR and glitches playback (it would coincide with the
  // scroll reset, which made the two look like one bug).
  char ntitle[METADATA_STRING_MAX];
  char nartist[METADATA_STRING_MAX];
  char nalbum[METADATA_STRING_MAX];
  if (event == PLAYBACK_EVENT_METADATA && data) {
    if (data->metadata.title[0]) {
      vn_nfc(data->metadata.title, ntitle, sizeof(ntitle));
    }
    if (data->metadata.artist[0]) {
      vn_nfc(data->metadata.artist, nartist, sizeof(nartist));
    }
    if (data->metadata.album[0]) {
      vn_nfc(data->metadata.album, nalbum, sizeof(nalbum));
    }
  }

  taskENTER_CRITICAL(&s_display_mux);

  switch (event) {
  case PLAYBACK_EVENT_CONNECTED:
    s_display.state = DISPLAY_STATE_CONNECTED;
    memset(s_display.title, 0, sizeof(s_display.title));
    memset(s_display.artist, 0, sizeof(s_display.artist));
    memset(s_display.album, 0, sizeof(s_display.album));
    s_display.duration_secs = 0;
    s_display.position_secs = 0;
    s_display.sync_time_us = 0;
    s_display.dirty = true;
    s_scroll_cmd = 1;
    break;

  case PLAYBACK_EVENT_PLAYING:
    s_display.state = DISPLAY_STATE_PLAYING;
    s_display.sync_time_us = esp_timer_get_time();
    s_display.dirty = true;
    break;

  case PLAYBACK_EVENT_PAUSED:
    // Freeze position at current estimate before pausing
    s_display.position_secs = estimated_position_locked();
    s_display.sync_time_us = 0;
    s_display.state = DISPLAY_STATE_PAUSED;
    s_display.dirty = true;
    break;

  case PLAYBACK_EVENT_DISCONNECTED:
    s_display.state = DISPLAY_STATE_STANDBY;
    memset(s_display.title, 0, sizeof(s_display.title));
    memset(s_display.artist, 0, sizeof(s_display.artist));
    memset(s_display.album, 0, sizeof(s_display.album));
    s_display.duration_secs = 0;
    s_display.position_secs = 0;
    s_display.sync_time_us = 0;
    s_display.standby_since_us = esp_timer_get_time();
    s_display.dirty = true;
    s_scroll_cmd = 1;
    break;

  case PLAYBACK_EVENT_METADATA:
    if (data) {
      // Detect a real track change so a spurious mid-song progress update
      // neither resets the progress bar nor rewinds the scrolling title.
      bool track_changed = false;
      if (data->metadata.title[0]) {
        track_changed =
            strncmp(s_display.title, ntitle, METADATA_STRING_MAX) != 0;
        memcpy(s_display.title, ntitle, sizeof(s_display.title));
      }
      if (data->metadata.artist[0]) {
        memcpy(s_display.artist, nartist, sizeof(s_display.artist));
      }
      if (data->metadata.album[0]) {
        memcpy(s_display.album, nalbum, sizeof(s_display.album));
      }
      if (data->metadata.duration_secs) {
        s_display.duration_secs = data->metadata.duration_secs;
      }
      // AirPlay occasionally emits position_secs=0 mid-song without a track
      // change, which would reset the progress bar. Only accept 0 on an
      // actual track change; otherwise ignore it and keep the current
      // interpolated position.
      if (data->metadata.position_secs != 0 || track_changed) {
        s_display.position_secs = data->metadata.position_secs;
        s_display.sync_time_us = esp_timer_get_time();
      }
      s_display.dirty = true;
      if (track_changed) {
        s_scroll_cmd = 2; // restart the marquee only on a real track change
      }
    }
    break;
  }

  taskEXIT_CRITICAL(&s_display_mux);
}

// ============================================================================
// Display task
// ============================================================================

static void display_task(void *pvParameters) {
  (void)pvParameters;
  const TickType_t interval = pdMS_TO_TICKS(CONFIG_DISPLAY_UPDATE_MS);
  const TickType_t one_sec = pdMS_TO_TICKS(1000);
  const TickType_t scroll_interval = pdMS_TO_TICKS(SCROLL_INTERVAL_MS);
  const int64_t blank_timeout_us =
      (int64_t)CONFIG_DISPLAY_BLANK_TIMEOUT_MS * 1000;
  TickType_t last_wake = xTaskGetTickCount();
  bool blanked = false;
  int last_min = -1;

  // Initial render
  display_render();

  while (1) {
    bool is_playing = (s_display.state == DISPLAY_STATE_PLAYING);

    // Transient overlay (volume / codec / wifi): refresh quickly and let
    // display_render() fall back to the normal state once it expires.
    if (s_overlay.kind != 0) {
      vTaskDelay(pdMS_TO_TICKS(200));
      last_wake = xTaskGetTickCount();
      display_render();
      continue;
    }

    // Any state other than idle standby means the panel must be showing
    // something, regardless of which branch below ends up rendering it.
    if (blanked && s_display.state != DISPLAY_STATE_STANDBY) {
      u8g2_SetPowerSave(&s_u8g2, 0);
      blanked = false;
    }

    if (s_scroll.active) {
      // A plain delay would add each render to the frame period, tying the
      // scroll speed to I2C timing rather than to the clock.
      if (xTaskDelayUntil(&last_wake, scroll_interval) == pdFALSE) {
        // Already past the deadline, so xTaskDelayUntil did not block. Yield
        // the minimum to keep the loop from spinning, then restart the cadence
        // from now; waiting out another whole interval would stall the scroll
        // exactly when it is already behind.
        vTaskDelay(1);
        last_wake = xTaskGetTickCount();
      }
      s_display.dirty = false;
      display_render();
      continue;
    }
    if (is_playing) {
      vTaskDelay(one_sec);
      last_wake = xTaskGetTickCount();
      s_display.dirty = false;
      display_render();
      continue;
    }
    vTaskDelay(interval);
    last_wake = xTaskGetTickCount();
    if (s_display.dirty) {
      s_display.dirty = false;
      display_render();
    } else if (blank_timeout_us > 0 && !blanked &&
               s_display.state == DISPLAY_STATE_STANDBY &&
               esp_timer_get_time() - s_display.standby_since_us >=
                   blank_timeout_us) {
      u8g2_SetPowerSave(&s_u8g2, 1);
      blanked = true;
    } else if (!blanked && (s_display.state == DISPLAY_STATE_STANDBY ||
                            s_display.state == DISPLAY_STATE_CONNECTED)) {
      // Live clock: repaint when the minute changes.
      time_t tn = time(NULL);
      struct tm tx;
      localtime_r(&tn, &tx);
      if (tx.tm_min != last_min) {
        last_min = tx.tm_min;
        display_render();
      }
    }
  }
}

// ============================================================================
// Initialization
// ============================================================================

void display_init(void *bus) {
  s_overlay.kind = 0; // don't flash a boot-time volume overlay
#if defined(CONFIG_DISPLAY_BUS_SPI)
  ESP_LOGI(
      TAG, "Initializing OLED display (SPI: CLK=%d MOSI=%d CS=%d DC=%d RST=%d)",
      CONFIG_DISPLAY_SPI_CLK, CONFIG_DISPLAY_SPI_MOSI, CONFIG_DISPLAY_SPI_CS,
      CONFIG_DISPLAY_SPI_DC, CONFIG_DISPLAY_SPI_RST);

  u8g2_esp32_hal_t hal = U8G2_ESP32_HAL_DEFAULT;
  if (bus == NULL) {
    hal.bus.spi.clk = CONFIG_DISPLAY_SPI_CLK;
    hal.bus.spi.mosi = CONFIG_DISPLAY_SPI_MOSI;
  }
  hal.bus.spi.cs = CONFIG_DISPLAY_SPI_CS;
  hal.dc = CONFIG_DISPLAY_SPI_DC;
  hal.reset = CONFIG_DISPLAY_SPI_RST;
  u8g2_esp32_hal_init(hal);
  if (bus != NULL) {
    u8g2_esp32_hal_set_spi_host((spi_host_device_t)(intptr_t)bus);
  }

  // Setup u8g2 for the selected display driver and height (SPI)
#if defined(CONFIG_DISPLAY_DRIVER_SH1106)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_sh1106_128x32_visionox_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                      u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_sh1106_128x64_noname_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                    u8g2_esp32_gpio_and_delay_cb);
#endif
#elif defined(CONFIG_DISPLAY_DRIVER_SSD1309)
  u8g2_Setup_ssd1309_128x64_noname0_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                      u8g2_esp32_gpio_and_delay_cb);
#elif defined(CONFIG_DISPLAY_DRIVER_SH1107)
  u8g2_Setup_sh1107_seeed_128x128_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                    u8g2_esp32_gpio_and_delay_cb);
#else // SSD1306 (default)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_ssd1306_128x32_univision_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_ssd1306_128x64_vcomh0_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                     u8g2_esp32_gpio_and_delay_cb);
#endif
#endif

#else // I2C (default)
  ESP_LOGI(TAG, "Initializing OLED display (I2C: SDA=%d SCL=%d addr=0x%02x)",
           CONFIG_DISPLAY_I2C_SDA, CONFIG_DISPLAY_I2C_SCL,
           CONFIG_DISPLAY_I2C_ADDR);

  // The generic board passes no bus, so create one from CONFIG_DISPLAY_I2C_*.
  // Without this the OLED stays dark on boards whose board.c has no I2C.
  i2c_master_bus_handle_t owned_bus = NULL;
  if (bus == NULL) {
    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = CONFIG_DISPLAY_I2C_SDA,
        .scl_io_num = CONFIG_DISPLAY_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_config, &owned_bus);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to create display I2C bus: %s",
               esp_err_to_name(err));
      return;
    }
    ESP_LOGI(TAG, "Display I2C bus created (SDA=%d SCL=%d)",
             CONFIG_DISPLAY_I2C_SDA, CONFIG_DISPLAY_I2C_SCL);
  }
  i2c_master_bus_handle_t i2c_bus =
      (bus != NULL) ? (i2c_master_bus_handle_t)bus : owned_bus;

  // Probe for the display before attempting init. OLED controllers can take
  // up to 100ms to boot after power-on, so retry a few times with delays.
  bool display_found = false;
  for (int attempt = 0; attempt < 5; attempt++) {
    if (attempt > 0) {
      vTaskDelay(pdMS_TO_TICKS(50));
      i2c_master_bus_reset(i2c_bus);
    }
    if (i2c_master_probe(i2c_bus, CONFIG_DISPLAY_I2C_ADDR, 100) == ESP_OK) {
      display_found = true;
      break;
    }
    ESP_LOGD(TAG, "Display probe attempt %d failed", attempt + 1);
  }

  if (!display_found) {
    ESP_LOGW(
        TAG,
        "No OLED display at I2C addr 0x%02x after retries — display disabled",
        CONFIG_DISPLAY_I2C_ADDR);
    i2c_master_bus_reset(i2c_bus);
    // Scan the bus so the caller can see what is actually present
    ESP_LOGW(TAG, "Scanning I2C bus for devices...");
    bool found_any = false;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
      if (i2c_master_probe(i2c_bus, addr, 10) == ESP_OK) {
        ESP_LOGW(TAG, "  found device at 0x%02x", addr);
        found_any = true;
      }
    }
    if (!found_any) {
      ESP_LOGW(TAG, "  no devices found on I2C bus");
    }
    return;
  }

  // Configure the ESP32 HAL for I2C
  u8g2_esp32_hal_t hal = U8G2_ESP32_HAL_DEFAULT;
  u8g2_esp32_hal_init(hal);
  u8g2_esp32_hal_set_i2c_bus(i2c_bus);

  // Setup u8g2 for the selected display driver and height (I2C)
#if defined(CONFIG_DISPLAY_DRIVER_SH1106)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_sh1106_i2c_128x32_visionox_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_sh1106_i2c_128x64_noname_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#endif
#elif defined(CONFIG_DISPLAY_DRIVER_SSD1309)
  u8g2_Setup_ssd1309_i2c_128x64_noname0_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#elif defined(CONFIG_DISPLAY_DRIVER_SH1107)
  u8g2_Setup_sh1107_i2c_seeed_128x128_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else // SSD1306 (default)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_ssd1306_i2c_128x32_univision_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_ssd1306_i2c_128x64_noname_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#endif
#endif

  // Set I2C address (u8x8 expects left-shifted 7-bit address)
  u8x8_SetI2CAddress(&s_u8g2.u8x8, CONFIG_DISPLAY_I2C_ADDR << 1);
#endif // DISPLAY_BUS

  u8g2_InitDisplay(&s_u8g2);
  u8g2_SetPowerSave(&s_u8g2, 0);

#ifdef CONFIG_DISPLAY_FLIP
  u8g2_SetFlipMode(&s_u8g2, 1);
#endif

  u8g2_ClearBuffer(&s_u8g2);
  u8g2_SendBuffer(&s_u8g2);

  // Initialize state
  s_display.state = DISPLAY_STATE_STANDBY;
  s_display.standby_since_us = esp_timer_get_time();
  s_display.dirty = true;

  // Register for RTSP events
  playback_events_register(on_playback_event, NULL);

  // Start display refresh task. Left unpinned: SendBuffer blocks eight times a
  // frame, and the audio core wakes every 5.8 ms, so affinity there is costly.
  xTaskCreate(display_task, "display", 4096, NULL, 3, NULL);
  s_ready = true;

  ESP_LOGI(TAG, "OLED display initialized");
}
