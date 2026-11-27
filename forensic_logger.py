"""
Lossless Compressed Forensic Log Vault (.log.gz)
================================================
Stores timestamped logs from Server, ESP32-CAM, and ESP32-WROOM on the laptop
inside `data/logs/YYYY-MM-DD_sentinel.log.gz` using lossless gzip compression.
Defaults to WARNING level (selectable: ERROR, WARNING, INFO, DEBUG).
"""

import gzip
import hashlib
import os
import re
import threading
from collections import deque
from datetime import datetime

LOG_LEVELS = {
    "ERROR": 40,
    "WARNING": 30,
    "WARN": 30,
    "INFO": 20,
    "DEBUG": 10,
}

_ALWAYS_PASS_SOURCES = {"SECURITY", "CRITICAL", "ALERT", "POWER", "SURGE"}
_ESP_LINE_RE = re.compile(r"^\[[^\]]+\]\[([A-Z]+)\]\[([^\]]+)\]\s*(.*)$")


class ForensicLogVault:
    def __init__(self, log_dir: str = os.path.join("data", "logs"), default_level: str = "WARNING"):
        self.log_dir = log_dir
        os.makedirs(self.log_dir, exist_ok=True)
        self._lock = threading.Lock()
        self._level_name = self._normalize_level(default_level)
        self._seen_ring: deque[str] = deque(maxlen=2000)
        self._seen_set: set[str] = set()
        self.entries_written = 0
        self.uncompressed_bytes = 0

    @staticmethod
    def _normalize_level(level_name: str) -> str:
        up = str(level_name or "WARNING").strip().upper()
        if up == "WARN":
            up = "WARNING"
        return up if up in ("ERROR", "WARNING", "INFO", "DEBUG") else "WARNING"

    def set_level(self, level_name: str) -> str:
        with self._lock:
            self._level_name = self._normalize_level(level_name)
            return self._level_name

    def get_level(self) -> str:
        return self._level_name

    def current_log_path(self) -> str:
        day = datetime.now().strftime("%Y-%m-%d")
        return os.path.join(self.log_dir, f"{day}_sentinel.log.gz")

    def _should_log(self, source: str, level_name: str) -> bool:
        src_up = str(source or "").upper()
        if src_up in _ALWAYS_PASS_SOURCES:
            return True
        lv = LOG_LEVELS.get(str(level_name or "INFO").upper(), 20)
        thresh = LOG_LEVELS.get(self._level_name, 30)
        return lv >= thresh

    def write_entry(self, source: str, level: str, message: str) -> bool:
        lv_norm = "WARNING" if str(level).upper() == "WARN" else str(level).upper()
        if not self._should_log(source, lv_norm):
            return False
        ts = datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
        clean_msg = str(message or "").replace("\r", " ").replace("\n", " ").strip()
        line = f"[{ts}][{str(source).upper()}][{lv_norm}] {clean_msg}\n"
        raw = line.encode("utf-8", errors="replace")
        path = self.current_log_path()
        with self._lock:
            os.makedirs(self.log_dir, exist_ok=True)
            with gzip.open(path, "ab", compresslevel=6) as gz:
                gz.write(raw)
            self.entries_written += 1
            self.uncompressed_bytes += len(raw)
        return True

    def ingest_esp32_logs(self, node_name: str, raw_text: str) -> int:
        if not raw_text:
            return 0
        added = 0
        for raw_line in raw_text.splitlines():
            s = raw_line.strip()
            if not s or s.startswith("[STORAGE:"):
                continue
            digest = hashlib.sha1(f"{node_name}|{s}".encode("utf-8", errors="ignore")).hexdigest()
            with self._lock:
                if digest in self._seen_set:
                    continue
                if len(self._seen_ring) == self._seen_ring.maxlen:
                    old = self._seen_ring.popleft()
                    self._seen_set.discard(old)
                self._seen_ring.append(digest)
                self._seen_set.add(digest)

            m = _ESP_LINE_RE.match(s)
            if m:
                lv, tag, msg = m.group(1), m.group(2), m.group(3)
                lv_norm = "WARNING" if lv == "WARN" else lv
                if self.write_entry(f"{node_name}:{tag}", lv_norm, msg):
                    added += 1
            else:
                if self.write_entry(node_name, "INFO", s):
                    added += 1
        return added

    def read_recent(self, limit: int = 80) -> list[str]:
        path = self.current_log_path()
        if not os.path.exists(path):
            return []
        try:
            with self._lock:
                with gzip.open(path, "rt", encoding="utf-8", errors="replace") as gz:
                    lines = gz.readlines()
            return [ln.rstrip("\r\n") for ln in lines[-max(1, min(500, int(limit))):]]
        except Exception:
            return []

    def get_stats(self) -> dict:
        path = self.current_log_path()
        comp_bytes = os.path.getsize(path) if os.path.exists(path) else 0
        uncomp_bytes = self.uncompressed_bytes
        if os.path.exists(path) and uncomp_bytes == 0:
            try:
                with gzip.open(path, "rb") as gz:
                    uncomp_bytes = len(gz.read())
                self.uncompressed_bytes = uncomp_bytes
            except Exception:
                pass
        saved_pct = 0.0
        if uncomp_bytes > 0:
            saved_pct = round(max(0.0, (1.0 - (comp_bytes / float(uncomp_bytes))) * 100.0), 1)
        return {
            "file": os.path.basename(path),
            "path": path,
            "level": self._level_name,
            "compressed_bytes": comp_bytes,
            "uncompressed_bytes": uncomp_bytes,
            "saved_pct": saved_pct,
            "entries_written": self.entries_written,
            "format": "gzip (.log.gz lossless)",
        }


forensic_vault = ForensicLogVault()
