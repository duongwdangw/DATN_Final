
/*
 * ESP32-S3-CAM
 * ESP-IDF 5.2
 *
 * Attendance and face enrollment bridge:
 *
 * ESP32-S3-CAM <--- Wi-Fi ---> Python AI Server
 * ESP32-S3-CAM <--- UART ---> ESP32 MAIN
 *
 * Features:
 * 1. Capture OV3660 JPEG frames.
 * 2. Send images to the Python AI server.
 * 3. Receive YuNet / SFace recognition results.
 * 8. Optional attendance evidence (JPEG over HTTP, never over UART).
 * 4. Send employee ID and RGB565 image to MAIN.
 * 5. Verify website enrollment requests through MAIN.
 * 6. Synchronize enrolled face IDs to MAIN.
 * 7. Forward employee face deletion requests.
 *
 * MAIN and S3 UART protocol:
 * UTST / TYPE / SEQUENCE / LENGTH / CRC32 / PAYLOAD
 *
 * Smooth camera pipeline (see "SMOOTH CAMERA PIPELINE" near the end):
 *   stream_task      camera -> keep-alive HTTP -> AI reply (10 fps target)
 *   uart_worker_task FACE / FACE_UNKNOWN to MAIN, off the camera path
 *   control_task     website / roster / delete polling
 * Camera resolution and JPEG quality are unchanged (VGA, q10).
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <inttypes.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "driver/uart.h"

#include "esp_camera.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_err.h"
#include "esp_random.h"

#include "nvs_flash.h"

#include "sdkconfig.h"
#include "face_config.h"
#include "face_uart_link.h"

/* GPIO43 and GPIO44 are reserved for UART1. */

#ifndef CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#error "Configure S3 console as USB Serial/JTAG in menuconfig"
#endif

static const char *TAG = "FACE_S3";

/* ============================================================
 * DEFINITIONS
 * ============================================================ */

#define FACE_UART UART_NUM_1

#define SERVER_MAGIC "FCR1"

#define SERVER_HEADER_LEN 15

#define SERVER_STATUS_MATCH 1
#define SERVER_STATUS_UNKNOWN 2

#define MAX_EMPLOYEE_ID_TEXT 10

#define SERVER_RESPONSE_MAX \
    (SERVER_HEADER_LEN + MAX_EMPLOYEE_ID_TEXT + FACE_THUMB_BYTES)

_Static_assert(
    FACE_THUMB_BYTES == FL_MAX_IMAGE_BYTES,
    "Expected RGB565 image 96x96"
);

/* ============================================================
 * GLOBAL STATE
 * ============================================================ */

static uint8_t *server_response_buffer;
static uint8_t *face_uart_payload;

static SemaphoreHandle_t uart_tx_mutex;

/* Serializes one complete S3 -> MAIN event transaction
 * (handshake + seq + send + wait ACK). Several tasks now send events:
 * uart_worker_task (FACE / FACE_UNKNOWN) and control_task (status). */
static SemaphoreHandle_t uart_event_lock;

static QueueHandle_t uart_reply_queue;
static QueueHandle_t employee_decision_queue;
static QueueHandle_t control_queue;

static uint32_t next_uart_seq = 1;

static volatile bool uart_link_ready = false;

static volatile bool person_present = true;

/* Written by control_task, read by stream_task. */
static volatile bool website_enrollment_active = false;

/* True while somebody watches the live preview on the website:
 * stream continuously even when LD2410C reports nobody present. */
static volatile bool web_viewer_active = false;

/* ============================================================
 * UART STRUCTURES
 * ============================================================ */

typedef struct {
    uint32_t type;
    uint32_t seq;
    uint32_t crc;
} uart_reply_t;

typedef struct {
    uint16_t id;
    char token[9];
    bool exists;
} employee_decision_t;

typedef enum {
    CONTROL_DELETE_FACE = 1
} control_type_t;

typedef struct {
    control_type_t type;
    uint16_t id;
} control_command_t;

/* ============================================================
 * OPTIONAL ATTENDANCE EVIDENCE
 *
 * Contract with MAIN_attendance_buzzer/main.c:
 * ATT_READY:<session hex16>
 * ATT_PHOTO:<session>:<id>:<RFID|FINGER>:<event hex32>
 * ATT_FACE:<session>:<id>:<event hex32>:<seq decimal>:<crc hex8>
 * Transport ACK is NOT confirmation that a photo is stored.
 * All JPEG uploads use a separate HTTP endpoint and a bounded queue.
 * ============================================================ */
#define ATT_EVIDENCE_ENABLE 1 /* Set to 0 for baseline camera path */
#define ATT_SESSION_LEN 16
#define ATT_EVENT_ID_LEN 32
#define ATT_MAX_JPEG 180000U
#define ATT_CAPTURE_WINDOW_US 500000LL
#define ATT_FACE_CACHE_US 12000000LL
#define ATT_UPLOAD_QUEUE_LEN 2
#define ATT_UPLOAD_TIMEOUT_MS 2500
#define ATT_UPLOAD_ENDPOINT "/api/device/attendance/photo"

typedef struct {
    char session[ATT_SESSION_LEN + 1];
    char event_id[ATT_EVENT_ID_LEN + 1];
    char method[7];
    uint16_t id;
    int64_t received_us;
} att_request_t;

typedef struct {
    att_request_t request;
    uint8_t *jpeg;
    size_t len;
} att_upload_t;

typedef struct {
    char session[ATT_SESSION_LEN + 1];
    uint16_t id;
    uint32_t seq, crc;
    int64_t expires_us;
    uint8_t *jpeg;
    size_t len;
} att_face_cache_t;

typedef struct {
    camera_fb_t copy;
    camera_fb_t *loan;
} att_frame_t;

/* Publish only after all optional resources are ready. */
static atomic_bool att_enabled = ATOMIC_VAR_INIT(false);
static SemaphoreHandle_t att_lock;
static QueueHandle_t att_capture_q, att_upload_q;
static QueueHandle_t att_normal_q, att_normal_result_q, att_loan_return_q;
static char att_session[ATT_SESSION_LEN + 1];
static bool att_announced;
static att_face_cache_t att_face_cache;
/* Only UART receiver touches this dedupe ring. */
static char att_recent[8][ATT_EVENT_ID_LEN + 1];
static unsigned att_recent_next;

static bool att_hex_valid(const char *s, size_t n)
{
    return strlen(s) == n && strspn(s, "0123456789abcdef") == n;
}

static bool att_session_matches(const char *session)
{
    if (!att_enabled || xSemaphoreTake(att_lock, 0) != pdTRUE)
        return false;
    bool ok = att_session[0] && strcmp(att_session, session) == 0;
    xSemaphoreGive(att_lock);
    return ok;
}

/* Only the original main/UART sender thread resets sessions. */
static void att_new_session(bool ready)
{
    if (!att_enabled) return;
    xSemaphoreTake(att_lock, portMAX_DELAY);
    free(att_face_cache.jpeg);
    memset(&att_face_cache, 0, sizeof(att_face_cache));
    memset(att_session, 0, sizeof(att_session));
    att_announced = false;
    if (ready) {
        uint8_t random[8];
        static const char hex[] = "0123456789abcdef";
        esp_fill_random(random, sizeof(random));
        for (size_t i = 0; i < sizeof(random); ++i) {
            att_session[2*i] = hex[random[i] >> 4];
            att_session[2*i+1] = hex[random[i] & 15];
        }
    }
    xSemaphoreGive(att_lock);
}

static bool att_jpeg_valid(const camera_fb_t *frame)
{
    return frame && frame->buf && frame->format == PIXFORMAT_JPEG &&
           frame->len >= 4 && frame->len <= ATT_MAX_JPEG &&
           frame->buf[0] == 0xff && frame->buf[1] == 0xd8 &&
           frame->buf[frame->len-2] == 0xff && frame->buf[frame->len-1] == 0xd9;
}

static uint8_t *att_copy_jpeg(const camera_fb_t *frame)
{
    if (!att_jpeg_valid(frame)) return NULL;
    uint8_t *copy = heap_caps_malloc(frame->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy) memcpy(copy, frame->buf, frame->len);
    return copy;
}

