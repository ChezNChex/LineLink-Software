#!/usr/bin/env python3
"""LineLink gateway.

Receives telemetry from the signs over plain HTTP(S) POST, stores it in SQLite
for Grafana, and hands configuration changes and commands back to the signs in
the response. Also serves a small control page that is embedded in the Grafana
dashboard.

Standard library only. Configuration through environment variables:

  LINELINK_DEVICE_TOKEN    master secret the per-sign tokens are derived from
                           (required, >= 16 chars). Print a sign's token with
                           `python3 gateway.py token <device-id>`.
  LINELINK_ADMIN_TOKEN     secret for the management API (required, >= 16 chars)
  LINELINK_DB              database file (default /data/linelink.db)
  LINELINK_PORT            listen port (default 8080)
  LINELINK_BIND            listen address (default 0.0.0.0)
  LINELINK_RETENTION_DAYS  days of telemetry to keep (default 90)
  LINELINK_FRAME_ANCESTORS origins allowed to embed the control page
                           (default http://localhost:3000)
  LINELINK_MAX_DEVICES     most signs that may register (default 200)
"""

import hashlib
import hmac
import json
import os
import re
import sqlite3
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

MAX_BODY = 16 * 1024
DEVICE_ID_RE = re.compile(r"[A-Za-z0-9_-]{1,32}")
COMMANDS = ("reboot", "logs", "chg_stop", "chg_resume", "locate")
COMMAND_TTL_S = 24 * 3600
MAX_PENDING_COMMANDS = 5
# The firmware buffers at most 400 bytes of events, 5 bytes each at the least.
MAX_EVENTS_PER_REPORT = 80
MAX_LOG_ROWS_PER_DEVICE = 200
MAX_CONNECTIONS = 256
# Seconds a client gets to send its whole request.
REQUEST_DEADLINE_S = 10
# Per sign: a burst of this many requests, refilled one per RATE_REFILL_S.
RATE_BURST = 20
RATE_REFILL_S = 10
MAX_TELEMETRY_ROWS_PER_DEVICE = 50000
# The firmware's JSON parser accepts integers of at most nine digits.
MAX_WIRE_INT = 999999999
# Command ids are seconds since this instant, so they keep increasing even if
# the database is recreated while signs remember the last id they executed.
COMMAND_ID_EPOCH = 1700000000

# Mirrors SignConfig / sanitizeConfig() in components/data/signConfig.cpp.
# key: (default, min, max)
CONFIG_FIELDS = {
    "stop_id": (411, 1, 999999),
    "poll_near_s": (120, 30, 3600),
    "poll_mid_s": (180, 30, 3600),
    "poll_far_s": (600, 30, 7200),
    "eta_near_min": (10, 1, 120),
    "eta_far_min": (15, 1, 240),
    "svc_start_min": (240, 0, 1439),
    "svc_end_min": (1380, 0, 1439),
    "sunday_off": (1, 0, 1),
    "offhours_checkin_s": (21600, 300, 86400),
    "radio_off_s": (1800, 300, 86400),
    "report_every": (1, 1, 100),
    "log_level": (3, 1, 4),
    "charge_ma": (1000, 250, 2500),
    "batt_low_mv": (3400, 3000, 3800),
    "batt_ok_mv": (3600, 3100, 4100),
    "gps_every_h": (0, 0, 168),
}

# Battery charger (LTC4015). Millivolts, milliamps; tbat in tenths of a degree C.
CHARGER_FIELDS = (
    "chg", "chg_ma", "chg_alarm", "chg_hold", "chg_rst", "vbat", "ibat", "vin", "iin", "vsys",
    "tdie", "chg_st", "tbat",
)

# GPS fix: lat/lon in millionths of a degree, accuracy in metres, gps_ts = Unix time of the fix.
GPS_FIELDS = ("lat", "lon", "gps_acc", "gps_ts", "gps_ttf", "gps_sats")

# Telemetry JSON key -> column. Everything is an integer unless listed in TEXT_FIELDS.
TELEMETRY_FIELDS = (
    "fw", "boot", "wake", "rst", "awake_ms", "last_awake_ms", "sleep_s", "sleep_why", "radio_off",
    "report_every",
    "in_service", "fetch_ok", "http", "fetch_ms", "reg_ms", "n", "route", "eta", "fails",
    "wdt", "missed", "rsrp", "rsrq10", "mv", "psm", "sd_ok", "log_drop", "heap", "cfg_v",
    "ack",
) + CHARGER_FIELDS + GPS_FIELDS
TEXT_FIELDS = {"fw": 24, "rst": 16, "sleep_why": 24, "route": 16}

