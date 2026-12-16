/*
 * Wi-Fi setup hotspot, see setup.h and wifi.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "cJSON.h"
#include "settings.h"
#include "setup.h"
#include "wifi.h"

static const char *TAG = "setup";

extern const char setup_html_start[] asm("_binary_setup_html_start");
extern const char setup_html_end[] asm("_binary_setup_html_end");

static esp_netif_t *s_ap;
static httpd_handle_t s_httpd;
static TaskHandle_t s_dns;
static volatile bool s_active;
static char s_ssid[20];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_status[200];
static bool s_failed;

bool setup_active(void)
{
    return s_active;
}

const char *setup_ssid(void)
{
    return s_ssid;
}

void setup_set_status(const char *text, bool failed)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_status, text, sizeof(s_status));
    s_failed = failed;
    portEXIT_CRITICAL(&s_lock);
}

/* ---- DNS: every A question gets the hotspot's address ------------------ */

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(53) };
    struct timeval tv = { .tv_sec = 1 };
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "dns: no socket");
        goto out;
    }
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[512];
    while (s_active) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &flen);
        if (n < 12 || (buf[2] & 0x80) || buf[4] != 0 || buf[5] != 1) {
            continue;   /* not a query with one question */
        }
        int q = 12;
        while (q < n && buf[q]) {
            q += buf[q] + 1;
        }
        if (q + 5 > n) {
            continue;
        }
        bool a = buf[q + 1] == 0 && buf[q + 2] == 1;
        int end = q + 5;
        buf[2] = 0x84 | (buf[2] & 0x01);    /* response, authoritative, RD copied */
        buf[3] = 0x80;
        buf[6] = 0;
        buf[7] = a ? 1 : 0;
        memset(buf + 8, 0, 4);
        if (a) {
            esp_netif_ip_info_t ip = { 0 };
            esp_netif_get_ip_info(s_ap, &ip);
            const uint8_t rr[12] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4 };
            memcpy(buf + end, rr, sizeof(rr));
            memcpy(buf + end + 12, &ip.ip.addr, 4);
            end += 16;
        }
        sendto(sock, buf, end, 0, (struct sockaddr *)&from, flen);
    }
out:
    if (sock >= 0) {
        close(sock);
    }
    s_dns = NULL;
    vTaskDelete(NULL);
}

/* ---- the page ---------------------------------------------------------- */

static esp_err_t send_json(httpd_req_t *req, cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, s ? s : "{}");
    cJSON_free(s);
    return err;
}

static esp_err_t page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, setup_html_start, setup_html_end - setup_html_start);
}

static esp_err_t status(httpd_req_t *req)
{
    cJSON *j = cJSON_CreateObject();
    char ssid[33], ip[16], text[200];
    bool failed;
    portENTER_CRITICAL(&s_lock);
    strlcpy(text, s_status, sizeof(text));
    failed = s_failed;
    portEXIT_CRITICAL(&s_lock);
    wifi_saved_ssid(ssid, sizeof(ssid));
    wifi_sta_ip(ip, sizeof(ip));
    const settings_t *cfg = settings_get();
    cJSON_AddStringToObject(j, "saved", ssid);
    cJSON_AddStringToObject(j, "ip", ip);
    cJSON_AddStringToObject(j, "status", text);
    cJSON_AddBoolToObject(j, "failed", failed);
    cJSON_AddStringToObject(j, "server", cfg->server);
    cJSON_AddNumberToObject(j, "port", cfg->port);
    return send_json(req, j);
}

static esp_err_t scan(httpd_req_t *req)
{
    wifi_scan_config_t sc = { .show_hidden = false };
    cJSON *arr = cJSON_CreateArray();
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        uint16_t n = 24;
        wifi_ap_record_t *rec = calloc(n, sizeof(*rec));
        if (rec && esp_wifi_scan_get_ap_records(&n, rec) == ESP_OK) {
            for (int i = 0; i < n; i++) {       /* strongest first */
                const char *name = (const char *)rec[i].ssid;
                bool seen = !name[0] || !strcmp(name, s_ssid);
                for (int k = 0; k < i && !seen; k++) {
                    seen = !strcmp(name, (const char *)rec[k].ssid);
                }
                if (!seen) {
                    cJSON *o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "ssid", name);
                    cJSON_AddNumberToObject(o, "rssi", rec[i].rssi);
                    cJSON_AddBoolToObject(o, "secure", rec[i].authmode != WIFI_AUTH_OPEN);
                    cJSON_AddItemToArray(arr, o);
                }
            }
        } else {
            esp_wifi_clear_ap_list();
        }
        free(rec);
    }
    return send_json(req, arr);
}

