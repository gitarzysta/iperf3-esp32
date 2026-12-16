/*
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_console.h"
#include "nvs.h"
#include "argtable3/argtable3.h"
#include "settings.h"
#include "wifi_setup.h"

#define NS "iperf3"

static settings_t s_cfg;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

void settings_load(void)
{
    nvs_handle_t h;
    strlcpy(s_cfg.server, CONFIG_EXAMPLE_IPERF3_SERVER, sizeof(s_cfg.server));
    s_cfg.port = CONFIG_EXAMPLE_IPERF3_PORT;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_cfg.server);
        nvs_get_str(h, "server", s_cfg.server, &n);
        nvs_get_u16(h, "port", &s_cfg.port);
        nvs_close(h);
    }
}

const settings_t *settings_get(void)
{
    return &s_cfg;
}

esp_err_t settings_set_server(const char *host, uint16_t port)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_cfg.server, host, sizeof(s_cfg.server));
    s_cfg.port = port;
    portEXIT_CRITICAL(&s_lock);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_set_str(h, "server", host);
        nvs_set_u16(h, "port", port);
        err = nvs_commit(h);
        nvs_close(h);
    }
    return err;
}

static struct {
    struct arg_str *ssid;
    struct arg_str *password;
    struct arg_end *end;
} s_wifi_args;

static int cmd_wifi(int argc, char **argv)
{
    if (arg_parse(argc, argv, (void **)&s_wifi_args) != 0) {
        arg_print_errors(stderr, s_wifi_args.end, argv[0]);
        return 1;
    }
    const char *ssid = s_wifi_args.ssid->sval[0];
    const char *pass = s_wifi_args.password->count ? s_wifi_args.password->sval[0] : "";
    if (strlen(ssid) > 32 || strlen(pass) > 63) {
        printf("name up to 32 characters, password up to 63\n");
        return 1;
    }
    wifi_setup_join(ssid, pass);
    char ip[16];
    if (wifi_setup_wait_ip(20000)) {
        wifi_setup_sta_ip(ip, sizeof(ip));
        printf("connected to %s, address %s\n", ssid, ip);
        return 0;
    }
    printf("not connected to %s yet\n", ssid);
    return 1;
}

static int cmd_setup(int argc, char **argv)
{
    wifi_setup_open();
    printf("hotspot %s open: join it and open any address in a browser\n", wifi_setup_hotspot_name());
    return 0;
}

static struct {
    struct arg_str *host;
    struct arg_int *port;
    struct arg_end *end;
} s_server_args;

static int cmd_server(int argc, char **argv)
{
    if (arg_parse(argc, argv, (void **)&s_server_args) != 0) {
        arg_print_errors(stderr, s_server_args.end, argv[0]);
        return 1;
    }
    uint16_t port = s_server_args.port->count ? s_server_args.port->ival[0] : 5201;
    esp_err_t err = settings_set_server(s_server_args.host->sval[0], port);
    printf("server %s:%u %s\n", s_cfg.server, s_cfg.port, err == ESP_OK ? "saved" : esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_config(int argc, char **argv)
{
    char ssid[33], ip[16];
    wifi_setup_saved_ssid(ssid, sizeof(ssid));
    wifi_setup_sta_ip(ip, sizeof(ip));
    printf("wifi:    %s%s%s\n", ssid[0] ? ssid : "(none saved)", ip[0] ? ", address " : ", not connected", ip);
    printf("hotspot: %s\n", wifi_setup_hotspot_active() ? wifi_setup_hotspot_name() : "closed");
    printf("server:  %s:%u\n", s_cfg.server[0] ? s_cfg.server : "(none)", s_cfg.port);
    return 0;
}

void settings_register_cmds(void)
{
    s_wifi_args.ssid = arg_str1(NULL, NULL, "<ssid>", "network name");
    s_wifi_args.password = arg_str0(NULL, NULL, "<password>", "omit for an open network");
    s_wifi_args.end = arg_end(2);
    const esp_console_cmd_t wifi = {
        .command = "wifi",
        .help = "Save a Wi-Fi network and join it",
        .func = cmd_wifi,
        .argtable = &s_wifi_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifi));

    const esp_console_cmd_t setup = {
        .command = "setup",
        .help = "Open the Wi-Fi setup hotspot (same as holding BOOT for 3 s)",
        .func = cmd_setup,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&setup));

    s_server_args.host = arg_str1(NULL, NULL, "<host>", "iperf3 server name or address");
    s_server_args.port = arg_int0(NULL, NULL, "<port>", "server port (5201)");
    s_server_args.end = arg_end(2);
    const esp_console_cmd_t server = {
        .command = "server",
        .help = "Save the default iperf3 server, used when iperf3 gets no -c",
        .func = cmd_server,
        .argtable = &s_server_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&server));

    const esp_console_cmd_t config = {
        .command = "config",
        .help = "Show the Wi-Fi network, the hotspot and the saved server",
        .func = cmd_config,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&config));
}
