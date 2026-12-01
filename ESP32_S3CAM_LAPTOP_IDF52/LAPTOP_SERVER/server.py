
# """ESP32 Face AI HTTP server: website enrollment authorized by ESP32 MAIN.

# Compatible with the original FaceEngine, gallery and FCR1 protocol.
# Uses Python 3.11; runs on the laptop LAN address bound in config.json.
# """
# from __future__ import annotations

# import json
# import re
# import secrets
# import threading
# import time
# from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
# from pathlib import Path
# from urllib.parse import urlsplit

# from face_engine import FaceEngine
# from protocol import response, STATUS_ERROR
# from attendance_store import AttendanceStore, PhotoConflict, MAX_JPEG_SIZE

# ROOT = Path(__file__).resolve().parent
# ID_RE = re.compile(r"[1-9][0-9]{0,4}")
# TOKEN_RE = re.compile(r"[0-9a-f]{8}")
# PENDING_TTL = 90.0


# def cfg_load():
#     cfg = json.loads((ROOT / "config.json").read_text(encoding="utf-8"))

#     for key in ("device_key", "admin_key"):
#         if len(str(cfg.get(key, ""))) < 12:
#             raise RuntimeError(
#                 f"config.json needs {key} (>=12 chars)"
#             )

#     if cfg["admin_key"] == cfg["device_key"]:
#         raise RuntimeError(
#             "admin_key and device_key must differ"
#         )

#     cfg.setdefault("bind", "0.0.0.0")
#     cfg.setdefault("port", 5000)

#     return cfg


# def employee_id(value):
#     s = str(value).strip()

#     if (
#         not s.isascii()
#         or not s.isdecimal()
#         or not 1 <= int(s) <= 65535
#     ):
#         raise ValueError(
#             "Employee ID must be 1..65535"
#         )

#     return str(int(s))


# class FaceHTTP(ThreadingHTTPServer):
#     daemon_threads = True
#     allow_reuse_address = True

#     def __init__(self, address, config, engine):
#         super().__init__(address, FaceRequest)

#         self.config = config
#         self.engine = engine
#         self.attendance = AttendanceStore(config, ROOT)
#         self.lock = threading.RLock()

#         self.pending = None
#         self.pending_error = ""
#         self.completed = None

#     def expired(self):
#         if (
#             self.pending
#             and time.monotonic() -
#                 self.pending["created"] > PENDING_TTL
#         ):
#             self.pending_error = (
#                 "ESP32 MAIN không xác minh ID kịp thời."
#             )

#             self.pending = None


# class FaceRequest(BaseHTTPRequestHandler):
#     server: FaceHTTP
#     server_version = "ESP32FaceAI/2"

#     def log_message(self, fmt, *args):
#         print(
#             "[WEB]",
#             self.address_string(),
#             fmt % args,
#             flush=True
#         )

#     def send_data(
#         self,
#         code,
#         data: bytes,
#         mime="application/json; charset=utf-8"
#     ):
#         self.send_response(code)

#         self.send_header(
#             "Content-Type",
#             mime
#         )

#         self.send_header(
#             "Content-Length",
#             str(len(data))
#         )

#         self.send_header(
#             "Cache-Control",
#             "no-store"
#         )

#         self.send_header(
#             "X-Content-Type-Options",
#             "nosniff"
#         )

#         self.send_header(
#             "X-Frame-Options",
#             "DENY"
#         )

#         self.end_headers()

#         try:
#             self.wfile.write(data)

#         except (
#             BrokenPipeError,
#             ConnectionResetError
#         ):
#             pass

#     def json(self, code, obj):
#         self.send_data(
#             code,
#             json.dumps(
#                 obj,
#                 ensure_ascii=False
#             ).encode("utf-8")
#         )

#     def text(self, code, msg):
#         self.send_data(
#             code,
#             msg.encode("ascii"),
#             "text/plain; charset=ascii"
#         )

#     def authenticated(self, role):
#         header = (
#             "X-Admin-Key"
#             if role == "admin"
#             else "X-Device-Key"
#         )

#         key = self.server.config[
#             "admin_key"
#             if role == "admin"
#             else "device_key"
#         ]

#         if not secrets.compare_digest(
#             self.headers.get(header, ""),
#             key
#         ):
#             self.json(
#                 403,
#                 {
#                     "error":
#                         "Invalid " + role + " credential"
#                 }
#             )

#             return False

#         return True

#     def request_body(self, limit):
#         try:
#             n = int(
#                 self.headers.get(
#                     "Content-Length",
#                     "0"
#                 )
#             )

#         except ValueError as exc:
#             raise ValueError(
#                 "Invalid Content-Length"
#             ) from exc

#         if not 0 < n <= limit:
#             raise ValueError(
#                 "Body missing or too large"
#             )

#         body = self.rfile.read(n)

#         if len(body) != n:
#             raise ValueError(
#                 "Incomplete request"
#             )

#         return body

#     def json_body(self, limit=2048):
#         return json.loads(
#             self.request_body(limit).decode("utf-8")
#         )

#     def attendance_get(self, path):
#         """Return True only for a new attendance route; never lock FaceEngine."""
#         prefix = "/api/attendance/photo/"
#         if path != "/api/attendance/today" and not path.startswith(prefix):
#             return False
#         if not self.authenticated("admin"):
#             return True
#         try:
#             if path == "/api/attendance/today":
#                 result = self.server.attendance.today()
#                 self.json(200 if result.get("ok") else 503, result)
#             else:
#                 jpeg = self.server.attendance.get_photo(path[len(prefix):])
#                 if jpeg is None:
#                     self.json(404, {"error": "PHOTO_NOT_FOUND"})
#                 else:
#                     self.send_data(200, jpeg, "image/jpeg")
#         except ValueError:
#             self.json(400, {"error": "INVALID_EVENT_ID"})
#         except Exception as exc:
#             print("[ATTENDANCE] Read failed:", type(exc).__name__, flush=True)
#             self.json(500, {"error": "ATTENDANCE_READ_FAILED"})
#         return True

