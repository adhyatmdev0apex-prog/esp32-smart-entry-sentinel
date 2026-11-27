"""
Phase 11 & 12: Industrial-Grade Security Hardening Module
---------------------------------------------------------
Provides defense-in-depth for the Sentinel Smart Door Entry Server:
- Scrypt-hashed Admin PIN & cryptographically random API Key / HMAC secret (data/security_config.json)
- Remote/LAN mutation protection (loopback trusted unless 'lock_localhost' is enabled)
- Sliding-window per-IP rate limiting + brute-force lockout
- Strict path-traversal & identifier sanitization
- Security HTTP headers (X-Frame-Options, nosniff, Referrer-Policy, Permissions-Policy, no-store on /api/*)
- Secret masking for notification provider credentials
"""

import hashlib
import hmac
import json
import os
import re
import secrets
import threading
import time
from collections import defaultdict, deque
from functools import wraps

from flask import jsonify, redirect, request, session

SECRETS_H_PATH = os.path.join("firmware", "esp32-cam", "include", "secrets.h")
_SECRETS_DEFINE_RE = re.compile(r'^\s*#define\s+(SECRET_[A-Z0-9_]+)\s+"([^"]*)"', re.MULTILINE)


def load_secrets_h_credentials() -> dict:
    """Read SECRET_ADMIN_* and SECRET_VIEW_* logins live from firmware secrets.h."""
    creds = {
        "admin_user": "ADmin",
        "admin_pass": "",
        "view_user": "user",
        "view_pass": "",
    }
    try:
        if os.path.exists(SECRETS_H_PATH):
            with open(SECRETS_H_PATH, "r", encoding="utf-8", errors="ignore") as f:
                text = f.read()
            defines = dict(_SECRETS_DEFINE_RE.findall(text))
            if "SECRET_ADMIN_USER" in defines:
                creds["admin_user"] = defines["SECRET_ADMIN_USER"]
            if "SECRET_ADMIN_PASSWORD" in defines:
                creds["admin_pass"] = defines["SECRET_ADMIN_PASSWORD"]
            if "SECRET_VIEW_USER" in defines:
                creds["view_user"] = defines["SECRET_VIEW_USER"]
            if "SECRET_VIEW_PASSWORD" in defines:
                creds["view_pass"] = defines["SECRET_VIEW_PASSWORD"]
    except Exception:
        pass
    return creds


def verify_secrets_h_login(username: str, password: str) -> tuple[bool, str | None]:
    """Verify username & password against secrets.h. Returns (ok, role)."""
    if not username or not password:
        return False, None
    creds = load_secrets_h_credentials()
    if creds["admin_pass"] and hmac.compare_digest(username, creds["admin_user"]) and hmac.compare_digest(password, creds["admin_pass"]):
        return True, "admin"
    if creds["view_pass"] and hmac.compare_digest(username, creds["view_user"]) and hmac.compare_digest(password, creds["view_pass"]):
        return True, "user"
    return False, None

SECURITY_CONFIG_PATH = os.path.join("data", "security_config.json")
SAFE_ID_RE = re.compile(r"^[A-Za-z0-9_-]{1,48}$")
SAFE_FILENAME_RE = re.compile(r"^[A-Za-z0-9._-]{1,128}$")

SECURITY_TIERS = {
    "basic": {"mut_limit": 100, "read_limit": 300, "session_fp": False, "honeypot_ban_s": 0},
    "medium": {"mut_limit": 40, "read_limit": 160, "session_fp": True, "honeypot_ban_s": 900},
    "maxx": {"mut_limit": 15, "read_limit": 60, "session_fp": True, "honeypot_ban_s": 86400 * 365},
}

HONEYPOT_PATHS = (
    "/.env",
    "/wp-admin",
    "/wp-login.php",
    "/phpmyadmin",
    "/cgi-bin",
    "/config.json",
    "/admin.php",
    "/.git",
)

