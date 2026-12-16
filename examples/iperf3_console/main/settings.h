/*
 * The example's own settings, in the default NVS partition (namespace
 * "iperf3"): the iperf3 server used when the iperf3 command gets no -c.
 * Wi-Fi credentials are kept by the Wi-Fi driver (the wifi_setup component).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"

typedef struct {
    char     server[64];
    uint16_t port;
} settings_t;

void settings_load(void);
const settings_t *settings_get(void);
esp_err_t settings_set_server(const char *host, uint16_t port);
/* Registers the `wifi`, `setup`, `server` and `config` console commands. */
void settings_register_cmds(void);