#     def attendance_photo_upload(self):
#         if not self.authenticated("device"):
#             return
#         content_type = self.headers.get("Content-Type", "").split(";")[0].strip().lower()
#         if content_type != "image/jpeg":
#             self.json(415, {"ok": False, "error": "JPEG_REQUIRED"})
#             return
#         try:
#             self.connection.settimeout(3.0)
#             image = self.request_body(MAX_JPEG_SIZE)
#             result = self.server.attendance.save_photo(
#                 self.headers.get("X-Event-ID", ""),
#                 self.headers.get("X-Employee-ID", ""),
#                 self.headers.get("X-Attendance-Method", ""),
#                 image,
#             )
#             self.json(200, result)
#         except PhotoConflict:
#             self.json(409, {"ok": False, "error": "EVENT_ID_CONFLICT"})
#         except ValueError as exc:
#             self.json(400, {"ok": False, "error": str(exc)})
#         except TimeoutError:
#             self.json(408, {"ok": False, "error": "PHOTO_UPLOAD_TIMEOUT"})
#         except Exception as exc:
#             print("[ATTENDANCE] Save failed:", type(exc).__name__, flush=True)
#             self.json(500, {"ok": False, "error": "PHOTO_SAVE_FAILED"})

#     def do_GET(self):
#         path = urlsplit(self.path).path

#         if self.attendance_get(path):
#             return

#         # Logo Hoc vien Ky thuat Mat ma
#         if path == "/logo.png":
#             logo = ROOT / "templates" / "logo.png"

#             if not logo.is_file():
#                 self.json(404, {"error": "Logo not found"})
#             else:
#                 self.send_data(
#                     200,
#                     logo.read_bytes(),
#                     "image/png"
#                 )

#             return
#         # ----------------------------------------------------
#         # Website home page
#         # ----------------------------------------------------

#         if path == "/":
#             page = ROOT / "templates" / "index.html"

#             if not page.is_file():
#                 self.json(
#                     500,
#                     {
#                         "error":
#                             "Missing templates/index.html"
#                     }
#                 )

#             else:
#                 self.send_data(
#                     200,
#                     page.read_bytes(),
#                     "text/html; charset=utf-8"
#                 )

#             return

#         # ----------------------------------------------------
#         # Health check
#         # ----------------------------------------------------

#         if path == "/api/health":
#             self.json(
#                 200,
#                 {"ready": True}
#             )

#             return

#         # ----------------------------------------------------
#         # Website pending employee registration
#         #
#         # S3 polls this endpoint and asks MAIN whether the
#         # employee already has RFID and fingerprint data.
#         # ----------------------------------------------------

#         if path == "/api/device/enroll/pending":
#             if not self.authenticated("device"):
#                 return

#             with self.server.lock:
#                 self.server.expired()

#                 p = self.server.pending

#                 self.text(
#                     200,
#                     (
#                         f"CHECK:{p['id']}:{p['token']}\n"
#                         if p
#                         else "NONE\n"
#                     )
#                 )

#             return

#         # ----------------------------------------------------
#         # Enrollment capture mode
#         #
#         # While capturing 30 images, S3 must continue
#         # uploading camera frames even without radar presence.
#         # ----------------------------------------------------

#         if path == "/api/device/enroll/mode":
#             if not self.authenticated("device"):
#                 return

#             with self.server.engine.lock:
#                 active = bool(
#                     self.server.engine.enrollment
#                 )

#             self.text(
#                 200,
#                 (
#                     "ACTIVE:1\n"
#                     if active
#                     else "ACTIVE:0\n"
#                 )
#             )

#             return

#         # ----------------------------------------------------
#         # Enrolled face roster
#         #
#         # Example:
#         # IDS:101,102,103
#         #
#         # S3 transfers this to MAIN using UART STATUS frames.
#         # ----------------------------------------------------

#         if path == "/api/device/face/roster":
#             if not self.authenticated("device"):
#                 return

#             with self.server.engine.lock:
#                 ids = sorted({
#                     int(k)
#                     for k
#                     in self.server.engine.gallery.people
#                 })

#             if (
#                 len(ids) > 512
#                 or any(
#                     not 0 < i <= 65535
#                     for i in ids
#                 )
#             ):
#                 self.json(
#                     503,
#                     {
#                         "error":
#                             "Face roster exceeds bounds"
#                     }
#                 )

#                 return

#             roster = (
#                 "IDS:" +
#                 ",".join(map(str, ids)) +
#                 "\n"
#             )

#             if len(roster) >= 4096:
#                 self.json(
#                     503,
#                     {
#                         "error":
#                             "Face roster too large"
#                     }
#                 )

#                 return

#             self.text(200, roster)
#             return

#         # ----------------------------------------------------
#         # Admin-only APIs
#         # ----------------------------------------------------

#         if path not in (
#             "/api/preview",
#             "/api/status",
#             "/api/people"
#         ):
#             self.json(
#                 404,
#                 {"error": "Not found"}
#             )

#             return

#         if not self.authenticated("admin"):
#             return

#         engine = self.server.engine

#         with self.server.lock:
#             self.server.expired()

#             pending = self.server.pending

#             pending_status = (
#                 {
#                     "id": pending["id"],
#                     "state": "WAITING_MAIN"
#                 }
#                 if pending
#                 else None
#             )

#             pending_error = (
#                 self.server.pending_error
#             )

#         with engine.lock:

#             # Live camera preview

#             if path == "/api/preview":
#                 preview = engine.last_preview

#                 if preview:
#                     self.send_data(
#                         200,
#                         preview,
#                         "image/jpeg"
#                     )

#                 else:
#                     self.json(
#                         404,
#                         {
#                             "error":
#                                 "No camera frame"
#                         }
#                     )

