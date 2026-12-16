/*
 * iperf3 client for ESP-IDF.
 *
 * Written from the iperf3 wire protocol as observed against iperf 3.x
 * servers; no iperf3 source is included.
 *
 * Protocol outline (client side):
 *   control: connect, send 37-byte cookie
 *   <- PARAM_EXCHANGE       -> 4-byte length + JSON parameters
 *   <- CREATE_STREAMS       -> open N data connections, each sends the cookie
 *   <- TEST_START, TEST_RUNNING   data flows for the duration
 *   -> TEST_END
 *   <- EXCHANGE_RESULTS     -> our results JSON, <- the server's results JSON
 *   <- DISPLAY_RESULTS      -> IPERF_DONE, close
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "cJSON.h"
#include "iperf3_client.h"

static const char *TAG = "iperf3";

/* State bytes on the control connection. */
enum {
    ST_TEST_START       = 1,
    ST_TEST_RUNNING     = 2,
    ST_TEST_END         = 4,
    ST_PARAM_EXCHANGE   = 9,
    ST_CREATE_STREAMS   = 10,
    ST_SERVER_TERMINATE = 11,
    ST_CLIENT_TERMINATE = 12,
    ST_EXCHANGE_RESULTS = 13,
    ST_DISPLAY_RESULTS  = 14,
    ST_IPERF_DONE       = 16,
    ST_ACCESS_DENIED    = -1,
    ST_SERVER_ERROR     = -2,
};

#define COOKIE_LEN          37      /* 36 characters and a NUL */
#define MAX_JSON_LEN        (16 * 1024)
#define CTRL_TIMEOUT_MS     30000   /* a lossy long path can stall the control connection for seconds */
#define IO_TIMEOUT_MS       200
#define TICK_MS             100

typedef struct {
    bool     ok;
    uint32_t total;
    uint32_t idle[IPERF3_MAX_CORES];
    uint32_t client, tcpip, wifi;
    int      tcpip_core, wifi_core;
} cpu_snap_t;

typedef struct {
    int          fd;
    int          id;
    uint8_t     *buf;
    uint32_t     buf_size;
    portMUX_TYPE lock;
    uint64_t     bytes;
    uint64_t     iv_bytes;          /* bytes at the start of the current interval */
    TaskHandle_t task;
    void        *ctx;
} stream_t;

typedef struct {
    iperf3_opts_t     o;
    char              cookie[COOKIE_LEN];
    int               ctrl;
    stream_t          s[IPERF3_MAX_STREAMS];
    int               n;
    uint8_t          *buf;
    volatile bool     go;
    volatile bool     counting;     /* bytes moved now belong to the test */
    volatile bool     stop;
    SemaphoreHandle_t done;
    int64_t           t_start;
    int64_t           t_end;
    cpu_snap_t        iv_snap;      /* CPU state at the start of the interval */
} ctx_t;

static volatile bool s_stop_req;
static portMUX_TYPE s_run_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_running;

/* ---- small I/O helpers ------------------------------------------------ */

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void set_timeouts(int fd, int ms)
{
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static esp_err_t write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        int n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return ESP_FAIL;
        }
        p += n;
        len -= n;
    }
    return ESP_OK;
}