/* Decodes application/x-www-form-urlencoded in place. */
static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && s[1] && s[2]) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

static void form_value(const char *body, const char *key, char *out, size_t len)
{
    out[0] = 0;
    if (httpd_query_key_value(body, key, out, len) == ESP_OK) {
        url_decode(out);
    }
}

static esp_err_t join(httpd_req_t *req)
{
    char body[512];
    int n = req->content_len < sizeof(body) - 1 ? req->content_len : sizeof(body) - 1;
    int got = 0;
    while (got < n) {
        int r = httpd_req_recv(req, body + got, n - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = 0;
    char ssid[100], pass[200], server[200], port[16];
    form_value(body, "ssid", ssid, sizeof(ssid));
    form_value(body, "password", pass, sizeof(pass));
    form_value(body, "server", server, sizeof(server));
    form_value(body, "port", port, sizeof(port));
    if (server[0]) {
        settings_set_server(server, atoi(port) > 0 ? atoi(port) : 5201);
    }
    if (ssid[0]) {
        if (strlen(ssid) > 32 || strlen(pass) > 63) {
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "name or password too long");
        }
        wifi_join(ssid, pass);
    }
    return httpd_resp_sendstr(req, "ok");
}

/* Phones ask these to see whether there is internet. Saying yes keeps the
 * login sheet away: the page is opened in the browser instead, where it
 * can still follow the board to its new address. */
static esp_err_t probe(httpd_req_t *req)
{
    const char *u = req->uri;
    if (strstr(u, "generate_204") || strstr(u, "gen_204")) {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }
    if (strstr(u, "hotspot-detect") || strstr(u, "library/test/success")) {
        return httpd_resp_sendstr(req, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
    }
    if (strstr(u, "connecttest.txt")) {
        return httpd_resp_sendstr(req, "Microsoft Connect Test");
    }
    if (strstr(u, "ncsi.txt")) {
        return httpd_resp_sendstr(req, "Microsoft NCSI");
    }
    return page(req);
}

static void start_httpd(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.uri_match_fn = httpd_uri_match_wildcard;
    c.stack_size = 6144;
    c.lru_purge_enable = true;
    if (httpd_start(&s_httpd, &c) != ESP_OK) {
        ESP_LOGE(TAG, "no web server");
        return;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = page },
        { .uri = "/api/status",  .method = HTTP_GET,  .handler = status },
        { .uri = "/api/scan",    .method = HTTP_GET,  .handler = scan },
        { .uri = "/api/join",    .method = HTTP_POST, .handler = join },
        { .uri = "/*",           .method = HTTP_GET,  .handler = probe },
    };
    for (int i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
}

void setup_open(void)
{
    if (s_active) {
        return;
    }
    if (!s_ap) {
        s_ap = esp_netif_create_default_wifi_ap();
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        snprintf(s_ssid, sizeof(s_ssid), "iperf3-%02X%02X%02X", mac[3], mac[4], mac[5]);
    }
    wifi_config_t ap = {
        .ap = {
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN,
            .max_connection = 4,
        },
    };
    strlcpy((char *)ap.ap.ssid, s_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ssid);
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    setup_set_status("", false);
    s_active = true;
    for (int i = 0; s_dns && i < 20; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));     /* the last one still winding down */
    }
    if (!s_dns) {
        xTaskCreate(dns_task, "dns", 3072, NULL, 3, &s_dns);
    }
    if (!s_httpd) {
        start_httpd();
    }
}

void setup_close(void)
{
    if (!s_active) {
        return;
    }
    ESP_LOGI(TAG, "closing the hotspot");
    s_active = false;                       /* the DNS task ends within a second */
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    setup_set_status("", false);
}