#             # System status and registration progress

#             elif path == "/api/status":
#                 self.json(
#                     200,
#                     {
#                         "status":
#                             engine.last_status,

#                         "score":
#                             round(
#                                 float(engine.last_score),
#                                 3
#                             ),

#                         "face_count":
#                             int(engine.last_face_count),

#                         "enrollment":
#                             engine.enroll_status(),

#                         "pending":
#                             pending_status,

#                         "pending_error":
#                             pending_error,

#                         "people_count":
#                             len(
#                                 engine.gallery.people
#                             ),

#                         "camera_frame_received":
#                             bool(engine.last_preview)
#                     }
#                 )

#             # Registered employees

#             else:
#                 result = []

#                 for pid, name in (
#                     engine.gallery.people.items()
#                 ):
#                     result.append(
#                         {
#                             "id": str(pid),
#                             "name": name,
#                             "images": int(
#                                 sum(
#                                     engine.gallery.ids == pid
#                                 )
#                             )
#                         }
#                     )

#                 self.json(
#                     200,
#                     {"people": result}
#                 )

#     def do_POST(self):
#         path = urlsplit(self.path).path

#         try:

#             if path == "/api/device/attendance/photo":
#                 self.attendance_photo_upload()
#                 return

#             # ------------------------------------------------
#             # Camera JPEG upload
#             #
#             # S3 -> Python AI -> FCR1 binary response
#             # ------------------------------------------------

#             if path == "/api/frame":
#                 if not self.authenticated("device"):
#                     return

#                 content_type = (
#                     self.headers.get(
#                         "Content-Type",
#                         ""
#                     ).split(";")[0].strip()
#                 )

#                 if content_type != "image/jpeg":
#                     with self.server.engine.lock:
#                         self.server.engine.reset_verification()
#                     self.send_data(
#                         415,
#                         b"",
#                         "application/octet-stream"
#                     )

#                     return

#                 try:
#                     img = self.request_body(180000)
#                     out = (
#                         self.server.engine.process(
#                             img, stream=self.client_address[0],
#                             reset=self.headers.get('X-Face-Reset') == '1'
#                         )
#                     )

#                 except Exception as exc:
#                     with self.server.engine.lock:
#                         self.server.engine.reset_verification()
#                     print(
#                         "[AI] process failed:",
#                         type(exc).__name__,
#                         flush=True
#                     )

#                     out = response(
#                         STATUS_ERROR
#                     )

#                 self.send_data(
#                     200,
#                     out,
#                     "application/octet-stream"
#                 )

#                 return

#             # ------------------------------------------------
#             # S3 submits MAIN's employee verification result
#             # ------------------------------------------------

#             if path == "/api/device/enroll/decision":
#                 if not self.authenticated("device"):
#                     return

#                 p = self.json_body(512)

#                 eid = employee_id(
#                     p.get("id")
#                 )

#                 token = str(
#                     p.get("token", "")
#                 )

#                 exists = p.get("exists")

#                 if (
#                     type(exists) is not bool
#                     or not TOKEN_RE.fullmatch(token)
#                 ):
#                     raise ValueError(
#                         "Invalid decision"
#                     )

#                 with self.server.lock:
#                     self.server.expired()

#                     pending = self.server.pending

#                     if (
#                         not pending
#                         or pending["token"] != token
#                         or pending["id"] != eid
#                     ):
#                         self.json(
#                             200,
#                             {
#                                 "ok": False,
#                                 "state": "IGNORED"
#                             }
#                         )

#                         return

#                     self.server.pending = None

#                     if not exists:
#                         self.server.pending_error = (
#                             "ID chưa có đủ RFID và vân tay "
#                             "trên ESP32 MAIN."
#                         )

#                         self.json(
#                             200,
#                             {
#                                 "ok": False,
#                                 "state": "DENIED"
#                             }
#                         )

#                         return

#                     try:
#                         with self.server.engine.lock:

#                             if (
#                                 self.server.engine.enrollment
#                             ):
#                                 raise ValueError(
#                                     "Another enrollment is active"
#                                 )

#                             if any(
#                                 int(k) == int(eid)
#                                 for k
#                                 in self.server.engine.gallery.people
#                             ):
#                                 raise ValueError(
#                                     "This employee already has a face"
#                                 )

#                             self.server.engine.start_enroll(
#                                 eid,
#                                 pending["name"]
#                             )

#                     except ValueError as exc:
#                         self.server.pending_error = str(exc)

#                         self.json(
#                             409,
#                             {"error": str(exc)}
#                         )

#                         return

#                     self.server.pending_error = ""

#                 self.json(
#                     200,
#                     {
#                         "ok": True,
#                         "state": "CAPTURING"
#                     }
#                 )

#                 return

#             # ------------------------------------------------
#             # MAIN requests face deletion through S3
#             # ------------------------------------------------

#             if path == "/api/device/face/delete":
#                 if not self.authenticated("device"):
#                     return

#                 p = self.json_body(512)

#                 eid = employee_id(
#                     p.get("id")
#                 )

#                 with (
#                     self.server.lock,
#                     self.server.engine.lock
#                 ):
#                     if (
#                         self.server.engine.enrollment
#                         and
#                         self.server.engine.enrollment["id"]
#                         == eid
#                     ):
#                         self.server.engine.cancel_enroll()

#                     self.server.engine.gallery.delete(eid)

#                 self.text(
#                     200,
#                     f"DELETED:{eid}"
#                 )

#                 return

#             # ------------------------------------------------
#             # Admin-only commands
#             # ------------------------------------------------

#             if path not in (
#                 "/api/enroll/start",
#                 "/api/enroll/cancel",
#                 "/api/people/delete"
#             ):
#                 self.json(
#                     404,
#                     {"error": "Not found"}
#                 )

#                 return

#             if not self.authenticated("admin"):
#                 return

#             p = self.json_body(2048)

