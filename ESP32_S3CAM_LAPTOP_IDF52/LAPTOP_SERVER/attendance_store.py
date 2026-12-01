"""Attendance evidence + daily read-only view. Independent of FaceEngine."""
from __future__ import annotations

import copy
import json
import re
import shutil
import tempfile
import threading
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import Request, HTTPRedirectHandler, build_opener

VN = timezone(timedelta(hours=7))
MAX_JPEG_SIZE = 180000  # S3 ATT_MAX_JPEG
MAX_SHEET_RESPONSE = 2_000_000
EVENT_RE = re.compile(r"[0-9a-f]{32}")
EMPLOYEE_RE = re.compile(r"[1-9][0-9]{0,4}")
TIME_RE = re.compile(r"(?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9]")
METHODS = {"RFID", "FINGER", "FACE"}
# The page refreshes every 15 s. A short server cache keeps a new scan
# visible within ~20 s, while several open tabs still share one fetch.
CACHE_SECONDS = 5
STALE_SECONDS = 300
ERROR_RETRY_SECONDS = 10

# Apps Script error code -> message shown on the admin page.
SHEET_ERRORS = {
    "INVALID_TOKEN": "Google Apps Script token không đúng: attendance_token phải giống GSHEET_TOKEN của ESP32 MAIN.",
    "MISSING_ID": "attendance_url đang trỏ tới deployment Apps Script cũ (chưa có attendance_today). "
                  "Đặt attendance_url giống GSHEET_URL của ESP32 MAIN.",
    "UNKNOWN_ACTION": "Deployment Apps Script không hỗ trợ attendance_today. Hãy Deploy New version cho Code.gs mới.",
    "SPREADSHEET_NOT_CONFIGURED": "Apps Script chưa liên kết bảng tính: chạy configureSpreadsheet() rồi Deploy New version.",
    "SHEET_NOT_FOUND": "Không tìm thấy sheet ChamCong trong Google Sheets.",
    "SERVER_BUSY": "Google Apps Script đang bận, sẽ thử lại.",
}


class PhotoConflict(ValueError):
    """An event already exists with different evidence."""


class SheetError(ValueError):
    """Error whose message is safe and useful to show on the admin page."""


def event_id(value):
    if not isinstance(value, str) or not EVENT_RE.fullmatch(value):
        raise ValueError("Invalid event ID")
    return value


def employee_id(value):
    if not isinstance(value, str) or not EMPLOYEE_RE.fullmatch(value) or int(value) > 65535:
        raise ValueError("Invalid employee ID")
    return value


def method_name(value):
    if not isinstance(value, str) or value not in METHODS:
        raise ValueError("Invalid attendance method")
    return value


def vietnam_day():
    return datetime.now(VN).date().isoformat()


class GoogleResultRedirect(HTTPRedirectHandler):
    """ContentService returns a one-time GET URL, not another POST target."""
    max_redirections = 3

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        u = urlsplit(newurl)
        if (code not in (301, 302, 303) or u.scheme != "https"
                or u.netloc != "script.googleusercontent.com"
                or u.path != "/macros/echo" or u.fragment):
            raise ValueError("Unexpected Apps Script redirect")
        # Do not forward POST body, token or any request headers.
        return Request(newurl, method="GET", headers={"Accept": "application/json"})


