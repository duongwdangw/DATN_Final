#include "google_sheet.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_crt_bundle.h"

static const char *TAG = "GSHEET";

/*
 * ============================================================================
 * IMPORTANT - fill this in with YOUR deployment URL.
 *
 * In the Apps Script editor: Deploy -> New deployment -> type "Web app" ->
 * "Execute as: Me", "Who has access: Anyone" -> Deploy. Copy the URL it
 * gives you (it ends in /exec, NOT /edit - the /edit link is the editor,
 * not the callable endpoint).
 *
 *   https://script.google.com/macros/s/XXXXXXXXXXXXXXXXXXXXXXXX/exec
 *
 * Every time you click "New deployment" (not "Manage deployments" -> edit
 * existing) you get a NEW url, so keep this in sync with what you deployed.
 * ============================================================================
 */
#define GSHEET_URL   "https://script.google.com/macros/s/AKfycbzWTqgtkfa9jlr7pa5sDlaa5THTUgKOYQjFOzAt6Tjq4vTWeWeFNiCKdG1B0GJXCcrbgg/exec"

/* Must match the API_TOKEN constant in Code.gs exactly. */
#define GSHEET_TOKEN "ESP32_CHAM_CONG_2026"

#define GSHEET_HTTP_TIMEOUT_MS 8000

/* Response bodies here are always a couple hundred bytes at most
 * (id/name/method/device/error), so a fixed buffer is fine. */
#define GSHEET_RESP_BUF_SIZE 1024

/* ContentService redirects to a one-time response URL. The initial
 * /exec request is POST; retrieve its result with GET on the Google
 * content host. Never resend credentials to the content URL. */
#define GSHEET_MAX_MANUAL_REDIRECTS 3
#define GSHEET_LOCATION_BUF_SIZE 1024

/*
 * ============================================================================
 * WHY THIS FILE IS STRUCTURED AS A QUEUE + DEDICATED TASK
 * ----------------------------------------------------------------------------
 * google_sheet_log_attendance() does ZERO network I/O and never blocks. It
 * only memcpy's a small fixed-size record into a FreeRTOS queue and
 * returns - safe to call from any task, however small its stack (this
 * matters: an HTTPS request through esp_http_client + esp-tls + mbedtls
 * needs several KB of stack for the TLS handshake and certificate-bundle
 * verification alone, which is more than the 3-4 KB stacks used by
 * rfid_task/fingerprint_task/cam_task - calling it there directly used to
 * cause a stack overflow). A single dedicated "gsheet" task, created by
 * google_sheet_init() with its own generous 12 KB stack, drains the queue
 * and performs the actual blocking HTTP POST (including the manual
 * redirect handling above).
 * ============================================================================
 */
typedef struct {
    char id[32];
    char method[16];
    char device[48];
    char event_id[GSHEET_EVENT_ID_LEN + 1];
} gsheet_record_t;

#define GSHEET_QUEUE_LEN   8
#define GSHEET_TASK_STACK  12288  /* HTTPS/TLS + response buffers */
#define GSHEET_TASK_PRIO   4

static QueueHandle_t s_gsheet_queue;

typedef struct {
    char *buf;
    int len;
    bool body_truncated;
    bool location_truncated;
    char location[GSHEET_LOCATION_BUF_SIZE];
} gsheet_resp_ctx_t;

static esp_err_t gsheet_http_event_handler(esp_http_client_event_t *evt)
{
    gsheet_resp_ctx_t *ctx = (gsheet_resp_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        if (evt->header_key && strcasecmp(evt->header_key, "Location") == 0 &&
            evt->header_value) {
            int n = snprintf(ctx->location, sizeof(ctx->location), "%s", evt->header_value);
            ctx->location_truncated = n < 0 || n >= (int)sizeof(ctx->location);
        }
    } else if (evt->event_id == HTTP_EVENT_ON_DATA) {
        if (ctx->buf) {
            int space = GSHEET_RESP_BUF_SIZE - 1 - ctx->len;
            int to_copy = evt->data_len < space ? evt->data_len : space;
            if (to_copy < evt->data_len) ctx->body_truncated = true;
            if (to_copy > 0) {
                memcpy(ctx->buf + ctx->len, evt->data, to_copy);
                ctx->len += to_copy;
                ctx->buf[ctx->len] = 0;
            }
        }
    }
    return ESP_OK;
}

/*
 * Very small, dependency-free JSON scan: this project does not otherwise
 * link a JSON library, and the response shape is fixed/known (from your
 * own Code.gs), so a full parser would be overkill. Looks for
 * `"ok":true` or `"ok": true` anywhere in the body.
 */
