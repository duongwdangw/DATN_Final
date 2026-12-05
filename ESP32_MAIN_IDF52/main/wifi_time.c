#include "wifi_time.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sntp.h"

#include "lwip/sockets.h"
#include "lwip/netdb.h"

#define WIFI_SSID       "Lighthouse"
#define WIFI_PASSWORD   "261220044"

// #define WIFI_SSID       "Hai Dang"
// #define WIFI_PASSWORD   "22226666"

/* vn.pool.ntp.org first: closest servers, lowest RTT from Vietnam. */
#define NTP_SERVER_1    "vn.pool.ntp.org"
#define NTP_SERVER_2    "time.google.com"
#define NTP_SERVER_3    "pool.ntp.org"

/* How long app_main is allowed to block in wifi_time_init() waiting for the
 * clock. If it is not ready by then, boot continues and the background task
 * keeps trying; the LCD switches from "--:--:--" to the real time on its own
 * as soon as the clock is set. */
#define BOOT_TIME_WAIT_MS        15000

/* Fast NTP probe: one UDP request per server with a short timeout, instead of
 * lwIP SNTP's 0-5 s random start delay + 15 s retry timeout. */
#define FAST_NTP_RECV_TIMEOUT_MS 1500
#define FAST_NTP_ROUND_PAUSE_MS  1000

/* Wi-Fi reconnect back-off: 500 ms, 1 s, 2 s, then 3 s forever. Never gives
 * up, so the device recovers by itself when the router comes back. */
#define WIFI_RETRY_MIN_MS        500
#define WIFI_RETRY_MAX_MS        3000

#define WIFI_CONNECTED_BIT BIT0
#define TIME_SYNCED_BIT    BIT1

#define VALID_EPOCH_MIN    1700000000

static const char *TAG = "WIFI_TIME";

static const char *const s_ntp_servers[] = {
    NTP_SERVER_1,
    NTP_SERVER_2,
    NTP_SERVER_3,
};

static EventGroupHandle_t s_wifi_event_group;
static esp_timer_handle_t s_reconnect_timer;
static int s_wifi_retry_num = 0;

static bool clock_is_valid(void)
{
    return time(NULL) >= VALID_EPOCH_MIN;
}

static void log_local_time(const char *source)
{
    time_t now = time(NULL);
    struct tm vn;

    localtime_r(&now, &vn);

    ESP_LOGI(TAG,
             "%s: local time %02d:%02d:%02d %02d/%02d/%04d",
             source,
             vn.tm_hour, vn.tm_min, vn.tm_sec,
             vn.tm_mday, vn.tm_mon + 1, vn.tm_year + 1900);
}

static void time_sync_notification_cb(struct timeval *tv)
{
    (void)tv;

    xEventGroupSetBits(s_wifi_event_group, TIME_SYNCED_BIT);

    log_local_time("SNTP");
}

/* ------------------------------------------------------------------------
 * Wi-Fi
 * ------------------------------------------------------------------------ */

static void reconnect_timer_cb(void *arg)
{
    (void)arg;

    esp_err_t err = esp_wifi_connect();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    }
}