SCHEMA = """
CREATE TABLE IF NOT EXISTS devices (
    device_id      TEXT PRIMARY KEY,
    first_seen     INTEGER NOT NULL,
    last_seen      INTEGER NOT NULL,
    fw             TEXT,
    cfg_version    INTEGER NOT NULL DEFAULT 0,
    cfg_json       TEXT NOT NULL DEFAULT '{}',
    reported_cfg_v INTEGER
);
CREATE TABLE IF NOT EXISTS telemetry (
    id            INTEGER PRIMARY KEY,
    ts            INTEGER NOT NULL,
    device_id     TEXT NOT NULL,
    device_ts     INTEGER,
    fw            TEXT,
    boot          INTEGER,
    wake          INTEGER,
    rst           TEXT,
    awake_ms      INTEGER,
    last_awake_ms INTEGER,
    sleep_s       INTEGER,
    sleep_why     TEXT,
    radio_off     INTEGER,
    report_every  INTEGER,
    in_service    INTEGER,
    fetch_ok      INTEGER,
    http          INTEGER,
    fetch_ms      INTEGER,
    reg_ms        INTEGER,
    n             INTEGER,
    route         TEXT,
    eta           INTEGER,
    fails         INTEGER,
    wdt           INTEGER,
    missed        INTEGER,
    rsrp          INTEGER,
    rsrq10        INTEGER,
    mv            INTEGER,
    psm           INTEGER,
    sd_ok         INTEGER,
    log_drop      INTEGER,
    heap          INTEGER,
    cfg_v         INTEGER,
    ack           INTEGER,
    chg           INTEGER,
    chg_ma        INTEGER,
    chg_alarm     INTEGER,
    chg_hold      INTEGER,
    chg_rst       INTEGER,
    vbat          INTEGER,
    ibat          INTEGER,
    vin           INTEGER,
    iin           INTEGER,
    vsys          INTEGER,
    tdie          INTEGER,
    chg_st        INTEGER,
    tbat          INTEGER,
    lat           INTEGER,
    lon           INTEGER,
    gps_acc       INTEGER,
    gps_ts        INTEGER,
    gps_ttf       INTEGER,
    gps_sats      INTEGER
);
CREATE INDEX IF NOT EXISTS telemetry_device_ts ON telemetry (device_id, ts);
CREATE TABLE IF NOT EXISTS events (
    id        INTEGER PRIMARY KEY,
    ts        INTEGER NOT NULL,
    device_id TEXT NOT NULL,
    message   TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS events_device_ts ON events (device_id, ts);
CREATE TABLE IF NOT EXISTS logs (
    id        INTEGER PRIMARY KEY,
    ts        INTEGER NOT NULL,
    device_id TEXT NOT NULL,
    cmd_id    INTEGER,
    off       INTEGER,
    text      TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS logs_device_ts ON logs (device_id, ts);
CREATE TABLE IF NOT EXISTS commands (
    id         INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id  TEXT NOT NULL,
    cmd        TEXT NOT NULL,
    status     TEXT NOT NULL DEFAULT 'pending',
    created_ts INTEGER NOT NULL,
    sent_ts    INTEGER,
    acked_ts   INTEGER
);
CREATE INDEX IF NOT EXISTS commands_device ON commands (device_id, status);
"""


class ApiError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status
        self.message = message


def default_config():
    return {key: spec[0] for key, spec in CONFIG_FIELDS.items()}


def clean_config(values):
    """Return a full, clamped configuration. Raises ApiError on bad input."""
    if not isinstance(values, dict):
        raise ApiError(400, "configuration must be an object")
    config = default_config()
    for key, value in values.items():
        if key not in CONFIG_FIELDS:
            raise ApiError(400, "unknown configuration key: %s" % key)
        if isinstance(value, bool) or not isinstance(value, int):
            raise ApiError(400, "%s must be an integer" % key)
        _, low, high = CONFIG_FIELDS[key]
        if value < low or value > high:
            raise ApiError(400, "%s must be between %d and %d" % (key, low, high))
        config[key] = value
    if config["eta_far_min"] < config["eta_near_min"]:
        raise ApiError(400, "eta_far_min must not be smaller than eta_near_min")
    return config