/* Called BEFORE transmitting the FACE frame, with its exact seq and CRC.
 * Cache only a bounded copy of the same original JPEG sent to AI.
 * No cache entry authorizes attendance. Only ATT_FACE from MAIN does.
 */
static void att_cache_face(const camera_fb_t *frame, uint16_t id,
                           uint32_t seq, uint32_t crc)
{
    if (!att_enabled) return;
    uint8_t *copy = att_copy_jpeg(frame);
    xSemaphoreTake(att_lock, portMAX_DELAY);
    free(att_face_cache.jpeg);
    memset(&att_face_cache, 0, sizeof(att_face_cache));
    if (copy && att_session[0]) {
        memcpy(att_face_cache.session, att_session, sizeof(att_session));
        att_face_cache.id = id;
        att_face_cache.seq = seq;
        att_face_cache.crc = crc;
        att_face_cache.expires_us = esp_timer_get_time() + ATT_FACE_CACHE_US;
        att_face_cache.jpeg = copy;
        att_face_cache.len = frame->len;
        copy = NULL;
    }
    xSemaphoreGive(att_lock);
    free(copy);
}

static void att_expire_face_cache(void)
{
    if (!att_enabled) return;
    xSemaphoreTake(att_lock, portMAX_DELAY);
    if (att_face_cache.jpeg && esp_timer_get_time() >= att_face_cache.expires_us) {
        free(att_face_cache.jpeg);
        memset(&att_face_cache, 0, sizeof(att_face_cache));
    }
    xSemaphoreGive(att_lock);
}

/* Runs only on UART receiver; no camera or HTTP calls here. */
static bool att_handle_command(const char *command)
{
    if (!att_enabled) return false;
    att_request_t r = {0};
    char id_text[6] = {0}, seq_text[11] = {0}, crc_text[9] = {0};
    int end = 0;
    bool is_face = strncmp(command, "ATT_FACE:", 9) == 0;
    if (is_face) {
        if (sscanf(command, "ATT_FACE:%16[0-9a-f]:%5[0-9]:%32[0-9a-f]:%10[0-9]:%8[0-9a-f]%n",
                   r.session, id_text, r.event_id, seq_text, crc_text, &end) != 5 ||
            command[end] || !att_hex_valid(crc_text, 8)) return false;
        memcpy(r.method, "FACE", 5);
    } else {
        if (sscanf(command, "ATT_PHOTO:%16[0-9a-f]:%5[0-9]:%6[A-Z]:%32[0-9a-f]%n",
                   r.session, id_text, r.method, r.event_id, &end) != 4 || command[end] ||
            (strcmp(r.method, "RFID") && strcmp(r.method, "FINGER"))) return false;
    }
    unsigned long id = strtoul(id_text, NULL, 10);
    if (!id || id > 65535 || !att_hex_valid(r.session, ATT_SESSION_LEN) ||
        !att_hex_valid(r.event_id, ATT_EVENT_ID_LEN)) return false;
    r.id = (uint16_t)id;
    r.received_us = esp_timer_get_time();
    for (unsigned i = 0; i < 8; ++i)
        if (!strcmp(att_recent[i], r.event_id)) return false;

    /* Try-lock: evidence must not delay protocol processing. */
    if (xSemaphoreTake(att_lock, 0) != pdTRUE) return false;
    bool accepted = false;
    if (att_session[0] && !strcmp(att_session, r.session)) {
        if (is_face) {
            unsigned long long seq64 = strtoull(seq_text, NULL, 10);
            uint32_t crc = (uint32_t)strtoul(crc_text, NULL, 16);
            if (seq64 > 0 && seq64 <= UINT32_MAX && att_face_cache.jpeg &&
                att_face_cache.id == r.id && att_face_cache.seq == (uint32_t)seq64 &&
                att_face_cache.crc == crc && !strcmp(att_face_cache.session, r.session) &&
                r.received_us < att_face_cache.expires_us) {
                att_upload_t upload = { .request = r, .jpeg = att_face_cache.jpeg,
                                        .len = att_face_cache.len };
                if (xQueueSend(att_upload_q, &upload, 0) == pdTRUE) {
                    memset(&att_face_cache, 0, sizeof(att_face_cache));
                    accepted = true;
                }
            }
        } else {
            accepted = xQueueSend(att_capture_q, &r, 0) == pdTRUE;
        }
    }
    xSemaphoreGive(att_lock);
    if (accepted) {
        memcpy(att_recent[att_recent_next++ % 8], r.event_id, sizeof(r.event_id));
        ESP_LOGI(TAG, "ATT accepted event=%s id=%u method=%s", r.event_id, (unsigned)r.id, r.method);
    } else {
        ESP_LOGW(TAG, "ATT rejected (session, cache or queue) id=%u method=%s", (unsigned)r.id, r.method);
    }
    return accepted;
}

static bool att_upload_photo(const att_upload_t *u)
{
    char url[192], id[8];
    int n = snprintf(url, sizeof(url), "%s%s", FACE_SERVER_BASE_URL, ATT_UPLOAD_ENDPOINT);
    if (n <= 0 || n >= (int)sizeof(url)) return false;
    snprintf(id, sizeof(id), "%u", (unsigned)u->request.id);
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = ATT_UPLOAD_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .keep_alive_enable = false
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    bool ok = false;
    if (esp_http_client_set_header(client, "Content-Type", "image/jpeg") != ESP_OK ||
        esp_http_client_set_header(client, "X-Device-Key", FACE_DEVICE_KEY) != ESP_OK ||
        esp_http_client_set_header(client, "X-Event-ID", u->request.event_id) != ESP_OK ||
        esp_http_client_set_header(client, "X-Employee-ID", id) != ESP_OK ||
        esp_http_client_set_header(client, "X-Attendance-Method", u->request.method) != ESP_OK ||
        esp_http_client_set_post_field(client, (const char *)u->jpeg, (int)u->len) != ESP_OK)
        goto done;
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    ok = err == ESP_OK && status == 200;
    if (!ok) ESP_LOGW(TAG, "ATT upload HTTP=%d err=%s", status, esp_err_to_name(err));
 done:
    esp_http_client_cleanup(client);
    return ok;
}

static void att_upload_task(void *arg)
{
    (void)arg;
    att_upload_t u;
    for (;;) {
        if (xQueueReceive(att_upload_q, &u, portMAX_DELAY) == pdTRUE) {
            bool ok = att_upload_photo(&u);
            if (ok) ESP_LOGI(TAG, "ATT JPEG saved event=%s id=%u method=%s bytes=%u",
                             u.request.event_id, (unsigned)u.request.id, u.request.method, (unsigned)u.len);
            else ESP_LOGW(TAG, "ATT JPEG unavailable event=%s (attendance retained)", u.request.event_id);
            free(u.jpeg);
        }
    }
}

/* Driver timestamp is the first DMA buffer time (us since boot), verified
 * against the camera component in the supplied ZIP. Discard buffered old
 * frames. Never substitute an image captured after the capture window.
 * Only the camera owner task calls fb_get/fb_return when enabled.
 */
static void att_capture_evidence(const att_request_t *r)
{
    const int64_t deadline = r->received_us + ATT_CAPTURE_WINDOW_US;
    if (!att_session_matches(r->session) || esp_timer_get_time() >= deadline ||
        uxQueueSpacesAvailable(att_upload_q) == 0) return;
    for (unsigned attempt = 0; attempt < 3 && esp_timer_get_time() < deadline; ++attempt) {
        camera_fb_t *frame = esp_camera_fb_get();
        if (!frame) break;
        int64_t stamp = (int64_t)frame->timestamp.tv_sec * 1000000LL + frame->timestamp.tv_usec;
        int64_t now = esp_timer_get_time();
        bool fresh = stamp >= r->received_us && stamp <= now && now <= deadline;
        att_upload_t u = { .request = *r, .len = frame->len };
        if (fresh) u.jpeg = att_copy_jpeg(frame);
        esp_camera_fb_return(frame);
        if (fresh) {
            if (u.jpeg && esp_timer_get_time() <= deadline && att_session_matches(r->session) &&
                xQueueSend(att_upload_q, &u, 0) == pdTRUE) return;
            free(u.jpeg);
            break;
        }
    }
    ESP_LOGW(TAG, "ATT no fresh JPEG event=%s", r->event_id);
}