static bool gsheet_response_ok(const char *body)
{
    if (!body) return false;
    return strstr(body, "\"ok\":true") != NULL ||
           strstr(body, "\"ok\": true") != NULL;
}

/* Escape all JSON control characters without silently truncating fields. */
static bool gsheet_json_escape(const char *in, char *out, size_t cap)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    if (!in) in = "";
    for (; *in; ++in) {
        unsigned char c = (unsigned char)*in;
        size_t need = c < 0x20 ? 6 : (c == '"' || c == '\\' ? 2 : 1);
        if (n + need >= cap) return false;
        if (c < 0x20) {
            out[n++] = '\\'; out[n++] = 'u';
            out[n++] = '0'; out[n++] = '0';
            out[n++] = hex[c >> 4]; out[n++] = hex[c & 0xf];
        } else {
            if (need == 2) out[n++] = '\\';
            out[n++] = (char)c;
        }
    }
    if (n >= cap) return false;
    out[n] = '\0';
    return true;
}

static bool gsheet_valid_event_id(const char *event_id)
{
    return event_id && strlen(event_id) == GSHEET_EVENT_ID_LEN &&
           strspn(event_id, "0123456789abcdef") == GSHEET_EVENT_ID_LEN;
}

/* Only follow the expected Google response host, with an exact host boundary.
 * A redirect to a login page or any unrelated host is an error. */
static bool gsheet_content_url(const char *url)
{
    static const char prefix[] = "https://script.googleusercontent.com/";
    return strncmp(url, prefix, sizeof(prefix) - 1) == 0;
}

/* Executed ONLY by the dedicated HTTPS worker. A fresh HTTP handle per hop
 * prevents an old POST body/header from being carried into the GET. */
static bool gsheet_http_send(const gsheet_record_t *rec)
{
    char id_esc[sizeof(rec->id) * 6];
    char method_esc[sizeof(rec->method) * 6];
    char device_esc[sizeof(rec->device) * 6];
    char token_esc[sizeof(GSHEET_TOKEN) * 6];
    if (!gsheet_json_escape(rec->id, id_esc, sizeof(id_esc)) ||
        !gsheet_json_escape(rec->method, method_esc, sizeof(method_esc)) ||
        !gsheet_json_escape(rec->device, device_esc, sizeof(device_esc)) ||
        !gsheet_json_escape(GSHEET_TOKEN, token_esc, sizeof(token_esc))) {
        ESP_LOGE(TAG, "JSON escaping failed");
        return false;
    }

    char post_body[sizeof(id_esc) + sizeof(method_esc) + sizeof(device_esc) +
                   sizeof(token_esc) + GSHEET_EVENT_ID_LEN + 96];
    int body_len = snprintf(post_body, sizeof(post_body),
        "{\"token\":\"%s\",\"id\":\"%s\",\"method\":\"%s\",\"device\":\"%s\",\"event_id\":\"%s\"}",
        token_esc, id_esc, method_esc, device_esc, rec->event_id);
    if (body_len < 0 || body_len >= (int)sizeof(post_body)) {
        ESP_LOGE(TAG, "POST body truncated");
        return false;
    }

    char resp_buf[GSHEET_RESP_BUF_SIZE];
    char url[GSHEET_LOCATION_BUF_SIZE];
    int url_len = snprintf(url, sizeof(url), "%s", GSHEET_URL);
    if (url_len < 0 || url_len >= (int)sizeof(url)) return false;
    gsheet_resp_ctx_t ctx = { .buf = resp_buf };
    bool is_post = true;

    for (int hop = 0; hop <= GSHEET_MAX_MANUAL_REDIRECTS; ++hop) {
        resp_buf[0] = '\0';
        ctx.len = 0;
        ctx.location[0] = '\0';
        ctx.body_truncated = false;
        ctx.location_truncated = false;

        esp_http_client_config_t config = {
            .url = url,
            .method = is_post ? HTTP_METHOD_POST : HTTP_METHOD_GET,
            .event_handler = gsheet_http_event_handler,
            .user_data = &ctx,
            .timeout_ms = GSHEET_HTTP_TIMEOUT_MS,
            .disable_auto_redirect = true,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) {
            ESP_LOGE(TAG, "esp_http_client_init failed");
            return false;
        }
        esp_err_t err = ESP_OK;
        if (is_post) {
            err = esp_http_client_set_header(client, "Content-Type", "application/json");
            if (err == ESP_OK)
                err = esp_http_client_set_post_field(client, post_body, body_len);
        }
        if (err == ESP_OK) err = esp_http_client_perform(client);
        int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
        esp_http_client_cleanup(client);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HTTP request failed (hop %d): %s; event=%s",
                     hop, esp_err_to_name(err), rec->event_id);
            return false;
        }

        if (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308) {
            if (hop == GSHEET_MAX_MANUAL_REDIRECTS || ctx.location_truncated ||
                !gsheet_content_url(ctx.location)) {
                ESP_LOGW(TAG, "Unexpected or excessive HTTP redirect: %d", status);
                return false;
            }
            /* ContentService returns a response URL, not another write API.
             * GET only: do not send token or attendance body to that host. */
            ESP_LOGI(TAG, "HTTP %d: fetching Google response with GET", status);
            memcpy(url, ctx.location, strlen(ctx.location) + 1);
            is_post = false;
            continue;
        }

        if (status != 200 || ctx.body_truncated || !gsheet_response_ok(resp_buf)) {
            ESP_LOGW(TAG, "Google Sheet response not confirmed: HTTP %d, event=%s",
                     status, rec->event_id);
            return false;
        }
        if (rec->event_id[0]) {
            char expected[GSHEET_EVENT_ID_LEN + 16];
            snprintf(expected, sizeof(expected), "\"event_id\":\"%s\"", rec->event_id);
            if (!strstr(resp_buf, expected)) {
                ESP_LOGW(TAG, "Write acknowledged but EventID not echoed; check Code.gs: %s",
                         rec->event_id);
                return false;
            }
        }
        ESP_LOGI(TAG, "Logged to Google Sheet: id=%s method=%s event=%s",
                 rec->id, rec->method, rec->event_id);
        return true;
    }
    return false;
}