#             # ------------------------------------------------
#             # Begin face enrollment through website
#             #
#             # Important:
#             # This does NOT immediately start taking images.
#             # MAIN must verify the employee first.
#             # ------------------------------------------------

#             if path == "/api/enroll/start":
#                 eid = employee_id(
#                     p.get("id")
#                 )

#                 name = str(
#                     p.get("name", "")
#                 ).strip()

#                 if not 1 <= len(name) <= 64:
#                     raise ValueError(
#                         "Employee name must be 1..64 characters"
#                     )

#                 with self.server.lock:
#                     self.server.expired()

#                     if self.server.pending:
#                         raise ValueError(
#                             "Another employee is waiting for MAIN"
#                         )

#                     with self.server.engine.lock:

#                         if self.server.engine.enrollment:
#                             raise ValueError(
#                                 "Another enrollment is active"
#                             )

#                         if any(
#                             int(k) == int(eid)
#                             for k
#                             in self.server.engine.gallery.people
#                         ):
#                             raise ValueError(
#                                 "ID already has a face. Delete first."
#                             )

#                     self.server.pending = {
#                         "id": eid,
#                         "name": name,
#                         "token": secrets.token_hex(4),
#                         "created": time.monotonic()
#                     }

#                     self.server.pending_error = ""

#                 self.json(
#                     200,
#                     {
#                         "ok": True,
#                         "pending": True
#                     }
#                 )

#                 return

#             # ------------------------------------------------
#             # Cancel pending or active enrollment
#             # ------------------------------------------------

#             if path == "/api/enroll/cancel":
#                 with self.server.lock:
#                     self.server.pending = None
#                     self.server.pending_error = ""

#                 self.server.engine.cancel_enroll()

#                 self.json(
#                     200,
#                     {"ok": True}
#                 )

#                 return

#             # ------------------------------------------------
#             # Delete one registered face through website
#             #
#             # RFID and fingerprint are not deleted.
#             # Updated roster automatically removes FACE
#             # permission from MAIN after synchronization.
#             # ------------------------------------------------

#             if path == "/api/people/delete":
#                 eid = employee_id(
#                     p.get("id")
#                 )

#                 with (
#                     self.server.lock,
#                     self.server.engine.lock
#                 ):
#                     if self.server.engine.enrollment:
#                         raise ValueError(
#                             "Cancel active enrollment before delete"
#                         )

#                     removed = (
#                         self.server.engine.gallery.delete(eid)
#                     )

#                 self.json(
#                     200,
#                     {"ok": bool(removed)}
#                 )

#                 return

#         except (
#             ValueError,
#             TypeError,
#             KeyError,
#             json.JSONDecodeError
#         ) as exc:
#             self.json(
#                 400,
#                 {"error": str(exc)}
#             )

#         except Exception as exc:
#             print(
#                 "[HTTP] unexpected error:",
#                 repr(exc),
#                 flush=True
#             )

#             self.json(
#                 500,
#                 {
#                     "error":
#                         "Internal server error"
#                 }
#             )


# def main():
#     config = cfg_load()

#     engine = FaceEngine(config)

#     server = FaceHTTP(
#         (
#             str(config["bind"]),
#             int(config["port"])
#         ),
#         config,
#         engine
#     )

#     print(
#         f"AI server listening on "
#         f"{config['bind']}:{config['port']}",
#         flush=True
#     )

#     try:
#         server.serve_forever(
#             poll_interval=0.3
#         )

#     except KeyboardInterrupt:
#         print(
#             "Stopping server",
#             flush=True
#         )

#     finally:
#         server.server_close()


# if __name__ == "__main__":
#     main()



"""ESP32 Face AI HTTP server: website enrollment authorized by ESP32 MAIN.

Compatible with the original FaceEngine, gallery and FCR1 protocol.
Uses Python 3.11; runs on the laptop LAN address bound in config.json.
"""
from __future__ import annotations

import json
import os
import re
import secrets
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

from face_engine import FaceEngine
from frame_hub import FrameHub
from protocol import response, STATUS_ERROR
from attendance_store import AttendanceStore, PhotoConflict, MAX_JPEG_SIZE

ROOT = Path(__file__).resolve().parent
ID_RE = re.compile(r"[1-9][0-9]{0,4}")
TOKEN_RE = re.compile(r"[0-9a-f]{8}")
PENDING_TTL = 90.0

MJPEG_BOUNDARY = "frame"

# High-rate endpoints: successful requests are not logged (10+ lines/s
# on the Windows console would slow the server). Errors are still logged.
QUIET_PATHS = {
    "/api/frame",
    "/api/status",
    "/api/people",
    "/api/preview",
    "/api/device/mode",
    "/api/device/enroll/mode",
    "/api/device/enroll/pending",
    "/api/device/face/roster",
}


def disable_windows_quick_edit():
    """A click inside the console window (QuickEdit) suspends every print()
    and therefore the whole server until Enter is pressed. Disable it."""
    if os.name != "nt":
        return
    try:
        import ctypes

        kernel32 = ctypes.windll.kernel32
        handle = kernel32.GetStdHandle(-10)  # STD_INPUT_HANDLE
        mode = ctypes.c_uint32()
        if kernel32.GetConsoleMode(handle, ctypes.byref(mode)):
            ENABLE_QUICK_EDIT_MODE = 0x0040
            ENABLE_EXTENDED_FLAGS = 0x0080
            kernel32.SetConsoleMode(
                handle,
                (mode.value | ENABLE_EXTENDED_FLAGS) & ~ENABLE_QUICK_EDIT_MODE
            )
    except Exception:
        pass