/* Preserve the old normal capture path and camera configuration. A normal
 * frame is copied to PSRAM so HTTP/UART processing does not hold the driver
 * framebuffer; evidence can be acquired while recognition is in flight.
 * If the copy allocation fails, loan the original buffer and wait for MAIN
 * loop to release it (normal recognition retained; optional evidence may drop).
 */
static void att_camera_owner_task(void *arg)
{
    (void)arg;
    const TickType_t wait = pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1;
    for (;;) {
        att_request_t r;
        if (xQueueReceive(att_capture_q, &r, 0) == pdTRUE)
            att_capture_evidence(&r);
        uint8_t request;
        if (xQueueReceive(att_normal_q, &request, wait) != pdTRUE) continue;
        att_frame_t result = {0};
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb) {
            uint8_t *copy = fb->buf && fb->len ? heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
            if (copy) {
                memcpy(copy, fb->buf, fb->len);
                result.copy = *fb;
                result.copy.buf = copy;
                esp_camera_fb_return(fb);
            } else {
                result.loan = fb;
            }
        }
        xQueueSend(att_normal_result_q, &result, portMAX_DELAY);
        if (result.loan) {
            uint8_t returned;
            xQueueReceive(att_loan_return_q, &returned, portMAX_DELAY);
            esp_camera_fb_return(result.loan);
        }
    }
}

static camera_fb_t *att_normal_capture(att_frame_t *storage)
{
    memset(storage, 0, sizeof(*storage));
    if (!att_enabled) return esp_camera_fb_get();
    uint8_t request = 1;
    xQueueSend(att_normal_q, &request, portMAX_DELAY);
    xQueueReceive(att_normal_result_q, storage, portMAX_DELAY);
    return storage->loan ? storage->loan : (storage->copy.buf ? &storage->copy : NULL);
}

static void att_normal_release(att_frame_t *storage, camera_fb_t *frame)
{
    if (!att_enabled) { esp_camera_fb_return(frame); return; }
    if (storage->loan) {
        uint8_t returned = 1;
        xQueueSend(att_loan_return_q, &returned, portMAX_DELAY);
    } else {
        free(storage->copy.buf);
    }
}

/* Optional feature: allocation/task failure keeps baseline recognition alive.
 * Called after camera and Wi-Fi init, after baseline UART receiver exists.
 */
static void att_init(void)
{
    if (!ATT_EVIDENCE_ENABLE) return;
    if (!heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) {
        ESP_LOGW(TAG, "ATT evidence disabled: PSRAM unavailable");
        return;
    }
    att_lock = xSemaphoreCreateMutex();
    att_capture_q = xQueueCreate(1, sizeof(att_request_t));
    att_upload_q = xQueueCreate(ATT_UPLOAD_QUEUE_LEN, sizeof(att_upload_t));
    att_normal_q = xQueueCreate(1, sizeof(uint8_t));
    att_normal_result_q = xQueueCreate(1, sizeof(att_frame_t));
    att_loan_return_q = xQueueCreate(1, sizeof(uint8_t));
    TaskHandle_t upload_task = NULL;
    if (att_lock && att_capture_q && att_upload_q && att_normal_q &&
        att_normal_result_q && att_loan_return_q &&
        xTaskCreate(att_upload_task, "att_upload", 6144, NULL, 3, &upload_task) == pdPASS &&
        xTaskCreate(att_camera_owner_task, "att_camera", 4096, NULL, 4, NULL) == pdPASS) {
        atomic_store_explicit(&att_enabled, true, memory_order_release);
        ESP_LOGI(TAG, "ATT evidence enabled; camera settings unchanged");
        return;
    }
    if (upload_task) vTaskDelete(upload_task);
    if (att_lock) vSemaphoreDelete(att_lock);
    if (att_capture_q) vQueueDelete(att_capture_q);
    if (att_upload_q) vQueueDelete(att_upload_q);
    if (att_normal_q) vQueueDelete(att_normal_q);
    if (att_normal_result_q) vQueueDelete(att_normal_result_q);
    if (att_loan_return_q) vQueueDelete(att_loan_return_q);
    ESP_LOGW(TAG, "ATT evidence init failed; original camera path retained");
}

/* ============================================================
 * LITTLE-ENDIAN HELPERS
 * ============================================================ */

static uint16_t load_u16(const uint8_t *p)
{
    return (uint16_t)p[0] |
           ((uint16_t)p[1] << 8);
}

static uint32_t load_u32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ============================================================
 * UART TRANSMISSION
 * ============================================================ */

static bool uart_send(
    uint32_t type,
    uint32_t seq,
    const void *payload,
    uint32_t length,
    uint32_t crc)
{
    return fl_send_frame(
        FACE_UART,
        uart_tx_mutex,
        type,
        seq,
        payload,
        length,
        crc
    );
}

/* Wait for matching ACK/READY from MAIN. */

static bool uart_wait_reply(
    uint32_t wanted_type,
    uint32_t wanted_seq,
    uint32_t wanted_crc,
    uint32_t timeout_ms)
{
    uart_reply_t reply;

    int64_t deadline =
        esp_timer_get_time() +
        (int64_t)timeout_ms * 1000;

    while (esp_timer_get_time() < deadline) {

        if (xQueueReceive(
                uart_reply_queue,
                &reply,
                pdMS_TO_TICKS(30)
            ) != pdTRUE) {
            continue;
        }

        if (
            reply.seq == wanted_seq &&
            reply.type == FL_TYPE_NACK
        ) {
            return false;
        }

        if (
            reply.type == wanted_type &&
            reply.seq == wanted_seq &&
            reply.crc == wanted_crc
        ) {
            return true;
        }
    }

    return false;
}

/* ============================================================
 * UART HANDSHAKE
 * ============================================================ */

static bool uart_handshake(void)
{
    uart_link_ready = false;
    att_new_session(false);

    for (unsigned attempt = 1;
         attempt <= 3;
         ++attempt) {

        xQueueReset(uart_reply_queue);

        bool sent = uart_send(
            FL_TYPE_HELLO,
            0,
            NULL,
            0,
            0
        );

        if (
            sent &&
            uart_wait_reply(
                FL_TYPE_READY,
                0,
                0,
                1800
            )
        ) {
            next_uart_seq = 1;
            uart_link_ready = true;
            att_new_session(true);

            ESP_LOGI(
                TAG,
                "UART HANDSHAKE PASS"
            );

            return true;
        }

        ESP_LOGW(
            TAG,
            "UART HANDSHAKE attempt=%u failed",
            attempt
        );
    }

    return false;
}

/* ============================================================
 * RELIABLE UART EVENT
 * ============================================================ */

/* Caller must hold uart_event_lock. Logic unchanged from the original. */
static bool uart_send_event_locked(
    uint32_t type,
    const uint8_t *payload,
    uint32_t length,
    const camera_fb_t *source, uint16_t employee_id)
{
    if (
        !uart_link_ready &&
        !uart_handshake()
    ) {
        return false;
    }

    uint32_t seq = next_uart_seq++;

    uint32_t crc = fl_crc32(
        payload,
        length
    );

    if (type == FL_TYPE_FACE && source)
        att_cache_face(source, employee_id, seq, crc);

    for (unsigned attempt = 1;
         attempt <= 3;
         ++attempt) {

        xQueueReset(uart_reply_queue);

        bool sent = uart_send(
            type,
            seq,
            payload,
            length,
            crc
        );

        if (
            sent &&
            uart_wait_reply(
                FL_TYPE_ACK,
                seq,
                crc,
                2500
            )
        ) {
            if (attempt > 1) {
                ESP_LOGW(
                    TAG,
                    "UART recovered seq=%" PRIu32
                    " attempt=%u",
                    seq,
                    attempt
                );
            }

            return true;
        }

        ESP_LOGW(
            TAG,
            "UART no ACK type=%" PRIu32
            " seq=%" PRIu32
            " attempt=%u",
            type,
            seq,
            attempt
        );
    }

    uart_link_ready = false;
    att_new_session(false);

    ESP_LOGE(
        TAG,
        "UART EVENT FAILED seq=%" PRIu32,
        seq
    );

    return false;
}

/* Thread-safe entry: one event transaction at a time, from any task.
 * MAIN still sees exactly the original UTST sequence/ACK behaviour. */