def as_int(value):
    """Integer from untrusted JSON, None when it is not a sane integer."""
    if isinstance(value, bool) or not isinstance(value, int):
        return None
    if value < -(2 ** 31) or value >= 2 ** 32:
        return None
    return value


def as_text(value, limit):
    if not isinstance(value, str):
        return None
    # Lone surrogates from "\ud800" style escapes cannot be stored or logged.
    return value.encode("utf-8", "replace").decode("utf-8")[:limit]


def valid_device_id(value):
    return isinstance(value, str) and DEVICE_ID_RE.fullmatch(value) is not None


def device_token(master, device_id):
    """Token of one sign: a holder can only speak for that sign."""
    digest = hmac.new(master.encode("utf-8"), device_id.encode("utf-8"), hashlib.sha256)
    return digest.hexdigest()[:32]


class Store:
    """All database access. One connection, serialised with a lock."""

    def __init__(self, path, retention_days=90, max_devices=200):
        self.max_devices = max_devices
        self.lock = threading.Lock()
        self.retention_s = retention_days * 86400
        self.last_prune = 0
        self.db = sqlite3.connect(path, check_same_thread=False, isolation_level=None)
        self.db.row_factory = sqlite3.Row
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.execute("PRAGMA synchronous=NORMAL")
        self.db.executescript(SCHEMA)
        # Columns added after the first release.
        columns = [row[1] for row in self.db.execute("PRAGMA table_info(telemetry)")]
        for column in ("radio_off", "report_every") + CHARGER_FIELDS + GPS_FIELDS:
            if column not in columns:
                self.db.execute("ALTER TABLE telemetry ADD COLUMN %s INTEGER" % column)

    # -- helpers ---------------------------------------------------------

    def _device(self, device_id):
        return self.db.execute(
            "SELECT * FROM devices WHERE device_id = ?", (device_id,)).fetchone()

    def _require_device(self, device_id):
        row = self._device(device_id)
        if row is None:
            raise ApiError(404, "unknown device")
        return row

    @staticmethod
    def _config_of(row):
        try:
            stored = json.loads(row["cfg_json"])
        except ValueError:
            stored = {}
        config = default_config()
        for key, (_, low, high) in CONFIG_FIELDS.items():
            value = stored.get(key) if isinstance(stored, dict) else None
            if isinstance(value, int) and not isinstance(value, bool) and low <= value <= high:
                config[key] = value
        return config

    def _expire_commands(self, device_id, now):
        self.db.execute(
            "UPDATE commands SET status = 'expired' "
            "WHERE device_id = ? AND status IN ('pending', 'sent') AND created_ts < ?",
            (device_id, now - COMMAND_TTL_S))

    def _prune(self, now):
        if now - self.last_prune < 3600:
            return
        self.last_prune = now
        cutoff = now - self.retention_s
        for table in ("telemetry", "events", "logs"):
            self.db.execute("DELETE FROM %s WHERE ts < ?" % table, (cutoff,))
        self.db.execute(
            "DELETE FROM commands WHERE created_ts < ? AND status != 'pending'", (cutoff,))
        # A sign (or someone holding its token) must not fill the disk.
        for row in self.db.execute(
                "SELECT device_id FROM telemetry GROUP BY device_id HAVING COUNT(*) > ?",
                (MAX_TELEMETRY_ROWS_PER_DEVICE,)).fetchall():
            self.db.execute(
                "DELETE FROM telemetry WHERE device_id = ? AND id NOT IN "
                "(SELECT id FROM telemetry WHERE device_id = ? ORDER BY id DESC LIMIT ?)",
                (row[0], row[0], MAX_TELEMETRY_ROWS_PER_DEVICE))

    # -- device facing ---------------------------------------------------

    def telemetry(self, device_id, body, now=None):
        """Store a report and build the answer for the sign."""
        now = int(now if now is not None else time.time())
        with self.lock:
            self.db.execute("BEGIN IMMEDIATE")
            try:
                answer = self._telemetry(device_id, body, now)
                self._prune(now)
                self.db.execute("COMMIT")
                return answer
            except BaseException:
                self.db.execute("ROLLBACK")
                raise

    def _telemetry(self, device_id, body, now):
        values = {}
        for key in TELEMETRY_FIELDS:
            if key in TEXT_FIELDS:
                values[key] = as_text(body.get(key), TEXT_FIELDS[key])
            else:
                values[key] = as_int(body.get(key))

        reported = values["cfg_v"]
        if reported is not None and not 0 <= reported <= MAX_WIRE_INT:
            reported = values["cfg_v"] = None

        if self._device(device_id) is None:
            count = self.db.execute("SELECT COUNT(*) FROM devices").fetchone()[0]
            if count >= self.max_devices:
                raise ApiError(403, "device limit reached")

        self.db.execute(
            "INSERT INTO devices (device_id, first_seen, last_seen, fw, reported_cfg_v) "
            "VALUES (?, ?, ?, ?, ?) "
            "ON CONFLICT(device_id) DO UPDATE SET last_seen = excluded.last_seen, "
            "fw = excluded.fw, reported_cfg_v = excluded.reported_cfg_v",
            (device_id, now, now, values["fw"], values["cfg_v"]))

        columns = ["ts", "device_id", "device_ts"] + list(TELEMETRY_FIELDS)
        params = [now, device_id, as_int(body.get("ts"))] + [values[k] for k in TELEMETRY_FIELDS]
        self.db.execute(
            "INSERT INTO telemetry (%s) VALUES (%s)" % (
                ", ".join(columns), ", ".join("?" * len(columns))), params)

        events = as_text(body.get("ev"), 1024) or ""
        for message in events.split(";")[:MAX_EVENTS_PER_REPORT]:
            message = message.strip()
            if message:
                self.db.execute(
                    "INSERT INTO events (ts, device_id, message) VALUES (?, ?, ?)",
                    (now, device_id, message[:200]))

        # Commands: acknowledge what the sign executed, expire stale ones.
        ack = values["ack"] or 0
        if ack > 0:
            self.db.execute(
                "UPDATE commands SET status = 'acked', acked_ts = ? "
                "WHERE device_id = ? AND id <= ? AND status = 'sent'",
                (now, device_id, ack))
        self._expire_commands(device_id, now)

        device = self._device(device_id)
        if device["cfg_version"] == 0:
            # Nothing was ever configured here (new sign, or a new database):
            # leave the sign's own settings alone by echoing its version.
            answer = {"ok": 1, "cfg_v": reported if reported is not None else 0}
        else:
            answer = {"ok": 1, "cfg_v": device["cfg_version"]}
            if reported != device["cfg_version"]:
                answer["cfg"] = self._config_of(device)

        command = self.db.execute(
            "SELECT id, cmd FROM commands WHERE device_id = ? AND id > ? "
            "AND status IN ('pending', 'sent') ORDER BY id LIMIT 1",
            (device_id, ack)).fetchone()
        if command is not None:
            answer["cmd"] = command["cmd"]
            answer["cmd_id"] = command["id"]
            self.db.execute(
                "UPDATE commands SET status = 'sent', sent_ts = COALESCE(sent_ts, ?) "
                "WHERE id = ?", (now, command["id"]))

        return answer

    def log_chunk(self, device_id, body, now=None):
        now = int(now if now is not None else time.time())
        text = as_text(body.get("text"), 4096)
        if text is None:
            raise ApiError(400, "text missing")
        with self.lock:
            if self._device(device_id) is None:
                raise ApiError(404, "unknown device")
            self.db.execute(
                "INSERT INTO logs (ts, device_id, cmd_id, off, text) VALUES (?, ?, ?, ?, ?)",
                (now, device_id, as_int(body.get("cmd_id")), as_int(body.get("off")), text))
            self.db.execute(
                "DELETE FROM logs WHERE device_id = ? AND id NOT IN "
                "(SELECT id FROM logs WHERE device_id = ? ORDER BY id DESC LIMIT ?)",
                (device_id, device_id, MAX_LOG_ROWS_PER_DEVICE))
        return {"ok": 1}

    # -- management ------------------------------------------------------

    def devices(self):
        with self.lock:
            rows = self.db.execute("SELECT * FROM devices ORDER BY device_id").fetchall()
            return [self._summary(row) for row in rows]

    def _summary(self, row):
        last = self.db.execute(
            "SELECT * FROM telemetry WHERE device_id = ? ORDER BY ts DESC, id DESC LIMIT 1",
            (row["device_id"],)).fetchone()
        return {
            "device_id": row["device_id"],
            "first_seen": row["first_seen"],
            "last_seen": row["last_seen"],
            "fw": row["fw"],
            "cfg_version": row["cfg_version"],
            "reported_cfg_v": row["reported_cfg_v"],
            "config": self._config_of(row),
            "last": dict(last) if last is not None else None,
        }

    def device(self, device_id):
        with self.lock:
            row = self._require_device(device_id)
            summary = self._summary(row)
            summary["commands"] = [dict(r) for r in self.db.execute(
                "SELECT id, cmd, status, created_ts, sent_ts, acked_ts FROM commands "
                "WHERE device_id = ? ORDER BY id DESC LIMIT 10", (device_id,))]
            last = summary["last"] or {}
            summary["last_ack"] = last.get("ack") or 0
            summary["events"] = [dict(r) for r in self.db.execute(
                "SELECT ts, message FROM events WHERE device_id = ? "
                "ORDER BY ts DESC, id DESC LIMIT 20", (device_id,))]
            return summary

    def set_config(self, device_id, changes):
        with self.lock:
            row = self._require_device(device_id)
            if not isinstance(changes, dict):
                raise ApiError(400, "configuration must be an object")
            merged = self._config_of(row)
            merged.update(changes)
            config = clean_config(merged)
            # The version only has to differ from what the sign runs for the
            # sign to pick the change up; it is never derived from sign input.
            version = row["cfg_version"] % MAX_WIRE_INT + 1
            if version == row["reported_cfg_v"]:
                version = version % MAX_WIRE_INT + 1
            self.db.execute(
                "UPDATE devices SET cfg_json = ?, cfg_version = ? WHERE device_id = ?",
                (json.dumps(config, sort_keys=True), version, device_id))
            return {"cfg_version": version, "config": config}

    def add_command(self, device_id, cmd, now=None):
        now = int(now if now is not None else time.time())
        if cmd not in COMMANDS:
            raise ApiError(400, "unknown command, use one of: %s" % ", ".join(COMMANDS))
        with self.lock:
            self._require_device(device_id)
            self._expire_commands(device_id, now)
            pending = self.db.execute(
                "SELECT COUNT(*) FROM commands WHERE device_id = ? "
                "AND status IN ('pending', 'sent')", (device_id,)).fetchone()[0]
            if pending >= MAX_PENDING_COMMANDS:
                raise ApiError(409, "too many commands are already waiting for this sign")
            highest = self.db.execute("SELECT COALESCE(MAX(id), 0) FROM commands").fetchone()[0]
            command_id = max(now - COMMAND_ID_EPOCH, highest + 1, 1)
            if command_id > MAX_WIRE_INT:
                raise ApiError(500, "command id space exhausted")
            self.db.execute(
                "INSERT INTO commands (id, device_id, cmd, created_ts) VALUES (?, ?, ?, ?)",
                (command_id, device_id, cmd, now))
            return {"id": command_id, "cmd": cmd, "status": "pending"}

    def logs(self, device_id, limit):
        with self.lock:
            self._require_device(device_id)
            rows = self.db.execute(
                "SELECT ts, cmd_id, off, text FROM logs WHERE device_id = ? "
                "ORDER BY id DESC LIMIT ?", (device_id, limit)).fetchall()
            return [dict(r) for r in reversed(rows)]


