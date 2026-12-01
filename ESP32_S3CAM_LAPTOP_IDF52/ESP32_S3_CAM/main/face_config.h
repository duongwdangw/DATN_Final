#pragma once
/* IMPORTANT: fill in values before flash. Both devices/laptop need same Wi-Fi LAN.
 * Keep this file private when sharing project online. */



#define FACE_WIFI_SSID       "Lighthouse"
#define FACE_WIFI_PASSWORD   "261220044"

#define FACE_SERVER_BASE_URL "http://172.20.10.4:5000"
#define FACE_SERVER_URL      FACE_SERVER_BASE_URL "/api/frame"

#define FACE_DEVICE_KEY      "S3CameraDevice_2026_X7p9K2m8R4q6"



/* ESP32-S3-EYE camera pin map as in YOUR tested Arduino example. */
#define CAM_PIN_PWDN -1
#define CAM_PIN_RESET -1
#define CAM_PIN_XCLK 15
#define CAM_PIN_SIOD 4
#define CAM_PIN_SIOC 5
#define CAM_PIN_D0 11
#define CAM_PIN_D1 9
#define CAM_PIN_D2 8
#define CAM_PIN_D3 10
#define CAM_PIN_D4 12
#define CAM_PIN_D5 18
#define CAM_PIN_D6 17
#define CAM_PIN_D7 16
#define CAM_PIN_VSYNC 6
#define CAM_PIN_HREF 7
#define CAM_PIN_PCLK 13

/* NOTE: app_main.c uart_init() really uses GPIO43 (TX) / GPIO44 (RX).
 * The two defines below are NOT used by the firmware (kept for history).
 * S3 TX43 -> ESP32 MAIN GPIO32 (RX); S3 RX44 <- ESP32 MAIN GPIO33 (TX)
 * TX and RX are voltage-level 3.3V, common GND is mandatory. */
#define FACE_S3_TX_GPIO 2
#define FACE_S3_RX_GPIO 1
#define FACE_UART_BAUD 115200

/* ------------------------------------------------------------------
 * SMOOTH CAMERA PIPELINE (stream_task / control_task / uart_worker)
 *
 * Recognition quality is NOT traded for speed: the stream keeps the
 * original VGA / JPEG quality 10 frames. Smoothness comes from removing
 * blocking work from the camera loop, not from smaller images.
 * Enrollment is still limited by the server to ~1 saved photo/s.
 * ------------------------------------------------------------------ */

/* Target period while someone is present, enrolling, or watching the web
 * preview. 100 ms = 10 fps. The real rate is min(target, network + AI). */
#define FACE_STREAM_PERIOD_MS 100

/* Minimum yield between frames so lower-priority tasks always run. */
#define FACE_STREAM_MIN_GAP_MS 10

/* Nobody present (LD2410C = 0), no enrollment and no web viewer:
 * keep the original safety scan of one frame every 1.5 s. */
#define FACE_IDLE_SCAN_PERIOD_MS 1500

/* Back-off after the AI server failed, so a dead laptop is not hammered. */
#define FACE_STREAM_RETRY_MS 500

/* /api/frame timeout. AI needs ~40-65 ms; 3 s is generous on a LAN. */
#define FACE_FRAME_HTTP_TIMEOUT_MS 3000

/* How often control_task asks the server for ENROLL / VIEW mode. */
#define FACE_MODE_POLL_MS 1000

/* FACE_UNKNOWN (red screen on MAIN) only after an unknown face has been
 * seen continuously for this long. Time-based instead of "3 frames",
 * so a higher frame rate does not make the red screen trigger faster
 * for an enrolled employee who is briefly turning the head. */
#define FACE_UNKNOWN_HOLD_MS 1500

/* OV3660 master clock. 10 MHz is the original, verified value.
 * If the STREAM log shows cam >= 80 ms or the preview is blurry when
 * moving, try 20000000; revert to 10000000 if JPEG errors / stripes. */
#define FACE_CAM_XCLK_HZ 10000000

#define FACE_CAM_VERTICAL_FLIP 1
#define FACE_CAM_HORIZONTAL_MIRROR 0
#define FACE_THUMB_W 96
#define FACE_THUMB_H 96
#define FACE_THUMB_BYTES (FACE_THUMB_W * FACE_THUMB_H * 2)