static bool uart_send_event_impl(
    uint32_t type,
    const uint8_t *payload,
    uint32_t length,
    const camera_fb_t *source, uint16_t employee_id)
{
    if (
        !payload ||
        length == 0 ||
        length > FL_MAX_PAYLOAD ||
        !uart_event_lock
    ) {
        return false;
    }

    if (xSemaphoreTake(uart_event_lock, portMAX_DELAY) != pdTRUE)
        return false;

    bool ok = uart_send_event_locked(
        type,
        payload,
        length,
        source,
        employee_id
    );

    xSemaphoreGive(uart_event_lock);

    return ok;
}

static bool uart_send_event(uint32_t type, const uint8_t *payload, uint32_t length)
{
    return uart_send_event_impl(type, payload, length, NULL, 0);
}

static bool uart_send_status(const char *text)
{
    if (!text)
        return false;

    size_t length = strlen(text);

    if (
        length == 0 ||
        length > 110
    ) {
        return false;
    }

    return uart_send_event(
        FL_TYPE_STATUS,
        (const uint8_t *)text,
        (uint32_t)length
    );
}

/* Same UART sender as before; announce once per successful handshake. */
static void att_announce_if_needed(void)
{
    if (!att_enabled || !uart_link_ready || att_announced) return;
    char message[32];
    xSemaphoreTake(att_lock, portMAX_DELAY);
    snprintf(message, sizeof(message), "ATT_READY:%s", att_session);
    xSemaphoreGive(att_lock);
    if (uart_send_status(message)) att_announced = true;
}

/* ============================================================
 * UART COMMAND RECEIVER
 *
 * Only this FreeRTOS task reads UART1.
 * ============================================================ */

static void uart_receiver_task(void *arg)
{
    (void)arg;

    uint8_t payload[128];
    fl_header_t header;

    uint32_t last_command_seq = 0;
    uint32_t last_command_crc = 0;

    while (true) {

        fl_rx_result_t result = fl_read_frame(
            FACE_UART,
            &header,
            payload,
            sizeof(payload),
            1000,
            1500
        );

        if (result == FL_RX_NONE)
            continue;

        if (result != FL_RX_OK) {

            ESP_LOGW(
                TAG,
                "UART RX error=%d",
                (int)result
            );

            if (
                header.type == FL_TYPE_COMMAND &&
                header.seq != 0
            ) {
                uart_send(
                    FL_TYPE_NACK,
                    header.seq,
                    NULL,
                    0,
                    0
                );
            }

            if (
                result == FL_RX_BAD_HEADER ||
                result == FL_RX_INCOMPLETE
            ) {
                uart_flush_input(FACE_UART);
            }

            continue;
        }

        /* Replies to S3 -> MAIN events. */

        if (
            header.type == FL_TYPE_ACK ||
            header.type == FL_TYPE_NACK ||
            header.type == FL_TYPE_READY
        ) {
            uart_reply_t reply = {
                .type = header.type,
                .seq = header.seq,
                .crc = header.crc
            };

            xQueueSend(
                uart_reply_queue,
                &reply,
                0
            );

            continue;
        }

        if (header.type != FL_TYPE_COMMAND)
            continue;

        if (
            header.len == 0 ||
            header.len >= sizeof(payload)
        ) {
            uart_send(
                FL_TYPE_NACK,
                header.seq,
                NULL,
                0,
                0
            );

            continue;
        }

        payload[header.len] = '\0';

        const char *command =
            (const char *)payload;

        bool duplicate =
            header.seq == last_command_seq &&
            header.crc == last_command_crc;

        bool accepted = false;

        /* -----------------------------------------------
         * Duplicate command
         * ----------------------------------------------- */

        if (duplicate) {

            accepted = true;

        /* -----------------------------------------------
         * Website employee confirmation
         * ----------------------------------------------- */

        } else if (strncmp(command, "ATT_PHOTO:", 10) == 0 ||
                   strncmp(command, "ATT_FACE:", 9) == 0) {
            accepted = att_handle_command(command);
        } else if (
            strncmp(command, "EMP_OK:", 7) == 0 ||
            strncmp(command, "EMP_NO:", 7) == 0
        ) {

            unsigned id = 0;
            char token[9] = {0};
            int end_pos = 0;

            if (
                sscanf(
                    command + 7,
                    "%u:%8[0-9a-f]%n",
                    &id,
                    token,
                    &end_pos
                ) == 2 &&
                command[7 + end_pos] == '\0' &&
                strlen(token) == 8 &&
                id > 0 &&
                id <= 65535
            ) {

                employee_decision_t decision = {
                    .id = (uint16_t)id,
                    .exists =
                        strncmp(
                            command,
                            "EMP_OK:",
                            7
                        ) == 0
                };

                memcpy(
                    decision.token,
                    token,
                    sizeof(decision.token)
                );

                accepted = xQueueSend(
                    employee_decision_queue,
                    &decision,
                    0
                ) == pdTRUE;

                ESP_LOGI(
                    TAG,
                    "MAIN employee check ID=%u exists=%d",
                    id,
                    decision.exists
                );
            }

        /* -----------------------------------------------
         * LD2410 presence
         * ----------------------------------------------- */

        } else if (
            strcmp(command, "PRESENCE:1") == 0
        ) {

            person_present = true;
            accepted = true;

        } else if (
            strcmp(command, "PRESENCE:0") == 0
        ) {

            person_present = false;
            accepted = true;

        /* -----------------------------------------------
         * Delete face from Python server
         * ----------------------------------------------- */

        } else if (
            strncmp(command, "FACE_DELETE:", 12) == 0
        ) {

            const char *number = command + 12;

            unsigned id = 0;
            bool valid = true;

            if (
                !*number ||
                strlen(number) > 5
            ) {
                valid = false;
            }

            for (
                const char *p = number;
                valid && *p;
                ++p
            ) {
                if (*p < '0' || *p > '9') {
                    valid = false;
                    break;
                }

                id =
                    id * 10 +
                    (unsigned)(*p - '0');
            }

            if (
                valid &&
                id > 0 &&
                id <= 65535
            ) {

                control_command_t task = {
                    .type = CONTROL_DELETE_FACE,
                    .id = (uint16_t)id
                };

                accepted = xQueueSend(
                    control_queue,
                    &task,
                    0
                ) == pdTRUE;
            }
        }

        if (accepted) {

            last_command_seq = header.seq;
            last_command_crc = header.crc;

            uart_send(
                FL_TYPE_ACK,
                header.seq,
                NULL,
                0,
                header.crc
            );

        } else {

            ESP_LOGW(
                TAG,
                "Unsupported UART command: %s",
                command
            );

            uart_send(
                FL_TYPE_NACK,
                header.seq,
                NULL,
                0,
                0
            );
        }
    }
}

/* ============================================================
 * TRANSMIT FACE RESULT TO MAIN
 * ============================================================ */

static void uart_send_face(
    const char *employee_id,
    const uint8_t *pixels,
    size_t image_length,
    const camera_fb_t *source)
{
    if (
        !employee_id ||
        !pixels ||
        image_length != FL_MAX_IMAGE_BYTES ||
        !face_uart_payload
    ) {
        return;
    }

    char *end = NULL;

    unsigned long id = strtoul(
        employee_id,
        &end,
        10
    );

    if (
        end == employee_id ||
        *end != '\0' ||
        id == 0 ||
        id > 65535
    ) {
        return;
    }

    /* Two-byte employee ID. */

    face_uart_payload[0] =
        (uint8_t)id;

    face_uart_payload[1] =
        (uint8_t)(id >> 8);

    /* 18432-byte RGB565 image. */

    memcpy(
        face_uart_payload + 2,
        pixels,
        image_length
    );

    bool success = uart_send_event_impl(
        FL_TYPE_FACE,
        face_uart_payload,
        (uint32_t)image_length + 2,
        source, (uint16_t)id
    );

    if (success) {

        ESP_LOGI(
            TAG,
            "FACE UART ACK id=%lu bytes=%u",
            id,
            (unsigned)image_length
        );

    } else {

        ESP_LOGE(
            TAG,
            "FACE UART NOT ACKED id=%lu",
            id
        );
    }
}

/* ============================================================
 * DEVICE HTTP CLIENT
 *
 * GET and POST commands used for:
 * - employee verification
 * - face roster synchronization
 * - face deletion
 * ============================================================ */