def token_ok(given, expected):
    if not isinstance(given, str) or not expected:
        return False
    try:
        return hmac.compare_digest(given.encode("utf-8"), expected.encode("utf-8"))
    except UnicodeEncodeError:
        return False


class RateLimiter:
    """Token bucket per key, in memory."""

    def __init__(self, burst=RATE_BURST, refill_s=RATE_REFILL_S):
        self.burst = burst
        self.refill_s = refill_s
        self.lock = threading.Lock()
        self.buckets = {}

    def allow(self, key, now=None):
        now = time.monotonic() if now is None else now
        with self.lock:
            tokens, stamp = self.buckets.get(key, (float(self.burst), now))
            tokens = min(float(self.burst), tokens + (now - stamp) / self.refill_s)
            if tokens < 1.0:
                self.buckets[key] = (tokens, now)
                return False
            self.buckets[key] = (tokens - 1.0, now)
            return True


class GatewayServer(ThreadingHTTPServer):
    """Refuses connections beyond MAX_CONNECTIONS instead of growing without bound."""

    request_queue_size = 128
    daemon_threads = True

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self._live = 0
        self._live_lock = threading.Lock()

    def process_request(self, request, client_address):
        with self._live_lock:
            if self._live >= MAX_CONNECTIONS:
                self.shutdown_request(request)
                return
            self._live += 1
        try:
            super().process_request(request, client_address)
        except Exception:
            with self._live_lock:
                self._live -= 1
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            with self._live_lock:
                self._live -= 1


