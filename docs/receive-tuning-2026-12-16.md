# Receiving over long and lossy paths (2026-12-16)

What decides single-stream TCP receive speed (`iperf3 -R`, the device receives)
on an ESP32-S3 with ESP-IDF v5.5.5, and which settings fix it. Everything is
measured, on four ESP32-S3 boards with 8 MB octal PSRAM on a 2.4 GHz network
(RSSI -32 to -47 dBm), against stock iperf3 3.18 on a wired Linux host.
Latency and loss were added on that host with `tc netem`, on traffic to (and,
for the uplink tests, from) the board under test only; emulated latency was
checked against real servers at 15, 52, 110 and 184 ms and matched within
about 10%.

All figures are single-stream `-R` in Mbit/s, the median over the four boards
(2 runs each without loss, 1 with loss, 10 s per run), two significant digits.

## The builds

- **example** before today's change: 240 MHz, 32 KB instruction cache, TCP
  window 64 KB, Wi-Fi and lwIP buffers in internal RAM, no SACK.
- **+ SACK + copy + OOSEQ 0**: the example with `LWIP_TCP_SACK_OUT`,
  `LWIP_L2_TO_L3_COPY` and `LWIP_TCP_OOSEQ_MAX_PBUFS=0` (now the example's
  defaults).
- **256 KB / 1 MB**: window scaling (`LWIP_WND_SCALE`, `LWIP_TCP_RCV_SCALE`
  3 / 4), the window and Wi-Fi/lwIP buffers in PSRAM
  (`SPIRAM_TRY_ALLOCATE_WIFI_LWIP`, which needs `SPIRAM_IGNORE_NOTFOUND` off),
  plus SACK, copy and OOSEQ 0.

## Latency (no loss)

| RTT added | example | + SACK + copy + OOSEQ 0 | 256 KB | 1 MB |
|---|---|---|---|---|
| 0 | 33 | 35 | 34 | 30 |
| 15 ms | 16 | 22 | 35 | 32 |
| 50 ms | 6.6 | 6.9 | 29 | 34 |
| 110 ms | 4.1 | 4.1 | 17 | 34 |
| 190 ms | 2.5 | 2.5 | 9.8 | 32 |
| 300 ms | 1.6 | 1.6 | 6.0 | 21 |
| 500 ms | 0.92 | 0.92 | 3.4 | 11 |

Without loss the window decides: at most one window per round trip
(64 KB / 190 ms = 2.8 Mbit/s). Clock, caches and where the buffers live only
show at short range.

## Loss (towards the board)

| condition | example | + SACK + copy + OOSEQ 0 | 256 KB | 1 MB |
|---|---|---|---|---|
| 15 ms + 1% | 1.9 | 8.4* | 31 | 34 |
| 15 ms + 5% | 0.39 | 7.6* | 27 | 31 |
| 50 ms + 1% | 0.49 | 6.0 | 21 | 28 |
| 50 ms + 5% | 0.26 | 4.9 | 16 | 23 |
| 190 ms + 1% | 0.39 | 2.1 | 6.2 | 13 |
| 190 ms + 5% | 0.09 | 1.5 | 5.1 | 11 |

\* four boards shared the channel for these runs, about 8-9 Mbit/s each at most.

- **`LWIP_L2_TO_L3_COPY`** is the essential one. Without it lwIP keeps the
  Wi-Fi driver's receive buffers in its out-of-order queue; with a big window
  that queue takes every buffer, the radio can receive nothing (not even the
  resent segment), the board goes silent for about 15 s until the queue times
  out, and then throws it away. Captured on the bench; the audio radio found
  the same the day before.
- **`LWIP_TCP_OOSEQ_MAX_PBUFS=0`**: `SPIRAM_IGNORE_NOTFOUND=y` silently caps
  the out-of-order queue at 4 pbufs; with the copy in place there is no reason
  for the cap.
- **`LWIP_TCP_SACK_OUT`** turns one loss into one resend: with copy and OOSEQ 0
  it is worth 20-80% more under loss.
- Both the copy and window scaling cost nothing measurable without loss.

## Things that made no difference

- **Loss of the board's ACKs** (1% and 5% towards the server, 15 and 190 ms):
  no change for any build. Each ACK repeats everything before it.
- **ACK every segment** (lwIP patched to skip delayed ACKs): within noise with
  loss either way, slightly slower at short range.
- **Server congestion control** (BBR instead of cubic, `-C bbr`): better with
  SACK, worse without, and less stable; it is the server's choice anyway.

## Outages

100% loss for B seconds in the middle of a stream (radio settings and the
example alike, in either direction):

| outage | 1 s | 2 s | 4 s | 8 s | 16 s |
|---|---|---|---|---|---|
| silence | 1.0 s | 2.5 s | 6.5 s | 13 s | 27 s |

The server's retransmission timer doubles while the link is out (resends seen
after 0.44, 0.86, 1.7, 3.4, 6.9, 13.6 s), so after the link is back nothing
moves until the next resend. No receiver setting shortens that; a client that
reconnects after 3-4 s without data skips it.

## Cost

| build | PSRAM peak | internal RAM peak | CPU at that rate |
|---|---|---|---|
| example | 0 | 60-90 KB | |
| + SACK + copy + OOSEQ 0 | 0 | about 40 KB | copy about 36 us per packet |
| 256 KB | about 290 KB | about 25 KB | |
| 1 MB | about 1.1 MB | about 32 KB | tcpip task up to ~45% of a core at 10+ Mbit/s |

## Recommendation

Everywhere:

```
CONFIG_LWIP_L2_TO_L3_COPY=y
CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS=0
CONFIG_LWIP_TCP_SACK_OUT=y
```

For long paths, with PSRAM to spare (PSRAM required at boot):

```
# CONFIG_SPIRAM_IGNORE_NOTFOUND is not set
CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y
CONFIG_LWIP_WND_SCALE=y
CONFIG_LWIP_TCP_RCV_SCALE=3          # 4 for the 1 MB window
CONFIG_LWIP_TCP_WND_DEFAULT=262144   # 1024000 for 1 MB
CONFIG_LWIP_TCP_RECVMBOX_SIZE=256    # 1024 for 1 MB
CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=128  # 512 for 1 MB
CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM=128
```

and in a streaming client, reconnect after 3-4 s without data.