static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT &&
        event_id == WIFI_EVENT_STA_START) {

        esp_wifi_connect();

    } else if (event_base == WIFI_EVENT &&
               event_id == WIFI_EVENT_STA_DISCONNECTED) {

        wifi_event_sta_disconnected_t *disc =
            (wifi_event_sta_disconnected_t *)event_data;

        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        int delay_ms = WIFI_RETRY_MIN_MS << (s_wifi_retry_num < 3 ? s_wifi_retry_num : 3);

        if (delay_ms > WIFI_RETRY_MAX_MS) {
            delay_ms = WIFI_RETRY_MAX_MS;
        }

        s_wifi_retry_num++;

        ESP_LOGW(TAG,
                 "Wi-Fi disconnected (reason %d), retry #%d in %d ms",
                 disc ? disc->reason : -1,
                 s_wifi_retry_num,
                 delay_ms);

        esp_timer_stop(s_reconnect_timer);
        esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);

    } else if (event_base == IP_EVENT &&
               event_id == IP_EVENT_STA_GOT_IP) {

        ip_event_got_ip_t *event =
            (ip_event_got_ip_t *)event_data;

        ESP_LOGI(TAG,
                 "Wi-Fi OK, IP: " IPSTR,
                 IP2STR(&event->ip_info.ip));

        s_wifi_retry_num = 0;

        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static bool wifi_start(void)
{
    esp_err_t err;

    err = esp_netif_init();

    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_event_loop_create_default();

    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s",
                 esp_err_to_name(err));
        return false;
    }

    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();

    if (!sta_netif) {
        ESP_LOGE(TAG, "Failed to create STA netif");
        return false;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };

    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(
            WIFI_EVENT, ESP_EVENT_ANY_ID,
            &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP,
            &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {0};

    strncpy((char *)wifi_config.sta.ssid, WIFI_SSID,
            sizeof(wifi_config.sta.ssid) - 1);

    strncpy((char *)wifi_config.sta.password, WIFI_PASSWORD,
            sizeof(wifi_config.sta.password) - 1);

    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;

    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    ESP_ERROR_CHECK(esp_wifi_start());

    /* Default STA power-save (MIN_MODEM) only wakes the radio on DTIM
     * beacons, which delays/drops DNS and NTP replies. The board is mains
     * powered, so keep the radio fully awake. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "Connecting to Wi-Fi: %s", WIFI_SSID);

    return true;
}

/* ------------------------------------------------------------------------
 * Time
 * ------------------------------------------------------------------------ */

#define NTP_PACKET_SIZE       48
#define NTP_UNIX_OFFSET       2208988800UL   /* 1900-01-01 -> 1970-01-01 */

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

/* One plain SNTP request to one server with a short timeout. On success the
 * system clock is set and true is returned. */
static bool fast_ntp_query(const char *server)
{
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_DGRAM,
    };
    struct addrinfo *res = NULL;

    int gai = getaddrinfo(server, "123", &hints, &res);

    if (gai != 0 || !res) {
        ESP_LOGW(TAG, "NTP: DNS lookup for %s failed (%d)", server, gai);
        return false;
    }

    int sock = socket(res->ai_family, res->ai_socktype, 0);

    if (sock < 0) {
        freeaddrinfo(res);
        return false;
    }

    struct timeval tv_to = {
        .tv_sec = FAST_NTP_RECV_TIMEOUT_MS / 1000,
        .tv_usec = (FAST_NTP_RECV_TIMEOUT_MS % 1000) * 1000,
    };

    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv_to, sizeof(tv_to));

    uint8_t pkt[NTP_PACKET_SIZE] = {0};

    pkt[0] = 0x1B;   /* LI = 0, VN = 3, Mode = 3 (client) */

    bool ok = false;
    int64_t t_send_us = esp_timer_get_time();

    if (sendto(sock, pkt, sizeof(pkt), 0, res->ai_addr, res->ai_addrlen) ==
        (int)sizeof(pkt)) {

        int n = recv(sock, pkt, sizeof(pkt), 0);
        int64_t rtt_us = esp_timer_get_time() - t_send_us;

        uint8_t mode = pkt[0] & 0x07;
        uint8_t stratum = pkt[1];

        if (n >= NTP_PACKET_SIZE && mode == 4 && stratum != 0 && stratum < 16) {

            uint32_t secs = be32(&pkt[40]);
            uint32_t frac = be32(&pkt[44]);

            if (secs > NTP_UNIX_OFFSET) {

                /* Transmit timestamp + half the round trip. */
                int64_t unix_us =
                    ((int64_t)(secs - NTP_UNIX_OFFSET) * 1000000LL) +
                    (int64_t)(((uint64_t)frac * 1000000ULL) >> 32) +
                    rtt_us / 2;

                struct timeval now = {
                    .tv_sec = (time_t)(unix_us / 1000000LL),
                    .tv_usec = (suseconds_t)(unix_us % 1000000LL),
                };

                if (now.tv_sec >= VALID_EPOCH_MIN) {
                    settimeofday(&now, NULL);
                    ok = true;
                    ESP_LOGI(TAG, "NTP: %s answered in %lld ms",
                             server, (long long)(rtt_us / 1000));
                }
            }
        } else {
            ESP_LOGW(TAG, "NTP: no valid reply from %s", server);
        }
    }

    close(sock);
    freeaddrinfo(res);

    return ok;
}

