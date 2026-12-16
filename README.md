# iperf3-esp32

An iperf3 **client** for ESP-IDF (tested on ESP32-S3, ESP-IDF v5.5.5) that runs
TCP tests against a stock `iperf3 -s`. Nothing listens on the device.

- iperf3 control protocol: cookie, JSON parameter exchange, state machine,
  results exchange, clean shutdown (`IPERF_DONE`)
- TCP forward (device sends) and reverse (`-R`, device receives)
- parallel streams (`-P`, up to 8), duration, interval reports
- reports what the test cost the device: CPU busy per core, CPU share of the
  client tasks, lwIP `tcpip` and Wi-Fi tasks, internal RAM and PSRAM use

UDP is not implemented.

## Component

`components/iperf3_client`, API in `include/iperf3_client.h`:

```c
iperf3_opts_t o = IPERF3_OPTS_DEFAULT();
o.duration_s = 10;
o.parallel = 4;
o.reverse = true;
iperf3_result_t r;
if (iperf3_client_run("192.168.1.10", &o, &r) == ESP_OK) {
    printf("board %.2f Mbit/s, server %.2f Mbit/s\n", r.local_bps / 1e6, r.remote_bps / 1e6);
}
```

`iperf3_client_run()` blocks for the test. `interval_cb` in the options gets
each interval report. `iperf3_client_stop()` ends a running test early, still
with a results exchange.

Each stream is a task (3 KB stack by default) doing blocking `send()`/`recv()`;
all streams share one 16 KB buffer (`buf_size`, optionally in PSRAM). The
caller's task runs the control connection.

The CPU figures need `CONFIG_FREERTOS_USE_TRACE_FACILITY` and
`CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`; without them `cost.cpu_valid` is
false. Core busy = 100 % minus that core's idle task share over the timed
part of the test. RAM "peak use" = free heap before the test minus the lowest
free heap during it, so it includes lwIP and Wi-Fi buffers the test caused.

### Agreement with the server's numbers

Board and server count different things, as with two stock iperf3 ends:

- The sender counts bytes handed to its socket; the receiver counts bytes
  read. Data still in the sender's socket buffer when the test ends is
  counted by the sender only.
- The Linux server reads TCP in whole blocks of `len` (128 KB by default), so
  its receiver count moves in 128 KB steps per stream.

## Example: console app

`examples/iperf3_console` joins Wi-Fi and offers:

```
iperf3 [-c <host>] [-p <port>] [-t <s>] [-i <s>] [-P <n>] [-R] [-l <bytes>] [-b <bytes>] [--psram] [--core <0|1>]
wifi <ssid> [<password>]     save Wi-Fi credentials (NVS) and reconnect
server <host> [<port>]       save the default server, used when iperf3 has no -c
config                       show the saved settings
```

Settings live in the default `nvs` partition (namespace `iperf3`); the
Kconfig values (`EXAMPLE_WIFI_SSID`, `EXAMPLE_WIFI_PASSWORD`,
`EXAMPLE_IPERF3_SERVER`, `EXAMPLE_IPERF3_PORT`) apply while nothing is saved.
`EXAMPLE_AUTORUN` runs `;`-separated commands once after the first IP address.

The console is on USB-Serial-JTAG. `sdkconfig.defaults` raises the lwIP and
Wi-Fi buffers for throughput (TCP window 65534, send buffer 32768: with 65534
four forward streams exhausted internal RAM on the emulator).

```
cd examples/iperf3_console
idf.py build flash monitor
```

## Licence

MIT. Written clean-room: iperf3's source (BSD-3 with an additional
"Enhancements" clause, LBNL) was read only to learn the wire protocol; none of
its code is included.