/* The only task in this file that ever touches the network. 12 KB stack,
 * created once by google_sheet_init(). */
static void gsheet_task(void *arg)
{
    (void)arg;
    gsheet_record_t rec;
    for (;;) {
        if (xQueueReceive(s_gsheet_queue, &rec, portMAX_DELAY) == pdTRUE) {
            (void)gsheet_http_send(&rec);
        }
    }
}

bool google_sheet_init(void)
{
    if (s_gsheet_queue) return true; /* already initialized */

    s_gsheet_queue = xQueueCreate(GSHEET_QUEUE_LEN, sizeof(gsheet_record_t));
    if (!s_gsheet_queue) {
        ESP_LOGE(TAG, "Failed to create queue");
        return false;
    }

    BaseType_t created = xTaskCreate(gsheet_task, "gsheet", GSHEET_TASK_STACK,
                                     NULL, GSHEET_TASK_PRIO, NULL);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create gsheet task");
        vQueueDelete(s_gsheet_queue);
        s_gsheet_queue = NULL;
        return false;
    }

    ESP_LOGI(TAG, "Google Sheet logging task started");
    return true;
}

static bool gsheet_enqueue(const char *id, const char *method,
                           const char *device, const char *event_id)
{
    if (!s_gsheet_queue) {
        ESP_LOGW(TAG, "google_sheet_init() was never called; dropping record");
        return false;
    }
    if (!id || !*id || !method || !*method) {
        ESP_LOGE(TAG, "id/method must not be NULL");
        return false;
    }

    gsheet_record_t rec = {0};
    if (strlen(id) >= sizeof(rec.id) || strlen(method) >= sizeof(rec.method) ||
        (device && strlen(device) >= sizeof(rec.device))) {
        ESP_LOGW(TAG, "Attendance field too long");
        return false;
    }
    if (event_id) {
        if (!gsheet_valid_event_id(event_id)) {
            ESP_LOGW(TAG, "Invalid attendance EventID");
            return false;
        }
        memcpy(rec.event_id, event_id, sizeof(rec.event_id));
    }
    strncpy(rec.id, id, sizeof(rec.id) - 1);
    strncpy(rec.method, method, sizeof(rec.method) - 1);
    strncpy(rec.device, device ? device : "", sizeof(rec.device) - 1);

    /* Never block the caller (rfid_task/fingerprint_task/cam_task): if
     * the queue is momentarily full, drop the record rather than wait. */
    if (xQueueSend(s_gsheet_queue, &rec, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Queue full, dropping attendance record for id=%s", id);
        return false;
    }
    return true;
}

bool google_sheet_log_attendance_event(const char *id, const char *method,
                                       const char *device, const char *event_id)
{
    if (!event_id || !*event_id) return false;
    return gsheet_enqueue(id, method, device, event_id);
}

/* Legacy API: the original MAIN can still send records without EventID. */
bool google_sheet_log_attendance(const char *id, const char *method,
                                 const char *device)
{
    return gsheet_enqueue(id, method, device, NULL);
}