def cfg_load():
    cfg = json.loads((ROOT / "config.json").read_text(encoding="utf-8"))

    # Smooth-camera defaults (can be overridden in config.json).
    # 3 consecutive candidates must also span >= 0.8 s, so 10 fps does not
    # weaken the evidence compared with the old ~1.6 fps stream.
    cfg.setdefault("minimum_confirm_span_seconds", 0.8)
    cfg.setdefault("log_every_frame", False)

    for key in ("device_key", "admin_key"):
        if len(str(cfg.get(key, ""))) < 12:
            raise RuntimeError(
                f"config.json needs {key} (>=12 chars)"
            )

    if cfg["admin_key"] == cfg["device_key"]:
        raise RuntimeError(
            "admin_key and device_key must differ"
        )

    cfg.setdefault("bind", "0.0.0.0")
    cfg.setdefault("port", 5000)

    return cfg


def employee_id(value):
    s = str(value).strip()

    if (
        not s.isascii()
        or not s.isdecimal()
        or not 1 <= int(s) <= 65535
    ):
        raise ValueError(
            "Employee ID must be 1..65535"
        )

    return str(int(s))


class FaceHTTP(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, config, engine):
        super().__init__(address, FaceRequest)

        self.config = config
        self.engine = engine
        self.attendance = AttendanceStore(config, ROOT)
        self.lock = threading.RLock()

        # Live preview fan-out, independent of engine.lock.
        self.hub = FrameHub()
        engine.preview_sink = self.hub.publish

        self.pending = None
        self.pending_error = ""
        self.completed = None

    def server_close(self):
        # Wake every MJPEG viewer so its thread ends.
        self.hub.close()
        super().server_close()

    def expired(self):
        if (
            self.pending
            and time.monotonic() -
                self.pending["created"] > PENDING_TTL
        ):
            self.pending_error = (
                "ESP32 MAIN không xác minh ID kịp thời."
            )

            self.pending = None


