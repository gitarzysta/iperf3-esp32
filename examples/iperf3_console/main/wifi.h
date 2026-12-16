/*
 * Wi-Fi for the example, set up the way the audio radio and the video boards
 * do it:
 *
 * - The network is kept by the Wi-Fi driver in the default NVS partition
 *   (WIFI_STORAGE_FLASH), the same place the video boards' firmware keeps it,
 *   so flashing this example over one of them keeps its network.
 * - With no network saved, when the saved one is not joined within
 *   WIFI_SETUP_AFTER_MS, when BOOT is held for 3 s, or on the `setup`
 *   command, the board opens the open hotspot "iperf3-XXXXXX" next to its
 *   station. Any address typed in a browser on it leads to the setup page
 *   (setup.c), which lists the networks around, joins the one picked while
 *   the hotspot stays up and shows the board's new address. The hotspot
 *   closes 60 s after the board joined. A network picked there that does not
 *   take is replaced by the one saved before.
 * - Kconfig's EXAMPLE_WIFI_SSID is used only while nothing is saved.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define WIFI_SETUP_AFTER_MS 30000

void wifi_start(void);
/* Waits up to ms for an IP address on the station; true when there is one. */
bool wifi_wait_ip(int ms);
/* Saves a network and joins it; the result comes as events (setup status). */
void wifi_join(const char *ssid, const char *password);
/* The network saved now, "" with none. */
void wifi_saved_ssid(char *out, size_t len);
/* The station's address, "" while it has none. */
void wifi_sta_ip(char *out, size_t len);
/* Opens the setup hotspot now. */
void wifi_open_setup(void);