static bool device_http(
    const char *endpoint,
    const char *body,
    char *output,
    size_t output_capacity)
{
    if (
        !endpoint ||
        !output ||
        output_capacity < 2
    ) {
        return false;
    }

    char url[192];

    int written = snprintf(
        url,
        sizeof(url),
        "%s%s",
        FACE_SERVER_BASE_URL,
        endpoint
    );

    if (
        written <= 0 ||
        written >= (int)sizeof(url)
    ) {
        return false;
    }

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = 5000,
        .keep_alive_enable = false
    };

    esp_http_client_handle_t client =
        esp_http_client_init(&config);

    if (!client)
        return false;

    esp_http_client_set_header(
        client,
        "X-Device-Key",
        FACE_DEVICE_KEY
    );

    int body_length =
        body ? (int)strlen(body) : 0;

    if (body) {

        esp_http_client_set_method(
            client,
            HTTP_METHOD_POST
        );

        esp_http_client_set_header(
            client,
            "Content-Type",
            "application/json"
        );

    } else {

        esp_http_client_set_method(
            client,
            HTTP_METHOD_GET
        );
    }

    bool success = false;

    if (
        esp_http_client_open(
            client,
            body_length
        ) != ESP_OK
    ) {
        goto cleanup;
    }

    if (body) {

        int sent = esp_http_client_write(
            client,
            body,
            body_length
        );

        if (sent != body_length)
            goto cleanup;
    }

    if (
        esp_http_client_fetch_headers(
            client
        ) < 0
    ) {
        goto cleanup;
    }

    if (
        esp_http_client_get_status_code(
            client
        ) != 200
    ) {
        goto cleanup;
    }

    size_t used = 0;

    while (used < output_capacity - 1) {

        int n = esp_http_client_read(
            client,
            output + used,
            (int)(output_capacity - 1 - used)
        );

        if (n <= 0)
            break;

        used += (size_t)n;
    }

    output[used] = '\0';

    success = used > 0;

cleanup:

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    return success;
}

/* ============================================================
 * DEVICE MODE: ENROLLMENT + WEB VIEWER
 *
 * When website registration is active, or somebody is watching the
 * live preview, camera frames must keep flowing regardless of
 * LD2410C.
 *
 * New server:  GET /api/device/mode        -> "MODE:<enroll>:<view>\n"
 * Old server:  GET /api/device/enroll/mode -> "ACTIVE:0|1\n" (fallback)
 * ============================================================ */

static void poll_device_mode(void)
{
    static int64_t next_poll_us = 0;

    int64_t now = esp_timer_get_time();

    if (now < next_poll_us)
        return;

    next_poll_us = now + FACE_MODE_POLL_MS * 1000LL;

    char reply[32];
    int enroll = 0;
    int view = 0;

    if (
        device_http(
            "/api/device/mode",
            NULL,
            reply,
            sizeof(reply)
        ) &&
        sscanf(reply, "MODE:%d:%d", &enroll, &view) == 2
    ) {
        website_enrollment_active = enroll == 1;
        web_viewer_active = view == 1;
        return;
    }

    /* Server not updated yet (404) or unreachable. */
    web_viewer_active = false;

    if (
        device_http(
            "/api/device/enroll/mode",
            NULL,
            reply,
            sizeof(reply)
        )
    ) {
        website_enrollment_active =
            strcmp(reply, "ACTIVE:1\n") == 0;
    }
}

/* ============================================================
 * WEBSITE REGISTRATION REQUEST
 *
 * Website -> Server -> S3 -> MAIN.
 * MAIN verifies local employee ID.
 * ============================================================ */

static void poll_website_registration(void)
{
    static int64_t next_poll_us = 0;
    static int64_t last_sent_us = 0;
    static char last_token[9] = {0};

    int64_t now = esp_timer_get_time();

    if (now < next_poll_us)
        return;

    next_poll_us = now + 1500000LL;

    char reply[96];

    if (
        !device_http(
            "/api/device/enroll/pending",
            NULL,
            reply,
            sizeof(reply)
        )
    ) {
        return;
    }

    unsigned id = 0;
    char token[9] = {0};
    int end_pos = 0;

    if (
        sscanf(
            reply,
            "CHECK:%u:%8[0-9a-f]%n",
            &id,
            token,
            &end_pos
        ) != 2 ||
        strlen(token) != 8 ||
        (
            reply[end_pos] != '\n' &&
            reply[end_pos] != '\0'
        ) ||
        id == 0 ||
        id > 65535
    ) {
        return;
    }

    /* Avoid flooding MAIN with repeated checks. */

    if (
        strcmp(last_token, token) == 0 &&
        now - last_sent_us < 4000000LL
    ) {
        return;
    }

    char message[48];

    snprintf(
        message,
        sizeof(message),
        "CHECK_EMP:%u:%s",
        id,
        token
    );

    if (uart_send_status(message)) {

        memcpy(
            last_token,
            token,
            sizeof(last_token)
        );

        last_sent_us = now;

        ESP_LOGI(
            TAG,
            "Website checking employee ID=%u",
            id
        );
    }
}

/* ============================================================
 * SEND MAIN'S DECISION BACK TO SERVER
 * ============================================================ */

static void submit_employee_decision(void)
{
    static bool pending = false;
    static employee_decision_t decision;
    static int64_t retry_after_us = 0;

    if (
        esp_timer_get_time() < retry_after_us
    ) {
        return;
    }

    if (!pending) {

        pending = xQueueReceive(
            employee_decision_queue,
            &decision,
            0
        ) == pdTRUE;
    }

    if (!pending)
        return;

    char body[120];
    char reply[128];

    snprintf(
        body,
        sizeof(body),
        "{\"id\":\"%u\","
        "\"token\":\"%s\","
        "\"exists\":%s}",
        (unsigned)decision.id,
        decision.token,
        decision.exists ? "true" : "false"
    );

    if (
        device_http(
            "/api/device/enroll/decision",
            body,
            reply,
            sizeof(reply)
        )
    ) {

        ESP_LOGI(
            TAG,
            "MAIN verification delivered ID=%u",
            decision.id
        );

        pending = false;

    } else {

        retry_after_us =
            esp_timer_get_time() + 2000000LL;
    }
}

/* ============================================================
 * SYNCHRONIZE SERVER FACE ROSTER
 *
 * Server returns:
 * IDS:101,102,103\n
 *
 * S3 sends:
 * FACE_SYNC_BEGIN:generation:count
 * FACE_SYNC_ID:id
 * FACE_SYNC_END:generation:count
 *
 * MAIN commits only a complete roster.
 * ============================================================ */

static void synchronize_face_roster(void)
{
    static int64_t next_sync_us = 0;
    static uint32_t generation = 0;

    static char text[4096];
    static uint16_t ids[512];

    int64_t now = esp_timer_get_time();

    if (now < next_sync_us)
        return;

    next_sync_us = now + 7000000LL;

    if (
        !device_http(
            "/api/device/face/roster",
            NULL,
            text,
            sizeof(text)
        )
    ) {
        return;
    }

    size_t length = strlen(text);

    if (
        length < 5 ||
        strncmp(text, "IDS:", 4) != 0 ||
        text[length - 1] != '\n'
    ) {
        return;
    }

    text[length - 1] = '\0';

    unsigned count = 0;

    if (text[4] != '\0') {

        char *save = NULL;

        char *item = strtok_r(
            text + 4,
            ",",
            &save
        );

        while (item) {

            if (count >= 512)
                return;

            char *end = NULL;

            unsigned long id = strtoul(
                item,
                &end,
                10
            );

            if (
                end == item ||
                *end != '\0' ||
                id == 0 ||
                id > 65535 ||
                (
                    count > 0 &&
                    id <= ids[count - 1]
                )
            ) {
                return;
            }

            ids[count++] = (uint16_t)id;

            item = strtok_r(
                NULL,
                ",",
                &save
            );
        }
    }

    uint32_t current_gen = ++generation;

    char message[64];

    snprintf(
        message,
        sizeof(message),
        "FACE_SYNC_BEGIN:%" PRIu32 ":%u",
        current_gen,
        count
    );

    if (!uart_send_status(message))
        return;

    for (unsigned i = 0; i < count; ++i) {

        snprintf(
            message,
            sizeof(message),
            "FACE_SYNC_ID:%u",
            (unsigned)ids[i]
        );

        if (!uart_send_status(message))
            return;
    }

    snprintf(
        message,
        sizeof(message),
        "FACE_SYNC_END:%" PRIu32 ":%u",
        current_gen,
        count
    );

    if (!uart_send_status(message))
        return;

    ESP_LOGI(
        TAG,
        "FACE roster synchronized: %u IDs",
        count
    );
}

