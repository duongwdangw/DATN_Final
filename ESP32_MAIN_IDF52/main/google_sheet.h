#ifndef GOOGLE_SHEET_H
#define GOOGLE_SHEET_H

#include <stdbool.h>

/* Feature marker used by main.c to enable EventID-aware attendance. */
#define GOOGLE_SHEET_EVENT_ID_API 1
#define GSHEET_EVENT_ID_LEN 32

/* Call once in app_main() before starting attendance tasks.
 * Creates a queue and a dedicated HTTPS task; performs no network I/O.
 * Returns false if initialization fails. */
bool google_sheet_init(void);

/* Legacy API: queues a record without an EventID.
 * No network I/O, no waiting, copies all arguments into the queue. */
bool google_sheet_log_attendance(const char *id, const char *method,
                                 const char *device);

/* New API used by grant_impl() in main.c.
 * event_id must be exactly 32 lowercase hexadecimal characters (128 bits).
 * The SAME event ID is used by S3-CAM and Google Sheets.
 * Returns true only when queued, NOT when Google confirms the write.
 * Returns false on invalid parameters, no queue or full queue.
 * Never blocks the caller; caller retains local authentication result. */
bool google_sheet_log_attendance_event(const char *id, const char *method,
                                       const char *device,
                                       const char *event_id);

#endif /* GOOGLE_SHEET_H */
