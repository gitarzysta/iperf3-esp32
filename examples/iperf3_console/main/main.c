/*
 * iperf3 console example: joins Wi-Fi through the wifi_setup component and
 * offers an `iperf3` command.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "esp_console.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "argtable3/argtable3.h"
#include "iperf3_client.h"
#include "settings.h"
#include "slots.h"
#include "wifi_setup.h"

static const char *TAG = "example";

/* Rates the way iperf3 prints them: decimal units, bits per second. */
static void fmt_rate(char *out, size_t n, double bps)
{
    if (bps >= 1e9) {
        snprintf(out, n, "%.2f Gbits/sec", bps / 1e9);
    } else if (bps >= 1e6) {
        snprintf(out, n, "%.2f Mbits/sec", bps / 1e6);
    } else {
        snprintf(out, n, "%.2f Kbits/sec", bps / 1e3);
    }
}

/* Byte counts the way iperf3 prints them: binary units. */
static void fmt_bytes(char *out, size_t n, double b)
{
    if (b >= 1024.0 * 1024 * 1024) {
        snprintf(out, n, "%.2f GBytes", b / (1024.0 * 1024 * 1024));
    } else if (b >= 1024.0 * 1024) {
        snprintf(out, n, "%.2f MBytes", b / (1024.0 * 1024));
    } else {
        snprintf(out, n, "%.2f KBytes", b / 1024.0);
    }
}

static void on_interval(const iperf3_interval_t *iv, void *ctx)
{
    char b[24], r[24], cpu[48] = "";
    fmt_bytes(b, sizeof(b), iv->bytes);
    fmt_rate(r, sizeof(r), iv->bits_per_second);
    if (iv->cpu_valid) {
        /* busy per core, then the iperf3 tasks' share of one core */
        int n = snprintf(cpu, sizeof(cpu), "  cpu");
        for (int k = 0; k < iv->cores; k++) {
            n += snprintf(cpu + n, sizeof(cpu) - n, "%s%3.0f%%", k ? "/" : " ", iv->core_busy_pct[k]);
        }
        snprintf(cpu + n, sizeof(cpu) - n, " iperf3 %.0f%%", iv->client_pct);
    }
    if (iv->stream_index < 0) {
        printf("[SUM] %6.2f-%-6.2f sec  %12s  %16s%s\n", iv->start, iv->end, b, r, cpu);
    } else {
        printf("[%3d] %6.2f-%-6.2f sec  %12s  %16s%s\n", iv->stream_id, iv->start, iv->end, b, r, cpu);
    }
}

static void print_result(const iperf3_result_t *res)
{
    char b[24], r[24];
    const char *loc = res->reverse ? "receiver" : "sender";
    const char *rem = res->reverse ? "sender" : "receiver";
    printf("- - - - - - - - - - - - - - - - - - - - - - - - -\n");
    for (int i = 0; i < res->streams; i++) {
        const iperf3_stream_result_t *s = &res->stream[i];
        fmt_bytes(b, sizeof(b), s->local_bytes);
        fmt_rate(r, sizeof(r), s->local_seconds > 0 ? s->local_bytes * 8.0 / s->local_seconds : 0);
        printf("[%3d] 0.00-%.2f sec  %12s  %16s  board  %s\n", s->id, s->local_seconds, b, r, loc);
        fmt_bytes(b, sizeof(b), s->remote_bytes);
        fmt_rate(r, sizeof(r), s->remote_seconds > 0 ? s->remote_bytes * 8.0 / s->remote_seconds : 0);
        printf("[%3d] 0.00-%.2f sec  %12s  %16s  server %s\n", s->id, s->remote_seconds, b, r, rem);
    }
    if (res->streams > 1) {
        fmt_bytes(b, sizeof(b), res->local_bytes);
        fmt_rate(r, sizeof(r), res->local_bps);
        printf("[SUM] 0.00-%.2f sec  %12s  %16s  board  %s\n", res->local_seconds, b, r, loc);
        fmt_bytes(b, sizeof(b), res->remote_bytes);
        fmt_rate(r, sizeof(r), res->remote_bps);
        printf("[SUM] 0.00-%.2f sec  %12s  %16s  server %s\n", res->remote_seconds, b, r, rem);
    }
    printf("bytes: board %" PRIu64 ", server %" PRIu64 "\n", res->local_bytes, res->remote_bytes);
    if (res->remote_retransmits >= 0) {
        printf("server retransmits: %d\n", res->remote_retransmits);
    }
    printf("server CPU: %.1f%%\n", res->remote_cpu_total);

    const iperf3_cost_t *c = &res->cost;
    if (c->cpu_valid) {
        printf("board CPU busy:");
        for (int k = 0; k < c->cores; k++) {
            printf(" core%d %.1f%%", k, c->core_busy_pct[k]);
        }
        printf("\nof one core: iperf3 tasks %.1f%% (core %d), tcpip %.1f%% (core %d), wifi %.1f%% (core %d)\n",
               c->client_pct, c->client_core, c->tcpip_pct, c->tcpip_core, c->wifi_pct, c->wifi_core);
    } else {
        printf("board CPU: no run-time stats (enable CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS)\n");
    }
    printf("internal RAM: free before %" PRIu32 ", lowest during %" PRIu32 ", peak use %" PRIu32
           " (own allocations %" PRIu32 ")\n",
           c->internal_before, c->internal_min, c->internal_before - c->internal_min, c->own_internal);
    printf("PSRAM: free before %" PRIu32 ", lowest during %" PRIu32 ", peak use %" PRIu32
           " (own allocations %" PRIu32 ")\n",
           c->psram_before, c->psram_min, c->psram_before - c->psram_min, c->own_psram);
}

