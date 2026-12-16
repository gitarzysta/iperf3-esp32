# iperf3_client

An iperf3 **client** for ESP-IDF (ESP-IDF 5.0 or later; tested on ESP32-S3 with
v5.5.5). It runs TCP tests against a stock `iperf3 -s`, forward or reverse
(`-R`), with up to 8 parallel streams (`-P`). Nothing listens on the device.

## Adding it to a project

Add it to your project's `main/idf_component.yml`; the build fetches it:

```yaml
dependencies:
  iperf3_client:
    git: https://github.com/gitarzysta/iperf3-esp32.git
    path: components/iperf3_client
    version: main        # or a tag or commit
```

or with the CLI:

```sh
idf.py add-dependency --git https://github.com/gitarzysta/iperf3-esp32.git \
    --git-ref main --path components/iperf3_client iperf3_client
```

Then `REQUIRES iperf3_client` (or `PRIV_REQUIRES`) in your component's
`CMakeLists.txt`. Copying `components/iperf3_client` into your project's
`components/` works too.

## Using it

```c
#include "iperf3_client.h"

iperf3_opts_t o = IPERF3_OPTS_DEFAULT();
o.duration_s = 10;
o.parallel = 4;
o.reverse = true;              /* the server sends, the device receives */
iperf3_result_t *r = calloc(1, sizeof(*r));
if (iperf3_client_run("192.168.1.10", &o, r) == ESP_OK) {
    printf("device %.2f Mbit/s, server %.2f Mbit/s\n", r->local_bps / 1e6, r->remote_bps / 1e6);
}
free(r);
```

`iperf3_client_run()` blocks for the test (setup plus `duration_s`) and needs
the network up. Set `interval_cb` for interval reports (bytes and rate per
stream and summed, with CPU busy per core and the client's share for the
same interval); `iperf3_client_stop()`
ends a running test early, still with the results exchange. One test runs at
a time.

What it costs and needs:

- one task per stream (`stream_stack`, 3 KB by default) and one shared 16 KB
  buffer (`buf_size`, `buf_in_psram`); the caller's task runs the control
  connection and needs about 4 KB of stack
- `result.cost` reports CPU busy per core and the shares of the client tasks,
  lwIP `tcpip` and the Wi-Fi task, given `CONFIG_FREERTOS_USE_TRACE_FACILITY`
  and `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`, plus internal RAM and PSRAM
  use during the test
- throughput depends on your lwIP and Wi-Fi buffer settings; see the example's
  `sdkconfig.defaults` for the ones used in testing

The full option and result fields are documented in `include/iperf3_client.h`.
