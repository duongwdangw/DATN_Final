"""Live camera fan-out for the web preview (MJPEG).

Independent of FaceEngine.lock: viewers never wait for the AI, and the AI
never waits for viewers. Only the newest frame is kept; a slow browser
simply skips frames instead of building up delay.
"""
from __future__ import annotations

import secrets
import statistics
import threading
import time
from collections import deque


class FrameHub:
    def __init__(self, max_viewers: int = 3, token_ttl: float = 60.0):
        self._cond = threading.Condition()
        self._jpeg: bytes | None = None
        self._seq = 0
        self._closed = False

        self._arrivals: deque[float] = deque(maxlen=64)
        self._ai_ms: deque[float] = deque(maxlen=64)

        self.max_viewers = max_viewers
        self._viewers = 0
        self._last_snapshot_view = 0.0

        self._token_ttl = token_ttl
        self._tokens: dict[str, float] = {}

    # ------------------------------------------------------------------
    # Producer side (called from the /api/frame request thread)
    # ------------------------------------------------------------------

    def publish(self, jpeg: bytes | None) -> None:
        if not jpeg:
            return
        with self._cond:
            self._jpeg = bytes(jpeg)
            self._seq += 1
            self._arrivals.append(time.monotonic())
            self._cond.notify_all()

    def record_ai(self, ms: float) -> None:
        with self._cond:
            self._ai_ms.append(float(ms))

    # ------------------------------------------------------------------
    # Consumer side
    # ------------------------------------------------------------------

    def snapshot(self) -> bytes | None:
        """Single JPEG for the legacy /api/preview endpoint."""
        with self._cond:
            self._last_snapshot_view = time.monotonic()
            return self._jpeg

    def wait_next(self, seq: int, timeout: float):
        """Block until a frame newer than `seq` exists.

        Returns (new_seq, jpeg) or (seq, None) on timeout / close.
        """
        with self._cond:
            self._cond.wait_for(
                lambda: self._closed or self._seq != seq,
                timeout
            )
            if self._closed or self._seq == seq:
                return seq, None
            return self._seq, self._jpeg

    @property
    def closed(self) -> bool:
        with self._cond:
            return self._closed

    def close(self) -> None:
        with self._cond:
            self._closed = True
            self._cond.notify_all()

    # ------------------------------------------------------------------
    # Viewers and short-lived stream tokens
    # (an <img src=...> cannot send the X-Admin-Key header)
    # ------------------------------------------------------------------

    def issue_token(self) -> str:
        now = time.monotonic()
        with self._cond:
            for token, expires in list(self._tokens.items()):
                if expires < now:
                    del self._tokens[token]
            if len(self._tokens) > 32:
                self._tokens.clear()
            token = secrets.token_urlsafe(18)
            self._tokens[token] = now + self._token_ttl
            return token

    def redeem(self, token: str) -> bool:
        """Single use: a leaked URL cannot be replayed."""
        with self._cond:
            expires = self._tokens.pop(token, None)
        return expires is not None and expires >= time.monotonic()

    def enter_viewer(self) -> bool:
        with self._cond:
            if self._viewers >= self.max_viewers:
                return False
            self._viewers += 1
            return True

    def leave_viewer(self) -> None:
        with self._cond:
            self._viewers = max(0, self._viewers - 1)

    def viewers(self) -> int:
        with self._cond:
            return self._viewers

    def viewer_active(self) -> bool:
        """Somebody is looking at the camera: S3 should stream continuously."""
        with self._cond:
            return (
                self._viewers > 0
                or time.monotonic() - self._last_snapshot_view < 5.0
            )

    # ------------------------------------------------------------------
    # Metrics for /api/status and the web page
    # ------------------------------------------------------------------

    def stats(self) -> dict:
        now = time.monotonic()
        with self._cond:
            recent = [t for t in self._arrivals if now - t <= 3.0]
            ai = list(self._ai_ms)
            viewers = self._viewers
        fps = 0.0
        if len(recent) >= 2 and recent[-1] > recent[0]:
            fps = (len(recent) - 1) / (recent[-1] - recent[0])
        return {
            "camera_fps": round(fps, 1),
            "ai_ms": round(statistics.median(ai), 1) if ai else None,
            "stream_viewers": viewers,
        }