/* ============================================================
 * DELETE FACE ON PYTHON SERVER
 * ============================================================ */

static void process_control_command(
    control_command_t command)
{
    if (
        command.type != CONTROL_DELETE_FACE
    ) {
        return;
    }

    char body[48];

    snprintf(
        body,
        sizeof(body),
        "{\"id\":\"%u\"}",
        (unsigned)command.id
    );

    char reply[96];

    if (
        device_http(
            "/api/device/face/delete",
            body,
            reply,
            sizeof(reply)
        ) &&
        strncmp(
            reply,
            "DELETED:",
            8
        ) == 0
    ) {

        char message[48];

        snprintf(
            message,
            sizeof(message),
            "FACE_DELETED:%u",
            (unsigned)command.id
        );

        uart_send_status(message);

        ESP_LOGI(
            TAG,
            "Face deleted on server ID=%u",
            command.id
        );

    } else {

        ESP_LOGW(
            TAG,
            "Face delete pending ID=%u",
            command.id
        );
    }
}

/* ============================================================
 * WIFI CALLBACK
 * ============================================================ */

static void wifi_event_handler(
    void *arg,
    esp_event_base_t base,
    int32_t event,
    void *data)
{
    (void)arg;

    if (
        base == WIFI_EVENT &&
        event == WIFI_EVENT_STA_DISCONNECTED
    ) {

        ESP_LOGW(
            TAG,
            "Wi-Fi disconnected"
        );

        esp_wifi_connect();

    } else if (
        base == IP_EVENT &&
        event == IP_EVENT_STA_GOT_IP
    ) {

        ip_event_got_ip_t *ip =
            (ip_event_got_ip_t *)data;

        ESP_LOGI(
            TAG,
            "Camera IP: " IPSTR,
            IP2STR(&ip->ip_info.ip)
        );
    }
}

/* ============================================================
 * WIFI INITIALIZATION
 * ============================================================ */

static void wifi_init_sta(void)
{
    ESP_ERROR_CHECK(esp_netif_init());

    ESP_ERROR_CHECK(
        esp_event_loop_create_default()
    );

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_config =
        WIFI_INIT_CONFIG_DEFAULT();

    ESP_ERROR_CHECK(
        esp_wifi_init(&init_config)
    );

    ESP_ERROR_CHECK(
        esp_event_handler_register(
            WIFI_EVENT,
            WIFI_EVENT_STA_DISCONNECTED,
            wifi_event_handler,
            NULL
        )
    );

    ESP_ERROR_CHECK(
        esp_event_handler_register(
            IP_EVENT,
            IP_EVENT_STA_GOT_IP,
            wifi_event_handler,
            NULL
        )
    );

    wifi_config_t config = {0};

    snprintf(
        (char *)config.sta.ssid,
        sizeof(config.sta.ssid),
        "%s",
        FACE_WIFI_SSID
    );

    snprintf(
        (char *)config.sta.password,
        sizeof(config.sta.password),
        "%s",
        FACE_WIFI_PASSWORD
    );

    config.sta.threshold.authmode =
        WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(
        esp_wifi_set_mode(WIFI_MODE_STA)
    );

    ESP_ERROR_CHECK(
        esp_wifi_set_config(
            WIFI_IF_STA,
            &config
        )
    );

    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_ERROR_CHECK(
        esp_wifi_set_ps(WIFI_PS_NONE)
    );

    esp_wifi_connect();
}

/* ============================================================
 * OV3660 CAMERA INITIALIZATION
 * ============================================================ */

static esp_err_t camera_init(void)
{
    bool psram =
        heap_caps_get_total_size(
            MALLOC_CAP_SPIRAM
        ) > 0;

    ESP_LOGI(
        TAG,
        "PSRAM bytes=%u",
        (unsigned)heap_caps_get_total_size(
            MALLOC_CAP_SPIRAM
        )
    );

    camera_config_t config = {
        .pin_pwdn = CAM_PIN_PWDN,
        .pin_reset = CAM_PIN_RESET,

        .pin_xclk = CAM_PIN_XCLK,

        .pin_sccb_sda = CAM_PIN_SIOD,
        .pin_sccb_scl = CAM_PIN_SIOC,

        .pin_d0 = CAM_PIN_D0,
        .pin_d1 = CAM_PIN_D1,
        .pin_d2 = CAM_PIN_D2,
        .pin_d3 = CAM_PIN_D3,
        .pin_d4 = CAM_PIN_D4,
        .pin_d5 = CAM_PIN_D5,
        .pin_d6 = CAM_PIN_D6,
        .pin_d7 = CAM_PIN_D7,

        .pin_vsync = CAM_PIN_VSYNC,
        .pin_href = CAM_PIN_HREF,
        .pin_pclk = CAM_PIN_PCLK,

        .xclk_freq_hz = FACE_CAM_XCLK_HZ,

        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,

        .pixel_format = PIXFORMAT_JPEG,

        .frame_size =
            psram ? FRAMESIZE_VGA : FRAMESIZE_QVGA,

        .jpeg_quality =
            psram ? 10 : 13,

        .fb_count =
            psram ? 2 : 1,

        .fb_location =
            psram ?
            CAMERA_FB_IN_PSRAM :
            CAMERA_FB_IN_DRAM,

        .grab_mode =
            psram ?
            CAMERA_GRAB_LATEST :
            CAMERA_GRAB_WHEN_EMPTY
    };

    esp_err_t result =
        esp_camera_init(&config);

    if (result != ESP_OK)
        return result;

    sensor_t *sensor =
        esp_camera_sensor_get();

    if (sensor) {

        sensor->set_vflip(
            sensor,
            FACE_CAM_VERTICAL_FLIP
        );

        sensor->set_hmirror(
            sensor,
            FACE_CAM_HORIZONTAL_MIRROR
        );

        sensor->set_brightness(
            sensor,
            1
        );

        sensor->set_saturation(
            sensor,
            -1
        );
    }

    return ESP_OK;
}

/* ============================================================
 * UART INITIALIZATION
 * ============================================================ */

static void uart_init(void)
{
    uart_config_t config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT
    };

    ESP_ERROR_CHECK(
        uart_param_config(
            FACE_UART,
            &config
        )
    );

    /* S3 TX43 -> MAIN RX32
     * S3 RX44 <- MAIN TX33
     */

    ESP_ERROR_CHECK(
        uart_set_pin(
            FACE_UART,
            GPIO_NUM_43,
            GPIO_NUM_44,
            UART_PIN_NO_CHANGE,
            UART_PIN_NO_CHANGE
        )
    );

    ESP_ERROR_CHECK(
        uart_driver_install(
            FACE_UART,
            4096,
            4096,
            0,
            NULL,
            0
        )
    );
}

/* ============================================================
 * SMOOTH CAMERA PIPELINE
 *
 * Before: one loop did capture -> new TCP -> AI -> (on match) 1.6 s UART
 *         -> website/roster polling -> vTaskDelay(330). ~1.6 fps.
 *
 * Now three tasks, so nothing slow ever sits in the camera path:
 *
 *   stream_task      (core 1, prio 5)
 *       camera -> ONE keep-alive HTTP connection -> FCR1 reply.
 *       Never touches UART directly, never polls the website.
 *
 *   uart_worker_task (prio 4)
 *       Every S3 -> MAIN event produced by the stream (FACE result,
 *       FACE_UNKNOWN). 18 434 bytes @115200 = ~1.6 s no longer freezes
 *       the video.
 *
 *   control_task     (prio 3)
 *       Website mode / employee check / decision / roster / delete.
 *       These use 5 s HTTP timeouts and may block only themselves.
 *
 * All S3 -> MAIN events are serialized by uart_event_lock inside
 * uart_send_event_impl(), so the UTST seq/ACK protocol is unchanged
 * and ESP32 MAIN needs NO reflash.
 * ============================================================ */