def make_handler(store, master_token, admin_token, frame_ancestors, admin_html):
    limiter = RateLimiter()

    class Handler(BaseHTTPRequestHandler):
        server_version = "LineLinkGateway/1"
        protocol_version = "HTTP/1.1"
        timeout = REQUEST_DEADLINE_S  # Per socket read; the body has an overall deadline.

        # -- plumbing ------------------------------------------------------

        def version_string(self):
            return "LineLinkGateway"

        def log_message(self, fmt, *args):
            # The request line is attacker controlled: keep it on one line.
            text = "".join(c if 32 <= ord(c) < 127 else "?" for c in fmt % args)
            sys.stderr.write("%s %s %s\n" % (
                time.strftime("%Y-%m-%dT%H:%M:%S"), self.client_address[0], text[:300]))

        def _send(self, status, payload, content_type="application/json"):
            if isinstance(payload, (dict, list)):
                data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
            else:
                data = payload
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            # The signs need an explicit length to receive the body.
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)
            self.close_connection = True

        def _send_quietly(self, status, payload):
            try:
                self._send(status, payload)
            except OSError:
                self.close_connection = True  # The client is gone.

        def _json_body(self):
            try:
                length = int(self.headers.get("Content-Length", ""))
            except ValueError:
                raise ApiError(411, "Content-Length required")
            if length < 0 or length > MAX_BODY:
                raise ApiError(413, "request too large")
            # One deadline for the whole body, so a client trickling bytes
            # cannot hold a connection open.
            deadline = time.monotonic() + REQUEST_DEADLINE_S
            chunks = []
            received = 0
            while received < length:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise ApiError(408, "request took too long")
                self.connection.settimeout(remaining)
                try:
                    chunk = self.rfile.read1(min(4096, length - received))
                except TimeoutError:
                    raise ApiError(408, "request took too long")
                if not chunk:
                    raise ApiError(400, "incomplete request")
                chunks.append(chunk)
                received += len(chunk)
            raw = b"".join(chunks)
            try:
                body = json.loads(raw.decode("utf-8"))
            except (ValueError, UnicodeDecodeError):
                raise ApiError(400, "invalid JSON")
            if not isinstance(body, dict):
                raise ApiError(400, "JSON object expected")
            return body

        def _require_admin(self):
            header = self.headers.get("Authorization", "")
            if not header.startswith("Bearer ") or not token_ok(header[7:], admin_token):
                raise ApiError(401, "admin token required")

        def _device_auth(self, body):
            device_id = body.get("id")
            if not valid_device_id(device_id):
                raise ApiError(400, "invalid device id")
            if not token_ok(body.get("tok"), device_token(master_token, device_id)):
                raise ApiError(401, "bad device token")
            if not limiter.allow(device_id):
                raise ApiError(429, "too many requests from this sign")
            return device_id

        def _dispatch(self, method):
            try:
                url = urlparse(self.path)
                parts = [p for p in url.path.split("/") if p]
                self._route(method, parts, parse_qs(url.query))
            except ApiError as error:
                self._send_quietly(error.status, {"error": error.message})
            except (TimeoutError, OSError):
                self.close_connection = True
            except Exception as error:  # Never let one request take the server down.
                self.log_message("unhandled error: %r", error)
                self._send_quietly(500, {"error": "internal error"})

        def do_GET(self):
            self._dispatch("GET")

        def do_POST(self):
            self._dispatch("POST")

        def do_PUT(self):
            self._dispatch("PUT")

        # -- routes --------------------------------------------------------

        def _route(self, method, parts, query):
            if method == "GET" and parts == ["healthz"]:
                return self._send(200, {"ok": 1})

            if method == "GET" and urlparse(self.path).path in ("/", "/admin"):
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(admin_html)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("X-Content-Type-Options", "nosniff")
                self.send_header("Referrer-Policy", "no-referrer")
                self.send_header(
                    "Content-Security-Policy",
                    "default-src 'self'; script-src 'unsafe-inline'; "
                    "style-src 'unsafe-inline'; frame-ancestors 'self' %s" % frame_ancestors)
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(admin_html)
                self.close_connection = True
                return None

            if parts[:2] != ["api", "v1"]:
                raise ApiError(404, "not found")
            api = parts[2:]

            # Device facing
            if method == "POST" and api == ["telemetry"]:
                body = self._json_body()
                device_id = self._device_auth(body)
                return self._send(200, store.telemetry(device_id, body))
            if method == "POST" and api == ["log"]:
                body = self._json_body()
                device_id = self._device_auth(body)
                return self._send(200, store.log_chunk(device_id, body))

            # Management
            if api[:1] == ["devices"]:
                self._require_admin()
                if method == "GET" and len(api) == 1:
                    return self._send(200, store.devices())
                if len(api) >= 2 and not valid_device_id(api[1]):
                    raise ApiError(400, "invalid device id")
                if method == "GET" and len(api) == 2:
                    return self._send(200, store.device(api[1]))
                if method == "PUT" and len(api) == 3 and api[2] == "config":
                    return self._send(200, store.set_config(api[1], self._json_body()))
                if method == "POST" and len(api) == 3 and api[2] == "commands":
                    cmd = self._json_body().get("cmd")
                    if not isinstance(cmd, str):
                        raise ApiError(400, "cmd missing")
                    return self._send(201, store.add_command(api[1], cmd))
                if method == "GET" and len(api) == 3 and api[2] == "logs":
                    try:
                        limit = int(query.get("limit", ["50"])[0])
                    except ValueError:
                        raise ApiError(400, "limit must be a number")
                    return self._send(200, store.logs(api[1], max(1, min(limit, 500))))

            raise ApiError(404, "not found")

    return Handler


