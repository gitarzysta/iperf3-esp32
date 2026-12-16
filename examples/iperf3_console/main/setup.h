/*
 * The Wi-Fi setup hotspot: an open access point, a DNS server that answers
 * every name with the board's address, and the setup page. All three exist
 * only while the hotspot is open; see wifi.h for when that is.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Wi-Fi must be started. */
void setup_open(void);
void setup_close(void);
bool setup_active(void);
/* The hotspot's name, "iperf3-" and the last three bytes of the AP MAC. */
const char *setup_ssid(void);

/* What the hotspot shows: "" while waiting for a network to be picked, then
 * "Connecting to X...", "Wrong password for X?", "Connected to X: ...". */
void setup_set_status(const char *text, bool failed);