/* ------------------------------------------------------------
 * UART job queue (stream -> uart_worker_task)
 * ------------------------------------------------------------ */

typedef enum {
    UART_JOB_STATUS = 1,
    UART_JOB_FACE = 2
} uart_job_kind_t;

typedef struct {
    uart_job_kind_t kind;
    char text[24];      /* STATUS text, or FACE employee ID (decimal) */
    uint8_t *thumb;     /* FACE: 96x96 RGB565 from the server (heap)   */
    uint8_t *jpeg;      /* FACE: original JPEG for ATT evidence or NULL */
    size_t jpeg_len;
} uart_job_t;

#define UART_JOB_QUEUE_LEN 4

static QueueHandle_t uart_job_queue;

static void uart_job_free(uart_job_t *job)
{
    free(job->thumb);
    free(job->jpeg);
    job->thumb = NULL;
    job->jpeg = NULL;
}

/* Non-blocking: the camera loop must never wait for UART. */
static bool uart_post_status(const char *text)
{
    uart_job_t job = { .kind = UART_JOB_STATUS };
    size_t n = text ? strlen(text) : 0;

    if (!uart_job_queue || n == 0 || n >= sizeof(job.text))
        return false;

    memcpy(job.text, text, n + 1);

    return xQueueSend(uart_job_queue, &job, 0) == pdTRUE;
}

static void uart_worker_task(void *arg)
{
    (void)arg;
    uart_job_t job;

    for (;;) {
        if (xQueueReceive(uart_job_queue, &job, portMAX_DELAY) != pdTRUE)
            continue;

        if (job.kind == UART_JOB_FACE) {
            /* The ATT cache must hold the EXACT JPEG that produced this
             * match; it was copied by stream_task before the camera
             * buffer was released. */
            camera_fb_t source = {
                .buf = job.jpeg,
                .len = job.jpeg_len,
                .format = PIXFORMAT_JPEG
            };

            uart_send_face(
                job.text,
                job.thumb,
                FL_MAX_IMAGE_BYTES,
                job.jpeg ? &source : NULL
            );
        } else {
            (void)uart_send_status(job.text);
        }

        uart_job_free(&job);
    }
}

/* ------------------------------------------------------------
 * Keep-alive HTTP client for /api/frame
 *
 * esp_http_client_perform() keeps the socket open when the server
 * answers HTTP/1.1 without "Connection: close" (verified in
 * ESP-IDF 5.2.7 esp_http_client.c). This removes one TCP handshake
 * per frame. The reply body is collected by the event handler.
 * ------------------------------------------------------------ */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
} frame_reply_t;

static frame_reply_t frame_reply;

static esp_err_t frame_http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || evt->data_len <= 0)
        return ESP_OK;

    frame_reply_t *r = (frame_reply_t *)evt->user_data;

    if (!r || !r->buf)
        return ESP_OK;

    size_t n = (size_t)evt->data_len;

    if (n > r->cap - r->len) {
        r->overflow = true;
        n = r->cap - r->len;
    }

    if (n) {
        memcpy(r->buf + r->len, evt->data, n);
        r->len += n;
    }

    return ESP_OK;
}

static esp_http_client_handle_t frame_client_create(void)
{
    esp_http_client_config_t config = {
        .url = FACE_SERVER_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = FACE_FRAME_HTTP_TIMEOUT_MS,
        .event_handler = frame_http_event,
        .user_data = &frame_reply,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = true,
        /* TCP keepalive probes: detect a silently dead laptop/AP. */
        .keep_alive_enable = true,
        .keep_alive_idle = 5,
        .keep_alive_interval = 2,
        .keep_alive_count = 3
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);

    if (!client)
        return NULL;

    if (esp_http_client_set_header(client, "Content-Type", "image/jpeg") != ESP_OK ||
        esp_http_client_set_header(client, "X-Device-Key", FACE_DEVICE_KEY) != ESP_OK) {
        esp_http_client_cleanup(client);
        return NULL;
    }

    return client;
}

/* Returns the HTTP status code, or -1 on transport failure. */
static int frame_post(
    esp_http_client_handle_t *client,
    const camera_fb_t *frame)
{
    for (int attempt = 0; attempt < 2; ++attempt) {

        if (!*client) {
            *client = frame_client_create();

            if (!*client)
                return -1;
        }

        frame_reply.len = 0;
        frame_reply.overflow = false;

        esp_http_client_set_post_field(
            *client,
            (const char *)frame->buf,
            (int)frame->len
        );

        int64_t started = esp_timer_get_time();

        esp_err_t err = esp_http_client_perform(*client);

        if (err == ESP_OK)
            return esp_http_client_get_status_code(*client);

        /* A reused socket that the server already closed fails almost
         * immediately: reconnect once. A real timeout is not retried,
         * so a dead server costs one timeout, not two. */
        bool quick_failure =
            esp_timer_get_time() - started < 500000LL;

        ESP_LOGW(
            TAG,
            "Frame HTTP failed: %s (attempt %d)",
            esp_err_to_name(err),
            attempt + 1
        );

        esp_http_client_cleanup(*client);
        *client = NULL;

        if (!quick_failure)
            break;
    }

    return -1;
}

/* ------------------------------------------------------------
 * FACE_UNKNOWN: time-based instead of frame-count based
 * ------------------------------------------------------------ */

static int64_t unknown_since_us = 0;
static int64_t last_unknown_report_us = 0;
static unsigned non_unknown_run = 0;

static void face_unknown_track(uint8_t status, int64_t now)
{
    if (status == SERVER_STATUS_UNKNOWN && !website_enrollment_active) {

        non_unknown_run = 0;

        if (!unknown_since_us)
            unknown_since_us = now;

        if (now - unknown_since_us >= FACE_UNKNOWN_HOLD_MS * 1000LL &&
            now - last_unknown_report_us > 5000000LL) {

            if (uart_post_status("FACE_UNKNOWN"))
                last_unknown_report_us = now;

            unknown_since_us = 0;
        }

        return;
    }

    /* A single IDLE frame (e.g. no face for one frame) does not break an
     * unknown episode; a MATCH or two non-unknown frames do. */
    if (status == SERVER_STATUS_MATCH || ++non_unknown_run >= 2) {
        unknown_since_us = 0;
        non_unknown_run = 0;
    }
}

/* ------------------------------------------------------------
 * Parse the FCR1 reply that the event handler collected.
 *
 * FCR1 | status u8 | id_len u16 | w u16 | h u16 | img_len u32
 *      | ID string | RGB565 thumbnail
 * ------------------------------------------------------------ */

static void handle_frame_reply(const camera_fb_t *frame)
{
    const uint8_t *b = frame_reply.buf;

    if (frame_reply.overflow ||
        frame_reply.len < SERVER_HEADER_LEN ||
        memcmp(b, SERVER_MAGIC, 4) != 0) {
        return;
    }

    uint8_t status = b[4];
    uint16_t id_length = load_u16(b + 5);
    uint16_t image_width = load_u16(b + 7);
    uint16_t image_height = load_u16(b + 9);
    uint32_t image_length = load_u32(b + 11);

    if ((size_t)SERVER_HEADER_LEN + id_length + image_length !=
        frame_reply.len) {
        return;
    }

    face_unknown_track(status, esp_timer_get_time());

    if (status != SERVER_STATUS_MATCH ||
        id_length == 0 ||
        id_length > MAX_EMPLOYEE_ID_TEXT ||
        image_width != FACE_THUMB_W ||
        image_height != FACE_THUMB_H ||
        image_length != FACE_THUMB_BYTES) {
        return;
    }

    uart_job_t job = { .kind = UART_JOB_FACE };

    for (unsigned i = 0; i < id_length; ++i) {
        char c = (char)b[SERVER_HEADER_LEN + i];

        if (c < '0' || c > '9')
            return;

        job.text[i] = c;
    }

    job.text[id_length] = '\0';

    job.thumb = heap_caps_malloc(
        FL_MAX_IMAGE_BYTES,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );

    if (!job.thumb)
        job.thumb = malloc(FL_MAX_IMAGE_BYTES);

    if (!job.thumb) {
        ESP_LOGE(TAG, "FACE match id=%s dropped: no memory", job.text);
        return;
    }

    memcpy(
        job.thumb,
        b + SERVER_HEADER_LEN + id_length,
        FL_MAX_IMAGE_BYTES
    );

    /* Optional evidence: copy of the exact JPEG that matched. */
    job.jpeg = att_enabled ? att_copy_jpeg(frame) : NULL;
    job.jpeg_len = job.jpeg ? frame->len : 0;

    if (xQueueSend(uart_job_queue, &job, 0) != pdTRUE) {
        ESP_LOGE(TAG, "FACE match id=%s dropped: UART queue full", job.text);
        uart_job_free(&job);
        return;
    }

    ESP_LOGI(TAG, "FACE match id=%s queued for MAIN", job.text);
}