def require_secret(name):
    value = os.environ.get(name, "")
    if len(value) < 16 or value.lower().startswith("change"):
        sys.exit("%s must be set to a secret of at least 16 characters" % name)
    return value


def env_int(name, default, minimum):
    try:
        value = int(os.environ.get(name, str(default)))
    except ValueError:
        sys.exit("%s must be a whole number" % name)
    if value < minimum:
        sys.exit("%s must be at least %d" % (name, minimum))
    return value


def main():
    master_token = require_secret("LINELINK_DEVICE_TOKEN")

    if len(sys.argv) == 3 and sys.argv[1] == "token":
        if not valid_device_id(sys.argv[2]):
            sys.exit("device id: 1 to 32 letters, digits, '-' or '_'")
        print(device_token(master_token, sys.argv[2]))
        return
    if len(sys.argv) > 1:
        sys.exit("usage: gateway.py [token <device-id>]")

    admin_token = require_secret("LINELINK_ADMIN_TOKEN")
    if master_token == admin_token:
        sys.exit("LINELINK_DEVICE_TOKEN and LINELINK_ADMIN_TOKEN must differ")

    frame_ancestors = os.environ.get("LINELINK_FRAME_ANCESTORS", "http://localhost:3000")
    if not re.fullmatch(r"[A-Za-z0-9:/.\-\[\]* ]*", frame_ancestors) or \
            "*" in frame_ancestors.replace("*.", ""):
        sys.exit("LINELINK_FRAME_ANCESTORS contains unexpected characters")

    here = os.path.dirname(os.path.abspath(__file__))
    with open(os.path.join(here, "admin.html"), "rb") as page:
        admin_html = page.read()

    store = Store(os.environ.get("LINELINK_DB", "/data/linelink.db"),
                  env_int("LINELINK_RETENTION_DAYS", 90, 1),
                  env_int("LINELINK_MAX_DEVICES", 200, 1))
    handler = make_handler(store, master_token, admin_token, frame_ancestors, admin_html)
    address = (os.environ.get("LINELINK_BIND", "0.0.0.0"),
               env_int("LINELINK_PORT", 8080, 1))
    server = GatewayServer(address, handler)
    sys.stderr.write("LineLink gateway listening on %s:%d\n" % address)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