/* Reads exactly len bytes, giving up after timeout_ms without progress. */
static esp_err_t read_all(int fd, void *buf, size_t len, int timeout_ms)
{
    uint8_t *p = buf;
    int64_t deadline = now_us() + (int64_t)timeout_ms * 1000;
    while (len) {
        int n = recv(fd, p, len, 0);
        if (n > 0) {
            p += n;
            len -= n;
            deadline = now_us() + (int64_t)timeout_ms * 1000;
        } else if (n == 0) {
            return ESP_ERR_INVALID_STATE;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return ESP_FAIL;
        } else if (now_us() > deadline) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

static esp_err_t send_state(ctx_t *c, int8_t st)
{
    return write_all(c->ctrl, &st, 1);
}

static esp_err_t read_state(ctx_t *c, int8_t *st, int timeout_ms)
{
    esp_err_t err = read_all(c->ctrl, st, 1, timeout_ms);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "control connection: %s", esp_err_to_name(err));
        return err;
    }
    if (*st == ST_ACCESS_DENIED) {
        ESP_LOGE(TAG, "server is busy (access denied)");
        return ESP_ERR_NOT_ALLOWED;
    }
    if (*st == ST_SERVER_ERROR) {
        uint32_t e[2] = { 0, 0 };
        read_all(c->ctrl, e, sizeof(e), 1000);
        ESP_LOGE(TAG, "server error: iperf error %d, errno %d", (int)ntohl(e[0]), (int)ntohl(e[1]));
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t expect_state(ctx_t *c, int8_t want, int timeout_ms)
{
    int8_t st;
    esp_err_t err = read_state(c, &st, timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    if (st != want) {
        ESP_LOGE(TAG, "expected state %d, server sent %d", want, st);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t write_json(ctx_t *c, cJSON *j)
{
    char *str = cJSON_PrintUnformatted(j);
    if (!str) {
        return ESP_ERR_NO_MEM;
    }
    uint32_t len = strlen(str);
    uint32_t nlen = htonl(len);
    ESP_LOGD(TAG, "-> %s", str);
    esp_err_t err = write_all(c->ctrl, &nlen, 4);
    if (err == ESP_OK) {
        err = write_all(c->ctrl, str, len);
    }
    cJSON_free(str);
    return err;
}

static cJSON *read_json(ctx_t *c)
{
    uint32_t nlen;
    if (read_all(c->ctrl, &nlen, 4, CTRL_TIMEOUT_MS) != ESP_OK) {
        return NULL;
    }
    uint32_t len = ntohl(nlen);
    if (len == 0 || len > MAX_JSON_LEN) {
        ESP_LOGE(TAG, "results JSON length %" PRIu32 " out of range", len);
        return NULL;
    }
    char *str = malloc(len + 1);
    if (!str) {
        return NULL;
    }
    cJSON *j = NULL;
    if (read_all(c->ctrl, str, len, CTRL_TIMEOUT_MS) == ESP_OK) {
        str[len] = 0;
        ESP_LOGD(TAG, "<- %s", str);
        j = cJSON_Parse(str);
    }
    free(str);
    return j;
}

static int tcp_connect(const struct sockaddr_in *addr, int timeout_ms)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        return -1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, (const struct sockaddr *)addr, sizeof(*addr));
    if (r < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (r < 0) {
        fd_set ws;
        FD_ZERO(&ws);
        FD_SET(fd, &ws);
        struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        if (select(fd + 1, NULL, &ws, NULL, &tv) <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0) {
            close(fd);
            errno = soerr ? soerr : ETIMEDOUT;
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    return fd;
}

/* ---- data streams ----------------------------------------------------- */

static void stream_task(void *arg)
{
    stream_t *s = arg;
    ctx_t *c = s->ctx;
    while (!c->go && !c->stop) {
        vTaskDelay(1);
    }
    while (!c->stop) {
        int n = c->o.reverse ? recv(s->fd, s->buf, s->buf_size, 0)
                             : send(s->fd, s->buf, s->buf_size, 0);
        if (n > 0) {
            portENTER_CRITICAL(&s->lock);
            if (c->counting) {
                s->bytes += n;
            }
            portEXIT_CRITICAL(&s->lock);
            if (c->o.reverse && c->o.rx_wait_ms && n < s->buf_size) {
                vTaskDelay(pdMS_TO_TICKS(c->o.rx_wait_ms));
            }
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            if (c->counting) {
                ESP_LOGW(TAG, "stream %d ended early (%d, errno %d)", s->id, n, errno);
            }
            break;
        }
    }
    xSemaphoreGive(c->done);
    vTaskSuspend(NULL);     /* deleted by the runner once its CPU time is read */
}

static uint64_t stream_bytes(stream_t *s)
{
    portENTER_CRITICAL(&s->lock);
    uint64_t b = s->bytes;
    portEXIT_CRITICAL(&s->lock);
    return b;
}

/* ---- cost measurement ------------------------------------------------- */


static void cpu_snapshot(ctx_t *c, TaskHandle_t caller, cpu_snap_t *snap)
{
    memset(snap, 0, sizeof(*snap));
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t cap = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *ts = malloc(cap * sizeof(TaskStatus_t));
    if (!ts) {
        return;
    }
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(ts, cap, &total);
    snap->total = total;
    snap->tcpip_core = snap->wifi_core = -1;
    for (UBaseType_t i = 0; i < n; i++) {
        TaskHandle_t h = ts[i].xHandle;
        uint32_t rt = ts[i].ulRunTimeCounter;
        for (int k = 0; k < portNUM_PROCESSORS && k < IPERF3_MAX_CORES; k++) {
            if (h == xTaskGetIdleTaskHandleForCore(k)) {
                snap->idle[k] = rt;
            }
        }
        bool mine = (h == caller);
        for (int k = 0; k < c->n; k++) {
            mine |= (h == c->s[k].task);
        }
        BaseType_t aff = xTaskGetCoreID(h);
        int core = aff == tskNO_AFFINITY ? -1 : (int)aff;
        if (mine) {
            snap->client += rt;
        } else if (strcmp(ts[i].pcTaskName, "tiT") == 0) {
            snap->tcpip += rt;
            snap->tcpip_core = core;
        } else if (strcmp(ts[i].pcTaskName, "wifi") == 0) {
            snap->wifi += rt;
            snap->wifi_core = core;
        }
    }
    free(ts);
    snap->ok = n > 0;
#endif
}

static void cpu_cost(const cpu_snap_t *a, const cpu_snap_t *b, iperf3_cost_t *cost)
{
    uint32_t dt = b->total - a->total;
    cost->cores = MIN(portNUM_PROCESSORS, IPERF3_MAX_CORES);
    if (!a->ok || !b->ok || dt == 0) {
        cost->cpu_valid = false;
        return;
    }
    cost->cpu_valid = true;
    for (int k = 0; k < cost->cores; k++) {
        cost->core_busy_pct[k] = 100.0f - 100.0f * (float)(b->idle[k] - a->idle[k]) / dt;
    }
    cost->client_pct = 100.0f * (float)(b->client - a->client) / dt;
    cost->tcpip_pct = 100.0f * (float)(b->tcpip - a->tcpip) / dt;
    cost->wifi_pct = 100.0f * (float)(b->wifi - a->wifi) / dt;
    cost->tcpip_core = b->tcpip_core;
    cost->wifi_core = b->wifi_core;
}

static void mem_sample(iperf3_cost_t *cost)
{
    uint32_t i = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t p = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    cost->internal_min = MIN(cost->internal_min, i);
    cost->psram_min = MIN(cost->psram_min, p);
}

/* ---- the test --------------------------------------------------------- */

static void make_cookie(char *cookie)
{
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    for (int i = 0; i < COOKIE_LEN - 1; i++) {
        cookie[i] = alphabet[esp_random() % 32];
    }
    cookie[COOKIE_LEN - 1] = 0;
}

static esp_err_t send_params(ctx_t *c)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddTrueToObject(j, "tcp");
    cJSON_AddNumberToObject(j, "omit", 0);
    cJSON_AddNumberToObject(j, "time", c->o.duration_s);
    cJSON_AddNumberToObject(j, "num", 0);
    cJSON_AddNumberToObject(j, "blockcount", 0);
    cJSON_AddNumberToObject(j, "parallel", c->n);
    if (c->o.reverse) {
        cJSON_AddTrueToObject(j, "reverse");
    }
    cJSON_AddNumberToObject(j, "len", c->o.block_len);
    cJSON_AddNumberToObject(j, "pacing_timer", 1000);
    cJSON_AddStringToObject(j, "client_version", "3.18");
    if (c->o.congestion && c->o.congestion[0]) {
        cJSON_AddStringToObject(j, "congestion", c->o.congestion);
    }
    esp_err_t err = write_json(c, j);
    cJSON_Delete(j);
    return err;
}

static esp_err_t send_results(ctx_t *c, const iperf3_result_t *r)
{
    cJSON *j = cJSON_CreateObject();
    if (!j) {
        return ESP_ERR_NO_MEM;
    }
    /* The server prints these as the remote CPU use: average busy share
     * across cores, all of it counted as user time. */
    double busy = 0;
    if (r->cost.cpu_valid) {
        for (int k = 0; k < r->cost.cores; k++) {
            busy += r->cost.core_busy_pct[k];
        }
        busy /= r->cost.cores;
    }
    cJSON_AddNumberToObject(j, "cpu_util_total", busy);
    cJSON_AddNumberToObject(j, "cpu_util_user", busy);
    cJSON_AddNumberToObject(j, "cpu_util_system", 0);
    /* lwIP exposes no retransmit counter: as a sender we have none to give,
     * as a receiver iperf3 always sends -1. */
    cJSON_AddNumberToObject(j, "sender_has_retransmits", c->o.reverse ? -1 : 0);
    cJSON *arr = cJSON_AddArrayToObject(j, "streams");
    for (int i = 0; i < c->n; i++) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "id", c->s[i].id);
        cJSON_AddNumberToObject(s, "bytes", (double)r->stream[i].local_bytes);
        cJSON_AddNumberToObject(s, "retransmits", -1);
        cJSON_AddNumberToObject(s, "jitter", 0);
        cJSON_AddNumberToObject(s, "errors", 0);
        cJSON_AddNumberToObject(s, "omitted_errors", 0);
        cJSON_AddNumberToObject(s, "packets", 0);
        cJSON_AddNumberToObject(s, "omitted_packets", 0);
        cJSON_AddNumberToObject(s, "start_time", 0);
        cJSON_AddNumberToObject(s, "end_time", r->stream[i].local_seconds);
        cJSON_AddItemToArray(arr, s);
    }
    esp_err_t err = write_json(c, j);
    cJSON_Delete(j);
    return err;
}

static esp_err_t get_results(ctx_t *c, iperf3_result_t *r)
{
    cJSON *j = read_json(c);
    if (!j) {
        ESP_LOGE(TAG, "no results from the server");
        return ESP_ERR_INVALID_RESPONSE;
    }
    esp_err_t err = ESP_OK;
    cJSON *cpu = cJSON_GetObjectItem(j, "cpu_util_total");
    cJSON *shr = cJSON_GetObjectItem(j, "sender_has_retransmits");
    cJSON *arr = cJSON_GetObjectItem(j, "streams");
    if (!cJSON_IsNumber(cpu) || !cJSON_IsArray(arr)) {
        err = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }
    r->remote_cpu_total = cpu->valuedouble;
    bool has_rt = cJSON_IsNumber(shr) && shr->valueint == 1;
    r->remote_retransmits = has_rt ? 0 : -1;
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        cJSON *id = cJSON_GetObjectItem(it, "id");
        cJSON *bytes = cJSON_GetObjectItem(it, "bytes");
        cJSON *rt = cJSON_GetObjectItem(it, "retransmits");
        cJSON *t0 = cJSON_GetObjectItem(it, "start_time");
        cJSON *t1 = cJSON_GetObjectItem(it, "end_time");
        if (!cJSON_IsNumber(id) || !cJSON_IsNumber(bytes)) {
            err = ESP_ERR_INVALID_RESPONSE;
            goto out;
        }
        int k = 0;
        while (k < c->n && c->s[k].id != id->valueint) {
            k++;
        }
        if (k == c->n) {
            ESP_LOGE(TAG, "server reported unknown stream id %d", id->valueint);
            err = ESP_ERR_INVALID_RESPONSE;
            goto out;
        }
        r->stream[k].remote_bytes = (uint64_t)bytes->valuedouble;
        if (cJSON_IsNumber(t0) && cJSON_IsNumber(t1)) {
            r->stream[k].remote_seconds = t1->valuedouble - t0->valuedouble;
        }
        if (has_rt && cJSON_IsNumber(rt) && rt->valueint > 0) {
            r->remote_retransmits += rt->valueint;
        }
    }
out:
    cJSON_Delete(j);
    return err;
}

/* Reports the interval that ends now; snap is the CPU state now, and
 * becomes the start of the next interval. */
static void report_intervals(ctx_t *c, double t0, double t1, const cpu_snap_t *snap)
{
    iperf3_interval_t iv = { .start = t0, .end = t1 };
    iperf3_cost_t cost = { 0 };
    cpu_cost(&c->iv_snap, snap, &cost);
    c->iv_snap = *snap;
    iv.cpu_valid = cost.cpu_valid;
    iv.cores = cost.cores;
    for (int k = 0; k < IPERF3_MAX_CORES; k++) {
        iv.core_busy_pct[k] = cost.core_busy_pct[k];
    }
    iv.client_pct = cost.client_pct;
    uint64_t sum = 0;
    for (int i = 0; i < c->n; i++) {
        uint64_t b = stream_bytes(&c->s[i]);
        iv.stream_index = i;
        iv.stream_id = c->s[i].id;
        iv.bytes = b - c->s[i].iv_bytes;
        iv.bits_per_second = t1 > t0 ? iv.bytes * 8.0 / (t1 - t0) : 0;
        c->s[i].iv_bytes = b;
        sum += iv.bytes;
        if (c->o.interval_cb) {
            c->o.interval_cb(&iv, c->o.cb_ctx);
        }
    }
    if (c->n > 1 && c->o.interval_cb) {
        iv.stream_index = -1;
        iv.stream_id = 0;
        iv.bytes = sum;
        iv.bits_per_second = t1 > t0 ? sum * 8.0 / (t1 - t0) : 0;
        c->o.interval_cb(&iv, c->o.cb_ctx);
    }
}

/* Runs the timed part: from TEST_RUNNING until the duration is up, the
 * caller asks to stop, or the server ends the test. */
static esp_err_t run_timed(ctx_t *c, iperf3_result_t *r, cpu_snap_t *a, cpu_snap_t *b)
{
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    int64_t dur = (int64_t)c->o.duration_s * 1000000;
    int64_t iv_us = (int64_t)c->o.interval_ms * 1000;
    int64_t next_iv = iv_us;
    int64_t iv_start = 0;           /* where the interval being measured began */
    esp_err_t err = ESP_OK;

    cpu_snapshot(c, me, a);
    c->iv_snap = *a;
    c->t_start = now_us();
    c->counting = true;
    c->go = true;

    for (;;) {
        int64_t el = now_us() - c->t_start;
        if (el >= dur || s_stop_req) {
            break;
        }
        if (iv_us && el >= next_iv) {
            cpu_snap_t now;
            cpu_snapshot(c, me, &now);
            report_intervals(c, iv_start / 1e6, el / 1e6, &now);
            iv_start = el;
            while (next_iv <= el) {
                next_iv += iv_us;   /* a late wake-up does not shorten the next one */
            }
            continue;
        }
        mem_sample(&r->cost);
        int64_t wait = MIN(dur - el, (int64_t)TICK_MS * 1000);
        if (iv_us) {
            wait = MIN(wait, next_iv - el);
        }
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(c->ctrl, &rs);
        struct timeval tv = { .tv_sec = wait / 1000000, .tv_usec = wait % 1000000 };
        if (select(c->ctrl + 1, &rs, NULL, NULL, &tv) > 0) {
            int8_t st = 0;
            err = read_state(c, &st, 1000);
            if (err == ESP_OK) {
                ESP_LOGE(TAG, "server sent state %d during the test", st);
                err = ESP_ERR_INVALID_STATE;
            }
            break;
        }
    }
    cpu_snapshot(c, me, b);
    c->t_end = now_us();
    if (c->o.reverse) {
        /* Receivers keep draining until the results are exchanged, or a
         * server blocked on a full socket never reads TEST_END; what they
         * read from here on is not counted. */
        c->counting = false;
        for (int i = 0; i < c->n; i++) {
            portENTER_CRITICAL(&c->s[i].lock);
            portEXIT_CRITICAL(&c->s[i].lock);
        }
    } else {
        c->stop = true;
    }
    int64_t el = c->t_end - c->t_start;
    if (iv_us && el > iv_start + 50000) {
        report_intervals(c, iv_start / 1e6, el / 1e6, b);
    }
    return err;
}

static void cleanup(ctx_t *c, int started)
{
    c->stop = true;
    for (int i = 0; i < started; i++) {
        if (c->s[i].fd >= 0) {
            shutdown(c->s[i].fd, SHUT_RDWR);
        }
    }
    for (int i = 0; i < started; i++) {
        if (c->s[i].task) {
            xSemaphoreTake(c->done, pdMS_TO_TICKS(2000));
        }
    }
    for (int i = 0; i < started; i++) {
        if (c->s[i].task) {
            vTaskDelete(c->s[i].task);
        }
        if (c->s[i].fd >= 0) {
            close(c->s[i].fd);
        }
    }
    heap_caps_free(c->buf);
    if (c->ctrl >= 0) {
        close(c->ctrl);
    }
    if (c->done) {
        vSemaphoreDelete(c->done);
    }
}

esp_err_t iperf3_client_run(const char *host, const iperf3_opts_t *opts, iperf3_result_t *r)
{
    if (!host || !opts || !r) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_run_lock);
    bool busy = s_running;
    s_running = true;
    portEXIT_CRITICAL(&s_run_lock);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    s_stop_req = false;

    memset(r, 0, sizeof(*r));
    r->cost.internal_before = r->cost.internal_min = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    r->cost.psram_before = r->cost.psram_min = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    r->remote_retransmits = -1;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    heap_caps_monitor_local_minimum_free_size_start();
#endif

    ctx_t *c = calloc(1, sizeof(ctx_t));
    if (!c) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    r->cost.own_internal += sizeof(ctx_t);
    c->o = *opts;
    if (!c->o.port) c->o.port = IPERF3_DEFAULT_PORT;
    if (!c->o.duration_s) c->o.duration_s = 10;
    if (!c->o.parallel) c->o.parallel = 1;
    if (!c->o.block_len) c->o.block_len = 128 * 1024;
    if (!c->o.buf_size) c->o.buf_size = 16 * 1024;
    if (!c->o.stream_stack) c->o.stream_stack = 3072;
    if (!c->o.stream_prio) c->o.stream_prio = 5;
    if (!c->o.connect_timeout_ms) c->o.connect_timeout_ms = 10000;
    c->n = MIN(c->o.parallel, IPERF3_MAX_STREAMS);
    c->ctrl = -1;
    for (int i = 0; i < IPERF3_MAX_STREAMS; i++) {
        c->s[i].fd = -1;
        portMUX_INITIALIZE(&c->s[i].lock);
    }
    int started = 0;
    esp_err_t err;
    cpu_snap_t ca, cb;

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *ai = NULL;
    if (getaddrinfo(host, NULL, &hints, &ai) != 0 || !ai) {
        ESP_LOGE(TAG, "cannot resolve %s", host);
        err = ESP_ERR_NOT_FOUND;
        goto out;
    }
    struct sockaddr_in addr = *(struct sockaddr_in *)ai->ai_addr;
    freeaddrinfo(ai);
    addr.sin_port = htons(c->o.port);

    c->done = xSemaphoreCreateCounting(IPERF3_MAX_STREAMS, 0);
    make_cookie(c->cookie);

    c->ctrl = tcp_connect(&addr, c->o.connect_timeout_ms);
    if (c->ctrl < 0) {
        ESP_LOGE(TAG, "cannot connect to %s:%u (errno %d)", host, c->o.port, errno);
        err = ESP_ERR_TIMEOUT;
        goto out;
    }
    int one = 1;
    setsockopt(c->ctrl, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    set_timeouts(c->ctrl, IO_TIMEOUT_MS);

    if ((err = write_all(c->ctrl, c->cookie, COOKIE_LEN)) != ESP_OK ||
        (err = expect_state(c, ST_PARAM_EXCHANGE, CTRL_TIMEOUT_MS)) != ESP_OK ||
        (err = send_params(c)) != ESP_OK ||
        (err = expect_state(c, ST_CREATE_STREAMS, CTRL_TIMEOUT_MS)) != ESP_OK) {
        goto out;
    }

    /* The server numbers streams 1, 3, 4, ... in the order it accepts them,
     * so connect them one after another. */
    /* The payload is never looked at, so every stream shares one buffer:
     * senders read it, receivers overwrite it. */
    uint32_t caps = c->o.buf_in_psram ? MALLOC_CAP_SPIRAM : (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    c->buf = heap_caps_malloc(c->o.buf_size, caps);
    if (!c->buf) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }
    if (c->o.buf_in_psram) {
        r->cost.own_psram += c->o.buf_size;
    } else {
        r->cost.own_internal += c->o.buf_size;
    }
    for (uint32_t k = 0; k < c->o.buf_size; k++) {
        c->buf[k] = (uint8_t)esp_random();
    }
    for (int i = 0; i < c->n; i++) {
        stream_t *s = &c->s[i];
        s->id = i == 0 ? 1 : i + 2;
        s->ctx = c;
        s->buf = c->buf;
        s->buf_size = c->o.buf_size;
        started = i + 1;
        s->fd = tcp_connect(&addr, c->o.connect_timeout_ms);
        if (s->fd < 0) {
            ESP_LOGE(TAG, "stream %d: cannot connect (errno %d)", s->id, errno);
            err = ESP_ERR_TIMEOUT;
            goto out;
        }
        set_timeouts(s->fd, IO_TIMEOUT_MS);
        if ((err = write_all(s->fd, c->cookie, COOKIE_LEN)) != ESP_OK) {
            goto out;
        }
        char name[12];
        snprintf(name, sizeof(name), "iperf3_s%d", i);
        BaseType_t core = c->o.stream_core < 0 ? tskNO_AFFINITY : c->o.stream_core;
        if (xTaskCreatePinnedToCore(stream_task, name, c->o.stream_stack, s, c->o.stream_prio,
                                    &s->task, core) != pdPASS) {
            err = ESP_ERR_NO_MEM;
            goto out;
        }
        r->cost.own_internal += c->o.stream_stack;
    }

    if ((err = expect_state(c, ST_TEST_START, CTRL_TIMEOUT_MS)) != ESP_OK ||
        (err = expect_state(c, ST_TEST_RUNNING, CTRL_TIMEOUT_MS)) != ESP_OK) {
        goto out;
    }

    esp_err_t run_err = run_timed(c, r, &ca, &cb);
    if (!c->o.reverse) {
        /* Let every sender finish its last send, so the counts are final. */
        for (int i = 0; i < c->n; i++) {
            xSemaphoreTake(c->done, pdMS_TO_TICKS(2 * IO_TIMEOUT_MS + 1000));
        }
        for (int i = 0; i < c->n; i++) {
            vTaskDelete(c->s[i].task);
            c->s[i].task = NULL;
        }
    }
    cpu_cost(&ca, &cb, &r->cost);
    r->cost.client_core = c->o.stream_core;
    mem_sample(&r->cost);

    r->reverse = c->o.reverse;
    r->streams = c->n;
    r->local_seconds = (c->t_end - c->t_start) / 1e6;
    for (int i = 0; i < c->n; i++) {
        r->stream[i].id = c->s[i].id;
        r->stream[i].local_bytes = stream_bytes(&c->s[i]);
        r->stream[i].local_seconds = r->local_seconds;
        r->local_bytes += r->stream[i].local_bytes;
    }
    if (run_err != ESP_OK) {
        err = run_err;
        goto out;
    }

    if ((err = send_state(c, ST_TEST_END)) != ESP_OK ||
        (err = expect_state(c, ST_EXCHANGE_RESULTS, CTRL_TIMEOUT_MS)) != ESP_OK ||
        (err = send_results(c, r)) != ESP_OK ||
        (err = get_results(c, r)) != ESP_OK ||
        (err = expect_state(c, ST_DISPLAY_RESULTS, CTRL_TIMEOUT_MS)) != ESP_OK ||
        (err = send_state(c, ST_IPERF_DONE)) != ESP_OK) {
        goto out;
    }

    for (int i = 0; i < c->n; i++) {
        /* Servers older than 3.2 send no start and end times. */
        if (r->stream[i].remote_seconds <= 0) {
            r->stream[i].remote_seconds = r->stream[i].local_seconds;
        }
        r->remote_bytes += r->stream[i].remote_bytes;
        r->remote_seconds = MAX(r->remote_seconds, r->stream[i].remote_seconds);
    }
    r->local_bps = r->local_seconds > 0 ? r->local_bytes * 8.0 / r->local_seconds : 0;
    r->remote_bps = r->remote_seconds > 0 ? r->remote_bytes * 8.0 / r->remote_seconds : 0;
    r->sender_bps = c->o.reverse ? r->remote_bps : r->local_bps;
    r->receiver_bps = c->o.reverse ? r->local_bps : r->remote_bps;

out:
    if (err != ESP_OK && c->ctrl >= 0 && started > 0) {
        send_state(c, ST_CLIENT_TERMINATE);
    }
    cleanup(c, started);
    free(c);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    r->cost.internal_min = MIN(r->cost.internal_min, heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    r->cost.psram_min = MIN(r->cost.psram_min, heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    heap_caps_monitor_local_minimum_free_size_stop();
#endif
    s_running = false;
    return err;
}

void iperf3_client_stop(void)
{
    s_stop_req = true;
}