/* ------------------------------------------------------------
 * stream_task: the only code path between sensor and AI server
 * ------------------------------------------------------------ */

static void stream_task(void *arg)
{
    (void)arg;

    esp_http_client_handle_t client = NULL;

    int64_t last_idle_scan_us = 0;
    int64_t stats_started_us = esp_timer_get_time();

    uint32_t frames = 0;
    uint32_t failures = 0;
    int64_t cam_us_total = 0;
    int64_t http_us_total = 0;

    for (;;) {

        int64_t t0 = esp_timer_get_time();

        bool live =
            person_present ||
            website_enrollment_active ||
            web_viewer_active;

        bool idle_scan =
            !live &&
            t0 - last_idle_scan_us >=
                FACE_IDLE_SCAN_PERIOD_MS * 1000LL;

        bool server_ok = true;

        if (live || idle_scan) {

            if (idle_scan)
                last_idle_scan_us = t0;

            att_frame_t captured;
            camera_fb_t *frame = att_normal_capture(&captured);

            int64_t t1 = esp_timer_get_time();

            if (frame) {

                int status = frame_post(&client, frame);

                int64_t t2 = esp_timer_get_time();

                if (status == 200) {
                    handle_frame_reply(frame);
                    frames++;
                    cam_us_total += t1 - t0;
                    http_us_total += t2 - t1;
                } else {
                    failures++;
                    server_ok = false;
                }

                att_normal_release(&captured, frame);

            } else {
                failures++;
                ESP_LOGW(TAG, "Camera frame unavailable");
            }
        }

        int64_t now = esp_timer_get_time();

        /* One line every 5 s: the numbers to tune FACE_* settings. */
        if (now - stats_started_us >= 5000000LL) {

            if (frames || failures) {
                int64_t window = now - stats_started_us;

                ESP_LOGI(
                    TAG,
                    "STREAM fps=%lld.%lld cam=%lldms http+ai=%lldms fail=%u live=%d viewer=%d",
                    (long long)(frames * 10000000LL / window / 10),
                    (long long)(frames * 10000000LL / window % 10),
                    (long long)(frames ? cam_us_total / frames / 1000 : 0),
                    (long long)(frames ? http_us_total / frames / 1000 : 0),
                    (unsigned)failures,
                    (int)live,
                    (int)web_viewer_active
                );
            }

            stats_started_us = now;
            frames = 0;
            failures = 0;
            cam_us_total = 0;
            http_us_total = 0;
        }

        /* Pace to the target period, measured from the START of this
         * frame, instead of the old fixed 330 ms sleep AFTER the work. */
        int64_t elapsed_ms = (now - t0) / 1000;
        int64_t wait_ms;

        if (!server_ok)
            wait_ms = FACE_STREAM_RETRY_MS;
        else if (live)
            wait_ms = FACE_STREAM_PERIOD_MS - elapsed_ms;
        else
            wait_ms = 50; /* only re-check presence / viewer flags */

        if (wait_ms < FACE_STREAM_MIN_GAP_MS)
            wait_ms = FACE_STREAM_MIN_GAP_MS;

        vTaskDelay(pdMS_TO_TICKS(wait_ms) ? pdMS_TO_TICKS(wait_ms) : 1);
    }
}

/* ------------------------------------------------------------
 * control_task: everything slow that used to share the camera loop
 * ------------------------------------------------------------ */

static void control_task(void *arg)
{
    (void)arg;

    /* Initial UART synchronization (was in app_main). */
    (void)uart_send_status("CAM_READY");
    att_announce_if_needed();

    for (;;) {

        att_expire_face_cache();
        att_announce_if_needed();

        control_command_t command;

        if (xQueueReceive(control_queue, &command, 0) == pdTRUE)
            process_control_command(command);

        /* Website registration and web viewer must not depend on radar. */
        poll_device_mode();

        /* Website -> S3 -> MAIN verification. */
        submit_employee_decision();
        poll_website_registration();

        /* Server face roster -> MAIN. */
        synchronize_face_roster();

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ============================================================
 * MAIN ENTRY POINT
 * ============================================================ */

void app_main(void)
{
    /* --------------------------------------------------------
     * NVS
     * -------------------------------------------------------- */

    esp_err_t err = nvs_flash_init();

    if (
        err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND
    ) {

        ESP_ERROR_CHECK(
            nvs_flash_erase()
        );

        err = nvs_flash_init();
    }

    ESP_ERROR_CHECK(err);

    /* --------------------------------------------------------
     * UART hardware
     * -------------------------------------------------------- */

    uart_init();

    /* --------------------------------------------------------
     * Queue and memory
     * -------------------------------------------------------- */

    uart_tx_mutex = xSemaphoreCreateMutex();
    uart_event_lock = xSemaphoreCreateMutex();

    uart_reply_queue = xQueueCreate(
        16,
        sizeof(uart_reply_t)
    );

    employee_decision_queue = xQueueCreate(
        8,
        sizeof(employee_decision_t)
    );

    control_queue = xQueueCreate(
        8,
        sizeof(control_command_t)
    );

    uart_job_queue = xQueueCreate(
        UART_JOB_QUEUE_LEN,
        sizeof(uart_job_t)
    );

    face_uart_payload = heap_caps_malloc(
        FL_MAX_PAYLOAD,
        MALLOC_CAP_8BIT
    );

    server_response_buffer = heap_caps_malloc(
        SERVER_RESPONSE_MAX,
        MALLOC_CAP_8BIT
    );

    if (
        !uart_tx_mutex ||
        !uart_event_lock ||
        !uart_reply_queue ||
        !employee_decision_queue ||
        !control_queue ||
        !uart_job_queue ||
        !face_uart_payload ||
        !server_response_buffer
    ) {

        ESP_LOGE(
            TAG,
            "Queue or memory allocation failed"
        );

        abort();
    }

    frame_reply.buf = server_response_buffer;
    frame_reply.cap = SERVER_RESPONSE_MAX;

    /* --------------------------------------------------------
     * UART receiver task
     * -------------------------------------------------------- */

    if (
        xTaskCreate(
            uart_receiver_task,
            "uart_receiver",
            4096,
            NULL,
            5,
            NULL
        ) != pdPASS
    ) {

        ESP_LOGE(
            TAG,
            "UART receiver task creation failed"
        );

        abort();
    }

    /* --------------------------------------------------------
     * Camera
     * -------------------------------------------------------- */

    ESP_ERROR_CHECK(
        camera_init()
    );

    /* --------------------------------------------------------
     * Wi-Fi
     * -------------------------------------------------------- */

    wifi_init_sta();

    att_init();

    ESP_LOGI(
        TAG,
        "Camera initialized"
    );

    ESP_LOGI(
        TAG,
        "AI server: %s, target period %d ms",
        FACE_SERVER_URL,
        FACE_STREAM_PERIOD_MS
    );

    /* --------------------------------------------------------
     * Pipeline tasks
     * -------------------------------------------------------- */

    if (
        xTaskCreate(
            uart_worker_task,
            "uart_worker",
            4096,
            NULL,
            4,
            NULL
        ) != pdPASS ||

        xTaskCreate(
            control_task,
            "control",
            8192,
            NULL,
            3,
            NULL
        ) != pdPASS ||

        /* Wi-Fi/LwIP run on core 0: keep the camera loop on core 1. */
        xTaskCreatePinnedToCore(
            stream_task,
            "stream",
            6144,
            NULL,
            5,
            NULL,
            1
        ) != pdPASS
    ) {

        ESP_LOGE(
            TAG,
            "Pipeline task creation failed"
        );

        abort();
    }

    /* app_main returns; the FreeRTOS tasks above keep running. */
}