MUTATION_PREFIXES = (
    "/api/person/",
    "/api/merge",
    "/api/system/",
    "/api/camera/",
    "/api/v1/notifications/config",
    "/api/v1/notifications/test",
    "/api/v1/security/",
    "/reset",
)


def _hash_pin(pin: str, salt_hex: str | None = None) -> tuple[str, str]:
    salt = bytes.fromhex(salt_hex) if salt_hex else secrets.token_bytes(16)
    dk = hashlib.scrypt(pin.encode("utf-8"), salt=salt, n=16384, r=8, p=1, dklen=32)
    return salt.hex(), dk.hex()


def _verify_pin(pin: str, salt_hex: str, expected_hex: str) -> bool:
    if not salt_hex or not expected_hex:
        return False
    _, actual_hex = _hash_pin(pin, salt_hex)
    return hmac.compare_digest(actual_hex, expected_hex)


class SecurityGuard:
    def __init__(self, config_path: str = SECURITY_CONFIG_PATH):
        self.config_path = config_path
        self._lock = threading.Lock()
        self._rate_buckets: dict[str, deque[float]] = defaultdict(deque)
        self._failed_auth: dict[str, list] = {}  # ip -> [count, unlock_epoch]
        self._ip_quarantine: dict[str, float] = {}  # ip -> release_epoch
        self.blocked_count = 0
        self.honeypot_trips = 0
        self.session_hijacks_blocked = 0
        self.config = self._load_or_init()

    def _load_or_init(self) -> dict:
        os.makedirs(os.path.dirname(self.config_path) or ".", exist_ok=True)
        if os.path.exists(self.config_path):
            try:
                with open(self.config_path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                if isinstance(data, dict) and data.get("api_key") and data.get("flask_secret"):
                    return data
            except Exception:
                pass
        cfg = {
            "flask_secret": secrets.token_hex(32),
            "api_key": secrets.token_urlsafe(32),
            "hmac_secret": secrets.token_hex(32),
            "lock_localhost": False,
            "pin_salt": "",
            "pin_hash": "",
            "trusted_lan_events": True,  # Allow ESP32-WROOM / ESP32-CAM on LAN to POST /api/v1/event
            "security_level": "medium",
            "log_level": "WARNING",
        }
        self._save(cfg)
        return cfg

    def _save(self, cfg: dict | None = None):
        target = cfg if cfg is not None else self.config
        os.makedirs(os.path.dirname(self.config_path) or ".", exist_ok=True)
        tmp = self.config_path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(target, f, indent=2)
        os.replace(tmp, self.config_path)

    def is_loopback(self, ip: str | None) -> bool:
        return ip in ("127.0.0.1", "::1", "localhost")

    def has_pin(self) -> bool:
        return bool(self.config.get("pin_hash"))

    def set_pin(self, pin: str):
        with self._lock:
            if not pin:
                self.config["pin_salt"] = ""
                self.config["pin_hash"] = ""
                self.config["lock_localhost"] = False
            else:
                salt_h, dk_h = _hash_pin(pin)
                self.config["pin_salt"] = salt_h
                self.config["pin_hash"] = dk_h
            self._save()

    def set_lock_localhost(self, locked: bool):
        with self._lock:
            if locked and not self.has_pin():
                raise ValueError("Set an Admin PIN before enabling localhost lock")
            self.config["lock_localhost"] = bool(locked)
            self._save()

    def rotate_api_key(self) -> str:
        with self._lock:
            self.config["api_key"] = secrets.token_urlsafe(32)
            self._save()
            return self.config["api_key"]

    def check_pin(self, pin: str, client_ip: str) -> tuple[bool, str]:
        now = time.time()
        with self._lock:
            rec = self._failed_auth.get(client_ip)
            if rec and now < rec[1]:
                rem = int(rec[1] - now)
                return False, f"Too many failed attempts. Locked for {rem}s."
        if not self.has_pin():
            return True, "no_pin_configured"
        ok = _verify_pin(pin, self.config.get("pin_salt", ""), self.config.get("pin_hash", ""))
        with self._lock:
            if ok:
                self._failed_auth.pop(client_ip, None)
                return True, "ok"
            rec = self._failed_auth.get(client_ip, [0, 0.0])
            rec[0] += 1
            if rec[0] >= 5:
                rec[1] = now + 120.0
                self.blocked_count += 1
            self._failed_auth[client_ip] = rec
            return False, "Invalid PIN"

    def get_security_level(self) -> str:
        lvl = str(self.config.get("security_level", "medium")).lower()
        return lvl if lvl in SECURITY_TIERS else "medium"

    def set_security_level(self, level: str) -> str:
        lvl = str(level or "medium").lower().strip()
        if lvl not in SECURITY_TIERS:
            raise ValueError(f"Invalid security level: {level}")
        with self._lock:
            self.config["security_level"] = lvl
            self._save()
        return lvl

    def set_log_level(self, level_name: str) -> str:
        up = str(level_name or "WARNING").upper().strip()
        if up not in ("ERROR", "WARNING", "INFO", "DEBUG"):
            up = "WARNING"
        with self._lock:
            self.config["log_level"] = up
            self._save()
        return up

    def _compute_session_fp(self, client_ip: str) -> str:
        ua = request.headers.get("User-Agent", "")
        return hashlib.sha256(f"{ua}|{client_ip}".encode("utf-8", errors="ignore")).hexdigest()[:24]

    def bind_session_fingerprint(self):
        client_ip = request.remote_addr or "unknown"
        session["sentinel_fp"] = self._compute_session_fp(client_ip)

    def quarantine_ip(self, client_ip: str, duration_s: float):
        if duration_s <= 0 or not client_ip:
            return
        with self._lock:
            self._ip_quarantine[client_ip] = time.time() + float(duration_s)

    def is_quarantined(self, client_ip: str) -> bool:
        now = time.time()
        with self._lock:
            until = self._ip_quarantine.get(client_ip)
            if not until:
                return False
            if now >= until:
                self._ip_quarantine.pop(client_ip, None)
                return False
            return True

    def clear_quarantine(self) -> int:
        with self._lock:
            n = len(self._ip_quarantine)
            self._ip_quarantine.clear()
            return n

    def check_rate_limit(self, client_ip: str, is_mutation: bool) -> bool:
        now = time.time()
        window = 10.0
        tier = SECURITY_TIERS[self.get_security_level()]
        limit = tier["mut_limit"] if is_mutation else tier["read_limit"]
        key = f"{client_ip}:{'m' if is_mutation else 'r'}"
        with self._lock:
            q = self._rate_buckets[key]
            while q and (now - q[0]) > window:
                q.popleft()
            if len(q) >= limit:
                self.blocked_count += 1
                return False
            q.append(now)
            return True

    def is_authorized(self, client_ip: str, path: str, method: str) -> tuple[bool, str]:
        # Public read / auth / health endpoints
        if path in ("/login", "/logout", "/favicon.ico", "/api/v1/security/login", "/api/v1/security/status", "/api/v1/system/healthz"):
            return True, "public"

        # Allow ESP32-WROOM / ESP32-CAM on LAN to post hardware events
        if path == "/api/v1/event" and method == "POST" and self.config.get("trusted_lan_events", True):
            return True, "lan_event"

        # Check API Key header
        api_hdr = request.headers.get("X-Sentinel-API-Key", "")
        if api_hdr and hmac.compare_digest(api_hdr, self.config.get("api_key", "")):
            return True, "api_key"

        # Loopback trust unless lock_localhost is enabled
        if self.is_loopback(client_ip) and not self.config.get("lock_localhost", False):
            return True, "loopback"

        is_mut = method in ("POST", "PUT", "DELETE", "PATCH") or any(path.startswith(p) for p in MUTATION_PREFIXES)

        # Authenticated session cookie
        if session.get("sentinel_auth") is True:
            if session.get("auth_role") == "user" and is_mut:
                return False, "admin_required"
            return True, "session"

        # Allow read-only GET dashboard assets when no PIN is configured on loopback;
        # require auth for all remote mutations and when locked
        if not is_mut and self.is_loopback(client_ip) and not self.config.get("lock_localhost", False):
            return True, "loopback_read"

        if not self.has_pin() and self.is_loopback(client_ip):
            return True, "loopback_no_pin"

        return False, "unauthorized"

    def get_public_status(self) -> dict:
        key = self.config.get("api_key", "")
        masked_key = f"{key[:6]}...{key[-4:]}" if len(key) > 10 else "configured"
        lvl = self.get_security_level()
        tier = SECURITY_TIERS[lvl]
        return {
            "pin_configured": self.has_pin(),
            "lock_localhost": bool(self.config.get("lock_localhost", False)),
            "security_level": lvl,
            "log_level": self.config.get("log_level", "WARNING"),
            "api_key_preview": masked_key,
            "blocked_requests": self.blocked_count,
            "honeypot_trips": self.honeypot_trips,
            "quarantined_ips": list(self._ip_quarantine.keys()),
            "session_hijacks_blocked": self.session_hijacks_blocked,
            "session_fingerprint_active": bool(tier["session_fp"]),
            "protocol_bench_safe": True,
            "rate_limiter": f"{lvl.upper()} ({tier['mut_limit']} mut / {tier['read_limit']} read per 10s)",
            "headers_hardened": True,
            "path_guard": True,
            "secret_masking": True,
        }


def is_safe_id(val: str | None) -> bool:
    return bool(val and SAFE_ID_RE.match(val))


def is_safe_filename(val: str | None) -> bool:
    if not val or ".." in val or "/" in val or "\\" in val or "\x00" in val:
        return False
    return bool(SAFE_FILENAME_RE.match(val))


def mask_notification_secrets(cfg: dict) -> dict:
    """Return a deep-ish copy of notification config with sensitive tokens masked."""
    out = json.loads(json.dumps(cfg))
    secret_fields = ("bot_token", "secret", "app_token", "user_key", "api_key", "password")
    for pcfg in out.get("providers", {}).values():
        if not isinstance(pcfg, dict):
            continue
        for k in secret_fields:
            v = pcfg.get(k)
            if isinstance(v, str) and len(v) > 4:
                pcfg[k] = "***" + v[-4:]
    return out


def strip_masked_secrets(patch: dict) -> dict:
    """Prevent UI saves with '***xxxx' masked placeholders from overwriting real secrets."""
    cleaned = json.loads(json.dumps(patch))
    secret_fields = ("bot_token", "secret", "app_token", "user_key", "api_key", "password")
    for pcfg in cleaned.get("providers", {}).values():
        if not isinstance(pcfg, dict):
            continue
        for k in secret_fields:
            v = pcfg.get(k)
            if isinstance(v, str) and v.startswith("***"):
                pcfg.pop(k, None)
    return cleaned


security_guard = SecurityGuard()


def init_app_security(app, audit_cb=None):
    """Attach Flask security secret, 16 MB upload cap, rate limiter, auth guard, and headers."""
    app.secret_key = security_guard.config["flask_secret"]
    app.config["MAX_CONTENT_LENGTH"] = 16 * 1024 * 1024
    app.config["SESSION_COOKIE_HTTPONLY"] = True
    app.config["SESSION_COOKIE_SAMESITE"] = "Lax"

    @app.before_request
    def _security_before_request():
        client_ip = request.remote_addr or "unknown"
        path = request.path or "/"
        method = request.method or "GET"

        # Honeypot tripwire paths
        lower_path = path.lower()
        if any(lower_path.startswith(hp) for hp in HONEYPOT_PATHS):
            security_guard.honeypot_trips += 1
            security_guard.blocked_count += 1
            tier = SECURITY_TIERS[security_guard.get_security_level()]
            is_test_probe = request.headers.get("X-Test-Honeypot") == "1"
            if tier["honeypot_ban_s"] > 0 and (not security_guard.is_loopback(client_ip) or is_test_probe):
                if not security_guard.is_loopback(client_ip):
                    security_guard.quarantine_ip(client_ip, tier["honeypot_ban_s"])
            if audit_cb:
                audit_cb("security", "HONEYPOT_TRIPPED", client_ip, f"{method} {path}")
            return jsonify({"ok": False, "error": "Forbidden (honeypot tripwire)"}), 403

        # Quarantine check (never block loopback admin recovery unless quarantined)
        if not security_guard.is_loopback(client_ip) and security_guard.is_quarantined(client_ip):
            security_guard.blocked_count += 1
            return jsonify({"ok": False, "error": "IP quarantined by Sentinel Zero-Trust SOC"}), 403

        # Path traversal quick reject
        if ".." in path or "\x00" in path:
            security_guard.blocked_count += 1
            if audit_cb:
                audit_cb("security", "path_traversal_blocked", client_ip, path)
            return jsonify({"ok": False, "error": "Invalid path"}), 400

        # Session fingerprint verification (MEDIUM / MAXX tiers)
        tier = SECURITY_TIERS[security_guard.get_security_level()]
        if tier["session_fp"] and session.get("sentinel_auth") is True:
            expected_fp = security_guard._compute_session_fp(client_ip)
            cur_fp = session.get("sentinel_fp")
            if cur_fp and not hmac.compare_digest(cur_fp, expected_fp):
                session.clear()
                security_guard.session_hijacks_blocked += 1
                security_guard.blocked_count += 1
                if audit_cb:
                    audit_cb("security", "SESSION_HIJACK_BLOCKED", client_ip, path)
                return jsonify({"ok": False, "error": "Session fingerprint mismatch", "code": "SESSION_HIJACK"}), 401

        # Rate limiting (exempt authenticated Testing Tab Protocol Bench mutations from lockout)
        is_mut = method in ("POST", "PUT", "DELETE", "PATCH")
        if path != "/api/testing/simulate" and not security_guard.check_rate_limit(client_ip, is_mut):
            if audit_cb:
                audit_cb("security", "rate_limit_blocked", client_ip, f"{method} {path}")
            return jsonify({"ok": False, "error": "Rate limit exceeded"}), 429

        # Authorization check for mutations / locked mode
        ok, reason = security_guard.is_authorized(client_ip, path, method)
        if not ok:
            security_guard.blocked_count += 1
            if audit_cb:
                audit_cb("security", "unauthorized_blocked", client_ip, f"{method} {path} ({reason})")
            if reason == "admin_required":
                return jsonify({"ok": False, "error": "Admin role required for this action", "code": "ADMIN_REQUIRED"}), 403
            if method == "GET" and not path.startswith("/api/") and path != "/live":
                return redirect("/login")
            return jsonify({"ok": False, "error": "Authentication required", "code": "AUTH_REQUIRED"}), 401

    @app.after_request
    def _security_after_request(resp):
        resp.headers["X-Content-Type-Options"] = "nosniff"
        resp.headers["X-Frame-Options"] = "DENY"
        resp.headers["Referrer-Policy"] = "strict-origin-when-cross-origin"
        resp.headers["Permissions-Policy"] = "camera=(), microphone=(), geolocation=()"
        resp.headers["Cross-Origin-Opener-Policy"] = "same-origin"
        resp.headers["Cross-Origin-Resource-Policy"] = "same-origin"
        resp.headers["X-Permitted-Cross-Domain-Policies"] = "none"
        resp.headers["Content-Security-Policy"] = (
            "default-src 'self' 'unsafe-inline' 'unsafe-eval' data: blob: https://cdnjs.cloudflare.com; "
            "img-src 'self' data: blob: http: https:; "
            "connect-src 'self' http: https:; "
            "frame-ancestors 'none';"
        )
        if (request.path or "").startswith("/api/"):
            resp.headers["Cache-Control"] = "no-store"
        return resp
