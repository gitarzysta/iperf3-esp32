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

`components/iperf3_client` is an ESP-IDF component. To use it in another
project, add to that project's `main/idf_component.yml`:

```yaml
dependencies:
  iperf3_client:
    git: https://github.com/gitarzysta/iperf3-esp32.git
    path: components/iperf3_client
    version: main        # or a tag or commit
```

and `REQUIRES iperf3_client` in the component that calls it. The API is in
`include/iperf3_client.h`, and `components/iperf3_client/README.md` covers usage
and what the client costs.

## Example: console app

`examples/iperf3_console` joins Wi-Fi and offers these console commands:

```
iperf3 [-c <host>] [-p <port>] [-t <s>] [-i <s>] [-P <n>] [-R] [-l <bytes>] [-b <bytes>] [--psram] [--core <0|1>]
wifi <ssid> [<password>]     save a Wi-Fi network and join it
setup                        open the Wi-Fi setup hotspot
server <host> [<port>]       save the default server, used when iperf3 has no -c
config                       show the network, the hotspot and the saved server
```

Wi-Fi setup works like the audio radio's:

- The network is kept by the Wi-Fi driver in the `nvs` partition. The example's
  partition table puts `nvs` where the video boards' firmware has it (0x9000,
  16 KB), so flashed over one of them it joins the network that board knew.
- With no network saved, when the saved one is not joined within 30 s, when
  BOOT is held for 3 s, or on `setup`, the board opens the open hotspot
  `iperf3-XXXXXX`. On it, any address in a browser leads to the setup page:
  it lists the networks around, joins the one picked while the hotspot stays
  up, shows the board's new address or why it failed (a wrong password puts
  the previous network back), and saves the default iperf3 server. The
  hotspot, its DNS and its web server close 60 s after the board joined; they
  are the only listening sockets, and only while the hotspot is open.
- The default server is kept in NVS (namespace `iperf3`). Kconfig's
  `EXAMPLE_WIFI_SSID`/`PASSWORD` and `EXAMPLE_IPERF3_SERVER`/`PORT` apply only
  while nothing is saved. `EXAMPLE_AUTORUN` runs `;`-separated commands once
  after the first IP address.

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