class AttendanceStore:
    def __init__(self, config, root=None):
        self.url = str(config.get("attendance_url", "")).strip()
        self.token = str(config.get("attendance_token", "")).strip()
        base = Path(root) if root is not None else Path(__file__).resolve().parent
        self.photo_root = base / "data" / "attendance_photos"
        self._photo_lock = threading.RLock()
        self._cache_lock = threading.Lock()
        self._cached = None
        self._fetched = 0.0
        self._fetching = False
        self._retry_after = 0.0
        self._error = ""

    def save_photo(self, eid, emp_id, method, jpeg):
        eid = event_id(eid)
        emp_id = employee_id(emp_id)
        method = method_name(method)
        # Basic JPEG marker/size check; no AI or image recompression.
        if (not isinstance(jpeg, bytes) or not 4 <= len(jpeg) <= MAX_JPEG_SIZE
                or not jpeg.startswith(b"\xff\xd8") or not jpeg.endswith(b"\xff\xd9")):
            raise ValueError("Invalid or incomplete JPEG")
        meta = {"event_id": eid, "employee_id": emp_id, "method": method,
                "received_at": datetime.now(VN).isoformat(), "size": len(jpeg)}
        with self._photo_lock:
            self.photo_root.mkdir(parents=True, exist_ok=True)
            dest = self.photo_root / eid
            if dest.exists():
                old = self._metadata_unlocked(eid)
                if (not old or old.get("employee_id") != emp_id or old.get("method") != method
                        or (dest / "photo.jpg").read_bytes() != jpeg):
                    raise PhotoConflict("Event ID already has different evidence")
                return {"ok": True, "duplicate": True, "event_id": eid}
            # Same-volume rename publishes the JPEG and metadata together.
            temp = Path(tempfile.mkdtemp(prefix=".pending-", dir=self.photo_root))
            try:
                (temp / "photo.jpg").write_bytes(jpeg)
                (temp / "metadata.json").write_text(json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8")
                temp.rename(dest)
            finally:
                if temp.exists():
                    shutil.rmtree(temp, ignore_errors=True)
        return {"ok": True, "duplicate": False, "event_id": eid}

    def _metadata_unlocked(self, eid):
        p = self.photo_root / eid
        try:
            obj = json.loads((p / "metadata.json").read_text(encoding="utf-8"))
            if (not isinstance(obj, dict) or obj.get("event_id") != eid
                    or not (p / "photo.jpg").is_file()
                    or (p / "photo.jpg").stat().st_size != obj.get("size")):
                return None
            return obj
        except (OSError, ValueError, TypeError):
            return None

    def get_photo(self, eid):
        eid = event_id(eid)
        with self._photo_lock:
            meta = self._metadata_unlocked(eid)
            if meta is None:
                return None
            size = meta.get("size")
            if type(size) is not int or not 4 <= size <= MAX_JPEG_SIZE:
                return None
            jpeg = (self.photo_root / eid / "photo.jpg").read_bytes()
            if len(jpeg) != size or not jpeg.startswith(b"\xff\xd8") or not jpeg.endswith(b"\xff\xd9"):
                return None
            return jpeg

    def photo_status(self, eid, emp_id, method):
        if not isinstance(eid, str) or not EVENT_RE.fullmatch(eid):
            return "NO_EVENT_ID"
        with self._photo_lock:
            meta = self._metadata_unlocked(eid)
            if meta is None:
                return "UNAVAILABLE"
            if meta.get("employee_id") != emp_id or meta.get("method") != method:
                return "MISMATCH"
            return "AVAILABLE"

    def _fetch_sheet(self):
        u = urlsplit(self.url)
        if (u.scheme != "https" or u.netloc != "script.google.com"
                or not re.fullmatch(r"/macros/s/[A-Za-z0-9_-]+/exec", u.path)
                or u.query or u.fragment or not self.token
                or self.token.startswith("YOUR_") or self.token.startswith("<")
                or "REPLACE_WITH" in self.url or self.token.startswith("REPLACE_WITH")):
            raise SheetError("Chưa cấu hình attendance_url/attendance_token trong config.json")
        req = Request(self.url,
                      data=json.dumps({"action": "attendance_today", "token": self.token}).encode("utf-8"),
                      headers={"Content-Type": "application/json", "Accept": "application/json"},
                      method="POST")
        try:
            with build_opener(GoogleResultRedirect()).open(req, timeout=10) as res:
                raw = res.read(MAX_SHEET_RESPONSE + 1)
        except ValueError as exc:
            # GoogleResultRedirect refused a login page or an unexpected host.
            raise SheetError("Apps Script yêu cầu đăng nhập: đặt Who has access = Anyone rồi Deploy.") from exc
        except (TimeoutError, OSError) as exc:
            raise SheetError("Không kết nối được Google Apps Script (kiểm tra Internet của laptop).") from exc
        if len(raw) > MAX_SHEET_RESPONSE:
            raise SheetError("Dữ liệu Google Sheets quá lớn.")
        try:
            obj = json.loads(raw)
        except ValueError as exc:
            raise SheetError("Apps Script không trả JSON: kiểm tra attendance_url (phải kết thúc /exec).") from exc
        if not isinstance(obj, dict) or obj.get("ok") is not True:
            code = str(obj.get("error", "")) if isinstance(obj, dict) else ""
            print("[ATTENDANCE] Apps Script error code:", code or "NONE", flush=True)
            raise SheetError(SHEET_ERRORS.get(code, f"Apps Script báo lỗi {code or 'không rõ'}."))
        return obj

    @staticmethod
    def _validate_sheet(obj, day):
        # Respect Code_flexible.gs: first/last, 5-minute gap, status and +9h.
        if obj.get("date") != day or obj.get("timezone") != "Asia/Ho_Chi_Minh" or not isinstance(obj.get("people"), list):
            raise ValueError("Invalid attendance date or schema")
        people = []
        seen = set()
        for p in obj["people"]:
            if not isinstance(p, dict) or not isinstance(p.get("id"), str) or not p["id"] or p["id"] in seen:
                raise ValueError("Invalid/duplicate employee in attendance data")
            seen.add(p["id"])
            if not isinstance(p.get("name"), str) or not isinstance(p.get("arrival"), dict):
                raise ValueError("Invalid attendance row")
            for e in (p["arrival"], p.get("departure")):
                if e is None:
                    continue
                if (not isinstance(e, dict) or not isinstance(e.get("time"), str)
                        or not TIME_RE.fullmatch(e["time"]) or not isinstance(e.get("method"), str)
                        or not isinstance(e.get("event_id", ""), str)
                        or type(e.get("timestamp_ms")) is not int
                        or datetime.fromtimestamp(e["timestamp_ms"] / 1000, VN).date().isoformat() != day):
                    raise ValueError("Invalid attendance event")
            people.append(p)
        return {"ok": True, "date": day, "timezone": "Asia/Ho_Chi_Minh", "people": people}

    def _decorate(self, result, stale=False):
        # Never modify the shared cache; photo status is always checked live.
        result = copy.deepcopy(result)
        result["stale"] = stale
        for p in result["people"]:
            for field in ("arrival", "departure"):
                e = p.get(field)
                if not e:
                    continue
                state = self.photo_status(e.get("event_id", ""), p["id"], e["method"])
                e["photo_status"] = state
                e["photo_available"] = state == "AVAILABLE"
                e["photo_url"] = "/api/attendance/photo/" + e["event_id"] if e["photo_available"] else None
        return result

    @staticmethod
    def _unavailable(day, message):
        return {"ok": False, "date": day, "timezone": "Asia/Ho_Chi_Minh", "people": [],
                "stale": False, "error": message}

    def today(self):
        day = vietnam_day()
        now = time.monotonic()
        result = None
        stale = False
        with self._cache_lock:
            cached = self._cached if self._cached and self._cached["date"] == day else None
            age = now - self._fetched
            if cached and age < CACHE_SECONDS:
                result = cached
            elif self._fetching or now < self._retry_after:
                if cached and age <= STALE_SECONDS:
                    result, stale = cached, True
                else:
                    return self._unavailable(day, self._error or "Đang tải dữ liệu Google Sheets")
            else:
                self._fetching = True
        if result is not None:
            return self._decorate(result, stale)

        # Network I/O outside any shared lock; only this admin request fetches.
        fetched = None
        error = ""
        try:
            fetched = self._validate_sheet(self._fetch_sheet(), vietnam_day())
        except Exception as exc:
            # No URL/token or raw remote response in logs.
            if isinstance(exc, SheetError):
                error = str(exc)
            elif isinstance(exc, ValueError):
                error = "Dữ liệu Google Sheets sai định dạng: " + str(exc)
            else:
                error = "Không lấy được dữ liệu Google Sheets"
            # ascii(): a Vietnamese message must never crash the request on a
            # non-UTF-8 console (cp1252 when output is redirected).
            print("[ATTENDANCE] Sheets fetch failed:", type(exc).__name__, "-", ascii(error), flush=True)
        finally:
            with self._cache_lock:
                self._fetching = False
                current_day = vietnam_day()
                if fetched is not None and fetched["date"] == current_day:
                    self._cached = fetched
                    self._fetched = time.monotonic()
                    self._retry_after = 0.0
                    self._error = ""
                    result = fetched
                else:
                    self._retry_after = time.monotonic() + ERROR_RETRY_SECONDS
                    self._error = error or "Ngày đã thay đổi, vui lòng tải lại"
                    if (self._cached and self._cached["date"] == current_day
                            and time.monotonic() - self._fetched <= STALE_SECONDS):
                        result, stale = self._cached, True
                    else:
                        result = None
        if result is None:
            return self._unavailable(vietnam_day(), self._error or "Không lấy được dữ liệu Google Sheets")
        return self._decorate(result, stale)
