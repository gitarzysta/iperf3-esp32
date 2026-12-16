/*
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>
#include "esp_console.h"
#include "nvs.h"
#include "argtable3/argtable3.h"
#include "settings.h"

#define NS "iperf3"

static settings_t *s_cfg;
static void (*s_reconnect)(const settings_t *s);

static void get_str(nvs_handle_t h, const char *key, char *out, size_t len, const char *def)
{
    size_t n = len;
    if (!h || nvs_get_str(h, key, out, &n) != ESP_OK) {
        strlcpy(out, def, len);
    }
}

void settings_load(settings_t *s)
{
    nvs_handle_t h = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        h = 0;
    }
    get_str(h, "ssid", s->ssid, sizeof(s->ssid), CONFIG_EXAMPLE_WIFI_SSID);
    get_str(h, "pass", s->password, sizeof(s->password), CONFIG_EXAMPLE_WIFI_PASSWORD);
    get_str(h, "server", s->server, sizeof(s->server), CONFIG_EXAMPLE_IPERF3_SERVER);
    s->port = CONFIG_EXAMPLE_IPERF3_PORT;
    if (h) {
        nvs_get_u16(h, "port", &s->port);
        nvs_close(h);
    }
}

static esp_err_t save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(h, "ssid", s_cfg->ssid);
    nvs_set_str(h, "pass", s_cfg->password);
    nvs_set_str(h, "server", s_cfg->server);
    nvs_set_u16(h, "port", s_cfg->port);
    err = nvs_commit(h);
    nvs_close(h);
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
    strlcpy(s_cfg->ssid, s_wifi_args.ssid->sval[0], sizeof(s_cfg->ssid));
    strlcpy(s_cfg->password, s_wifi_args.password->count ? s_wifi_args.password->sval[0] : "",
            sizeof(s_cfg->password));
    esp_err_t err = save();
    printf("Wi-Fi \"%s\" %s\n", s_cfg->ssid, err == ESP_OK ? "saved" : esp_err_to_name(err));
    if (s_reconnect) {
        s_reconnect(s_cfg);
    }
    return err == ESP_OK ? 0 : 1;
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
    strlcpy(s_cfg->server, s_server_args.host->sval[0], sizeof(s_cfg->server));
    s_cfg->port = s_server_args.port->count ? s_server_args.port->ival[0] : 5201;
    esp_err_t err = save();
    printf("server %s:%u %s\n", s_cfg->server, s_cfg->port, err == ESP_OK ? "saved" : esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_config(int argc, char **argv)
{
    printf("wifi:   \"%s\" (password %s)\n", s_cfg->ssid, s_cfg->password[0] ? "set" : "none");
    printf("server: %s:%u\n", s_cfg->server[0] ? s_cfg->server : "(none)", s_cfg->port);
    return 0;
}

void settings_register_cmds(settings_t *s, void (*reconnect)(const settings_t *s))
{
    s_cfg = s;
    s_reconnect = reconnect;

    s_wifi_args.ssid = arg_str1(NULL, NULL, "<ssid>", "network name");
    s_wifi_args.password = arg_str0(NULL, NULL, "<password>", "omit for an open network");
    s_wifi_args.end = arg_end(2);
    const esp_console_cmd_t wifi = {
        .command = "wifi",
        .help = "Save Wi-Fi credentials and reconnect",
        .func = cmd_wifi,
        .argtable = &s_wifi_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&wifi));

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
        .help = "Show the saved settings",
        .func = cmd_config,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&config));
}
