/*
 * Example settings kept in the default NVS partition (namespace "iperf3"):
 * Wi-Fi credentials and the default iperf3 server. Kconfig values are the
 * fallback while a key is unset.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>

typedef struct {
    char     ssid[33];
    char     password[65];
    char     server[64];
    uint16_t port;
} settings_t;

void settings_load(settings_t *s);
/* Registers `wifi`, `server` and `config` console commands. reconnect is
 * called after new Wi-Fi credentials are saved. */
void settings_register_cmds(settings_t *s, void (*reconnect)(const settings_t *s));
