// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sdkconfig.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * OLED display module - Shows track metadata, playback position &
 * progress bar. Registers as an RTSP event observer to receive metadata
 * updates automatically.
 *
 * When CONFIG_DISPLAY_ENABLED is not set, display_init() is an inline no-op
 * and no display code is compiled or linked.
 */

#ifdef CONFIG_DISPLAY_ENABLED

/**
 * Initialize the OLED display and register for RTSP events.
 *
 * @param bus  Pre-initialised bus handle to share with the board:
 *             - I2C mode: pass an i2c_master_bus_handle_t
 *             - SPI mode: pass (void*)(intptr_t)spi_host_device_t
 *             Pass NULL to let the display component initialise its own bus
 *             (uses the GPIO pins from Kconfig).
 */
void display_init(void *bus);

/* Transient overlays (ignored on builds without an OLED driver). */
void display_show_volume(int percent);
void display_show_codec(const char *codec, uint32_t sample_rate);
void display_show_wifi(bool connected, const char *ip);

#else

static inline void display_init(void *bus) {
  (void)bus;
}
static inline void display_show_volume(int percent) { (void)percent; }
static inline void display_show_codec(const char *codec, uint32_t rate) {
  (void)codec;
  (void)rate;
}
static inline void display_show_wifi(bool connected, const char *ip) {
  (void)connected;
  (void)ip;
}

#endif
