/*
 * iperf3 client for ESP-IDF.
 *
 * Speaks the iperf3 control protocol to a stock `iperf3 -s` and runs TCP
 * tests in either direction with one or more parallel streams. Client only:
 * nothing listens on the device.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPERF3_DEFAULT_PORT        5201
#define IPERF3_MAX_STREAMS         8
#define IPERF3_MAX_CORES           2

/* One interval report, delivered while the test runs. */
typedef struct {
    int      stream_index;      /* 0..n-1 for a stream, -1 for the sum */
    int      stream_id;         /* iperf3 stream id (1, 3, 4, ...), 0 for the sum */
    double   start;             /* seconds since the test started */
    double   end;
    uint64_t bytes;
    double   bits_per_second;
    /* CPU over the same interval (the same on every line of it), as in
     * iperf3_cost_t; cpu_valid is false without FreeRTOS run-time stats. */
    bool     cpu_valid;
    int      cores;
    float    core_busy_pct[IPERF3_MAX_CORES];
    float    client_pct;
} iperf3_interval_t;

typedef void (*iperf3_interval_cb_t)(const iperf3_interval_t *iv, void *ctx);

typedef struct {
    uint16_t port;              /* 0 = 5201 */
    uint32_t duration_s;        /* 0 = 10 */
    uint32_t interval_ms;       /* 0 = no interval reports */
    uint8_t  parallel;          /* 0 = 1, max IPERF3_MAX_STREAMS */
    bool     reverse;           /* true = server sends, device receives (-R) */
    uint32_t block_len;         /* "len" sent to the server; 0 = 131072 like iperf3 */
    uint32_t buf_size;          /* send/recv buffer, shared by all streams; 0 = 16384 */
    bool     buf_in_psram;      /* put that buffer in PSRAM */
    uint32_t stream_stack;      /* stream task stack; 0 = 3072 */
    uint8_t  stream_prio;       /* stream task priority; 0 = 5 */
    int8_t   stream_core;       /* -1 = no affinity, else 0 or 1 */
    uint32_t connect_timeout_ms;/* 0 = 10000 */
    const char *congestion;     /* TCP congestion algorithm asked of the server (iperf3 -C),
                                   e.g. "bbr"; it applies where the server sends (-R); NULL = its default */
    uint8_t  rx_wait_ms;        /* receiving: after a read that took less than a full
                                   buffer, wait this long before the next, so reads come
                                   in fewer, larger batches; 0 = read again at once */
    iperf3_interval_cb_t interval_cb;
    void    *cb_ctx;
} iperf3_opts_t;

#define IPERF3_OPTS_DEFAULT() { .stream_core = -1 }

typedef struct {
    int      id;
    uint64_t local_bytes;       /* bytes this device sent (forward) or received (-R) */
    uint64_t remote_bytes;      /* bytes the server reported for the same stream */
    double   local_seconds;
    double   remote_seconds;
} iperf3_stream_result_t;

/* What the test cost the device, measured over the run. */
typedef struct {
    int      cores;
    bool     cpu_valid;                         /* false without FreeRTOS run-time stats */
    float    core_busy_pct[IPERF3_MAX_CORES];   /* 100 - idle task share, per core */
    /* Shares of one core's time over the run (100 = one full core), with
     * the core each group ran on, or -1 when it was not pinned. */
    float    client_pct;                        /* this component's tasks + the caller */
    float    tcpip_pct;                         /* lwIP tcpip_thread */
    float    wifi_pct;                          /* Wi-Fi driver task */
    int      client_core, tcpip_core, wifi_core;
    uint32_t internal_before;                   /* free internal heap before the test */
    uint32_t internal_min;                      /* lowest free internal heap during it */
    uint32_t psram_before;
    uint32_t psram_min;
    uint32_t own_internal;                      /* bytes this component allocated itself */
    uint32_t own_psram;
} iperf3_cost_t;

typedef struct {
    bool     reverse;
    int      streams;
    iperf3_stream_result_t stream[IPERF3_MAX_STREAMS];
    uint64_t local_bytes;
    uint64_t remote_bytes;
    double   local_seconds;
    double   remote_seconds;
    double   local_bps;         /* this device's side */
    double   remote_bps;        /* the server's side */
    double   sender_bps;        /* iperf3's "sender" line */
    double   receiver_bps;      /* iperf3's "receiver" line */
    double   remote_cpu_total;  /* server's CPU use as it reported it */
    int      remote_retransmits;/* summed from the server when it sent them, else -1 */
    iperf3_cost_t cost;
} iperf3_result_t;

/*
 * Run one test against host (IPv4 address or name). Blocks for the test's
 * duration plus setup. Returns ESP_OK when the full exchange, results
 * included, completed.
 */
esp_err_t iperf3_client_run(const char *host, const iperf3_opts_t *opts, iperf3_result_t *result);

/* Ask a running test to stop early; it ends cleanly with results. */
void iperf3_client_stop(void);

#ifdef __cplusplus
}
#endif