static struct {
    struct arg_str *host;
    struct arg_int *port;
    struct arg_int *time;
    struct arg_dbl *interval;
    struct arg_int *parallel;
    struct arg_lit *reverse;
    struct arg_int *len;
    struct arg_int *buf;
    struct arg_lit *psram;
    struct arg_int *core;
    struct arg_int *rxwait;
    struct arg_str *congestion;
    struct arg_end *end;
} s_args;

static int cmd_iperf3(int argc, char **argv)
{
    if (arg_parse(argc, argv, (void **)&s_args) != 0) {
        arg_print_errors(stderr, s_args.end, argv[0]);
        return 1;
    }
    iperf3_opts_t o = IPERF3_OPTS_DEFAULT();
    const settings_t *cfg = settings_get();
    const char *host = s_args.host->count ? s_args.host->sval[0] : cfg->server;
    if (!host[0]) {
        printf("no server: give -c <host> or save one with the server command\n");
        return 1;
    }
    o.port = s_args.port->count ? s_args.port->ival[0] : (s_args.host->count ? 0 : cfg->port);
    o.duration_s = s_args.time->count ? s_args.time->ival[0] : 10;
    o.interval_ms = s_args.interval->count ? (uint32_t)(s_args.interval->dval[0] * 1000) : 1000;
    o.parallel = s_args.parallel->count ? s_args.parallel->ival[0] : 1;
    o.reverse = s_args.reverse->count > 0;
    o.block_len = s_args.len->count ? s_args.len->ival[0] : 0;
    o.buf_size = s_args.buf->count ? s_args.buf->ival[0] : 0;
    o.buf_in_psram = s_args.psram->count > 0;
    o.stream_core = s_args.core->count ? s_args.core->ival[0] : -1;
    o.rx_wait_ms = s_args.rxwait->count ? s_args.rxwait->ival[0] : 0;
    o.congestion = s_args.congestion->count ? s_args.congestion->sval[0] : NULL;
    o.interval_cb = on_interval;
    if (o.parallel > IPERF3_MAX_STREAMS) {
        printf("at most %d streams\n", IPERF3_MAX_STREAMS);
        return 1;
    }
    printf("Connecting to host %s, port %u%s, %u stream(s), %" PRIu32 " s\n", host,
           o.port ? o.port : IPERF3_DEFAULT_PORT, o.reverse ? ", reverse (server sends)" : "",
           o.parallel, o.duration_s);
    iperf3_result_t *res = calloc(1, sizeof(*res));
    if (!res) {
        return 1;
    }
    esp_err_t err = iperf3_client_run(host, &o, res);
    if (err == ESP_OK) {
        print_result(res);
        printf("iperf3 done\n");
    } else {
        printf("iperf3 failed: %s\n", esp_err_to_name(err));
    }
    free(res);
    return err == ESP_OK ? 0 : 1;
}