static void sntp_background_start(void)
{
    /* lwIP SNTP keeps the clock corrected afterwards (every
     * CONFIG_LWIP_SNTP_UPDATE_DELAY, 1 h by default). Only as many servers
     * as CONFIG_LWIP_SNTP_MAX_SERVERS are used. */
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);

    for (int i = 0;
         i < (int)(sizeof(s_ntp_servers) / sizeof(s_ntp_servers[0])) &&
         i < CONFIG_LWIP_SNTP_MAX_SERVERS;
         i++) {
        esp_sntp_setservername(i, s_ntp_servers[i]);
    }

    esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb);

    esp_sntp_init();
}

/* Waits for Wi-Fi, gets the time quickly with direct NTP queries, then hands
 * over to lwIP SNTP for periodic re-sync and exits. */
static void time_sync_task(void *arg)
{
    (void)arg;

    const int n_servers = (int)(sizeof(s_ntp_servers) / sizeof(s_ntp_servers[0]));
    int round = 0;

    while (!clock_is_valid()) {

        xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT,
                            pdFALSE, pdTRUE, portMAX_DELAY);

        bool synced = false;

        for (int i = 0; i < n_servers && !synced; i++) {
            synced = fast_ntp_query(s_ntp_servers[(round + i) % n_servers]);
        }

        if (synced) {
            break;
        }

        round++;
        vTaskDelay(pdMS_TO_TICKS(FAST_NTP_ROUND_PAUSE_MS));
    }

    xEventGroupSetBits(s_wifi_event_group, TIME_SYNCED_BIT);
    log_local_time("NTP");

    sntp_background_start();

    vTaskDelete(NULL);
}

bool wifi_time_init(void)
{
    ESP_LOGI(TAG, "Initializing Wi-Fi + NTP...");

    /* Vietnam = UTC+7, no DST. */
    setenv("TZ", "ICT-7", 1);
    tzset();

    s_wifi_event_group = xEventGroupCreate();

    if (!s_wifi_event_group) {
        ESP_LOGE(TAG, "Failed to create Wi-Fi event group");
        return false;
    }

    if (!wifi_start()) {
        return false;
    }

    if (xTaskCreate(time_sync_task, "time_sync", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create time sync task");
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group, TIME_SYNCED_BIT,
        pdFALSE, pdTRUE, pdMS_TO_TICKS(BOOT_TIME_WAIT_MS));

    if (!(bits & TIME_SYNCED_BIT)) {
        ESP_LOGW(TAG,
                 "Time not ready after %d ms; continuing boot, "
                 "sync keeps running in background",
                 BOOT_TIME_WAIT_MS);
        return false;
    }

    return true;
}

bool wifi_time_get_display(char *day_out, size_t day_out_sz,
                           char *time_out, size_t time_out_sz,
                           char *date_out, size_t date_out_sz)
{
    if (!day_out || day_out_sz == 0 ||
        !time_out || time_out_sz == 0 ||
        !date_out || date_out_sz == 0) {

        return false;
    }

    time_t now = time(NULL);

    if (now < 1700000000) {

        snprintf(day_out, day_out_sz, "---------");
        snprintf(time_out, time_out_sz, "--:--:--");
        snprintf(date_out, date_out_sz, "--/--/----");

        return false;
    }

    struct tm vn;

    localtime_r(
        &now,
        &vn
    );

    /* %A gives the English weekday name in the default "C" locale
     * (e.g. "Thursday"); upper-case it to match the font, which only
     * has glyphs for A-Z, 0-9, ':' and '/'. */
    strftime(
        day_out,
        day_out_sz,
        "%A",
        &vn
    );
    for (char *p = day_out; *p; ++p) {
        *p = (char)toupper((unsigned char)*p);
    }

    snprintf(
        time_out,
        time_out_sz,
        "%02d : %02d : %02d",
        vn.tm_hour,
        vn.tm_min,
        vn.tm_sec
    );

    strftime(
        date_out,
        date_out_sz,
        "%d/%m/%Y",
        &vn
    );

    return true;
}