class FaceRequest(BaseHTTPRequestHandler):
    server: FaceHTTP
    server_version = "ESP32FaceAI/3"

    # HTTP/1.1 keep-alive: the S3 reuses ONE TCP connection for every
    # /api/frame instead of a new handshake per frame.
    protocol_version = "HTTP/1.1"

    # TCP_NODELAY: with keep-alive, headers and body are two small writes;
    # Nagle + delayed ACK would add up to ~200 ms per response.
    disable_nagle_algorithm = True

    # Idle keep-alive connections are closed after 30 s.
    timeout = 30

    def parse_request(self):
        # One handler instance serves many requests on a keep-alive
        # connection: reset per-request state here.
        self._body_consumed = False
        return super().parse_request()

    def log_request(self, code="-", size="-"):
        try:
            quiet = int(code) < 400
        except (TypeError, ValueError):
            quiet = False
        if quiet and urlsplit(self.path).path in QUIET_PATHS:
            return
        super().log_request(code, size)

    def log_error(self, fmt, *args):
        # Idle keep-alive timeouts are normal, not errors.
        if args and "timed out" in str(args[-1]):
            return
        super().log_error(fmt, *args)

    def log_message(self, fmt, *args):
        # Never print query strings (the stream token lives there).
        text = re.sub(r"\?[^\s\"]*", "", fmt % args)
        print(
            "[WEB]",
            self.address_string(),
            text,
            flush=True
        )

    def send_data(
        self,
        code,
        data: bytes,
        mime="application/json; charset=utf-8"
    ):
        # A request body that was not read (auth failure, 404, 415 ...)
        # would be parsed as the next request on a keep-alive connection,
        # and closing a socket with unread data makes Windows send RST,
        # which can destroy this response. Drain small bodies first.
        must_close = False

        if not getattr(self, "_body_consumed", False):
            try:
                pending = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                pending = -1

            if 0 < pending <= 200_000:
                try:
                    self.rfile.read(pending)
                    self._body_consumed = True
                except OSError:
                    must_close = True
            elif pending != 0:
                must_close = True

        self.send_response(code)

        if must_close:
            self.close_connection = True
            self.send_header("Connection", "close")

        self.send_header(
            "Content-Type",
            mime
        )

        self.send_header(
            "Content-Length",
            str(len(data))
        )

        self.send_header(
            "Cache-Control",
            "no-store"
        )

        self.send_header(
            "X-Content-Type-Options",
            "nosniff"
        )

        self.send_header(
            "X-Frame-Options",
            "DENY"
        )

        self.end_headers()

        try:
            self.wfile.write(data)

        except (
            BrokenPipeError,
            ConnectionResetError
        ):
            pass

    def json(self, code, obj):
        self.send_data(
            code,
            json.dumps(
                obj,
                ensure_ascii=False
            ).encode("utf-8")
        )

    def text(self, code, msg):
        self.send_data(
            code,
            msg.encode("ascii"),
            "text/plain; charset=ascii"
        )

    def authenticated(self, role):
        header = (
            "X-Admin-Key"
            if role == "admin"
            else "X-Device-Key"
        )

        key = self.server.config[
            "admin_key"
            if role == "admin"
            else "device_key"
        ]

        if not secrets.compare_digest(
            self.headers.get(header, ""),
            key
        ):
            self.json(
                403,
                {
                    "error":
                        "Invalid " + role + " credential"
                }
            )

            return False

        return True

    def request_body(self, limit):
        try:
            n = int(
                self.headers.get(
                    "Content-Length",
                    "0"
                )
            )

        except ValueError as exc:
            raise ValueError(
                "Invalid Content-Length"
            ) from exc

        if not 0 < n <= limit:
            raise ValueError(
                "Body missing or too large"
            )

        body = self.rfile.read(n)

        if len(body) != n:
            self.close_connection = True
            raise ValueError(
                "Incomplete request"
            )

        self._body_consumed = True
        return body

    def json_body(self, limit=2048):
        return json.loads(
            self.request_body(limit).decode("utf-8")
        )

    def attendance_get(self, path):
        """Return True only for a new attendance route; never lock FaceEngine."""
        prefix = "/api/attendance/photo/"
        if path != "/api/attendance/today" and not path.startswith(prefix):
            return False
        if not self.authenticated("admin"):
            return True
        try:
            if path == "/api/attendance/today":
                result = self.server.attendance.today()
                self.json(200 if result.get("ok") else 503, result)
            else:
                jpeg = self.server.attendance.get_photo(path[len(prefix):])
                if jpeg is None:
                    self.json(404, {"error": "PHOTO_NOT_FOUND"})
                else:
                    self.send_data(200, jpeg, "image/jpeg")
        except ValueError:
            self.json(400, {"error": "INVALID_EVENT_ID"})
        except Exception as exc:
            print("[ATTENDANCE] Read failed:", type(exc).__name__, flush=True)
            self.json(500, {"error": "ATTENDANCE_READ_FAILED"})
        return True

    def attendance_photo_upload(self):
        if not self.authenticated("device"):
            return
        content_type = self.headers.get("Content-Type", "").split(";")[0].strip().lower()
        if content_type != "image/jpeg":
            self.json(415, {"ok": False, "error": "JPEG_REQUIRED"})
            return
        try:
            self.connection.settimeout(3.0)
            image = self.request_body(MAX_JPEG_SIZE)
            result = self.server.attendance.save_photo(
                self.headers.get("X-Event-ID", ""),
                self.headers.get("X-Employee-ID", ""),
                self.headers.get("X-Attendance-Method", ""),
                image,
            )
            self.json(200, result)
        except PhotoConflict:
            self.json(409, {"ok": False, "error": "EVENT_ID_CONFLICT"})
        except ValueError as exc:
            self.json(400, {"ok": False, "error": str(exc)})
        except TimeoutError:
            self.json(408, {"ok": False, "error": "PHOTO_UPLOAD_TIMEOUT"})
        except Exception as exc:
            print("[ATTENDANCE] Save failed:", type(exc).__name__, flush=True)
            self.json(500, {"ok": False, "error": "PHOTO_SAVE_FAILED"})

    def mjpeg_stream(self, query):
        """multipart/x-mixed-replace: the browser decodes frames natively
        as soon as the S3 delivers them. No polling, no extra latency."""
        hub = self.server.hub
        token = parse_qs(query).get("token", [""])[0]

        if not hub.redeem(token):
            self.json(403, {"error": "Invalid or expired stream token"})
            return

        if not hub.enter_viewer():
            self.json(503, {"error": "Too many camera viewers"})
            return

        try:
            self.close_connection = True
            self.send_response(200)
            self.send_header(
                "Content-Type",
                "multipart/x-mixed-replace; boundary=" + MJPEG_BOUNDARY
            )
            self.send_header("Cache-Control", "no-store, no-cache, must-revalidate")
            self.send_header("Pragma", "no-cache")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Connection", "close")
            self.end_headers()

            seq = 0
            prefix = ("--" + MJPEG_BOUNDARY + "\r\n").encode("ascii")

            while not hub.closed:
                seq, jpeg = hub.wait_next(seq, 5.0)

                if jpeg is None:
                    continue

                # One write per frame; while the browser is slow, TCP
                # back-pressure blocks here and stale frames are skipped.
                self.wfile.write(
                    prefix
                    + b"Content-Type: image/jpeg\r\nContent-Length: "
                    + str(len(jpeg)).encode("ascii")
                    + b"\r\n\r\n"
                    + jpeg
                    + b"\r\n"
                )

        except (BrokenPipeError, ConnectionResetError,
                ConnectionAbortedError, TimeoutError, OSError):
            pass

        finally:
            hub.leave_viewer()

    def do_GET(self):
        parts = urlsplit(self.path)
        path = parts.path

        if self.attendance_get(path):
            return

        # ----------------------------------------------------
        # Live camera stream (token from POST /api/stream/token)
        # ----------------------------------------------------

        if path == "/api/stream":
            self.mjpeg_stream(parts.query)
            return

        # ----------------------------------------------------
        # Device mode for the S3: enrollment active + web viewer
        # "MODE:<enroll 0|1>:<viewer 0|1>"
        # ----------------------------------------------------

        if path == "/api/device/mode":
            if not self.authenticated("device"):
                return

            with self.server.engine.lock:
                enrolling = bool(self.server.engine.enrollment)

            viewing = self.server.hub.viewer_active()

            self.text(
                200,
                f"MODE:{int(enrolling)}:{int(viewing)}\n"
            )

            return

        # Logo Hoc vien Ky thuat Mat ma
        if path == "/logo.png":
            logo = ROOT / "templates" / "logo.png"

            if not logo.is_file():
                self.json(404, {"error": "Logo not found"})
            else:
                self.send_data(
                    200,
                    logo.read_bytes(),
                    "image/png"
                )

            return
        # ----------------------------------------------------
        # Website home page
        # ----------------------------------------------------

        if path == "/":
            page = ROOT / "templates" / "index.html"

            if not page.is_file():
                self.json(
                    500,
                    {
                        "error":
                            "Missing templates/index.html"
                    }
                )

            else:
                self.send_data(
                    200,
                    page.read_bytes(),
                    "text/html; charset=utf-8"
                )

            return

        # ----------------------------------------------------
        # Health check
        # ----------------------------------------------------

        if path == "/api/health":
            self.json(
                200,
                {"ready": True}
            )

            return

        # ----------------------------------------------------
        # Website pending employee registration
        #
        # S3 polls this endpoint and asks MAIN whether the
        # employee already has RFID and fingerprint data.
        # ----------------------------------------------------

        if path == "/api/device/enroll/pending":
            if not self.authenticated("device"):
                return

            with self.server.lock:
                self.server.expired()

                p = self.server.pending

                self.text(
                    200,
                    (
                        f"CHECK:{p['id']}:{p['token']}\n"
                        if p
                        else "NONE\n"
                    )
                )

            return

        # ----------------------------------------------------
        # Enrollment capture mode
        #
        # While capturing 30 images, S3 must continue
        # uploading camera frames even without radar presence.
        # ----------------------------------------------------

        if path == "/api/device/enroll/mode":
            if not self.authenticated("device"):
                return

            with self.server.engine.lock:
                active = bool(
                    self.server.engine.enrollment
                )

            self.text(
                200,
                (
                    "ACTIVE:1\n"
                    if active
                    else "ACTIVE:0\n"
                )
            )

            return

        # ----------------------------------------------------
        # Enrolled face roster
        #
        # Example:
        # IDS:101,102,103
        #
        # S3 transfers this to MAIN using UART STATUS frames.
        # ----------------------------------------------------

        if path == "/api/device/face/roster":
            if not self.authenticated("device"):
                return

            with self.server.engine.lock:
                ids = sorted({
                    int(k)
                    for k
                    in self.server.engine.gallery.people
                })

            if (
                len(ids) > 512
                or any(
                    not 0 < i <= 65535
                    for i in ids
                )
            ):
                self.json(
                    503,
                    {
                        "error":
                            "Face roster exceeds bounds"
                    }
                )

                return

            roster = (
                "IDS:" +
                ",".join(map(str, ids)) +
                "\n"
            )

            if len(roster) >= 4096:
                self.json(
                    503,
                    {
                        "error":
                            "Face roster too large"
                    }
                )

                return

            self.text(200, roster)
            return

        # ----------------------------------------------------
        # Admin-only APIs
        # ----------------------------------------------------

        if path not in (
            "/api/preview",
            "/api/status",
            "/api/people"
        ):
            self.json(
                404,
                {"error": "Not found"}
            )

            return

        if not self.authenticated("admin"):
            return

        # Single-JPEG preview (legacy / fallback): served from the hub,
        # so it never waits for engine.lock while the AI is running.
        if path == "/api/preview":
            preview = self.server.hub.snapshot()

            if preview:
                self.send_data(
                    200,
                    preview,
                    "image/jpeg"
                )

            else:
                self.json(
                    404,
                    {
                        "error":
                            "No camera frame"
                    }
                )

            return

        engine = self.server.engine
        stream_stats = self.server.hub.stats()

        with self.server.lock:
            self.server.expired()

            pending = self.server.pending

            pending_status = (
                {
                    "id": pending["id"],
                    "state": "WAITING_MAIN"
                }
                if pending
                else None
            )

            pending_error = (
                self.server.pending_error
            )

        with engine.lock:

            # System status and registration progress

            if path == "/api/status":
                self.json(
                    200,
                    {
                        "status":
                            engine.last_status,

                        "score":
                            round(
                                float(engine.last_score),
                                3
                            ),

                        "face_count":
                            int(engine.last_face_count),

                        "enrollment":
                            engine.enroll_status(),

                        "pending":
                            pending_status,

                        "pending_error":
                            pending_error,

                        "people_count":
                            len(
                                engine.gallery.people
                            ),

                        "camera_frame_received":
                            bool(engine.last_preview),

                        # Smooth-camera metrics
                        "camera_fps":
                            stream_stats["camera_fps"],

                        "ai_ms":
                            stream_stats["ai_ms"],

                        "stream_viewers":
                            stream_stats["stream_viewers"],

                        # The page reloads /api/people only when this changes.
                        "gallery_revision":
                            int(engine.gallery.revision)
                    }
                )

            # Registered employees

            else:
                result = []

                for pid, name in (
                    engine.gallery.people.items()
                ):
                    result.append(
                        {
                            "id": str(pid),
                            "name": name,
                            "images": int(
                                sum(
                                    engine.gallery.ids == pid
                                )
                            )
                        }
                    )

                self.json(
                    200,
                    {"people": result}
                )

    def do_POST(self):
        path = urlsplit(self.path).path

        try:

            if path == "/api/device/attendance/photo":
                self.attendance_photo_upload()
                return

            # ------------------------------------------------
            # Short-lived, single-use token for the MJPEG <img>
            # (an <img> cannot send the X-Admin-Key header)
            # ------------------------------------------------

            if path == "/api/stream/token":
                if not self.authenticated("admin"):
                    return

                self.json(
                    200,
                    {"token": self.server.hub.issue_token()}
                )

                return

            # ------------------------------------------------
            # Camera JPEG upload
            #
            # S3 -> Python AI -> FCR1 binary response
            # ------------------------------------------------

            if path == "/api/frame":
                if not self.authenticated("device"):
                    return

                content_type = (
                    self.headers.get(
                        "Content-Type",
                        ""
                    ).split(";")[0].strip()
                )

                if content_type != "image/jpeg":
                    with self.server.engine.lock:
                        self.server.engine.reset_verification()
                    self.send_data(
                        415,
                        b"",
                        "application/octet-stream"
                    )

                    return

                try:
                    img = self.request_body(180000)
                    started = time.perf_counter()
                    out = (
                        self.server.engine.process(
                            img, stream=self.client_address[0],
                            reset=self.headers.get('X-Face-Reset') == '1'
                        )
                    )
                    self.server.hub.record_ai(
                        (time.perf_counter() - started) * 1000
                    )

                except Exception as exc:
                    with self.server.engine.lock:
                        self.server.engine.reset_verification()
                    print(
                        "[AI] process failed:",
                        type(exc).__name__,
                        flush=True
                    )

                    out = response(
                        STATUS_ERROR
                    )

                self.send_data(
                    200,
                    out,
                    "application/octet-stream"
                )

                return

            # ------------------------------------------------
            # S3 submits MAIN's employee verification result
            # ------------------------------------------------

            if path == "/api/device/enroll/decision":
                if not self.authenticated("device"):
                    return

                p = self.json_body(512)

                eid = employee_id(
                    p.get("id")
                )

                token = str(
                    p.get("token", "")
                )

                exists = p.get("exists")

                if (
                    type(exists) is not bool
                    or not TOKEN_RE.fullmatch(token)
                ):
                    raise ValueError(
                        "Invalid decision"
                    )

                with self.server.lock:
                    self.server.expired()

                    pending = self.server.pending

                    if (
                        not pending
                        or pending["token"] != token
                        or pending["id"] != eid
                    ):
                        self.json(
                            200,
                            {
                                "ok": False,
                                "state": "IGNORED"
                            }
                        )

                        return

                    self.server.pending = None

                    if not exists:
                        self.server.pending_error = (
                            "ID chưa có đủ RFID và vân tay "
                            "trên ESP32 MAIN."
                        )

                        self.json(
                            200,
                            {
                                "ok": False,
                                "state": "DENIED"
                            }
                        )

                        return

                    try:
                        with self.server.engine.lock:

                            if (
                                self.server.engine.enrollment
                            ):
                                raise ValueError(
                                    "Another enrollment is active"
                                )

                            if any(
                                int(k) == int(eid)
                                for k
                                in self.server.engine.gallery.people
                            ):
                                raise ValueError(
                                    "This employee already has a face"
                                )

                            self.server.engine.start_enroll(
                                eid,
                                pending["name"]
                            )

                    except ValueError as exc:
                        self.server.pending_error = str(exc)

                        self.json(
                            409,
                            {"error": str(exc)}
                        )

                        return

                    self.server.pending_error = ""

                self.json(
                    200,
                    {
                        "ok": True,
                        "state": "CAPTURING"
                    }
                )

                return

            # ------------------------------------------------
            # MAIN requests face deletion through S3
            # ------------------------------------------------

            if path == "/api/device/face/delete":
                if not self.authenticated("device"):
                    return

                p = self.json_body(512)

                eid = employee_id(
                    p.get("id")
                )

                with (
                    self.server.lock,
                    self.server.engine.lock
                ):
                    if (
                        self.server.engine.enrollment
                        and
                        self.server.engine.enrollment["id"]
                        == eid
                    ):
                        self.server.engine.cancel_enroll()

                    self.server.engine.gallery.delete(eid)

                self.text(
                    200,
                    f"DELETED:{eid}"
                )

                return

            # ------------------------------------------------
            # Admin-only commands
            # ------------------------------------------------

            if path not in (
                "/api/enroll/start",
                "/api/enroll/cancel",
                "/api/people/delete"
            ):
                self.json(
                    404,
                    {"error": "Not found"}
                )

                return

            if not self.authenticated("admin"):
                return

            p = self.json_body(2048)

            # ------------------------------------------------
            # Begin face enrollment through website
            #
            # Important:
            # This does NOT immediately start taking images.
            # MAIN must verify the employee first.
            # ------------------------------------------------

            if path == "/api/enroll/start":
                eid = employee_id(
                    p.get("id")
                )

                name = str(
                    p.get("name", "")
                ).strip()

                if not 1 <= len(name) <= 64:
                    raise ValueError(
                        "Employee name must be 1..64 characters"
                    )

                with self.server.lock:
                    self.server.expired()

                    if self.server.pending:
                        raise ValueError(
                            "Another employee is waiting for MAIN"
                        )

                    with self.server.engine.lock:

                        if self.server.engine.enrollment:
                            raise ValueError(
                                "Another enrollment is active"
                            )

                        if any(
                            int(k) == int(eid)
                            for k
                            in self.server.engine.gallery.people
                        ):
                            raise ValueError(
                                "ID already has a face. Delete first."
                            )

                    self.server.pending = {
                        "id": eid,
                        "name": name,
                        "token": secrets.token_hex(4),
                        "created": time.monotonic()
                    }

                    self.server.pending_error = ""

                self.json(
                    200,
                    {
                        "ok": True,
                        "pending": True
                    }
                )

                return

            # ------------------------------------------------
            # Cancel pending or active enrollment
            # ------------------------------------------------

            if path == "/api/enroll/cancel":
                with self.server.lock:
                    self.server.pending = None
                    self.server.pending_error = ""

                self.server.engine.cancel_enroll()

                self.json(
                    200,
                    {"ok": True}
                )

                return

            # ------------------------------------------------
            # Delete one registered face through website
            #
            # RFID and fingerprint are not deleted.
            # Updated roster automatically removes FACE
            # permission from MAIN after synchronization.
            # ------------------------------------------------

            if path == "/api/people/delete":
                eid = employee_id(
                    p.get("id")
                )

                with (
                    self.server.lock,
                    self.server.engine.lock
                ):
                    if self.server.engine.enrollment:
                        raise ValueError(
                            "Cancel active enrollment before delete"
                        )

                    removed = (
                        self.server.engine.gallery.delete(eid)
                    )

                self.json(
                    200,
                    {"ok": bool(removed)}
                )

                return

        except (
            ValueError,
            TypeError,
            KeyError,
            json.JSONDecodeError
        ) as exc:
            self.json(
                400,
                {"error": str(exc)}
            )

        except Exception as exc:
            print(
                "[HTTP] unexpected error:",
                repr(exc),
                flush=True
            )

            self.json(
                500,
                {
                    "error":
                        "Internal server error"
                }
            )


def main():
    disable_windows_quick_edit()

    # Logs contain Vietnamese text; never let a cp1252 console raise
    # UnicodeEncodeError inside a request handler.
    import sys
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(errors="backslashreplace")
        except (AttributeError, ValueError):
            pass

    config = cfg_load()

    engine = FaceEngine(config)

    server = FaceHTTP(
        (
            str(config["bind"]),
            int(config["port"])
        ),
        config,
        engine
    )

    print(
        f"AI server listening on "
        f"{config['bind']}:{config['port']}",
        flush=True
    )

    try:
        server.serve_forever(
            poll_interval=0.3
        )

    except KeyboardInterrupt:
        print(
            "Stopping server",
            flush=True
        )

    finally:
        server.server_close()


if __name__ == "__main__":
    main()