static void register_cmd(void)
{
    s_args.host = arg_str0("c", "client", "<host>", "iperf3 server (default: the saved one)");
    s_args.port = arg_int0("p", "port", "<port>", "server port (5201)");
    s_args.time = arg_int0("t", "time", "<s>", "duration in seconds (10)");
    s_args.interval = arg_dbl0("i", "interval", "<s>", "interval reports, 0 for none (1)");
    s_args.parallel = arg_int0("P", "parallel", "<n>", "parallel streams (1)");
    s_args.reverse = arg_lit0("R", "reverse", "server sends, board receives");
    s_args.len = arg_int0("l", "length", "<bytes>", "block length asked of the server (131072)");
    s_args.buf = arg_int0("b", "buffer", "<bytes>", "local buffer per stream (16384)");
    s_args.psram = arg_lit0(NULL, "psram", "stream buffers in PSRAM");
    s_args.core = arg_int0(NULL, "core", "<0|1>", "pin stream tasks to a core");
    s_args.rxwait = arg_int0(NULL, "rxwait", "<ms>", "receiving: pause after a short read (0)");
    s_args.congestion = arg_str0("C", "congestion", "<algo>", "congestion algorithm for the server's side, e.g. bbr");
    s_args.end = arg_end(4);
    const esp_console_cmd_t cmd = {
        .command = "iperf3",
        .help = "Run an iperf3 TCP test against a stock iperf3 server",
        .func = cmd_iperf3,
        .argtable = &s_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

static void autorun(void)
{
    char *cmds = strdup(CONFIG_EXAMPLE_AUTORUN);
    char *save = NULL;
    for (char *line = strtok_r(cmds, ";", &save); line; line = strtok_r(NULL, ";", &save)) {
        while (*line == ' ') {
            line++;
        }
        if (!*line) {
            continue;
        }
        printf("autorun> %s\n", line);
        int ret;
        esp_console_run(line, &ret);
    }
    free(cmds);
}

/* The setup page asks for the default server too. */
static void server_get(char *out, size_t len, void *ctx)
{
    strlcpy(out, settings_get()->server, len);
}

static void server_set(const char *value, void *ctx)
{
    settings_set_server(value, settings_get()->port);
}

static void port_get(char *out, size_t len, void *ctx)
{
    snprintf(out, len, "%u", settings_get()->port);
}

static void port_set(const char *value, void *ctx)
{
    int port = atoi(value);
    if (port > 0 && port < 65536) {
        settings_set_server(settings_get()->server, port);
    }
}

static void wifi_start(void)
{
    static const wifi_setup_field_t fields[] = {
        { .key = "server", .label = "iperf3 server (used when iperf3 gets no -c)",
          .placeholder = "iperf3.example", .max_len = 63, .get = server_get, .set = server_set },
        { .key = "port", .label = "iperf3 server port", .placeholder = "5201", .max_len = 5,
          .get = port_get, .set = port_set },
    };
    wifi_setup_config_t cfg = WIFI_SETUP_CONFIG_DEFAULT();
    cfg.hotspot_name = "iperf3";
    cfg.title = "iperf3 client setup";
    cfg.fallback_ssid = CONFIG_EXAMPLE_WIFI_SSID;
    cfg.fallback_password = CONFIG_EXAMPLE_WIFI_PASSWORD;
    cfg.fields = fields;
    cfg.n_fields = sizeof(fields) / sizeof(fields[0]);
    ESP_ERROR_CHECK(wifi_setup_start(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    ESP_LOGI(TAG, "chip MAC " MACSTR, MAC2STR(mac));

    settings_load();
    wifi_start();

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "iperf3>";
    rc.task_stack_size = 6144;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t dc = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&dc, &rc, &repl));
#else
    esp_console_dev_uart_config_t dc = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&dc, &rc, &repl));
#endif
    esp_console_register_help_command();
    register_cmd();
    settings_register_cmds();
    slots_register_cmds();

    if (strlen(CONFIG_EXAMPLE_AUTORUN)) {
        while (!wifi_setup_wait_ip(60000)) {
        }
        autorun();
    }
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
