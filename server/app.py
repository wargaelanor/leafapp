#!/usr/bin/env python3
"""
LeafControl API — единый сервер для платы, PWA и Android-приложения.

Заменяет MQTT/OVMS-сервер: плата сама выходит на сервер (HTTP), телефон
ходит только на сервер. Команды доставляются через очередь + опрос платой.

Зависимостей нет: только стандартная библиотека Python 3.11+ и SQLite.
"""

import hashlib
import hmac
import json
import os
import re
import secrets
import shutil
import sqlite3
import threading
import time
from contextlib import contextmanager
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import ipaddress
from urllib.parse import urlparse, parse_qs

import xlsx as xl

DB_PATH = os.environ.get("LEAF_DB", "/data/leaf.db")
WEB_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web")
ADMIN_USER = os.environ.get("LEAF_ADMIN_USER", "admin")
ADMIN_PASSWORD = os.environ.get("LEAF_ADMIN_PASSWORD", "")
POLL_S = int(os.environ.get("LEAF_POLL_S", "10"))
# /api/samples returns at most this many points; longer windows come back
# decimated (every N-th row) instead of loading a year of telemetry in RAM.
SAMPLES_MAX = 4000
SESSION_DAYS = 30
# The board sends a short ping every 60 s; a full sync refreshes last_seen
# more often when the link is healthy. 45 s marked a healthy 60 s heartbeat
# as offline, so keep enough grace for one normal ping plus jitter.
ONLINE_WINDOW_S = 90

# 0x421 selector position published by the board ("sel"): the server page needs
# the same letters the board page shows, and the UDS answer is not part of the
# synced state.
GEAR_TEXT = {1: "P", 2: "R", 3: "N", 4: "D", 7: "Eco"}

# Публичный адрес этого сервера (для ссылок на прошивки и APK).
SERVER_BASE = os.environ.get("LEAF_SERVER_BASE", "https://leaf.controll.netcraze.pro")

# CAN-сессии платы (тестовый режим): файлы лежат рядом с базой и не теряются
# при перезапуске контейнера.
CAN_DIR = os.environ.get("LEAF_CAN_DIR", os.path.join(os.path.dirname(DB_PATH), "can"))

# Ссылка на Android-приложение (release-ассет проекта).
APP_REV = os.environ.get("LEAF_REV", "sync-classic-1")
APP_VERSION = "1.81"  # версия APK, доступная для скачивания
APP_NOTES = "Android 1.81: без фантомных зарядок/поездок, корректные единицы энергии и дедупликация серверных записей; синхронизация истории между сервером, платой и телефоном."

APK_URL = os.environ.get(
    "LEAF_APK_URL",
    "https://github.com/wargaelanor/leafapp/releases/download/android-v1.81/LeafControl-1.81-debug.apk",
)

# Команды, которые шлёт PWA (те же пути, что у платы).
PWA_COMMANDS = {
    "/hvac_on": "clim_on",
    "/hvac_off": "clim_off",
    "/lock": "lock",
    "/unlock": "unlock",
    "/charge_on": "charge_start",
    "/charge_off": "charge_stop",
    "/refresh": "refresh",
    "/lights": "lights",
    "/hornlights": "horn",
    "/rhloff": "lights",
}

db_lock = threading.Lock()

# Состояние дополнительного HTTP-порта для плат (SIM800 без TLS).
PLAIN_STATE = {"port": 0, "ok": False}

SCHEMA = """
CREATE TABLE IF NOT EXISTS users (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  username TEXT UNIQUE NOT NULL,
  pass_hash TEXT NOT NULL,
  role TEXT NOT NULL DEFAULT 'owner',
  created_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS sessions (
  token TEXT PRIMARY KEY,
  user_id INTEGER NOT NULL,
  created_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS devices (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  login TEXT UNIQUE NOT NULL,
  name TEXT,
  serial TEXT,
  fw TEXT,
  owner_id INTEGER,
  device_token TEXT UNIQUE NOT NULL,
  status TEXT NOT NULL DEFAULT 'pending',
  created_at INTEGER NOT NULL,
  last_seen INTEGER DEFAULT 0,
  last_link TEXT,
  last_rssi INTEGER,
  bus_age_s INTEGER,
  state_json TEXT,
  state_ts INTEGER DEFAULT 0
);
CREATE TABLE IF NOT EXISTS samples (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER NOT NULL,
  ts INTEGER NOT NULL,
  payload TEXT NOT NULL,
  spd REAL,
  pack_kw REAL,
  soc REAL,
  soh REAL,
  odo REAL,
  amb REAL,
  sim_kb REAL
);
CREATE INDEX IF NOT EXISTS samples_dev_ts ON samples(device_id, ts);
CREATE TABLE IF NOT EXISTS events (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER,
  kind TEXT NOT NULL,
  payload TEXT,
  ts INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS dev_sessions (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER NOT NULL,
  kind TEXT NOT NULL,
  started_at INTEGER,
  ended_at INTEGER,
  duration_s INTEGER,
  distance_km REAL,
  energy_kwh REAL,
  soc_start REAL,
  soc_end REAL,
  meta TEXT
);
CREATE INDEX IF NOT EXISTS ds_dev ON dev_sessions(device_id, ended_at);
-- Метки очистки истории. Запись с started_at <= cleared_at не должна
-- вернуться на сервер из очереди платы или из офлайн-кэша приложения.
CREATE TABLE IF NOT EXISTS history_clears (
  device_id INTEGER NOT NULL,
  kind TEXT NOT NULL,
  cleared_at INTEGER NOT NULL,
  PRIMARY KEY(device_id, kind)
);
CREATE TABLE IF NOT EXISTS commands (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER NOT NULL,
  user_id INTEGER,
  name TEXT NOT NULL,
  args TEXT,
  status TEXT NOT NULL DEFAULT 'queued',
  created_at INTEGER NOT NULL,
  delivered_at INTEGER,
  acked_at INTEGER,
  result TEXT
);
CREATE INDEX IF NOT EXISTS cmd_dev ON commands(device_id, status);
CREATE TABLE IF NOT EXISTS schedules (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER NOT NULL,
  user_id INTEGER,
  kind TEXT NOT NULL,
  at_ts INTEGER NOT NULL,
  args TEXT,
  status TEXT NOT NULL DEFAULT 'waiting',
  created_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS fcm_tokens (
  token TEXT PRIMARY KEY,
  user_id INTEGER NOT NULL,
  platform TEXT,
  created_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS app_settings (
  key TEXT PRIMARY KEY,
  value TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS can_logs (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER NOT NULL,
  name TEXT NOT NULL,
  size INTEGER NOT NULL DEFAULT 0,
  total INTEGER NOT NULL DEFAULT 0,
  complete INTEGER NOT NULL DEFAULT 0,
  started_at INTEGER,
  uploaded_at INTEGER NOT NULL,
  UNIQUE(device_id, name)
);
CREATE TABLE IF NOT EXISTS notices (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id INTEGER NOT NULL,
  text TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  read_at INTEGER
);
CREATE INDEX IF NOT EXISTS notices_user ON notices(user_id, read_at);
CREATE TABLE IF NOT EXISTS maintenance (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id INTEGER NOT NULL,
  title TEXT NOT NULL,
  due_km INTEGER,
  due_date TEXT,
  note TEXT,
  done_at INTEGER,
  created_at INTEGER NOT NULL
);
"""


# ---------------------------------------------------------------- утилиты

FW_NAME_PATTERNS = {
    "TCALL": (r"^fr-tcall\.(\d+)\.bin$", r"^tcall-(\d+)\.bin$"),
    "T2CAN": (r"^fr-2can\.(\d+)(?:_nui)?\.bin$", r"^t2can-(\d+)\.bin$"),
    "CMD": (r"^fr-2can\.(\d+)(?:_nui)?\.bin$", r"^t2can-(\d+)\.bin$"),
}

_fw_cache = {}


def fw_latest_name(board: str):
    """Newest firmware file name for a board.

    The scan is cached per board and invalidated by the folder mtime: t2can
    and tcall boards polling /api/fw/latest in alternation used to thrash one
    shared cache slot and rescan the directory every time.
    """
    fw_dir = os.path.join(WEB_DIR, "fw")
    board = board.upper()
    try:
        stamp = os.stat(fw_dir).st_mtime_ns
    except OSError:
        return None
    hit = _fw_cache.get("names:" + board)
    if hit and hit[0] == stamp:
        return hit[1]
    patterns = FW_NAME_PATTERNS.get(board, FW_NAME_PATTERNS["CMD"])
    best = None
    for name in os.listdir(fw_dir):
        low = name.lower()
        for idx, pat in enumerate(patterns):
            m = re.fullmatch(pat, low)
            if not m:
                continue
            nui = "_nui" in low
            key = (int(m.group(1)), -idx, 1 if nui else 0)
            if best is None or key > best[0]:
                best = (key, name)
            break
    result = best[1] if best else None
    _fw_cache["names:" + board] = (stamp, result)
    return result


def fw_prune(keep: int = 2) -> int:
    """Keep only the newest `keep` images per board; delete the rest.

    Every release used to stay in web/fw forever: thirty files, sixty megabytes,
    and an OTA list nobody could read. A board only ever downloads the latest,
    and one older version is enough to downgrade deliberately, so everything
    past the newest two per board is removed at startup. Returns the count of
    deleted files. Never raises: a read-only mount must not stop the API.
    """
    fw_dir = os.path.join(WEB_DIR, "fw")
    groups = {}
    try:
        names = os.listdir(fw_dir)
    except OSError:
        return 0
    for name in names:
        low = name.lower()
        if not low.endswith(".bin"):
            continue
        m = re.match(r"^(?:fr-2can\.|t2can-)(\d+)(?:_nui)?\.bin$", low) if (
            low.startswith("fr-2can.") or low.startswith("t2can-")) else None
        board = "T2CAN" if m else None
        if not board and (low.startswith("fr-tcall.") or low.startswith("tcall-")):
            m = re.match(r"^(?:fr-tcall\.|tcall-)(\d+)(?:_nui)?\.bin$", low)
            board = "TCALL" if m else None
        if not board:
            continue  # unknown name: never auto-delete
        groups.setdefault(board, []).append((int(m.group(1)), name))
    removed = 0
    for board, items in groups.items():
        items.sort(reverse=True)  # newest version first
        for _, name in items[keep:]:
            try:
                os.remove(os.path.join(fw_dir, name))
                removed += 1
            except OSError:
                break
    if removed:
        _fw_cache.clear()
        print(f"fw_prune: removed {removed} old firmware images (keep {keep})", flush=True)
    return removed


def fw_sha256(path: str) -> str:
    """Image digest for the board: GSM downloads have no TLS, so integrity
    must be checked before flashing. Cached by (mtime, size)."""
    try:
        stat = os.stat(path)
    except OSError:
        return ""
    stamp = (stat.st_mtime_ns, stat.st_size)
    hit = _fw_cache.get(path)
    if hit and hit[0] == stamp:
        return hit[1]
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    value = digest.hexdigest()
    _fw_cache[path] = (stamp, value)
    return value


def fw_bytes(name: str):
    """Image bytes for the download endpoints, cached by (mtime, size).

    A board that loses Wi-Fi mid-OTA retries the download within seconds, and
    each retry used to read 2 MB off the NAS volume. Two entries live here at
    most (t2can + tcall) and only while they are being served.
    """
    full = os.path.join(WEB_DIR, "fw", name)
    try:
        stat = os.stat(full)
    except OSError:
        return None
    stamp = (stat.st_mtime_ns, stat.st_size)
    hit = _fw_cache.get("bytes:" + name)
    if hit and hit[0] == stamp:
        return hit[1]
    try:
        with open(full, "rb") as f:
            data = f.read()
    except OSError:
        return None
    _fw_cache["bytes:" + name] = (stamp, data)
    for key in [k for k in _fw_cache if k.startswith("bytes:") and k != "bytes:" + name]:
        _fw_cache.pop(key, None)
    return data


def plain_fw_url(board: str) -> str:
    """Download URL for the board. The modem cannot do TLS with SNI, so the
    GSM path uses plain HTTP on the device port. The host must be the public
    name the board already dials (the KeenDNS relay tunnels that port), never
    the rewritten Host header the proxy hands us."""
    host = SERVER_BASE.split("://", 1)[-1].split("/")[0]
    port = PLAIN_STATE["port"] or 8090
    if not PLAIN_STATE["ok"]:
        return SERVER_BASE + "/api/device/fw/download?board=" + board
    return "http://%s:%d/api/device/fw/download?board=%s" % (host, port, board)


def now() -> int:
    return int(time.time())


def connect() -> sqlite3.Connection:
    conn = sqlite3.connect(DB_PATH, timeout=15)
    conn.row_factory = sqlite3.Row
    # journal_mode is persistent in the DB file (set once in init_db);
    # re-pragma-ing it per connection costs a write-lock handshake thousands
    # of times a day. busy_timeout is per-connection and must stay here.
    conn.execute("PRAGMA busy_timeout=8000")
    return conn


@contextmanager
def db():
    """Commit or roll back the transaction and always release the connection."""
    conn = connect()
    try:
        with conn:
            yield conn
    finally:
        conn.close()


# --- derived-history cache -------------------------------------------------
# movement_windows()/reconstructed_charge_rows() are pure functions of the
# samples table. Recomputing them per request made /api/charges exceed the HTTP
# timeout; the cache is small (a few dozen time windows) and refreshed on use.
_HIST_CACHE = {}
_HIST_LOCK = threading.Lock()
_JSON1 = None


def _hist_cached(name, key, ttl, build):
    stamp = now()
    with _HIST_LOCK:
        hit = _HIST_CACHE.get((name, key))
        if hit is not None and stamp - hit[0] < ttl:
            return hit[1]
    value = build()
    with _HIST_LOCK:
        if len(_HIST_CACHE) > 64:
            _HIST_CACHE.clear()
        _HIST_CACHE[(name, key)] = (stamp, value)
    return value


# The numbers every history and stats query needs. Extracting them from the
# JSON payload in SQL costs ~30 us per row, and a month of samples is a few
# hundred thousand rows: /api/stats took 5-15 s. They are stored as real
# columns on insert, so those queries never parse JSON.
SAMPLE_METRIC_KEYS = ("spd", "pack_kw", "soc", "soh", "odo", "amb", "sim_kb")


def sample_metrics(data):
    """Metric column values from a state dict, None where the key is absent."""
    out = []
    for key in SAMPLE_METRIC_KEYS:
        try:
            out.append(float(data.get(key)))
        except (AttributeError, TypeError, ValueError):
            out.append(None)
    return tuple(out)


def insert_sample(c, device_id, ts, payload_json, data=None):
    """Store one telemetry sample together with its metric columns."""
    values = sample_metrics(data) if isinstance(data, dict) else (None,) * len(SAMPLE_METRIC_KEYS)
    cols = ", ".join(SAMPLE_METRIC_KEYS)
    marks = ", ".join("?" * len(SAMPLE_METRIC_KEYS))
    c.execute(
        "INSERT INTO samples(device_id, ts, payload, " + cols + ") VALUES(?,?,?," + marks + ")",
        (device_id, ts, payload_json) + values,
    )


def _bucket_since(since, size=300):
    """Round a rolling ``since = now() - window`` down to a fixed size.

    Статистика спрашивает «за 24 часа», поэтому since() двигается каждую
    секунду и делал каждый ключ кэша уникальным: 300-тысячные сканы за
    movement_windows()/reconstructed_charge_rows() выполнялись на каждый
    клик по периоду. Округление вниз даёт надмножество запрошенного окна,
    никогда не подмножество, а размер больше TTL кэша (120 с).
    """
    ts = int(since or 0)
    return ts - ts % size if ts > 0 else 0


def _json1_ok(c):
    """SQLite JSON1 is built in since 3.38; fall back to Python parsing if not."""
    global _JSON1
    if _JSON1 is None:
        try:
            c.execute("SELECT json_extract('{\"a\":1}', '$.a')").fetchone()
            _JSON1 = True
        except sqlite3.OperationalError:
            _JSON1 = False
    return _JSON1


@contextmanager
def read_db():
    """Read connection for WAL-safe queries; never serialize behind write lock.

    Heavy history/statistics reads must not hold the process-wide write mutex:
    SQLite WAL already gives readers a consistent snapshot while sync/commands
    continue in their short write transactions.
    """
    conn = connect()
    try:
        conn.execute("PRAGMA query_only=ON")
        conn.execute("BEGIN")
        yield conn
    finally:
        conn.close()


def session_meta(row):
    try:
        return json.loads(row["meta"] or "{}")
    except (ValueError, TypeError, KeyError):
        return {}


def is_phone_session(row):
    # Phone uploads carry their device id in meta; board records do not.
    return session_meta(row).get("device") is not None


def session_bounds(row):
    start = int(row["started_at"] or 0)
    end = int(row["ended_at"] or start)
    if end < start:
        end = start
    return start, end


def sessions_overlap(a, b, tol=120):
    a0, a1 = session_bounds(a)
    b0, b1 = session_bounds(b)
    return a0 <= b1 + tol and b0 <= a1 + tol


def canonical_sessions(rows):
    """Hide duplicates and phantom sessions without deleting stored history.

    Overlapping sessions of the same kind form one event. A board record wins
    on equal terms; a longer phone record wins over short board fragments
    when the old detector split a drive into several "charge" pieces.

    The old charge detector treated regeneration as a plugged-in charger. Such
    records overlap a trip and show no SOC growth (often a SOC drop), so they
    are hidden from history and statistics.
    """
    rows = [dict(r) for r in rows]
    parent = list(range(len(rows)))

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    def union(i, j):
        ri, rj = find(i), find(j)
        if ri != rj:
            parent[max(ri, rj)] = min(ri, rj)

    # Sweep instead of the old all-pairs scan. Rows sorted by start only ever
    # need to meet the sessions that are still open at that moment, so a
    # 2000-row /api/stats call stays linear instead of doing ~2 million
    # overlap checks twice (augment + get_stats both call this).
    bounds = [session_bounds(r) for r in rows]
    active = []
    for i in sorted(range(len(rows)), key=lambda k: bounds[k][0]):
        start_i = bounds[i][0]
        active = [j for j in active if bounds[j][1] + 120 >= start_i]
        for j in active:
            if rows[i]["kind"] == rows[j]["kind"] and \
                    start_i <= bounds[j][1] + 120 and bounds[j][0] <= bounds[i][1] + 120:
                union(i, j)
        active.append(i)

    groups = {}
    for i, row in enumerate(rows):
        groups.setdefault(find(i), []).append(row)

    def num(value):
        try:
            return float(value or 0)
        except (TypeError, ValueError):
            return 0.0

    def score(row):
        start, end = session_bounds(row)
        dur = int(row["duration_s"] or 0) or max(0, end - start)
        km = num(row.get("distance_km"))
        value = dur + km * 60.0 + (0.0 if is_phone_session(row) else 1800.0)
        if row["kind"] == "trip":
            soc0, soc1 = num(row.get("soc_start")), num(row.get("soc_end"))
            # A drive consumes charge. A trip record whose SOC rose is either a
            # stale board fragment or a charge mislabeled as a trip.
            if soc0 >= 0 and soc1 >= 0 and soc1 > soc0 + 1:
                value -= 2400.0
            # The board can keep a trip open across a reboot/offline gap. Its
            # wall-clock span then becomes hours while the accumulated duration
            # stays minutes; such a record is not evidence of one long drive.
            span = max(0, end - start)
            if dur > 0 and span > dur * 2 + 600:
                value -= min(12000.0, (span - dur) * 2.0)
        return value

    def complementary_trip(group):
        """Join a stale board fragment with the phone record of the same drive.

        The old board detector could leave a trip open across a long stop. It
        then saved only the first leg (short distance, SOC that even rose)
        while the phone saved the later leg. They are two parts of one drive,
        not duplicates, so showing only the longer phone row loses kilometres.
        """
        trips = [r for r in group if r["kind"] == "trip"]
        if len(trips) < 2:
            return None
        phones = [r for r in trips if is_phone_session(r)]
        boards = [r for r in trips if not is_phone_session(r)]
        for phone in phones:
            p0, p1 = session_bounds(phone)
            pdur = int(phone["duration_s"] or 0) or max(0, p1 - p0)
            pkm = num(phone.get("distance_km"))
            ps0, ps1 = num(phone.get("soc_start")), num(phone.get("soc_end"))
            if ps0 >= 0 and ps1 > ps0 + 1:
                continue  # a phone "trip" with rising SOC is not a drive
            for board in boards:
                b0, b1 = session_bounds(board)
                bdur = int(board["duration_s"] or 0) or max(0, b1 - b0)
                bkm = num(board.get("distance_km"))
                bs0, bs1 = num(board.get("soc_start")), num(board.get("soc_end"))
                stale = ((bs0 >= 0 and bs1 > bs0 + 1) or
                         (bdur > 0 and b1 - b0 > bdur * 2 + 600))
                if not stale or bkm <= 0 or pkm <= bkm * 1.2:
                    continue
                # A board trip left open for hours (READY-off never seen) is
                # not an early leg of the phone's drive: merging it hides a
                # whole separate drive behind the phone record. Let the group
                # fall back to scoring, which already penalises such monsters.
                if b1 - b0 > max(pdur * 3 + 3600, 4 * 3600):
                    continue
                # If the phone record already spans the board fragment's SOC
                # range, both describe the same drive (the board fragment is a
                # stale duplicate, not a missing earlier leg). Summing would
                # double-count distance (e.g. 26 km phone + 18 km board = 44 km
                # for a real ~26 km trip). Only sum when the board clearly
                # captured a leg the phone did not (non-contained SOC ranges).
                # Skip this guard when the board SOC rose: that SOC is
                # unreliable for range comparison (test: stale early fragment).
                same_soc_trip = False
                if ps0 >= 0 and ps1 >= 0 and bs0 >= 0 and bs1 >= 0 and not (bs1 > bs0 + 1):
                    lo0, hi0 = min(ps0, ps1), max(ps0, ps1)
                    lo1, hi1 = min(bs0, bs1), max(bs0, bs1)
                    same_soc_trip = (lo0 <= lo1 + 2 and hi0 >= hi1 - 2)
                if same_soc_trip:
                    continue
                merged = dict(phone)
                # The phone leg is the coherent record; the board fragment's
                # wall clock can be hours off. Keep the phone time axis and
                # duration, and use the stale row only for the distance/energy
                # it captured before the phone started recording.
                merged["started_at"] = p0
                merged["ended_at"] = p1
                merged["duration_s"] = pdur
                merged["distance_km"] = pkm + bkm
                merged["energy_kwh"] = (num(phone.get("energy_kwh")) +
                                        num(board.get("energy_kwh")))
                merged["soc_start"] = ps0
                merged["soc_end"] = ps1
                meta = session_meta(phone)
                meta["merged_trip_ids"] = [
                    r["id"] for r in (board, phone) if r.get("id") is not None]
                meta["merged_board_fragment"] = True
                meta["merged_board_distance_km"] = bkm
                meta["merged_board_start"] = b0
                # Only the early fragment belongs to the shifted range. Do not
                # include the board's much later wall-clock end: that would
                # pull legitimate phone samples into the offset as well.
                meta["merged_board_end"] = b0 + max(60, min(bdur, 1800))
                merged["meta"] = json.dumps(meta, ensure_ascii=False)
                return merged
        return None

    out = []
    for group in groups.values():
        merged = complementary_trip(group) if group[0]["kind"] == "trip" else None
        out.append(merged if merged is not None else max(group, key=score))

    trip_rows = [r for r in out if r["kind"] == "trip"]
    kept = []
    for row in out:
        if row["kind"] == "charge":
            soc0, soc1 = num(row.get("soc_start")), num(row.get("soc_end"))
            soc_gain = (soc1 - soc0) if soc0 >= 0 and soc1 >= 0 else 0.0
            overlaps_trip = any(sessions_overlap(row, trip, tol=60) for trip in trip_rows)
            energy = num(row.get("energy_kwh"))
            if ((overlaps_trip and soc_gain <= 0.5) or
                    (energy <= 0 and soc_gain <= 0) or
                    # A Leaf cannot add several percent of SOC with <0.2 kWh.
                    (energy <= 0.2 and soc_gain <= 5)):
                continue
        kept.append(row)

    kept.sort(key=lambda r: session_bounds(r)[1], reverse=True)
    return kept


# The board used to miss slow timer charges (no usable plug signal), so the
# sessions table has a hole while the samples table still holds the whole
# charge. Rebuild those sessions from stationary negative-power samples instead
# of inventing a record or deleting the incomplete ones.
CHARGE_GAP_S = 1800       # bridge a sleeping gateway / a brief charger pause
CHARGE_ENERGY_GAP_S = 120 # never integrate a long silent gap as full power
CHARGE_MIN_S = 600        # ignore short regen/helper bursts


def charge_runs_from_samples(points):
    """Return charge rows from [(ts, kw, soc), ...]; kw=None marks a stationary sample with no charge current."""
    def new_run(ts, kw, soc):
        return {
            "start": ts, "last": ts, "last_charge": ts, "kwh": 0.0,
            "soc_start": soc, "soc_high": soc,
            "kw": kw,
        }

    runs = []
    cur = None
    for ts, kw, soc in points:
        charging = kw is not None and kw <= -0.25
        if cur is None:
            if charging:
                cur = new_run(ts, kw, soc)
            continue
        gap = ts - cur["last_charge"]
        if gap < 0:
            continue
        if not charging:
            # A stationary sample with SOC but no current: the charge just
            # finished. Extend the end by at most 15 min after real current.
            if gap <= 900 and soc is not None:
                cur["last"] = ts
                cur["soc_high"] = max(cur["soc_high"] or soc, soc)
            continue
        # Two sample sources can disagree by ~8 % SOC. Only a much larger drop
        # means the charger really restarted with a new low battery.
        soc_drop = (soc is not None and cur["soc_high"] is not None and
                    soc < cur["soc_high"] - 12.0)
        if gap > CHARGE_GAP_S or soc_drop:
            runs.append(cur)
            cur = new_run(ts, kw, soc)
            continue
        cur["kwh"] += abs(kw) * min(gap, CHARGE_ENERGY_GAP_S) / 3600.0
        cur["last"] = ts
        cur["last_charge"] = ts
        if soc is not None:
            if cur["soc_start"] is None:
                cur["soc_start"] = soc
            cur["soc_high"] = max(cur["soc_high"] or soc, soc)

    if cur:
        runs.append(cur)

    out = []
    for idx, run in enumerate(runs):
        duration = run["last"] - run["start"]
        if duration < CHARGE_MIN_S:
            continue
        out.append({
            "id": -100000 - idx,
            "kind": "charge",
            "started_at": run["start"],
            "ended_at": run["last"],
            "duration_s": duration,
            "distance_km": 0.0,
            "energy_kwh": round(run["kwh"], 4),
            "soc_start": -1 if run["soc_start"] is None else run["soc_start"],
            "soc_end": -1 if run["soc_high"] is None else run["soc_high"],
            "meta": json.dumps({"kind": "charge", "source": "samples_reconstructed"},
                               ensure_ascii=False),
        })
    return out


def reconstructed_charge_rows(c, device_id, since=0, until=None):
    until = until if until is not None else now() + 300
    since = _bucket_since(since)
    key = (int(device_id), int(since))

    def build():
        # Only stationary samples can be a charge. Reading the metric columns
        # keeps a month of samples out of the JSON parser.
        rows = c.execute(
            "SELECT ts, pack_kw AS kw, soc FROM samples"
            " WHERE device_id=? AND ts BETWEEN ? AND ? AND spd <= 1.0"
            " ORDER BY ts LIMIT 300000",
            (device_id, since, until),
        ).fetchall()
        points = []
        for r in rows:
            kw = r["kw"]
            soc = r["soc"]
            if kw is None:
                continue
            if soc is not None and soc < 0:
                soc = None
            if kw <= -0.25:
                points.append((r["ts"], kw, soc))
            elif soc is not None:
                points.append((r["ts"], None, soc))
        return charge_runs_from_samples(points)

    return _hist_cached("charge", key, 120, build)

# A phone trip can keep recording while the car is parked, swallowing a real
# short drive that followed a long stop. Use the speed samples to trim such a
# trip's *displayed* end to the last movement; the stored row is untouched.
TRIP_GAP_S = 600


def movement_windows(c, device_id, since=0, until=None):
    """Returns [(start, end), ...] of drives seen in the speed samples."""
    until = until if until is not None else now() + 300
    since = _bucket_since(since)
    key = (int(device_id), int(since))

    def build():
        # `spd` is a real column filled on insert (see sample_metrics), so the
        # grouping never parses a payload. Rows written before the column
        # existed are backfilled at startup.
        rows = c.execute(
            "SELECT ts FROM samples WHERE device_id=? AND ts BETWEEN ? AND ?"
            " AND spd > 1.0 ORDER BY ts LIMIT 300000",
            (device_id, since, until),
        ).fetchall()
        out = []
        cur = None
        for r in rows:
            ts = r["ts"]
            if cur is None:
                cur = [ts, ts]
            elif ts - cur[1] > TRIP_GAP_S:
                out.append(cur)
                cur = [ts, ts]
            else:
                cur[1] = ts
        if cur:
            out.append(cur)
        return out

    return _hist_cached("move", key, 120, build)

def trim_trips_with_samples(c, rows, device_id, since=0, until=None):
    """A recorded trip must not outlive the last movement by minutes.

    The phone keeps uploading stationary samples after the car is switched
    off, so its session often ends 5-15 minutes too late. Trim the displayed
    end to the last speed sample. A separate short drive that starts after a
    long stop is kept as its own stored trip, never swallowed again.
    """
    windows = movement_windows(c, device_id, since, until)
    out = [dict(r) for r in rows]
    trips = [r for r in out if r["kind"] == "trip" and r["started_at"]]
    for row in trips:
        start, end = session_bounds(row)
        inside = [w for w in windows if w[1] >= start - 300 and w[0] <= end + 300]
        if not inside:
            continue
        if session_meta(row).get("merged_trip_ids"):
            # The phone record carries the real driving time; its saved bounds
            # can be minutes late. Anchor the end to the last speed sample and
            # derive the start from the recorded duration, so a 30-minute drive
            # is not displayed as a three-hour one.
            new_end = min(end, max(w[1] for w in inside) + 60)
            duration = int(row["duration_s"] or 0)
            new_start = new_end - duration if duration > 0 else start
            if new_end > new_start and (new_start != start or new_end != end):
                row["started_at"] = new_start
                row["ended_at"] = new_end
                meta = session_meta(row)
                meta["bounds_trimmed_to_samples"] = True
                meta["start_derived_from_duration"] = True
                # The stale fragment keeps its distance, but its telemetry must
                # be drawn on the real time axis. Remember the offset so the
                # chart can fetch that range separately and shift it into the
                # trip window.
                old_start = int(meta.get("merged_board_start") or start)
                shift = new_start - old_start
                if 0 < shift < 6 * 3600:
                    meta["sample_shift_s"] = shift
                row["meta"] = json.dumps(meta, ensure_ascii=False)
            continue
        main = max(inside, key=lambda w: w[1] - w[0])
        new_end = min(end, main[1] + 60)
        # A phone/board start can be tens of seconds later than the first speed
        # sample. Pull it back to the same movement window so the chart has the
        # whole drive, never a different time axis from the record header.
        new_start = max(start - 300, min(start, main[0]))
        earlier = [session_bounds(t)[1] for t in trips if t is not row and
                   session_bounds(t)[1] <= start]
        if earlier:
            new_start = max(new_start, max(earlier) + 1)
        later = [session_bounds(t)[0] for t in trips if t is not row and
                 main[1] <= session_bounds(t)[0] <= end + 300]
        if later:
            new_end = min(new_end, min(later) - 120)
        if new_end < end or new_start < start:
            row["started_at"] = new_start
            row["ended_at"] = new_end
            row["duration_s"] = max(1, new_end - new_start)
            meta = session_meta(row)
            meta["bounds_trimmed_to_samples"] = True
            row["meta"] = json.dumps(meta, ensure_ascii=False)
    return out


def augment_rows_with_samples(c, rows, device_id, since=0, until=None):
    """Add evidence-based rows for holes left by the old board detector."""
    until = until if until is not None else now() + 300
    # Deduplicate while the original bounds are still intact. Trimming first
    # used to cut a stale board record into a separate early "trip" before the
    # overlapping phone record could hide it.
    rows = canonical_sessions(rows)
    rows = trim_trips_with_samples(c, rows, device_id, since, until)
    return reconstructed_charge_rows(c, device_id, since, until) + rows


def daily_metrics(c, device_id, since=0):
    """Per-day temperature/SOH plus period odometer and SIM counters.

    All of it is a pure function of (device, window), and the window is what
    the user picks in the UI, so the result is cached for two minutes: repeat
    views of the same period do not rescan the samples at all.
    """
    since = _bucket_since(since)
    key = (int(device_id), int(since))

    def build():
        ambient = c.execute(
            "SELECT date(ts,'unixepoch','localtime') d, AVG(amb) amb "
            "FROM samples WHERE device_id=? AND ts>=? AND amb BETWEEN -50 AND 60 "
            "GROUP BY d ORDER BY d",
            (device_id, max(since, now() - 90 * 86400)),
        ).fetchall()
        # SOH changes slowly but is attached to every sample: keep the last
        # value of each day. MAX(ts) makes the bare `soh` come from that row.
        soh = c.execute(
            "SELECT MAX(ts) ts, soh v FROM samples WHERE device_id=? AND ts>=?"
            " AND soh > 0 GROUP BY ts/86400 ORDER BY ts",
            (device_id, since),
        ).fetchall()
        # Monotonic board counters: first/last in the window give the odometer
        # distance and the SIM traffic for the period.
        def edge(column, desc):
            sql = ("SELECT %s v FROM samples WHERE device_id=? AND ts>=? AND %s IS NOT NULL"
                   " ORDER BY ts %s LIMIT 1" % (column, column, "DESC" if desc else ""))
            return c.execute(sql, (device_id, since)).fetchone()
        return {
            "ambient": ambient,
            "soh": soh,
            "odo_first": edge("odo", False),
            "odo_last": edge("odo", True),
            "sim_first": edge("sim_kb", False),
            "sim_last": edge("sim_kb", True),
        }

    return _hist_cached("daily", key, 120, build)


def init_db() -> None:
    os.makedirs(os.path.dirname(DB_PATH) or ".", exist_ok=True)
    with db_lock, db() as c:
        # Persistent journal mode: set once here, not in connect(). WAL lets
        # reader threads run while the writer commits.
        c.execute("PRAGMA journal_mode=WAL")
        c.executescript(SCHEMA)
        # Hot queries that used to table-scan (audit 2026-12-06):
        # connectivity loop reads the last event per device every 10 s, the
        # scheduler reads due rows every 15 s, session uploads dedupe by
        # (device, kind, started_at) on every board record.
        c.execute("CREATE INDEX IF NOT EXISTS ev_dev_id ON events(device_id, id)")
        c.execute("CREATE INDEX IF NOT EXISTS sched_due ON schedules(status, at_ts)")
        c.execute("CREATE INDEX IF NOT EXISTS sched_dev ON schedules(device_id)")
        c.execute("CREATE INDEX IF NOT EXISTS ds_dev_kind ON dev_sessions(device_id, kind, started_at)")
        c.execute("CREATE INDEX IF NOT EXISTS sess_user ON sessions(user_id)")
        c.execute("CREATE INDEX IF NOT EXISTS dev_owner ON devices(owner_id)")
        c.execute("CREATE INDEX IF NOT EXISTS maint_dev ON maintenance(device_id)")
        # Older phone clients sent watts in a field the server stores as kWh.
        # Repair those rows once; the marker prevents a second multiplication.
        if not c.execute("SELECT 1 FROM app_settings WHERE key='phone_energy_units_fixed'").fetchone():
            for r in c.execute("SELECT id,energy_kwh,meta FROM dev_sessions").fetchall():
                meta = session_meta(r)
                if meta.get("device") is None or "energy_units" in meta:
                    continue
                try:
                    value = float(r["energy_kwh"] or 0)
                except (TypeError, ValueError):
                    continue
                if value > 0:
                    meta["energy_units"] = "kwh_legacy_fixed"
                    c.execute("UPDATE dev_sessions SET energy_kwh=?, meta=? WHERE id=?",
                              (value * 1000.0, json.dumps(meta, ensure_ascii=False), r["id"]))
            c.execute("INSERT OR REPLACE INTO app_settings(key,value) VALUES(?,?)",
                      ("phone_energy_units_fixed", "1"))
        # Metric columns for the history/stats queries (see sample_metrics).
        sample_cols = [r[1] for r in c.execute("PRAGMA table_info(samples)").fetchall()]
        for name in SAMPLE_METRIC_KEYS:
            if name not in sample_cols:
                c.execute("ALTER TABLE samples ADD COLUMN %s REAL" % name)
        # Covering index: the stats queries read only these columns, and without
        # it every row read also pulls its payload page — a month of samples then
        # took seconds even after the JSON parsing was gone.
        c.execute("CREATE INDEX IF NOT EXISTS samples_metrics ON samples(device_id, ts, "
                  + ", ".join(SAMPLE_METRIC_KEYS) + ")")
        cols = [r[1] for r in c.execute("PRAGMA table_info(devices)").fetchall()]
        if "config_json" not in cols:
            c.execute("ALTER TABLE devices ADD COLUMN config_json TEXT")
        if "config_ts" not in cols:
            c.execute("ALTER TABLE devices ADD COLUMN config_ts INTEGER DEFAULT 0")
        if "claim_code" not in cols:
            c.execute("ALTER TABLE devices ADD COLUMN claim_code TEXT")
        c.execute("""CREATE TABLE IF NOT EXISTS feedback (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            user_id INTEGER,
            device_id INTEGER,
            text TEXT NOT NULL,
            created_at INTEGER,
            status TEXT DEFAULT 'new'
        )""")
        c.execute("CREATE INDEX IF NOT EXISTS fb_user ON feedback(user_id)")
        # Код привязки должен быть у каждой платы всегда: по нему машину
        # можно перенести в другой аккаунт.
        for d in c.execute("SELECT id FROM devices WHERE claim_code IS NULL OR claim_code=''").fetchall():
            c.execute("UPDATE devices SET claim_code=? WHERE id=?", (make_claim_code(), d["id"]))
        row = c.execute("SELECT id FROM users WHERE username=?", (ADMIN_USER,)).fetchone()
        if not row and ADMIN_PASSWORD:
            c.execute(
                "INSERT INTO users(username, pass_hash, role, created_at) VALUES(?,?,?,?)",
                (ADMIN_USER, hash_password(ADMIN_PASSWORD), "admin", now()),
            )
            log_event(c, None, "admin_created", {"username": ADMIN_USER})
        elif row and ADMIN_PASSWORD:
            # Пароль администратора задаётся окружением и является истиной:
            # при старте контейнера он приводится к значению из LEAF_ADMIN_PASSWORD.
            c.execute(
                "UPDATE users SET pass_hash=?, role='admin' WHERE username=?",
                (hash_password(ADMIN_PASSWORD), ADMIN_USER),
            )



# --- защита от перебора пароля: 8 неудач за 5 минут на IP ------------------
LOGIN_FAILS: dict[str, list] = {}
LOGIN_LOCK = threading.Lock()
LOGIN_MAX_FAILS = 8
LOGIN_WINDOW_S = 300


def login_blocked(ip: str) -> bool:
    with LOGIN_LOCK:
        ts = [t for t in LOGIN_FAILS.get(ip, []) if now() - t < LOGIN_WINDOW_S]
        LOGIN_FAILS[ip] = ts
        return len(ts) >= LOGIN_MAX_FAILS


def login_failed(ip: str) -> None:
    with LOGIN_LOCK:
        LOGIN_FAILS.setdefault(ip, []).append(now())


def login_ok(ip: str) -> None:
    with LOGIN_LOCK:
        LOGIN_FAILS.pop(ip, None)


def hash_password(password: str, salt: bytes | None = None) -> str:
    salt = salt or secrets.token_bytes(16)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, 200_000)
    return f"pbkdf2$200000${salt.hex()}${digest.hex()}"


def verify_password(password: str, stored: str) -> bool:
    try:
        _, iters, salt_hex, digest_hex = stored.split("$")
        digest = hashlib.pbkdf2_hmac(
            "sha256", password.encode(), bytes.fromhex(salt_hex), int(iters)
        )
        return hmac.compare_digest(digest.hex(), digest_hex)
    except Exception:
        return False


def make_claim_code() -> str:
    """Код привязки: 16 символов, группами по 4."""
    alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"
    raw = "".join(secrets.choice(alphabet) for _ in range(16))
    return "-".join(raw[i:i + 4] for i in range(0, 16, 4))


def normalize_code(code: str) -> str:
    return "".join(ch for ch in (code or "").upper() if ch.isalnum())


def cleanup_unused_accounts(c) -> int:
    """Удаляет владельцев без машин, созданных больше 3 суток назад."""
    cutoff = now() - 3 * 86400
    rows = c.execute(
        "SELECT u.id FROM users u WHERE u.role='owner' AND u.created_at < ? "
        "AND NOT EXISTS (SELECT 1 FROM devices d WHERE d.owner_id=u.id)",
        (cutoff,),
    ).fetchall()
    for r in rows:
        c.execute("DELETE FROM sessions WHERE user_id=?", (r["id"],))
        c.execute("DELETE FROM fcm_tokens WHERE user_id=?", (r["id"],))
        c.execute("DELETE FROM users WHERE id=?", (r["id"],))
    if rows:
        log_event(c, None, "accounts_cleaned", {"count": len(rows)})
    return len(rows)


def mail_settings(c: sqlite3.Connection) -> dict:
    """Параметры SMTP: из app_settings, иначе из окружения."""
    rows = c.execute("SELECT key,value FROM app_settings WHERE key LIKE 'smtp_%' OR key='mail_to'")
    cfg = {r["key"]: r["value"] for r in rows}
    return {
        "host": cfg.get("smtp_host") or os.environ.get("LEAF_SMTP_HOST", "smtp.yandex.ru"),
        "port": int(cfg.get("smtp_port") or os.environ.get("LEAF_SMTP_PORT", "465")),
        "user": cfg.get("smtp_user") or os.environ.get("LEAF_SMTP_USER", ""),
        "pass": cfg.get("smtp_pass") or os.environ.get("LEAF_SMTP_PASS", ""),
        "to": cfg.get("mail_to") or os.environ.get("LEAF_MAIL_TO", "wargaelanor@ya.ru"),
    }


def send_feedback_mail(username: str, text: str, created_at: int) -> None:
    """Дублирует обращение письмом. Ошибки только в лог — пользователь не ждёт."""
    try:
        import smtplib
        import ssl
        from email.message import EmailMessage

        with db_lock, db() as c:
            cfg = mail_settings(c)
        if not cfg["user"] or not cfg["pass"]:
            print("feedback mail: SMTP не настроен", flush=True)
            return
        msg = EmailMessage()
        msg["From"] = cfg["user"]
        msg["To"] = cfg["to"]
        msg["Subject"] = "LeafControl: обращение от %s" % username
        stamp = datetime.fromtimestamp(created_at, tz=timezone.utc).strftime("%d.%m.%Y %H:%M UTC")
        msg.set_content("Пользователь: %s\nВремя: %s\n\n%s\n" % (username, stamp, text))
        with smtplib.SMTP_SSL(cfg["host"], cfg["port"],
                              context=ssl.create_default_context(), timeout=20) as srv:
            srv.login(cfg["user"], cfg["pass"])
            srv.send_message(msg)
        print("feedback mail sent to", cfg["to"], flush=True)
    except Exception as exc:  # noqa: BLE001
        print("feedback mail error", repr(exc), flush=True)


def log_event(c: sqlite3.Connection, device_id, kind: str, payload: dict) -> None:
    c.execute(
        "INSERT INTO events(device_id, kind, payload, ts) VALUES(?,?,?,?)",
        (device_id, kind, json.dumps(payload, ensure_ascii=False), now()),
    )


def normalize_link(link, rssi, endpoint):
    """Truth out the board's link field.

    FR-2can.255 hardcodes "wifi" in the sync/heartbeat payloads even when the
    request physically travelled over the LTE modem: a real association
    reports a negative RSSI, so wifi with rssi >= 0 means modem. The ping
    body is honest about Wi-Fi status, and a delivered ping with wifi down
    can only have travelled over the modem.
    """
    if link == "none" and endpoint == "ping":
        return "modem"
    if link == "wifi":
        try:
            real = int(rssi) < 0
        except (TypeError, ValueError):
            real = False
        if not real:
            return "modem"
    return link


def _recent_unlock(c, dev_id, now_ts):
    """A remote unlock executed in the last 3 min makes an 'open' reading real."""
    try:
        row = c.execute(
            "SELECT name FROM commands"
            " WHERE device_id=? AND name IN ('lock','unlock')"
            " AND acked_at IS NOT NULL AND acked_at > ?"
            " ORDER BY id DESC LIMIT 1",
            (dev_id, now_ts - 180),
        ).fetchone()
    except sqlite3.Error:
        return False
    return bool(row and row["name"] == "unlock")


def _lock_anchor(c, dev_id):
    """Authoritative lock value from the last executed remote lock/unlock.

    The board only acks lock/unlock after it has observed the matching CAN edge
    (firmware checks lockState==1 for lock, ==0 for unlock), so the newest done
    command is ground truth at its ack time - unlike a plain 0x60D reading from
    a bus that is just waking, whose lock bit is a lie.
    """
    try:
        row = c.execute(
            "SELECT name,acked_at FROM commands"
            " WHERE device_id=? AND name IN ('lock','unlock') AND status='done'"
            " AND acked_at IS NOT NULL ORDER BY id DESC LIMIT 1",
            (dev_id,),
        ).fetchone()
    except sqlite3.Error:
        return None
    if not row:
        return None
    return (1 if row["name"] == "lock" else 0), int(row["acked_at"])


def normalize_lock(new, prev, prev_trusted, data, c, dev_id, now_ts):
    """Truth out the board's lock field. Returns (value, trusted_ts).

    FR-2can.255 collapses lockState to 0/1, and a just-woken sleeping bus reads
    the 0x60D 'locked' bit as 0 even when the doors are physically locked (the
    bit is an event, not a level - OVMS stops repeating once the requested state
    is seen). Firmware 259 fixes this on the board and reports a real tri-state
    (-1 unknown / 0 open / 1 locked), but old boards still send 0 for "never saw
    a trustworthy open edge". So an 'open' reading is accepted only with
    independent evidence that the car is genuinely open (a door ajar, movement,
    or a just-run remote unlock); otherwise the last trusted state is kept.
    When even that state was written before this rule existed (no trusted
    marker), the acked remote lock/unlock command re-anchors the truth.
    """
    try:
        new = int(new)
    except (TypeError, ValueError):
        new = -1
    if new == 1:
        return 1, now_ts
    try:
        doors_open = int(data.get("doors") or 0) == 1
    except (TypeError, ValueError):
        doors_open = False
    try:
        moving = float(data.get("spd") or 0) >= 3.0
    except (TypeError, ValueError):
        moving = False
    if new == 0 and (doors_open or moving or _recent_unlock(c, dev_id, now_ts)):
        return 0, now_ts
    # "open" with no supporting evidence (or an explicit unknown from new
    # firmware): keep the last trusted state instead of showing an open door.
    if prev is not None and prev_trusted:
        return prev, prev_trusted
    anchor = _lock_anchor(c, dev_id)
    if anchor is not None and prev is not None:
        return anchor
    if prev is not None:
        return prev, prev_trusted
    return new, 0


def note_device_contact(c: sqlite3.Connection, dev: sqlite3.Row, endpoint: str,
                        data: dict | None = None) -> None:
    """Log an online transition or link change before last_seen is refreshed.

    The board does not keep a persistent connection: every successful device
    API request is a "contact". We only log the first request after a gap at
    least ONLINE_WINDOW_S long, so the log matches the /api/devices online flag
    without producing an event for every ping.
    """
    if not dev:
        return
    data = data or {}
    prev = int(dev["last_seen"] or 0)
    gap = now() - prev if prev else 0
    if prev and gap >= ONLINE_WINDOW_S:
        # After a gap the board fires sync + heartbeat + history uploads at
        # once; every concurrent request still sees the old last_seen and used
        # to log its own "online". Only log when the last transition was
        # offline (or there was none), the same rule the offline loop uses.
        last = c.execute(
            "SELECT kind FROM events WHERE device_id=? "
            "AND kind IN ('device_online','device_offline') ORDER BY id DESC LIMIT 1",
            (dev["id"],),
        ).fetchone()
        if not last or last["kind"] != "device_online":
            log_event(c, dev["id"], "device_online", {
                "endpoint": endpoint,
                "gap_s": gap,
                "prev_last_seen": prev,
                "link": data.get("link") if data.get("link") is not None else dev["last_link"],
                "rssi": data.get("rssi") if data.get("rssi") is not None else dev["last_rssi"],
                "fw": data.get("fw") or dev["fw"],
            })
    link = data.get("link")
    if link is not None and link != dev["last_link"]:
        log_event(c, dev["id"], "device_link_change", {
            "endpoint": endpoint,
            "from": dev["last_link"],
            "to": link,
            "gap_s": gap,
            "rssi": data.get("rssi") if data.get("rssi") is not None else dev["last_rssi"],
        })


def log_offline_transitions(c: sqlite3.Connection) -> None:
    """Log one device_offline event per gap, using ONLINE_WINDOW_S."""
    rows = c.execute(
        "SELECT id,last_seen,last_link,last_rssi,fw FROM devices "
        "WHERE status='active' AND last_seen>0"
    ).fetchall()
    for r in rows:
        gap = now() - (r["last_seen"] or 0)
        if gap < ONLINE_WINDOW_S:
            continue
        last = c.execute(
            "SELECT kind FROM events WHERE device_id=? "
            "AND kind IN ('device_online','device_offline') ORDER BY id DESC LIMIT 1",
            (r["id"],),
        ).fetchone()
        if last and last["kind"] == "device_offline":
            continue
        log_event(c, r["id"], "device_offline", {
            "last_seen": r["last_seen"],
            "gap_s": gap,
            "threshold_s": ONLINE_WINDOW_S,
            "link": r["last_link"],
            "rssi": r["last_rssi"],
            "fw": r["fw"],
        })


def connectivity_log_loop():
    while True:
        try:
            with db_lock, db() as c:
                log_offline_transitions(c)
        except Exception as exc:  # noqa: BLE001
            print("connectivity log error", repr(exc), flush=True)
        time.sleep(10)


def row_to_device(r: sqlite3.Row) -> dict:
    return {
        "id": r["id"],
        "login": r["login"],
        "name": r["name"],
        "serial": r["serial"],
        "fw": r["fw"],
        "status": r["status"],
        "last_seen": r["last_seen"],
        "online": (now() - (r["last_seen"] or 0)) < ONLINE_WINDOW_S,
        "link": r["last_link"],
        "rssi": r["last_rssi"],
        "bus_age_s": r["bus_age_s"],
        "state": json.loads(r["state_json"]) if r["state_json"] else None,
        "state_ts": r["state_ts"],
        "poll_s": POLL_S,
        "claim_code": r["claim_code"],
    }


# ---------------------------------------------------------------- HTTP

class Api(BaseHTTPRequestHandler):
    server_version = "LeafControl/1.0"
    # Keep-alive: the board alone polls ping+sync+cmd every few seconds, and
    # HTTP/1.0 paid a fresh TCP handshake (and a thread) per request. Every
    # response sets Content-Length, so persistent connections are safe.
    # timeout bounds slow-loris readers once the socket stays open.
    # History requests do one full sample scan on a cold cache; 30 s used to
    # cut them off and the phone showed an empty history. Two minutes covers
    # the worst cold request without letting a silent client hold a thread.
    protocol_version = "HTTP/1.1"
    timeout = 120

    # ---------- infra

    def log_message(self, fmt, *args):
        # Board polling (cmd/sync/ping/ack) is the boot.log flood: the log once
        # grew to 1.85 GB. Quiet for 2xx/3xx on those paths, loud otherwise.
        line = "%s %s" % (self.address_string(), fmt % args)
        if ('" 2' in line or '" 3' in line) and "/api/device/" in line:
            return
        print(line, flush=True)

    def _send(self, code: int, body: bytes, ctype: str, extra: dict | None = None):
        self._drain_body()
        self._headers_done = True
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _drain_body(self):
        # HTTP/1.1 keep-alive corrupts the stream if an unread request body
        # stays in the socket. Handlers that ignore body() must still leave the
        # connection clean; oversized/aborted bodies just close the connection.
        if getattr(self, "_body_state", "init") != "init":
            return
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = 0
        if length <= 0:
            self._body_state = "clean"
            return
        if length > 65536:
            self.close_connection = True
            self._body_state = "skipped"
            return
        remaining = length
        while remaining > 0:
            chunk = self.rfile.read(min(remaining, 8192))
            if not chunk:
                self.close_connection = True
                break
            remaining -= len(chunk)
        self._body_state = "clean"

    def json(self, code: int, obj, extra: dict | None = None):
        self._send(code, json.dumps(obj, ensure_ascii=False).encode(), "application/json; charset=utf-8", extra)

    def err(self, code: int, message: str):
        self.json(code, {"error": message})

    def body(self) -> dict:
        self._body_state = "read"
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0:
            return {}
        if length > 4_000_000:
            self.close_connection = True
            raise ValueError("too large")
        raw = self.rfile.read(length)
        try:
            return json.loads(raw.decode("utf-8"))
        except Exception:
            self._body_log()
            return {}

    def _body_log(self):
        # A broken JSON body on an ingest path used to vanish silently: the
        # board received 200 and dropped the payload. Log once per minute.
        stamp = now()
        if getattr(self.__class__, "_last_body_err", 0) < stamp - 60:
            self.__class__._last_body_err = stamp
            print("WARN body: JSON parse failed from", self.client_address, flush=True)

    def cookies(self) -> dict:
        out = {}
        for part in (self.headers.get("Cookie") or "").split(";"):
            if "=" in part:
                k, v = part.split("=", 1)
                out[k.strip()] = v.strip()
        return out

    def is_secure_request(self) -> bool:
        """Запрос пришёл по HTTPS (напрямую или через прокси Keenetic).

        Keenetic терминирует TLS и переписывает Host на внутренний адрес, но
        оставляет заголовки X-Forwarded-*. Прямой доступ по LAN (без прокси)
        остаётся без Secure, иначе браузер не сохранит cookie на http.
        """
        forced = os.environ.get("LEAF_COOKIE_SECURE", "").strip().lower()
        if forced in ("1", "true", "yes"):
            return True
        if forced in ("0", "false", "no"):
            return False
        proto = (self.headers.get("X-Forwarded-Proto") or "").lower().strip()
        if proto:
            return proto == "https"
        if self.headers.get("X-Forwarded-For") or self.headers.get("X-Forwarded-Host"):
            return True
        host = (self.headers.get("Host") or "").lower().strip()
        return SERVER_BASE.startswith("https://") and bool(host) and host in SERVER_BASE.lower()

    def session_cookie(self, token: str) -> str:
        secure = "; Secure" if self.is_secure_request() else ""
        return f"leaf_session={token}; Path=/; HttpOnly; SameSite=Lax; Max-Age={SESSION_DAYS * 86400}{secure}"

    # ---------- auth helpers

    def user(self):
        token = self.cookies().get("leaf_session")
        if not token:
            return None
        with db_lock, db() as c:
            r = c.execute(
                "SELECT u.id,u.username,u.role,s.expires_at FROM sessions s "
                "JOIN users u ON u.id=s.user_id WHERE s.token=?",
                (token,),
            ).fetchone()
            if not r:
                return None
            if r["expires_at"] < now():
                c.execute("DELETE FROM sessions WHERE token=?", (token,))
                return None
            return {"id": r["id"], "username": r["username"], "role": r["role"]}

    def device(self):
        auth = self.headers.get("Authorization") or ""
        if auth.startswith("Bearer "):
            token = auth[7:].strip()
        else:
            # AT+HTTP на SIM800 не умеет свои заголовки — плата присылает токен
            # параметром. Сервер не логирует URL, поэтому он не утекает в логи.
            q = parse_qs(urlparse(self.path).query)
            token = (q.get("token") or [""])[0].strip()
        if not token:
            return None
        with db_lock, db() as c:
            return c.execute("SELECT * FROM devices WHERE device_token=?", (token,)).fetchone()

    def require_user(self):
        u = self.user()
        if not u:
            self.err(401, "auth required")
        return u

    def owned_device(self, u, device_ref: str):
        with db_lock, db() as c:
            if device_ref.isdigit():
                r = c.execute("SELECT * FROM devices WHERE id=?", (int(device_ref),)).fetchone()
            else:
                r = c.execute("SELECT * FROM devices WHERE login=?", (device_ref,)).fetchone()
        if not r:
            return None
        if u["role"] != "admin" and r["owner_id"] != u["id"]:
            return None
        return r

    # ---------- routing

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        self.route("GET")

    def do_POST(self):
        self.route("POST")

    def do_DELETE(self):
        self.route("DELETE")

    def do_PUT(self):
        self.route("PUT")

    def route(self, method: str):
        parsed = urlparse(self.path)
        path = parsed.path.rstrip("/") or "/"
        q = {k: v[-1] for k, v in parse_qs(parsed.query).items()}
        try:
            if path in ("/", "/index.html"):
                if self.user():
                    return self.serve_static("classic.html")
                return self.serve_static("login.html")
            if path in ("/classic", "/classic.html"):
                if self.user():
                    return self.serve_static("classic.html")
                return self._send(302, b"", "text/plain", {"Location": "/login"})
            if path == "/login":
                return self.serve_static("login.html")
            if path == "/admin":
                u = self.user()
                if not u:
                    return self._send(302, b"", "text/plain", {"Location": "/login"})
                if u["role"] != "admin":
                    return self.err(403, "admin only")
                return self.serve_static("admin.html")
            if path == "/settings":
                return self._send(302, b"", "text/plain", {"Location": "/"})
            if path == "/app.apk":
                # APK живёт на этом сервере (кладётся вместе с релизом);
                # редирект на GitHub остаётся запасным вариантом.
                if os.path.isfile(os.path.join(WEB_DIR, "app.apk")):
                    return self.serve_static("app.apk")
                return self._send(302, b"", "text/plain", {"Location": APK_URL})
            if path == "/ui":
                return self.json(200, {"ok": True})
            if path.startswith("/static/"):
                return self.serve_static(path[len("/static/"):])
            if path in ("/api/fw/latest", "/api/device/fw/latest") and method == "GET":
                # Последняя прошивка для платы. Имена: FR-2can.N (классический UI)
                # и FR-2can.N_nui (новый UI); старые t2can-N тоже принимаем.
                # При равном номере _nui приоритетнее.
                # /api/device/fw/latest — тот же ответ для платы: он проходит и
                # по plain-порту 8090, куда ходит модем без TLS.
                board = (q.get("board") or "CMD").upper()
                if board not in ("TCALL", "T2CAN", "CMD"):
                    return self.err(400, "unknown board")
                # The scan lives in fw_latest_name (cached per board); the old
                # inline copy re-listed the directory on every board poll.
                name = fw_latest_name(board)
                label = "FR-TCall" if board == "TCALL" else "FR-2can"
                cors = {"Access-Control-Allow-Origin": "*"}
                if name is None:
                    return self.json(200, {"ok": False, "board": board}, cors)
                full = os.path.join(WEB_DIR, "fw", name)
                mnum = re.search(r"(?:2can|tcall)[.-](\d+)", name, re.I)
                ver = mnum.group(1) if mnum else ""
                suffix = "_nui" if "_nui" in name.lower() else ""
                body = {
                    "ok": True,
                    "board": board,
                    "version": ver,
                    "name": label + "." + ver + suffix,
                    "file": name,
                    "url": SERVER_BASE + "/fw/" + name,
                    "size": os.path.getsize(full),
                    "sha256": fw_sha256(full),
                }
                if path == "/api/device/fw/latest":
                    # The modem has no TLS/SNI: give the board a plain-HTTP
                    # URL on this server's device port so GSM downloads work.
                    body["url"] = plain_fw_url(board)
                return self.json(200, body, cors)

            if path == "/api/device/fw/download" and method == "GET":
                # Binary image for the board. Lives under /api/device/ so the
                # plain HTTP port (modem path without TLS) serves it too.
                board = (q.get("board") or "CMD").upper()
                if board not in ("TCALL", "T2CAN", "CMD"):
                    return self.err(400, "unknown board")
                name = fw_latest_name(board)
                if not name:
                    return self.err(404, "no firmware")
                data = fw_bytes(name)
                if data is None:
                    return self.err(404, "no firmware")
                return self._send(200, data, "application/octet-stream",
                                  {"Content-Disposition": "attachment; filename=" + name})

            if path == "/api/app/latest" and method == "GET":
                local_apk = os.path.join(WEB_DIR, "app.apk")
                url = SERVER_BASE + "/app.apk" if os.path.isfile(local_apk) else APK_URL
                return self.json(200, {
                    "version": APP_VERSION,
                    "url": url,
                    "notes": APP_NOTES,
                })

            if path == "/api/health":
                return self.json(200, {"ok": True, "ts": now(), "rev": APP_REV,
                                       "app": APP_VERSION,
                                       "plain": PLAIN_STATE["ok"],
                                       "plain_port": PLAIN_STATE["port"],
                                       "host": (self.headers.get("Host") or "")[:64],
                                       "proto": (self.headers.get("X-Forwarded-Proto") or "")[:16],
                                       "fwd_host": (self.headers.get("X-Forwarded-Host") or "")[:64],
                                       "xff": (self.headers.get("X-Forwarded-For") or "")[:48]})
            if path.startswith("/api/"):
                return self.api(method, path, q)
            if method == "POST" and path in PWA_COMMANDS:
                return self.pwa_command(path, q)
            # Статика: /manifest.webmanifest, /sw.js, /icon-*.png, картинки PWA
            return self.serve_static(path.lstrip("/"))
        except Exception as exc:  # noqa: BLE001
            print("ERROR", path, repr(exc), flush=True)
            # With HTTP/1.1 a second response after partially-sent headers
            # corrupts the keep-alive stream; only answer if nothing left yet.
            if not getattr(self, "_headers_done", False):
                self.err(500, "internal error")

    def api(self, method: str, path: str, q: dict):
        # ---------- auth
        if path == "/api/auth/register" and method == "POST":
            return self.register()
        if path == "/api/feedback" and method == "POST":
            return self.post_feedback()
        if path == "/api/notices" and method == "GET":
            u = self.require_user()
            if not u:
                return
            with db_lock, db() as c:
                rows = c.execute(
                    "SELECT id,text,created_at,read_at FROM notices WHERE user_id=?"
                    " ORDER BY id DESC LIMIT 20", (u["id"],)).fetchall()
            items = [dict(r) for r in rows]
            return self.json(200, {"items": items,
                                   "unread": sum(1 for x in items if not x["read_at"])})
        if path == "/api/notices/read" and method == "POST":
            u = self.require_user()
            if not u:
                return
            nid = self.body().get("id")
            with db_lock, db() as c:
                if nid:
                    c.execute("UPDATE notices SET read_at=? WHERE id=? AND user_id=? AND read_at IS NULL",
                              (now(), int(nid), u["id"]))
                else:
                    c.execute("UPDATE notices SET read_at=? WHERE user_id=? AND read_at IS NULL",
                              (now(), u["id"]))
            return self.json(200, {"ok": True})
        if path == "/api/claim" and method == "POST":
            return self.claim_device()
        if path == "/api/auth/login" and method == "POST":
            return self.login()
        if path == "/api/auth/logout" and method == "POST":
            return self.logout()
        if path == "/api/auth/me" and method == "GET":
            u = self.require_user()
            if not u:
                return
            return self.json(200, {"user": u})
        if path == "/api/auth/password" and method == "POST":
            return self.change_password()

        # ---------- board endpoints (no user session)
        if path == "/api/device/enroll" and method == "POST":
            return self.device_enroll()
        if path == "/api/device/ping" and method == "POST":
            return self.device_ping()
        if path == "/api/device/hist" and method == "POST":
            return self.device_hist()
        if path == "/api/device/sync" and method == "POST":
            return self.device_sync()
        if path == "/api/device/state" and method == "POST":
            return self.device_state()
        if path == "/api/device/heartbeat" and method == "POST":
            return self.device_heartbeat()
        if path == "/api/device/canlog" and method == "POST":
            return self.device_canlog(q)
        if path == "/api/device/session" and method == "POST":
            return self.device_session()
        if path == "/api/device/history-clear" and method == "POST":
            return self.device_history_clear()
        if path == "/api/device/cmd" and method == "GET":
            return self.device_cmd_poll(q)
        if path == "/api/device/ack" and method == "POST":
            return self.device_ack()

        # ---------- user endpoints
        if path == "/api/stats" and method == "GET":
            return self.get_stats(q)
        if path == "/api/samples" and method == "GET":
            return self.get_samples(q)
        if path == "/api/export/xlsx" and method == "GET":
            return self.export_xlsx(q)
        if path == "/api/settings" and method == "GET":
            return self.get_settings()
        if path == "/api/settings" and method == "POST":
            return self.post_settings()
        if path == "/api/maintenance" and method == "GET":
            return self.maintenance_list(q)
        if path == "/api/maintenance" and method == "POST":
            return self.maintenance_add()
        if path == "/api/maintenance/done" and method == "POST":
            return self.maintenance_done()
        if path == "/api/config" and method == "GET":
            return self.get_config(q)
        if path == "/api/config" and method == "POST":
            return self.post_config()
        if path == "/api/device/config" and method == "POST":
            return self.device_config()
        if path == "/api/status" and method == "GET":
            return self.pwa_status(q)
        if path in ("/api/trips", "/api/charges", "/api/climate") and method == "GET":
            return self.pwa_history(path, q)
        if path in ("/api/trips/clear", "/api/charges/clear", "/api/climate/clear") and method == "POST":
            u = self.require_user()
            if not u:
                return
            dev = self.owned_device(u, str((self.body() or {}).get("device", ""))) \
                or self.pwa_pick_device(u)
            if not dev:
                return self.err(404, "device not found")
            if path.endswith("charges/clear"):
                scope = "charges"
            elif path.endswith("climate/clear"):
                scope = "climate"
            else:
                scope = "trips"
            ts = self.clear_history(dev, scope)
            return self.json(200, {"ok": True, "cleared_at": ts})
        if path == "/api/history/clear" and method == "POST":
            u = self.require_user()
            if not u:
                return
            b = self.body() or {}
            dev = self.owned_device(u, str(b.get("device", ""))) or self.pwa_pick_device(u)
            if not dev:
                return self.err(404, "device not found")
            scope = str(b.get("scope") or "all")
            if scope not in ("trips", "climate", "charges", "all"):
                return self.err(400, "bad scope")
            ts = self.clear_history(dev, scope)
            return self.json(200, {"ok": True, "cleared_at": ts})
        if path == "/api/session" and method == "POST":
            return self.put_session()
        if path == "/api/tariff":
            b = self.body()
            dev, uid = None, 0
            if method == "POST":
                u = self.require_user()
                if u:
                    uid = u["id"]
                    dev = (self.owned_device(u, str(b.get("device", "") or ""))
                           or self.pwa_pick_device(u))
            pairs = {"tariff_day": b.get("day"), "tariff_night": b.get("night"),
                     "night_from": b.get("from"), "night_to": b.get("to")}
            with db_lock, db() as c:
                if method == "POST":
                    for k, v in pairs.items():
                        if v is not None:
                            c.execute("INSERT OR REPLACE INTO app_settings(key,value) VALUES(?,?)",
                                      (k, str(v)))
                    # Тариф уезжает и на плату: единый источник — сервер.
                    if dev:
                        for k, v in pairs.items():
                            if v is None:
                                continue
                            c.execute(
                                "INSERT INTO commands(device_id,user_id,name,args,status,created_at)"
                                " VALUES(?,?,?,?,?,?)",
                                (dev["id"], uid, "set_config",
                                 json.dumps({"key": k, "value": v}, ensure_ascii=False),
                                 "queued", now()),
                            )
                    cfg = self.settings_all(c)
                else:
                    cfg = self.settings_all(c)
            return self.json(200, {
                "day": float(cfg["tariff_day"]), "night": float(cfg["tariff_night"]),
                "from": int(float(cfg["night_from"])), "to": int(float(cfg["night_to"])),
                "petrol_price": float(cfg["petrol_price"]),
                "petrol_l100": float(cfg["petrol_l100"]),
                "pushed": dev["id"] if dev else None,
            })
        if path == "/api/device/select" and method == "POST":
            u = self.require_user()
            if not u:
                return
            ref = str(self.body().get("device", "")).strip()
            d = self.owned_device(u, ref) if ref else None
            if not d:
                return self.err(404, "device not found")
            cookie = f"leaf_dev={d['id']}; Path=/; SameSite=Lax; Max-Age={365 * 86400}"
            if self.is_secure_request():
                cookie += "; Secure"
            return self.json(200, {"ok": True, "device": d["id"], "login": d["login"],
                                   "name": d["name"]}, {"Set-Cookie": cookie})

        if path == "/api/devices" and method == "GET":
            return self.list_devices()
        if path == "/api/state" and method == "GET":
            return self.get_state(q)
        if path == "/api/hist" and method == "GET":
            return self.get_hist(q)
        if path == "/api/sessions" and method == "GET":
            return self.get_sessions(q)
        if path == "/api/history-state" and method == "GET":
            return self.history_state(q)
        if path == "/api/session" and method == "GET":
            return self.get_session(q)
        if path == "/api/cmd" and method == "POST":
            return self.post_cmd()
        if path.startswith("/api/devices/") and method == "PUT":
            return self.rename_device(path)
        if path == "/api/sched" and method == "GET":
            return self.get_sched(q)
        if path == "/api/sched" and method == "POST":
            return self.post_sched()
        if path == "/api/sched/cancel" and method == "POST":
            return self.cancel_sched()
        if path == "/api/notify/token" and method == "POST":
            return self.register_fcm()

        # ---------- admin endpoints
        if path.startswith("/api/admin/"):
            u = self.require_user()
            if not u:
                return
            if u["role"] != "admin":
                return self.err(403, "admin only")
            return self.admin(method, path, q)

        return self.err(404, "unknown api")

    # ---------- static

    def serve_static(self, name: str):
        name = name.replace("\\", "/").lstrip("/")
        full = os.path.normpath(os.path.join(WEB_DIR, name))
        if os.path.commonpath((os.path.abspath(WEB_DIR), os.path.abspath(full))) != os.path.abspath(WEB_DIR) or not os.path.isfile(full):
            return self.err(404, "not found")
        ctype = {
            ".html": "text/html; charset=utf-8",
            ".js": "application/javascript; charset=utf-8",
            ".css": "text/css; charset=utf-8",
            ".png": "image/png",
            ".svg": "image/svg+xml",
            ".ico": "image/x-icon",
            ".json": "application/json",
            ".webmanifest": "application/manifest+json",
        }.get(os.path.splitext(full)[1].lower(), "application/octet-stream")
        extra = {"Access-Control-Allow-Origin": "*"} if name.startswith("fw/") else None
        size = os.path.getsize(full)
        if size > 1 << 20:
            # app.apk (~18 MB) and /fw/*.bin (~2 MB each): reading the whole
            # file per request burns RAM and the first-byte latency of an OTA
            # retry. Stream it; headers go out first, so mark them sent.
            self._drain_body()
            self._headers_done = True
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(size))
            self.send_header("Cache-Control", "no-store")
            for k, v in (extra or {}).items():
                self.send_header(k, v)
            self.end_headers()
            if self.command != "HEAD":
                with open(full, "rb") as fh:
                    while True:
                        block = fh.read(65536)
                        if not block:
                            break
                        try:
                            self.wfile.write(block)
                        except OSError:
                            break
            return
        with open(full, "rb") as fh:
            data = fh.read()
        self._send(200, data, ctype, extra)

    # ---------- auth

    def register(self):
        """Свободная регистрация владельца: свой логин и пароль, машины добавляются кодом."""
        data = self.body()
        username = (data.get("username") or "").strip().lower()
        password = data.get("password") or ""
        if not re.fullmatch(r"[a-z0-9_.-]{3,32}", username):
            return self.err(400, "логин: 3–32 символа, латиница, цифры, . _ -")
        if len(password) < 8:
            return self.err(400, "пароль короче 8 символов")
        # hash_password also costs 150-400 ms: compute it before taking the
        # global lock, the unique username check is re-checked by the INSERT.
        digest = hash_password(password)
        with db_lock, db() as c:
            if c.execute("SELECT 1 FROM users WHERE username=?", (username,)).fetchone():
                return self.err(409, "такой логин уже занят")
            cur = c.execute(
                "INSERT INTO users(username, pass_hash, role, created_at) VALUES(?,?,?,?)",
                (username, digest, "owner", now()),
            )
            uid = cur.lastrowid
            token = secrets.token_urlsafe(32)
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      (token, uid, now(), now() + SESSION_DAYS * 86400))
            log_event(c, None, "account_registered", {"username": username})
        cookie = self.session_cookie(token)
        self.json(200, {"ok": True, "user": {"id": uid, "username": username, "role": "owner"}},
                  {"Set-Cookie": cookie})

    def post_feedback(self):
        """Сообщение от владельца: что не работает, что улучшить."""
        u = self.require_user()
        if not u:
            return
        text = (self.body().get("text") or "").strip()
        if len(text) < 5:
            return self.err(400, "слишком коротко")
        if len(text) > 2000:
            text = text[:2000]
        stamp = now()
        with db_lock, db() as c:
            c.execute("INSERT INTO feedback(user_id,text,created_at,status) VALUES(?,?,?,'new')",
                      (u["id"], text, stamp))
            log_event(c, None, "feedback_new", {"username": u["username"]})
        threading.Thread(target=send_feedback_mail,
                         args=(u["username"], text, stamp), daemon=True).start()
        return self.json(200, {"ok": True})

    def claim_device(self):
        """Привязка платы к аккаунту по коду с её экрана."""
        u = self.require_user()
        if not u:
            return
        code = normalize_code(self.body().get("code"))
        if len(code) < 16:
            return self.err(400, "код слишком короткий")
        with db_lock, db() as c:
            # Код с экрана платы — это ключ к машине. Он действует всегда, поэтому
            # плату можно перенести в другой аккаунт, даже если она уже привязана.
            rows = c.execute("SELECT * FROM devices WHERE claim_code IS NOT NULL").fetchall()
            match = None
            for r in rows:
                if normalize_code(r["claim_code"]) == code:
                    match = r
                    break
            if not match:
                return self.err(404, "код не найден — проверьте его на экране платы")
            prev_owner = match["owner_id"]
            if prev_owner == u["id"]:
                return self.json(200, {"ok": True, "device_id": match["id"],
                                       "login": match["login"], "already": True})
            c.execute(
                "UPDATE devices SET owner_id=?, status='active', claim_code=? WHERE id=?",
                (u["id"], match["claim_code"], match["id"]),
            )
            log_event(c, match["id"], "device_claimed",
                      {"by": u["username"], "from_user": prev_owner})
        self.json(200, {"ok": True, "device_id": match["id"], "login": match["login"]})

    def login(self):
        ip = (self.client_address[0] if self.client_address else "?")
        if login_blocked(ip):
            return self.err(429, "слишком много попыток входа, подождите 5 минут")
        data = self.body()
        username = (data.get("username") or "").strip()
        password = data.get("password") or ""
        with db_lock, db() as c:
            r = c.execute("SELECT * FROM users WHERE username=?", (username,)).fetchone()
        # PBKDF2 runs 150-400 ms. Verifying it inside db_lock stopped every
        # board ping/sync for that window on every login attempt (and the
        # anti-brute-force path fires it on purpose, repeatedly).
        ok = r is not None and verify_password(password, r["pass_hash"])
        with db_lock, db() as c:
            if not ok:
                log_event(c, None, "login_failed", {"username": username})
                login_failed(ip)
                return self.err(401, "неверный логин или пароль")
            token = secrets.token_urlsafe(32)
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                (token, r["id"], now(), now() + SESSION_DAYS * 86400),
            )
            log_event(c, None, "login_ok", {"username": username})
        login_ok(ip)
        cookie = self.session_cookie(token)
        self.json(200, {"ok": True, "user": {"id": r["id"], "username": r["username"], "role": r["role"]}},
                  {"Set-Cookie": cookie})

    def logout(self):
        token = self.cookies().get("leaf_session")
        if token:
            with db_lock, db() as c:
                c.execute("DELETE FROM sessions WHERE token=?", (token,))
        self.json(200, {"ok": True}, {"Set-Cookie": "leaf_session=; Path=/; Max-Age=0"})

    def change_password(self):
        u = self.require_user()
        if not u:
            return
        data = self.body()
        old = data.get("old") or ""
        new = data.get("new") or ""
        if len(new) < 8:
            return self.err(400, "пароль короче 8 символов")
        digest = hash_password(new)
        with db_lock, db() as c:
            r = c.execute("SELECT pass_hash FROM users WHERE id=?", (u["id"],)).fetchone()
        # PBKDF2 (both directions) outside db_lock: the write lock is global.
        if not r or not verify_password(old, r["pass_hash"]):
            return self.err(403, "старый пароль неверен")
        with db_lock, db() as c:
            c.execute("UPDATE users SET pass_hash=? WHERE id=?", (digest, u["id"]))
            log_event(c, None, "password_changed", {"username": u["username"]})
        self.json(200, {"ok": True})

    # ---------- board

    def device_enroll(self):
        """Регистрация платы. Возвращает токен устройства и код привязки."""
        data = self.body()
        serial = (data.get("serial") or "").strip()
        login = (data.get("login") or "").strip().lower()
        fw = data.get("fw") or ""
        name = data.get("name") or "Leaf"
        with db_lock, db() as c:
            row = None
            if serial:
                row = c.execute("SELECT * FROM devices WHERE serial=?", (serial,)).fetchone()
            if not row and login:
                row = c.execute("SELECT * FROM devices WHERE login=?", (login,)).fetchone()
            if row:
                # serial может смениться (перепрошивка, MAC-источник) —
                # обновляем, если он ещё не занят другой платой.
                sets, params = "fw=?, last_seen=?", [fw, now()]
                if serial and not c.execute(
                    "SELECT 1 FROM devices WHERE serial=? AND id<>?",
                    (serial, row["id"]),
                ).fetchone():
                    sets += ", serial=?"
                    params.append(serial)
                params.append(row["id"])
                c.execute(f"UPDATE devices SET {sets} WHERE id=?", params)
                return self.json(200, {
                    "device_token": row["device_token"],
                    "status": row["status"],
                    "device_id": row["id"],
                    "claim_code": row["claim_code"] or "",
                })
            base = login or ("dev-" + re.sub(r"[^a-z0-9]", "", (serial or secrets.token_hex(4)).lower()))
            unique = base
            n = 0
            while c.execute("SELECT 1 FROM devices WHERE login=?", (unique,)).fetchone():
                n += 1
                unique = "%s%d" % (base, n)
            token = secrets.token_hex(24)
            code = make_claim_code()
            cur = c.execute(
                "INSERT INTO devices(login,name,serial,fw,owner_id,device_token,status,created_at,last_seen,claim_code)"
                " VALUES(?,?,?,?,NULL,?,?,?,?,?)",
                (unique, name, serial or None, fw, token, "unclaimed", now(), now(), code),
            )
            log_event(c, cur.lastrowid, "device_enrolled", {"serial": serial, "code": code})
        self.json(200, {"device_token": token, "status": "unclaimed",
                        "device_id": cur.lastrowid, "claim_code": code})

    def device_heartbeat(self):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        data = self.body()
        data["link"] = normalize_link(data.get("link"), data.get("rssi"), "heartbeat")
        with db_lock, db() as c:
            note_device_contact(c, dev, "heartbeat", data)
            c.execute(
                "UPDATE devices SET last_seen=?, last_link=?, last_rssi=?, bus_age_s=? WHERE id=?",
                (now(), data.get("link"), data.get("rssi"), data.get("bus_age_s"), dev["id"]),
            )
        self.json(200, {"ok": True, "poll_s": POLL_S})

    def device_ping(self):
        """Лёгкий признак жизни: версия прошивки и канал связи, без телеметрии."""
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        d = self.body()
        fw = (d.get("fw") or "").strip()[:64]
        d["link"] = normalize_link(d.get("link"), d.get("rssi"), "ping")
        with db_lock, db() as c:
            note_device_contact(c, dev, "ping", {"link": d.get("link"),
                                                  "rssi": d.get("rssi"), "fw": fw or None})
            c.execute(
                "UPDATE devices SET last_seen=?, last_link=COALESCE(?, last_link),"
                " last_rssi=COALESCE(?, last_rssi), fw=COALESCE(?, fw)"
                " WHERE id=?",
                (now(), d.get("link"), d.get("rssi"), fw or None, dev["id"]),
            )
        return self.json(200, {"ok": True, "ts": int(now())})

    def device_hist(self):
        """Пачка точек, накопленных платой, пока не было связи."""
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        d = self.body()
        pts = d.get("points") or []
        if not isinstance(pts, list):
            return self.err(400, "points must be a list")
        added = 0
        with db_lock, db() as c:
            seen = set()
            for p in pts[:500]:
                try:
                    ts = int(p[0])
                    soc = float(p[1])
                    kw = float(p[2])
                    batt = float(p[3])
                    spd = float(p[4])
                except (TypeError, ValueError, IndexError):
                    continue
                if ts in seen or not now() - 365 * 86400 <= ts <= now() + 300:
                    continue
                seen.add(ts)
                if c.execute("SELECT 1 FROM samples WHERE device_id=? AND ts=? LIMIT 1",
                             (dev["id"], ts)).fetchone():
                    continue
                payload = json.dumps({"soc": soc, "pack_kw": kw, "batt": batt,
                                      "spd": spd, "hist": True}, ensure_ascii=False)
                insert_sample(c, dev["id"], ts, payload,
                              {"soc": soc, "pack_kw": kw, "spd": spd})
                added += 1
        return self.json(200, {"ok": True, "added": added})

    def device_canlog(self, q):
        """Кусок CAN-сессии: плата шлёт файл по 192 КБ до полной выгрузки."""
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        name = (q.get("name") or "").strip()
        if not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", name):
            return self.err(400, "bad name")
        try:
            off = max(0, int(q.get("off") or 0))
            total = max(0, int(q.get("total") or 0))
        except ValueError:
            return self.err(400, "bad offset")
        last = (q.get("last") or "") in ("1", "true", "yes")
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > 1_000_000:
            return self.err(413, "bad chunk size")

        folder = os.path.join(CAN_DIR, str(dev["id"]))
        os.makedirs(folder, exist_ok=True)
        full = os.path.join(folder, name)
        if off > 0:
            # продолжить можно только уже начатый файл: иначе получится дыра
            if not os.path.isfile(full) or os.path.getsize(full) < off:
                return self.err(409, "offset mismatch")
            mode = "r+b"
        else:
            mode = "wb"
        got = 0
        try:
            with open(full, mode) as fh:
                fh.seek(off)
                while got < length:
                    piece = self.rfile.read(min(65536, length - got))
                    if not piece:
                        break
                    fh.write(piece)
                    got += len(piece)
                fh.truncate()
        except OSError as exc:  # noqa: BLE001
            print("CAN WRITE", name, repr(exc), flush=True)
            return self.err(500, "write failed")
        # The body was consumed here, not by body(): tell the keep-alive drain.
        # A truncated upload leaves the stream unusable for the next request.
        if got >= length:
            self._body_state = "read"
        else:
            self._body_state = "skipped"
            self.close_connection = True

        size = os.path.getsize(full)
        complete = 1 if (last and (total == 0 or size >= total)) else 0
        started = 0
        m = re.match(r"can_(\d+)\.bin$", name)
        if m:
            started = int(m.group(1))
        with db_lock, db() as c:
            c.execute(
                "INSERT INTO can_logs(device_id,name,size,total,complete,started_at,uploaded_at)"
                " VALUES(?,?,?,?,?,?,?)"
                " ON CONFLICT(device_id,name) DO UPDATE SET size=excluded.size,"
                " total=excluded.total, complete=excluded.complete,"
                " uploaded_at=excluded.uploaded_at",
                (dev["id"], name, size, total, complete, started, now()),
            )
        print("CAN chunk %s off=%d +%d size=%d%s" % (name, off, got, size,
                                                     " (done)" if complete else ""), flush=True)
        return self.json(200, {"ok": True, "size": size, "complete": bool(complete)})

    def device_sync(self):
        """Один запрос на цикл: состояние + подтверждения + очередь команд."""
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        data = self.body()
        try:
            ts = int(data.pop("ts", now()))
        except (TypeError, ValueError):
            return self.err(400, "bad timestamp")
        if not now() - 365 * 86400 <= ts <= now() + 300:
            return self.err(400, "bad timestamp")
        acks = data.pop("ack", []) or []
        nacks = data.pop("nack", []) or []
        if not isinstance(acks, list) or not isinstance(nacks, list):
            return self.err(400, "bad acknowledgements")
        link = data.pop("link", None)
        rssi = data.pop("rssi", None)
        link = normalize_link(link, rssi, "sync")
        bus_age = data.pop("bus_age_s", None)
        fw = data.pop("fw", None)

        state_json = json.dumps(data, ensure_ascii=False)
        with db_lock, db() as c:
            if "locked" in data:
                try:
                    prev_state = json.loads(dev["state_json"] or "{}")
                except (TypeError, ValueError):
                    prev_state = {}
                data["locked"], data["lock_ts"] = normalize_lock(
                    data.get("locked"), prev_state.get("locked"), prev_state.get("lock_ts") or 0,
                    data, c, dev["id"], now())
                state_json = json.dumps(data, ensure_ascii=False)
            note_device_contact(c, dev, "sync", {"link": link, "rssi": rssi, "fw": fw})
            c.execute(
                "UPDATE devices SET state_json=?, state_ts=?, last_seen=?, last_link=?, last_rssi=?,"
                " bus_age_s=?, fw=COALESCE(?, fw) WHERE id=?",
                (state_json, ts, now(), link, rssi,
                 bus_age, fw, dev["id"]),
            )
            last = c.execute(
                "SELECT ts FROM samples WHERE device_id=? ORDER BY ts DESC LIMIT 1", (dev["id"],)
            ).fetchone()
            if not last or ts - last["ts"] >= 5:
                insert_sample(c, dev["id"], ts, state_json, data)
            for aid in acks[:8]:
                try:
                    c.execute("UPDATE commands SET status='done', acked_at=? WHERE id=? AND device_id=? AND status IN ('queued','delivered')",
                              (now(), int(aid), dev["id"]))
                except (TypeError, ValueError):
                    pass
            for aid in nacks[:8]:
                try:
                    cmd_row = c.execute(
                        "SELECT name,args FROM commands WHERE id=? AND device_id=? AND status IN ('queued','delivered')",
                        (int(aid), dev["id"])).fetchone()
                    c.execute("UPDATE commands SET status='failed', acked_at=? WHERE id=? AND device_id=? AND status IN ('queued','delivered')",
                              (now(), int(aid), dev["id"]))
                    # A sleeping CAN bus often rejects the first climate
                    # request (the wake frame gets no ACK) but accepts the
                    # retry a few seconds later while the bus is still awake.
                    # Re-queue clim_on exactly once; the board reports the
                    # duplicate-safe sequence, so one retry cannot double-run.
                    if cmd_row and cmd_row["name"] == "clim_on":
                        try:
                            cargs = json.loads(cmd_row["args"] or "{}")
                        except (TypeError, ValueError):
                            cargs = {}
                        if not cargs.get("_retry"):
                            cargs["_retry"] = 1
                            c.execute(
                                "INSERT INTO commands(device_id,name,args,status,created_at)"
                                " VALUES(?,?,?, 'queued', ?)",
                                (dev["id"], "clim_on",
                                 json.dumps(cargs, ensure_ascii=False), now()))
                except (TypeError, ValueError):
                    pass
            # Команды старше 10 минут без подтверждения считаем потерянными
            # (плата уснула посреди отправки) и возвращаем в очередь — кроме
            # fw_update. Плата при OTA перезагружается ДО подтверждения, поэтому
            # скачавшая образ fw_update вечно висел бы «delivered» и
            # переотправлялся: каждое повторение — скачивание 2 МБ (рвёт Wi-Fi)
            # и ребут каждые 10 минут. Вердикт — по версии, которую плата сама
            # сообщает в этом sync: совпала с образом из URL — команда выполнена.
            stale = c.execute(
                "SELECT id,args FROM commands"
                " WHERE device_id=? AND status='delivered' AND name='fw_update'"
                " AND delivered_at < ?",
                (dev["id"], now() - 600),
            ).fetchall()
            for row in stale:
                try:
                    url = str(json.loads(row["args"] or "{}").get("url") or "")
                except (ValueError, TypeError):
                    url = ""
                mver = re.search(r"(?:FR-2can|FR-TCall|t2can|tcall)[.-]\d+", url, re.I)
                fw_now = ((fw or dev["fw"]) or "").strip().lower()
                if mver and mver.group(0).lower() in fw_now:
                    c.execute("UPDATE commands SET status='done', acked_at=?,"
                              " result='{\"note\":\"board already on target fw\"}' WHERE id=?",
                              (now(), row["id"]))
                else:
                    c.execute("UPDATE commands SET status='failed', acked_at=?,"
                              " result='{\"error\":\"no ack, not auto-requeued (OTA)\"}' WHERE id=?",
                              (now(), row["id"]))
            c.execute(
                "UPDATE commands SET status='queued', delivered_at=NULL"
                " WHERE device_id=? AND status='delivered' AND name<>'fw_update' AND delivered_at < ?",
                (dev["id"], now() - 600),
            )
            # A scheduled climate command must never execute hours after its
            # intended start if the board goes offline before fetching it.
            for stale in c.execute(
                "SELECT id,args FROM commands WHERE device_id=? AND status IN ('queued','delivered') "
                "AND name='clim_on' AND args LIKE '%_schedule_expires_at%'", (dev["id"],)
            ).fetchall():
                try:
                    expired = int(json.loads(stale["args"])["_schedule_expires_at"]) < now()
                except (ValueError, TypeError, KeyError):
                    expired = True
                if expired:
                    c.execute("UPDATE commands SET status='expired' WHERE id=?", (stale["id"],))
            row = c.execute(
                "SELECT * FROM commands WHERE device_id=? AND status='queued' ORDER BY id LIMIT 1",
                (dev["id"],),
            ).fetchone()
            cmd = None
            if row:
                c.execute("UPDATE commands SET status='delivered', delivered_at=? WHERE id=?",
                          (now(), row["id"]))
                cmd = {"id": row["id"], "name": row["name"],
                       "args": json.loads(row["args"]) if row["args"] else {}}
            want_cfg = (now() - (dev["config_ts"] or 0)) > 300
            online = True
        self.json(200, {"ok": True, "cmd": cmd, "poll_s": 5, "config": want_cfg,
                        "online": online, "claim_code": dev["claim_code"] or "",
                        "ts": now()})

    def device_state(self):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        data = self.body()
        try:
            ts = int(data.pop("ts", now()))
        except (TypeError, ValueError):
            return self.err(400, "bad timestamp")
        if not now() - 365 * 86400 <= ts <= now() + 300:
            return self.err(400, "bad timestamp")
        with db_lock, db() as c:
            if "locked" in data:
                try:
                    prev_state = json.loads(dev["state_json"] or "{}")
                except (TypeError, ValueError):
                    prev_state = {}
                data["locked"], data["lock_ts"] = normalize_lock(
                    data.get("locked"), prev_state.get("locked"), prev_state.get("lock_ts") or 0,
                    data, c, dev["id"], now())
            note_device_contact(c, dev, "state")
            c.execute(
                "UPDATE devices SET state_json=?, state_ts=?, last_seen=?, bus_age_s=? WHERE id=?",
                (json.dumps(data, ensure_ascii=False), ts, now(), data.get("bus_age_s"), dev["id"]),
            )
            insert_sample(c, dev["id"], ts, json.dumps(data, ensure_ascii=False), data)
        self.json(200, {"ok": True})

    def device_session(self):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        d = self.body()
        kind = d.get("kind")
        if kind not in ("trip", "charge", "climate"):
            return self.err(400, "kind must be trip|charge|climate")
        try:
            started_at = int(d.get("started_at"))
        except (ValueError, TypeError):
            return self.err(400, "started_at required")
        if not now() - 365 * 86400 <= started_at <= now() + 300:
            return self.err(400, "bad started_at")
        with db_lock, db() as c:
            # Очищенная история не должна вернуться из очереди платы.
            cl = c.execute("SELECT cleared_at FROM history_clears WHERE device_id=? AND kind=?",
                           (dev["id"], kind)).fetchone()
            if cl and started_at <= cl["cleared_at"]:
                return self.json(200, {"ok": True, "skipped": True})
            # Повторная отправка после офлайна: та же запись не должна
            # задваиваться в истории.
            dup = c.execute(
                "SELECT id FROM dev_sessions WHERE device_id=? AND kind=? AND started_at=? LIMIT 1",
                (dev["id"], kind, started_at),
            ).fetchone()
            if dup:
                return self.json(200, {"ok": True, "session_id": dup["id"], "duplicate": True})
            cur = c.execute(
                "INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,duration_s,distance_km,"
                "energy_kwh,soc_start,soc_end,meta) VALUES(?,?,?,?,?,?,?,?,?,?)",
                (dev["id"], kind, started_at, d.get("ended_at"), d.get("duration_s"),
                 d.get("distance_km"), d.get("energy_kwh"), d.get("soc_start"), d.get("soc_end"),
                 json.dumps(d, ensure_ascii=False)),
            )
            sid = cur.lastrowid
            log_event(c, dev["id"], f"session_{kind}", {"id": sid, "kwh": d.get("energy_kwh")})
        self.json(200, {"ok": True, "session_id": sid})

    def history_state(self, q):
        u = self.require_user()
        if not u:
            return
        dev = self.owned_device(u, str(q.get("device", ""))) or self.pwa_pick_device(u)
        if not dev:
            return self.err(404, "device not found")
        with db_lock, db() as c:
            rows = c.execute("SELECT kind,cleared_at FROM history_clears WHERE device_id=?",
                             (dev["id"],)).fetchall()
        self.json(200, {"ok": True, "clears": {r["kind"]: r["cleared_at"] for r in rows}})

    def clear_history(self, dev, scope, board_triggered=False):
        """Clear one history scope on the server and tell the other two sides.

        The server is the authority: a clear writes a marker so records that
        are still queued on the board (or cached offline in an app) cannot
        resurrect the deleted history. A durable command makes the board clear
        its own files even if it is offline at the moment of the clear.
        """
        kinds = {"trips": ("trip",),
                 "climate": ("climate",),
                 "charges": ("charge",),
                 "all": ("trip", "climate", "charge")}.get(scope, ("trip",))
        ts = now()
        with db_lock, db() as c:
            for kind in kinds:
                c.execute("DELETE FROM dev_sessions WHERE device_id=? AND kind=?",
                          (dev["id"], kind))
                c.execute("INSERT OR REPLACE INTO history_clears(device_id,kind,cleared_at)"
                          " VALUES(?,?,?)", (dev["id"], kind, ts))
            if not board_triggered:
                c.execute("INSERT INTO commands(device_id,user_id,name,args,status,created_at)"
                          " VALUES(?,?,?,?,?,?)",
                          (dev["id"], None, "history_clear",
                           json.dumps({"scope": scope}), "queued", ts))
            log_event(c, dev["id"], "history_clear",
                      {"scope": scope, "by_board": board_triggered})
        return ts

    def device_history_clear(self):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        b = self.body() or {}
        scope = str(b.get("scope") or "all")
        if scope not in ("trips", "climate", "charges", "all"):
            return self.err(400, "bad scope")
        ts = self.clear_history(dev, scope, board_triggered=True)
        self.json(200, {"ok": True, "cleared_at": ts})

    def put_session(self):
        """A phone-created session joins the same history as board sessions."""
        u = self.require_user()
        if not u:
            return
        b = self.body() or {}
        payload = dict(b)
        # Phone clients before the energy-unit fix sent watts as kWh. Normalise
        # at ingest so new rows match the repaired history.
        if b.get("device") and "energy_units" not in payload:
            try:
                value = float(payload.get("energy_kwh") or 0)
            except (TypeError, ValueError):
                value = 0.0
            if value > 0:
                payload["energy_kwh"] = value * 1000.0
                payload["energy_units"] = "kwh_legacy_fixed"
        dev = self.owned_device(u, str(b.get("device", ""))) or self.pwa_pick_device(u)
        if not dev:
            return self.err(404, "device not found")
        kind = b.get("kind")
        if kind not in ("trip", "charge", "climate"):
            return self.err(400, "kind must be trip|charge|climate")
        try:
            started = int(b.get("started_at"))
        except (ValueError, TypeError):
            return self.err(400, "started_at required")
        if not now() - 365 * 86400 <= started <= now() + 300:
            return self.err(400, "bad started_at")
        with db_lock, db() as c:
            cl = c.execute("SELECT cleared_at FROM history_clears WHERE device_id=? AND kind=?",
                           (dev["id"], kind)).fetchone()
            if cl and started <= cl["cleared_at"]:
                return self.json(200, {"ok": True, "skipped": True})
            # A phone and the board start the same session up to a minute apart;
            # exact matching would keep both copies in the shared history.
            dup = c.execute(
                "SELECT id FROM dev_sessions WHERE device_id=? AND kind=? "
                "AND ABS(started_at-?)<=120 ORDER BY ABS(started_at-?) LIMIT 1",
                (dev["id"], kind, started, started),
            ).fetchone()
            if dup:
                return self.json(200, {"ok": True, "session_id": dup["id"], "duplicate": True})
            cur = c.execute(
                "INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,duration_s,distance_km,"
                "energy_kwh,soc_start,soc_end,meta) VALUES(?,?,?,?,?,?,?,?,?,?)",
                (dev["id"], kind, started, payload.get("ended_at"), payload.get("duration_s"),
                 payload.get("distance_km"), payload.get("energy_kwh"), payload.get("soc_start"),
                 payload.get("soc_end"), json.dumps(payload, ensure_ascii=False)))
            sid = cur.lastrowid
        self.json(200, {"ok": True, "session_id": sid})

    def device_cmd_poll(self, q: dict):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        try:
            wait = max(0, min(int(q.get("wait", "0") or 0), 25))
        except ValueError:
            return self.err(400, "bad wait")
        deadline = time.time() + wait
        while True:
            with db_lock, db() as c:
                # Long polling refreshes last_seen every second; re-read the row
                # so a single reconnect cannot be logged many times.
                current = c.execute("SELECT * FROM devices WHERE id=?", (dev["id"],)).fetchone()
                note_device_contact(c, current, "cmd_poll")
                c.execute("UPDATE devices SET last_seen=? WHERE id=?", (now(), dev["id"]))
                r = c.execute(
                    "SELECT * FROM commands WHERE device_id=? AND status='queued' ORDER BY id LIMIT 1",
                    (dev["id"],),
                ).fetchone()
                if r:
                    c.execute("UPDATE commands SET status='delivered', delivered_at=? WHERE id=?",
                              (now(), r["id"]))
                    return self.json(200, {"id": r["id"], "name": r["name"],
                                           "args": json.loads(r["args"]) if r["args"] else {}})
            if time.time() >= deadline:
                return self.json(200, {"id": None})
            time.sleep(1)

    def device_ack(self):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        d = self.body()
        with db_lock, db() as c:
            c.execute("UPDATE commands SET status=?, acked_at=?, result=? WHERE id=? AND device_id=? AND status IN ('queued','delivered')",
                      ("done" if d.get("ok", True) else "failed", now(),
                       json.dumps(d.get("result"), ensure_ascii=False), d.get("id"), dev["id"]))
        self.json(200, {"ok": True})

    # ---------- user data

    def pwa_pick_device(self, u):
        """Устройство для PWA: выбранное в cookie, иначе на связи, иначе свежее."""
        ref = self.cookies().get("leaf_dev")
        if ref:
            d = self.owned_device(u, ref)
            if d:
                return d
        with db_lock, db() as c:
            if u["role"] == "admin":
                rows = c.execute("SELECT * FROM devices ORDER BY last_seen DESC").fetchall()
            else:
                rows = c.execute("SELECT * FROM devices WHERE owner_id=? ORDER BY last_seen DESC",
                                 (u["id"],)).fetchall()
        if not rows:
            return None
        for r in rows:
            if r["status"] == "active" and (now() - (r["last_seen"] or 0)) < ONLINE_WINDOW_S:
                return r
        for r in rows:
            if r["status"] == "active":
                return r
        return rows[0]

    def pwa_status(self, q):
        u = self.require_user()
        if not u:
            return
        d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "no devices")
        st = json.loads(d["state_json"]) if d["state_json"] else {}
        # The tariff lives on the server for a server-served page: without it
        # the history could never show roubles, only a dash.
        with read_db() as c:
            tariff_cfg = self.settings_all(c)
        try:
            tariff = {
                "day": float(tariff_cfg.get("tariff_day") or 0),
                "night": float(tariff_cfg.get("tariff_night") or 0),
                "from": int(float(tariff_cfg.get("night_from") or 0)),
                "to": int(float(tariff_cfg.get("night_to") or 7)),
            }
        except (TypeError, ValueError):
            tariff = {"day": 0.0, "night": 0.0, "from": 0, "to": 7}
        soc = st.get("soc", -1)
        charging = bool(st.get("charging"))
        # The board never sends its climate countdown in the sync payload, and
        # the old firmware loses the deadline when it re-arms climate internally
        # (a failed command + hvac_retry leaves timer=0 forever). The server
        # armed the command, so it can answer the countdown itself: minutes
        # from the newest clim_on, counted from delivery, cleared by clim_off.
        hvac_timer = 0
        try:
            hvac_timer = max(0, int(st.get("hvac_timer") or 0))
        except (TypeError, ValueError):
            hvac_timer = 0
        if hvac_timer == 0 and st.get("hvac"):
            try:
                with read_db() as c:
                    row = c.execute(
                        "SELECT name,args,COALESCE(delivered_at,created_at) AS at FROM commands"
                        " WHERE device_id=? AND name IN ('clim_on','clim_off')"
                        " AND COALESCE(delivered_at,created_at) > ?"
                        " ORDER BY id DESC LIMIT 1",
                        (d["id"], now() - 7200),
                    ).fetchone()
                if row and row["name"] == "clim_on":
                    mins = int(json.loads(row["args"] or "{}").get("minutes") or 15)
                    hvac_timer = max(0, int(mins - (now() - row["at"]) // 60))
            except (TypeError, ValueError):
                hvac_timer = 0
        online_now = (now() - (d["last_seen"] or 0)) < ONLINE_WINDOW_S
        payload = {
            "online": online_now,
            "age": int(now() - (d["state_ts"] or d["last_seen"] or now())),
            "fw": d["fw"] or "",
            "fw_desc": "",
            "soc": soc,
            "isoc": soc,
            "irange": -1,
            "cabin": st.get("cabin", -99),
            "amb": st.get("amb", -99),
            "btemp": st.get("batt", -99),
            "cdelta": st.get("cdelta", -1),
            "cmin": st.get("cmin", -1),
            "cmax": st.get("cmax", -1),
            "cavg": st.get("cavg", -1),
            "cweak": st.get("cweak", -1),
            "cage": st.get("cage", 0),
            "charging": charging,
            "charger": "charging" if charging else "",
            "hvac": bool(st.get("hvac")),
            "hvac_timer": hvac_timer,
            "setpoint": 22,
            "fan": 0,
            "heat": False,
            "cool": False,
            "vent": 0,
            "lock": -1 if st.get("locked") is None else int(st.get("locked") or 0),
            "locking": True,
            "lights": 0,
            "v": st.get("pack_v", -1),
            "i": 0,
            "power": st.get("pack_kw", 0),
            "pack": True,
            "vvalid": True,
            "soh": st.get("soh", -1),
            "gids": st.get("gids", -1),
            "sel": st.get("sel", -1),
            "tpms": st.get("tpms"),
            "odo": st.get("odo", 0),
            "vin": st.get("vin", "") or "",
            "on": 0,
            "seq": False,
            "fage": d["bus_age_s"] if d["bus_age_s"] is not None else -1,
            "epoch": d["state_ts"] or 0,
            "tariff_day": tariff["day"],
            "tariff_night": tariff["night"],
            "night_from": tariff["from"],
            "night_to": tariff["to"],
            "gps": None,
            "device": d["login"],
            "device_id": d["id"],
            "device_name": d["name"],
        }
        if st.get("v12") is not None or st.get("doors") is not None:
            payload["uds"] = {
                # The board publishes the 0x421 selector position as "sel";
                # that is the reliable gear source on the server side.
                "gear": GEAR_TEXT.get(st.get("sel"), ""),
                "v12": st.get("v12"),
                "i12": None,
                "plug": bool(charging),
                "mode": "",
                "spd": 0,
            }
        self.json(200, payload)

    def pwa_history(self, path, q):
        u = self.require_user()
        if not u:
            return
        d = self.pwa_pick_device(u)
        if not d:
            return self.json(200, [])
        if path.endswith("trips"):
            kind = "trip"
        elif path.endswith("climate"):
            kind = "climate"
        else:
            kind = "charge"
        with read_db() as c:
            rows = c.execute(
                "SELECT * FROM dev_sessions WHERE device_id=? AND kind=? "
                "ORDER BY COALESCE(ended_at,started_at) DESC LIMIT 500",
                (d["id"], kind),
            ).fetchall()
            if kind == "trip":
                rows = canonical_sessions(rows)
                if rows:
                    start = min(session_bounds(r)[0] for r in rows)
                    end = max(session_bounds(r)[1] for r in rows)
                    rows = trim_trips_with_samples(c, rows, d["id"], max(0, start - 300), end + 300)
            else:
                rows = augment_rows_with_samples(c, rows, d["id"],
                                                 now() - 365 * 86400, now() + 300)
                rows = [r for r in rows if r["kind"] == kind]
        out = []
        for r in canonical_sessions(rows):
            wh = (r["energy_kwh"] or 0) * 1000.0
            meta = session_meta(r)
            out.append({
                "s": r["started_at"] or 0,
                "e": r["ended_at"] or 0,
                "d": r["duration_s"] or 0,
                "k": r["distance_km"] or 0,
                "w": wh,
                "wd": wh,
                "wn": 0,
                "s0": r["soc_start"] if r["soc_start"] is not None else -1,
                "s1": r["soc_end"] if r["soc_end"] is not None else -1,
                "r": "server",
                "kind": r["kind"],
                # Cell diagnostics of the drive (board report modes):
                # cd = worst imbalance mV, cm/cx = lowest/highest cell mV,
                # cw = the weak cell's 1-based number.
                "cd": meta.get("cell_delta_mv"),
                "cm": meta.get("cell_min_mv"),
                "cx": meta.get("cell_max_mv"),
                "cw": meta.get("cell_weak_no"),
                # Mistimed board fragment: its telemetry is drawn after an
                # offset so the chart is not empty for the first part of a
                # continuous drive.
                "orig_s": int(meta.get("merged_board_start") or 0),
                "orig_e": int(meta.get("merged_board_end") or 0),
                "shift": int(meta.get("sample_shift_s") or 0),
            })
        # Короткие огрызки поездки (5 с / 0.1 км) — не поездки, а артефакт
        # перезапуска платы. Приклеиваем их к соседней нормальной поездке
        # (промежуток до 30 мин), а одиночные просто не показываем.
        # Критерий «поездка или огрызок» — по дистанции: реальная поездка
        # может длиться меньше двух минут (быстрый заезд за угол на 1 км),
        # а артефакт ребута всегда недобор и по километражу.
        if kind == "trip":
            def is_real(rec):
                return rec["k"] >= 0.2 or rec["d"] >= 120
            real = [x for x in out if is_real(x)]
            merged = []
            for rec in out:
                if is_real(rec):
                    merged.append(rec)
                    continue
                target, best = None, 1800
                for other in real:
                    gap = min(abs(other["s"] - rec["e"]), abs(rec["s"] - other["e"]))
                    if gap < best:
                        target, best = other, gap
                if target is None:
                    continue
                target["k"] = round(target["k"] + rec["k"], 2)
                target["d"] += rec["d"]
                target["w"] += rec["w"]
                target["wd"] += rec["wd"]
                target["wn"] += rec["wn"]
                target["s"] = min(target["s"], rec["s"])
                target["e"] = max(target["e"], rec["e"])
            out = merged
        self.json(200, out)

    def pwa_command(self, path, q):
        u = self.require_user()
        if not u:
            return
        d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "no devices")
        if d["status"] != "active" and u["role"] != "admin":
            return self.err(403, "device not approved")
        name = PWA_COMMANDS[path]
        args = {}
        if path == "/hvac_on":
            try:
                args["minutes"] = int(q.get("minutes", 20))
            except ValueError:
                args["minutes"] = 20
        with db_lock, db() as c:
            cur = c.execute(
                "INSERT INTO commands(device_id,user_id,name,args,status,created_at) VALUES(?,?,?,?,?,?)",
                (d["id"], u["id"], name, json.dumps(args, ensure_ascii=False), "queued", now()),
            )
            cid = cur.lastrowid
            log_event(c, d["id"], "cmd_queued", {"cmd": name, "id": cid, "by": u["username"]})
            online = (now() - (d["last_seen"] or 0)) < ONLINE_WINDOW_S
        return self.json(200, {"ok": True, "id": cid, "pushed": online, "poll_s": POLL_S})

    # ---------- настройки, статистика, ТО

    SETTING_DEFAULTS = {
        "tariff_day": "5.50",
        "tariff_night": "2.80",
        "night_from": "0",
        "night_to": "7",
        "petrol_price": "62.00",
        "petrol_l100": "7.0",
        "currency": "₽",
    }

    def settings_all(self, c):
        rows = c.execute("SELECT key, value FROM app_settings").fetchall()
        out = dict(self.SETTING_DEFAULTS)
        for r in rows:
            out[r["key"]] = r["value"]
        return out

    def get_settings(self):
        u = self.require_user()
        if not u:
            return
        with db_lock, db() as c:
            self.json(200, self.settings_all(c))

    def post_settings(self):
        u = self.require_user()
        if not u:
            return
        data = self.body()
        allowed = set(self.SETTING_DEFAULTS)
        with db_lock, db() as c:
            for k, v in data.items():
                if k in allowed:
                    c.execute("INSERT OR REPLACE INTO app_settings(key,value) VALUES(?,?)",
                              (k, str(v)))
            out = self.settings_all(c)
        self.json(200, out)

    def get_stats(self, q):
        u = self.require_user()
        if not u:
            return
        d = self.owned_device(u, q.get("device", "0"))
        if not d:
            d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        days = int(q.get("days", "0"))
        since = now() - days * 86400 if days > 0 else 0
        # Cut the window in SQL before anything iterates it: the old query
        # pulled the newest 2000 sessions for every period and then threw the
        # old ones away after two full dedup passes.
        window_from = since - 86400 if since else 0
        with read_db() as c:
            all_rows = c.execute(
                "SELECT * FROM dev_sessions WHERE device_id=? "
                "AND COALESCE(ended_at, started_at, 0) >= ? "
                "ORDER BY COALESCE(ended_at,started_at) DESC LIMIT 2000",
                (d["id"], window_from),
            ).fetchall()
            # "All time" used to mean since=0 for the sample scan as well: the
            # movement/charge reconstruction walked every sample ever stored.
            # Bound it by the oldest session in the window instead.
            sample_since = since
            if not sample_since and all_rows:
                sample_since = min(int(r["started_at"] or r["ended_at"] or 0)
                                   for r in all_rows)
            all_rows = augment_rows_with_samples(c, all_rows, d["id"], sample_since, now() + 300)
            canonical = canonical_sessions(all_rows)
            in_range = [r for r in canonical
                        if int(r["ended_at"] or r["started_at"] or 0) >= since]

            def rows_of(kind):
                return [r for r in in_range if r["kind"] == kind]

            trip_rows = rows_of("trip")
            charge_rows = rows_of("charge")
            climate_rows = rows_of("climate")
            trips = {
                "n": len(trip_rows),
                "km": sum(float(r["distance_km"] or 0) for r in trip_rows),
                "kwh": sum(float(r["energy_kwh"] or 0) for r in trip_rows),
            }
            charges = {
                "n": len(charge_rows),
                "kwh": sum(float(r["energy_kwh"] or 0) for r in charge_rows),
            }
            climate = {
                "n": len(climate_rows),
                "kwh": sum(float(r["energy_kwh"] or 0) for r in climate_rows),
                "secs": sum(int(r["duration_s"] or 0) for r in climate_rows),
            }
            per_day_map = {}
            for r in trip_rows:
                ts = int(r["ended_at"] or r["started_at"] or 0)
                day = datetime.fromtimestamp(ts).date().isoformat()
                agg = per_day_map.setdefault(day, {"km": 0.0, "kwh": 0.0})
                agg["km"] += float(r["distance_km"] or 0)
                agg["kwh"] += float(r["energy_kwh"] or 0)
            per_day = [dict(d=day, **agg) for day, agg in sorted(per_day_map.items())]
            # Device sync stores outdoor temperature in samples, and SOH/odometer/
            # SIM are attached to every sample. One cached helper answers all of
            # them from the metric columns (see daily_metrics).
            day_metrics = daily_metrics(c, d["id"], since)
            ambient_days = day_metrics["ambient"]
            cycle_rows = []
            for r in canonical:
                if r["kind"] in ("trip", "charge") and (r["ended_at"] or r["started_at"]):
                    item = dict(r)
                    item["ts"] = int(r["ended_at"] or r["started_at"])
                    cycle_rows.append(item)
            soh_rows = day_metrics["soh"]
            odo_first = day_metrics["odo_first"]
            odo_last = day_metrics["odo_last"]
            sim_first = day_metrics["sim_first"]
            sim_last = day_metrics["sim_last"]
            cfg = self.settings_all(c)
            maint = c.execute(
                "SELECT * FROM maintenance WHERE device_id=? AND done_at IS NULL ORDER BY due_km",
                (d["id"],),
            ).fetchall()

        km = float(trips["km"] or 0)
        kwh = float(trips["kwh"] or 0)
        ch_kwh = float(charges["kwh"] or 0)
        day_price = float(cfg.get("tariff_day", 0) or 0)
        night_price = float(cfg.get("tariff_night", 0) or 0)
        petrol_price = float(cfg.get("petrol_price", 0) or 0)
        petrol_l100 = float(cfg.get("petrol_l100", 0) or 0)

        electric_cost = kwh * day_price
        petrol_cost = (km / 100.0) * petrol_l100 * petrol_price
        consumption = (km / kwh) if kwh > 0 else 0
        ambient_by_day = {r["d"]: round(float(r["amb"]), 1) for r in ambient_days}

        # Last SOH reading per day: a smooth curve, not one point per sample.
        soh = []
        for r in soh_rows:
            v = r["v"]
            if v is None or v <= 0:
                continue
            point = {"ts": r["ts"], "soh": round(float(v), 2)}
            if soh and point["ts"] // 86400 == soh[-1]["ts"] // 86400:
                soh[-1] = point
            else:
                soh.append(point)

        try:
            distance_km = max(0.0, float(odo_last["v"]) - float(odo_first["v"])) \
                if odo_first and odo_last and odo_first["v"] is not None and odo_last["v"] is not None else None
        except (TypeError, ValueError):
            distance_km = None
        try:
            sim_mb = max(0.0, float(sim_last["v"]) - float(sim_first["v"])) / 1024.0 \
                if sim_first and sim_last and sim_first["v"] is not None and sim_last["v"] is not None else None
        except (TypeError, ValueError):
            sim_mb = None

        # Complete charge -> subsequent trips -> next charge. No extrapolation
        # across missing SOC measurements or the unfinished latest cycle.
        discharge_cycles = []
        start = None
        distance = 0.0
        saw_trip = False
        for r in reversed(cycle_rows):
            if r["kind"] == "charge":
                before = r["soc_start"]
                valid_before = isinstance(before, (int, float)) and 0 <= before <= 100
                if start and saw_trip and valid_before and float(before) < start["soc"]:
                    discharge_cycles.append({"ts": start["ts"], "soc_start": start["soc"],
                                             "soc_end": float(before), "km": round(distance, 2)})
                after = r["soc_end"]
                valid_after = isinstance(after, (int, float)) and 0 <= after <= 100
                start = {"ts": r["ts"], "soc": float(after)} if valid_after else None
                distance = 0.0
                saw_trip = False
            elif start:
                km_trip = r["distance_km"]
                if isinstance(km_trip, (int, float)) and 0 < km_trip < 1000:
                    distance += km_trip
                    saw_trip = True

        self.json(200, {
            "device": d["id"],
            "days": days,
            "trips": {"count": trips["n"], "km": round(km, 1), "kwh": round(kwh, 2)},
            "charges": {"count": charges["n"], "kwh": round(ch_kwh, 2)},
            "distance_km": round(distance_km, 1) if distance_km is not None else None,
            "sim_mb": round(sim_mb, 1) if sim_mb is not None else None,
            "soh_current": soh[-1]["soh"] if soh else None,
            "climate": {"count": climate["n"], "kwh": round(float(climate["kwh"] or 0), 2),
                        "hours": round(float(climate["secs"] or 0) / 3600.0, 2)},
            "per_day": [{"date": r["d"], "km": round(float(r["km"] or 0), 2),
                         "kwh": round(float(r["kwh"] or 0), 2),
                         "amb": ambient_by_day.get(r["d"])} for r in per_day],
            "consumption_km_per_kwh": round(consumption, 2),
            "cost": {
                "electric": round(electric_cost, 2),
                "petrol": round(petrol_cost, 2),
                "saved": round(petrol_cost - electric_cost, 2),
                "currency": cfg.get("currency", "₽"),
            },
            "soh": soh,
            "discharge_cycles": discharge_cycles[-30:],
            "maintenance": [dict(r) for r in maint],
            "settings": cfg,
        })

    # ---------- Excel

    def samples_between(self, device_id, start, end, limit=4000):
        with db_lock, db() as c:
            rows = c.execute(
                "SELECT ts, payload FROM samples WHERE device_id=? AND ts BETWEEN ? AND ?"
                " ORDER BY ts LIMIT ?", (device_id, start, end, limit)).fetchall()
        out = []
        for r in rows:
            try:
                p = json.loads(r["payload"])
            except Exception:  # noqa: BLE001
                continue
            out.append((r["ts"], p))
        return out

    def export_xlsx(self, q):
        """Книга Excel: обзор, дни, сессии, телеметрия, диаграммы и ссылки."""
        u = self.require_user()
        if not u:
            return
        dev = self.pwa_pick_device(u)
        if not dev:
            return self.err(404, "device not found")
        try:
            days = max(1, min(int(q.get("days", "90")), 365))
        except ValueError:
            days = 90
        since = now() - days * 86400
        with read_db() as c:
            rows = c.execute(
                "SELECT * FROM dev_sessions WHERE device_id=? AND"
                " COALESCE(ended_at,started_at)>=? ORDER BY COALESCE(started_at,ended_at)",
                (dev["id"], since)).fetchall()
            rows = augment_rows_with_samples(c, rows, dev["id"], since, now() + 300)
        sessions = canonical_sessions(rows)
        data = build_workbook(dev, sessions, days, self.samples_between, now())
        name = "leaf-%s-%s.xlsx" % (dev["login"], datetime.now().strftime("%Y%m%d"))
        self._send(200, data,
                   "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
                   {"Content-Disposition": 'attachment; filename="%s"' % name})

    def get_samples(self, q):
        u = self.require_user()
        if not u:
            return
        d = self.owned_device(u, q.get("device", "0"))
        if not d:
            d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        try:
            ts_from = int(q.get("from", 0))
            ts_to = int(q.get("to", 0))
        except ValueError:
            return self.err(400, "bad range")
        if ts_to <= ts_from:
            return self.json(200, {"points": []})
        with read_db() as c:
            # A client-chosen window used to load the whole history into RAM
            # (365 days of 5-second samples is hundreds of thousands of rows).
            # Count first, then fetch at most SAMPLES_MAX points with a
            # modulo step: a 10-minute chart is unchanged, a year-long
            # request comes back downsampled instead of exploding.
            total = c.execute(
                "SELECT COUNT(*) FROM samples WHERE device_id=? AND ts BETWEEN ? AND ?",
                (d["id"], ts_from, ts_to),
            ).fetchone()[0]
            step = max(1, (total + SAMPLES_MAX - 1) // SAMPLES_MAX)
            rows = c.execute(
                "SELECT ts, payload FROM samples WHERE device_id=? AND ts BETWEEN ? AND ?"
                " AND (ts % ?) = 0 ORDER BY ts",
                (d["id"], ts_from, ts_to, step),
            ).fetchall()
        pts = []
        for r in rows:
            try:
                p = json.loads(r["payload"])
            except Exception:
                continue
            soc = p.get("soc")
            # -1 means "BMS did not answer". Sending it as a percentage draws
            # a fake vertical spike on the SOC chart.
            try:
                if soc is not None and not 0 <= float(soc) <= 100:
                    soc = None
            except (TypeError, ValueError):
                soc = None
            pts.append({
                "ts": r["ts"],
                "kw": p.get("pack_kw"),
                "soc": soc,
                "batt": p.get("batt"),
                "spd": p.get("spd"),
            })
        self.json(200, {"points": pts})

    def maintenance_list(self, q):
        u = self.require_user()
        if not u:
            return
        d = self.owned_device(u, q.get("device", "0"))
        if not d:
            d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        with db_lock, db() as c:
            rows = c.execute("SELECT * FROM maintenance WHERE device_id=? ORDER BY done_at, due_km",
                             (d["id"],)).fetchall()
        self.json(200, {"items": [dict(r) for r in rows]})

    def maintenance_add(self):
        u = self.require_user()
        if not u:
            return
        body = self.body()
        d = self.owned_device(u, str(body.get("device", "0")))
        if not d:
            d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        title = (body.get("title") or "").strip()
        if not title:
            return self.err(400, "title required")
        with db_lock, db() as c:
            cur = c.execute(
                "INSERT INTO maintenance(device_id,title,due_km,due_date,note,done_at,created_at)"
                " VALUES(?,?,?,?,?,NULL,?)",
                (d["id"], title, body.get("due_km"), body.get("due_date"), body.get("note"), now()),
            )
            self.json(200, {"ok": True, "id": cur.lastrowid})

    def maintenance_done(self):
        u = self.require_user()
        if not u:
            return
        body = self.body()
        mid = int(body.get("id", 0))
        with db_lock, db() as c:
            row = c.execute("SELECT device_id FROM maintenance WHERE id=?", (mid,)).fetchone()
            if not row:
                return self.err(404, "not found")
            dev = c.execute("SELECT owner_id FROM devices WHERE id=?", (row["device_id"],)).fetchone()
            if u["role"] != "admin" and (not dev or dev["owner_id"] != u["id"]):
                return self.err(403, "forbidden")
            c.execute("UPDATE maintenance SET done_at=? WHERE id=?", (now(), mid))
        self.json(200, {"ok": True})

    # ---------- настройки платы

    def get_config(self, q):
        u = self.require_user()
        if not u:
            return
        d = self.owned_device(u, q.get("device", "0")) or self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        payload = json.loads(d["config_json"]) if d["config_json"] else {}
        # New boards describe themselves: the payload is schema + values, and the
        # admin page builds its form from that. The legacy client (the Android
        # screen) still expects one flat object under "config" with the old key
        # names, so both views are returned: the table on the board is the only
        # place that knows the aliases, nothing is hard-coded here.
        schema = payload.get("schema")
        values = payload.get("values")
        if isinstance(values, dict):
            # JSON booleans, while the legacy keys the Android screen reads are
            # integers (cfg.optInt("locking") == 1). Sending true there silently
            # turned every switch off in the app, so the flat view coerces them.
            def legacy(v):
                if v is True:
                    return 1
                if v is False:
                    return 0
                return v

            flat = {k: legacy(v) for k, v in values.items()}
            for item in schema or []:
                for alias in (item.get("aliases") or "").split("|"):
                    if alias:
                        flat[alias] = legacy(values.get(item.get("key")))
            cfg = flat
        else:
            # Old board: it still sends a flat list of a few fields.
            cfg = {k: v for k, v in payload.items() if k not in ("schema", "groups")}
        self.json(200, {"config": cfg, "ts": d["config_ts"] or 0,
                        "login": d["login"], "fw": d["fw"], "serial": d["serial"],
                        "schema": schema or [], "groups": payload.get("groups") or []})

    def device_config(self):
        dev = self.device()
        if not dev:
            return self.err(401, "bad device token")
        data = self.body()
        with db_lock, db() as c:
            # A board sends the schema once per boot and values-only afterwards.
            # Overwriting the row with a values-only push used to wipe the schema,
            # and the admin page then could not render a single setting.
            row = c.execute("SELECT config_json FROM devices WHERE id=?", (dev["id"],)).fetchone()
            stored = {}
            if row and row["config_json"]:
                try:
                    stored = json.loads(row["config_json"])
                except (TypeError, ValueError):
                    stored = {}
            if not data.get("schema") and isinstance(stored.get("schema"), list) and stored["schema"]:
                data["schema"] = stored["schema"]
                if not data.get("groups"):
                    data["groups"] = stored.get("groups") or []
            c.execute("UPDATE devices SET config_json=?, config_ts=? WHERE id=?",
                      (json.dumps(data, ensure_ascii=False), now(), dev["id"]))
        # Tell a board from before the settings table to send its schema; it
        # resends until it sees a stored one.
        has_schema = bool(data.get("schema"))
        self.json(200, {"ok": True, "need_schema": not has_schema})

    def post_config(self):
        u = self.require_user()
        if not u:
            return
        body = self.body()
        d = self.owned_device(u, str(body.get("device", "0"))) or self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        key = body.get("key")
        if not key:
            return self.err(400, "key required")
        value = body.get("value")
        with db_lock, db() as c:
            cur = c.execute(
                "INSERT INTO commands(device_id,user_id,name,args,status,created_at) VALUES(?,?,?,?,?,?)",
                (d["id"], u["id"], "set_config",
                 json.dumps({"key": key, "value": value}, ensure_ascii=False), "queued", now()),
            )
            cid = cur.lastrowid
            log_event(c, d["id"], "config_set", {"key": key, "value": value, "by": u["username"]})
            online = (now() - (d["last_seen"] or 0)) < ONLINE_WINDOW_S
        self.json(200, {"ok": True, "id": cid, "pushed": online, "poll_s": POLL_S})

    def admin_reset_password(self, path: str):
        """Админ задаёт новый пароль владельцу (например, если плата его не показала)."""
        try:
            uid = int(path.split("/")[4])
        except (ValueError, IndexError):
            return self.err(400, "bad user id")
        new = (self.body().get("password") or "").strip()
        if len(new) < 8:
            return self.err(400, "пароль короче 8 символов")
        digest = hash_password(new)
        with db_lock, db() as c:
            row = c.execute("SELECT username FROM users WHERE id=?", (uid,)).fetchone()
            if not row:
                return self.err(404, "user not found")
            c.execute("UPDATE users SET pass_hash=? WHERE id=?", (digest, uid))
            log_event(c, None, "admin_password_reset", {"username": row["username"]})
        self.json(200, {"ok": True, "username": row["username"]})

    def list_devices(self):
        u = self.require_user()
        if not u:
            return
        with db_lock, db() as c:
            if u["role"] == "admin":
                rows = c.execute("SELECT * FROM devices ORDER BY id").fetchall()
            else:
                rows = c.execute("SELECT * FROM devices WHERE owner_id=? ORDER BY id", (u["id"],)).fetchall()
        self.json(200, {"devices": [row_to_device(r) for r in rows], "role": u["role"]})

    def get_state(self, q: dict):
        u = self.require_user()
        if not u:
            return
        d = self.owned_device(u, q.get("device", "0"))
        if not d:
            d = self.pwa_pick_device(u)
        if not d:
            return self.err(404, "device not found")
        self.json(200, row_to_device(d))

    def rename_device(self, path: str):
        u = self.require_user()
        if not u:
            return
        try:
            dev_id = int(path.rsplit("/", 1)[-1])
        except ValueError:
            return self.err(400, "bad id")
        name = (self.body().get("name") or "").strip()
        if not name:
            return self.err(400, "name required")
        if len(name) > 40:
            return self.err(400, "name too long")
        with db_lock, db() as c:
            row = c.execute("SELECT owner_id FROM devices WHERE id=?", (dev_id,)).fetchone()
            if not row:
                return self.err(404, "device not found")
            if u["role"] != "admin" and row["owner_id"] != u["id"]:
                return self.err(403, "forbidden")
            c.execute("UPDATE devices SET name=? WHERE id=?", (name, dev_id))
            log_event(c, dev_id, "device_renamed", {"name": name, "by": u["username"]})
        self.json(200, {"ok": True, "name": name})

    def post_cmd(self):
        u = self.require_user()
        if not u:
            return
        d = self.body()
        dev = self.owned_device(u, str(d.get("device", "0")))
        if not dev:
            return self.err(404, "device not found")
        if dev["status"] != "active" and u["role"] != "admin":
            return self.err(403, "устройство не одобрено")
        name = d.get("cmd")
        if not name:
            return self.err(400, "cmd required")
        args = d.get("args") or {}
        with db_lock, db() as c:
            cur = c.execute(
                "INSERT INTO commands(device_id,user_id,name,args,status,created_at) VALUES(?,?,?,?,?,?)",
                (dev["id"], u["id"], name, json.dumps(args, ensure_ascii=False), "queued", now()),
            )
            cid = cur.lastrowid
            log_event(c, dev["id"], "cmd_queued", {"cmd": name, "id": cid, "by": u["username"]})
            online = (now() - (dev["last_seen"] or 0)) < ONLINE_WINDOW_S
        self.json(200, {"ok": True, "id": cid, "pushed": online, "poll_s": POLL_S})

    def get_hist(self, q: dict):
        u = self.require_user()
        if not u:
            return
        dev = self.owned_device(u, q.get("device", "0"))
        if not dev:
            return self.err(404, "device not found")
        hours = min(int(q.get("hours", "24")), 24 * 30)
        since = now() - hours * 3600
        limit = min(int(q.get("limit", "2000")), 5000)
        with db_lock, db() as c:
            rows = c.execute(
                "SELECT ts, payload FROM samples WHERE device_id=? AND ts>=? ORDER BY ts DESC LIMIT ?",
                (dev["id"], since, limit),
            ).fetchall()
        out = []
        for r in rows:
            p = json.loads(r["payload"])
            p["ts"] = r["ts"]
            out.append(p)
        out.reverse()
        self.json(200, {"points": out})

    def get_sessions(self, q: dict):
        u = self.require_user()
        if not u:
            return
        dev = self.owned_device(u, q.get("device", "0")) or self.pwa_pick_device(u)
        if not dev:
            return self.err(404, "device not found")
        days = min(int(q.get("days", "30")), 365)
        since = now() - days * 86400
        with read_db() as c:
            rows = c.execute(
                "SELECT * FROM dev_sessions WHERE device_id=? AND COALESCE(ended_at,started_at)>=?"
                " ORDER BY COALESCE(ended_at,started_at) DESC LIMIT 1000",
                (dev["id"], since),
            ).fetchall()
            rows = augment_rows_with_samples(c, rows, dev["id"], since, now() + 300)
        self.json(200, {"sessions": canonical_sessions(rows)})

    def get_session(self, q: dict):
        u = self.require_user()
        if not u:
            return
        with db_lock, db() as c:
            r = c.execute("SELECT * FROM dev_sessions WHERE id=?", (int(q.get("id", "0")),)).fetchone()
            if not r:
                return self.err(404, "session not found")
            d = c.execute("SELECT owner_id,status FROM devices WHERE id=?", (r["device_id"],)).fetchone()
        if u["role"] != "admin" and (not d or d["owner_id"] != u["id"]):
            return self.err(403, "forbidden")
        self.json(200, dict(r))

    # ---------- schedules

    def get_sched(self, q: dict):
        u = self.require_user()
        if not u:
            return
        ref = str(q.get("device") or "")
        dev = self.owned_device(u, ref) if ref else self.pwa_pick_device(u)
        if not dev:
            return self.err(404, "device not found")
        with db_lock, db() as c:
            rows = c.execute(
                "SELECT * FROM schedules WHERE device_id=? ORDER BY at_ts DESC LIMIT 50", (dev["id"],)
            ).fetchall()
        self.json(200, {"schedules": [dict(r) for r in rows]})

    def post_sched(self):
        u = self.require_user()
        if not u:
            return
        d = self.body()
        ref = str(d.get("device") or "")
        dev = self.owned_device(u, ref) if ref else self.pwa_pick_device(u)
        if not dev:
            return self.err(404, "device not found")
        if dev["status"] != "active":
            return self.err(403, "device not approved")
        at_ts = int(d.get("at", 0))
        if at_ts <= now() or at_ts > now() + 7 * 86400:
            return self.err(400, "время должно быть в пределах следующих 7 дней")
        minutes = int(d.get("minutes", 20))
        if minutes < 5 or minutes > 60:
            return self.err(400, "длительность климата должна быть от 5 до 60 минут")
        with db_lock, db() as c:
            cur = c.execute(
                "INSERT INTO schedules(device_id,user_id,kind,at_ts,args,status,created_at)"
                " VALUES(?,?,?,?,?,?,?)",
                (dev["id"], u["id"], "clim_on", at_ts,
                 json.dumps({"minutes": minutes}, ensure_ascii=False), "waiting", now()),
            )
            sid = cur.lastrowid
        self.json(200, {"ok": True, "id": sid})

    def cancel_sched(self):
        u = self.require_user()
        if not u:
            return
        d = self.body()
        with db_lock, db() as c:
            r = c.execute("SELECT * FROM schedules WHERE id=?", (int(d.get("id", 0)),)).fetchone()
            if not r:
                return self.err(404, "not found")
            if d.get("device") and str(r["device_id"]) != str(d["device"]):
                return self.err(404, "not found")
            dev = c.execute("SELECT owner_id FROM devices WHERE id=?", (r["device_id"],)).fetchone()
            if u["role"] != "admin" and (not dev or dev["owner_id"] != u["id"]):
                return self.err(403, "forbidden")
            if r["status"] == "cancelled":
                return self.json(200, {"ok": True})
            if r["status"] != "waiting":
                return self.err(409, "расписание уже выполнено или отменено")
            c.execute("UPDATE schedules SET status='cancelled' WHERE id=? AND status='waiting'", (r["id"],))
            log_event(c, r["device_id"], "sched_cancelled", {"id": r["id"]})
        self.json(200, {"ok": True})

    # ---------- notifications

    def register_fcm(self):
        u = self.require_user()
        if not u:
            return
        d = self.body()
        token = (d.get("token") or "").strip()
        if not token:
            return self.err(400, "token required")
        with db_lock, db() as c:
            c.execute(
                "INSERT OR REPLACE INTO fcm_tokens(token,user_id,platform,created_at) VALUES(?,?,?,?)",
                (token, u["id"], d.get("platform") or "android", now()),
            )
        self.json(200, {"ok": True})

    # ---------- admin

    # ---------- CAN-сессии

    def can_log_row(self, cid):
        with db_lock, db() as c:
            return c.execute(
                "SELECT l.*, d.login AS login FROM can_logs l"
                " LEFT JOIN devices d ON d.id=l.device_id WHERE l.id=?", (cid,)
            ).fetchone()

    def send_file(self, full: str, ctype: str, download: str):
        self._drain_body()
        self._headers_done = True
        size = os.path.getsize(full)
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(size))
        self.send_header("Content-Disposition", 'attachment; filename="%s"' % download)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if self.command == "HEAD":
            return
        with open(full, "rb") as fh:
            while True:
                block = fh.read(65536)
                if not block:
                    break
                self.wfile.write(block)

    def can_log_text(self, bin_path: str, fmt: str) -> str:
        """Перевод бинарных записей (19 байт) в текст/CSV. Кэшируется рядом."""
        import struct
        cache_dir = os.path.join(os.path.dirname(bin_path), "cache")
        os.makedirs(cache_dir, exist_ok=True)
        base = os.path.basename(bin_path)
        out_path = os.path.join(cache_dir, base + "." + fmt)
        try:
            if os.path.getmtime(out_path) >= os.path.getmtime(bin_path):
                return out_path
        except OSError:
            pass
        tmp = out_path + ".tmp"
        with open(bin_path, "rb") as src, open(tmp, "w", encoding="utf-8", newline="\n") as out:
            if fmt == "csv":
                out.write("time_s,bus,dir,id,len,data\n")
            else:
                out.write("# Leaf Control CAN log\n# time_s bus dir id len data\n")
            while True:
                rec = src.read(19)
                if len(rec) < 19:
                    break
                ms, cid, data8, ln, bus, direction = struct.unpack("<II8sBcc", rec)
                ln = min(ln, 8)
                bus_s = bus.decode("latin-1")
                dir_s = direction.decode("latin-1")
                hexs = " ".join("%02X" % b for b in data8[:ln])
                if fmt == "csv":
                    out.write('%.3f,%s,%s,"0x%03X",%d,%s\n'
                              % (ms / 1000.0, bus_s, dir_s, cid, ln, hexs))
                else:
                    out.write("%d.%03d %s %s 0x%03X %d %s\n"
                              % (ms // 1000, ms % 1000, bus_s, dir_s, cid, ln, hexs))
        os.replace(tmp, out_path)
        return out_path

    def admin(self, method: str, path: str, q: dict):
        if path == "/api/admin/mail" and method == "GET":
            with db_lock, db() as c:
                cfg = mail_settings(c)
            return self.json(200, {"host": cfg["host"], "port": cfg["port"],
                                   "user": cfg["user"], "to": cfg["to"],
                                   "configured": bool(cfg["user"] and cfg["pass"])})

        if path == "/api/admin/mail" and method == "POST":
            data = self.body()
            pairs = []
            for key, field in (("smtp_host", "host"), ("smtp_port", "port"),
                               ("smtp_user", "user"), ("smtp_pass", "pass"),
                               ("mail_to", "to")):
                value = data.get(field)
                if value is None:
                    continue
                value = str(value).strip()
                if field == "pass" and not value:
                    continue
                pairs.append((key, value))
            with db_lock, db() as c:
                for key, value in pairs:
                    c.execute("INSERT OR REPLACE INTO app_settings(key,value) VALUES(?,?)",
                              (key, value))
            return self.json(200, {"ok": True, "updated": len(pairs)})

        if path == "/api/admin/canlog" and method == "GET":
            with db_lock, db() as c:
                rows = c.execute(
                    "SELECT l.*, d.login AS login FROM can_logs l"
                    " LEFT JOIN devices d ON d.id=l.device_id"
                    " ORDER BY l.uploaded_at DESC LIMIT 200").fetchall()
            items = []
            for r in rows:
                items.append({
                    "id": r["id"], "device": r["login"], "device_id": r["device_id"],
                    "name": r["name"], "size": r["size"], "total": r["total"],
                    "complete": bool(r["complete"]), "started_at": r["started_at"],
                    "uploaded_at": r["uploaded_at"], "frames": r["size"] // 19,
                })
            return self.json(200, {"items": items})

        if path.startswith("/api/admin/canlog/") and method == "GET" and path.endswith("/download"):
            try:
                cid = int(path.split("/")[4])
            except (ValueError, IndexError):
                return self.err(400, "bad id")
            row = self.can_log_row(cid)
            if not row:
                return self.err(404, "not found")
            full = os.path.join(CAN_DIR, str(row["device_id"]), row["name"])
            if not os.path.isfile(full):
                return self.err(404, "file missing")
            fmt = (q.get("fmt") or "txt").lower()
            if fmt not in ("bin", "txt", "csv"):
                return self.err(400, "bad format")
            if fmt == "bin":
                return self.send_file(full, "application/octet-stream", row["name"])
            cached = self.can_log_text(full, fmt)
            ctype = "text/csv; charset=utf-8" if fmt == "csv" else "text/plain; charset=utf-8"
            return self.send_file(cached, ctype, row["name"].rsplit(".", 1)[0] + "." + fmt)

        if path.startswith("/api/admin/canlog/") and method == "DELETE":
            try:
                cid = int(path.rsplit("/", 1)[-1])
            except ValueError:
                return self.err(400, "bad id")
            row = self.can_log_row(cid)
            if not row:
                return self.err(404, "not found")
            with db_lock, db() as c:
                c.execute("DELETE FROM can_logs WHERE id=?", (cid,))
            folder = os.path.join(CAN_DIR, str(row["device_id"]))
            for name in (row["name"],
                         os.path.join("cache", row["name"] + ".txt"),
                         os.path.join("cache", row["name"] + ".csv")):
                try:
                    os.remove(os.path.join(folder, name))
                except OSError:
                    pass
            return self.json(200, {"ok": True})

        if path == "/api/admin/devices" and method == "GET":
            status = q.get("status", "pending")
            with db_lock, db() as c:
                if status == "all":
                    rows = c.execute("SELECT * FROM devices ORDER BY id DESC").fetchall()
                else:
                    rows = c.execute("SELECT * FROM devices WHERE status=? ORDER BY id DESC",
                                     (status,)).fetchall()
                users = {r["id"]: r["username"] for r in c.execute("SELECT id,username FROM users").fetchall()}
            out = []
            for r in rows:
                d = row_to_device(r)
                d["owner"] = users.get(r["owner_id"])
                d["last_seen"] = r["last_seen"]
                out.append(d)
            return self.json(200, {"devices": out})

        if path.startswith("/api/admin/devices/") and method == "POST":
            parts = path.split("/")
            try:
                dev_id = int(parts[4])
            except (ValueError, IndexError):
                return self.err(400, "bad id")
            action = parts[5] if len(parts) > 5 else ""
            if action == "unbind":
                with db_lock, db() as c:
                    row = c.execute("SELECT login FROM devices WHERE id=?", (dev_id,)).fetchone()
                    if not row:
                        return self.err(404, "device not found")
                    c.execute(
                        "UPDATE devices SET owner_id=NULL, status='unclaimed', claim_code=? WHERE id=?",
                        (make_claim_code(), dev_id),
                    )
                    log_event(c, dev_id, "admin_unbound_device", {"login": row["login"]})
                return self.json(200, {"ok": True})

            if action == "assign":
                username = (self.body().get("username") or "").strip().lower()
                with db_lock, db() as c:
                    urow = c.execute("SELECT id FROM users WHERE username=?", (username,)).fetchone()
                    if not urow:
                        return self.err(404, "user not found")
                    if not c.execute("SELECT 1 FROM devices WHERE id=?", (dev_id,)).fetchone():
                        return self.err(404, "device not found")
                    c.execute("UPDATE devices SET owner_id=?, status='active' WHERE id=?",
                              (urow["id"], dev_id))
                    log_event(c, dev_id, "admin_assigned_device", {"username": username})
                return self.json(200, {"ok": True, "owner": username})
            if action not in ("approve", "reject"):
                return self.err(400, "unknown action")
            new_status = "active" if action == "approve" else "rejected"
            with db_lock, db() as c:
                c.execute("UPDATE devices SET status=? WHERE id=?", (new_status, dev_id))
                log_event(c, dev_id, f"device_{action}", {})
                r = c.execute("SELECT login FROM devices WHERE id=?", (dev_id,)).fetchone()
            return self.json(200, {"ok": True, "status": new_status, "login": r["login"] if r else None})

        if path.startswith("/api/admin/users/") and method == "POST" and path.endswith("/password"):
            return self.admin_reset_password(path)

        if path == "/api/admin/users" and method == "POST":
            data = self.body()
            username = (data.get("username") or "").strip().lower()
            password = data.get("password") or ""
            if not re.fullmatch(r"[a-z0-9_.-]{3,32}", username):
                return self.err(400, "логин: 3-32 символа, латиница, цифры, . _ -")
            if len(password) < 8:
                return self.err(400, "пароль короче 8 символов")
            digest = hash_password(password)
            with db_lock, db() as c:
                if c.execute("SELECT 1 FROM users WHERE username=?", (username,)).fetchone():
                    return self.err(409, "такой логин уже занят")
                cur = c.execute(
                    "INSERT INTO users(username, pass_hash, role, created_at) VALUES(?,?,?,?)",
                    (username, digest, "owner", now()),
                )
                log_event(c, None, "admin_created_user", {"username": username})
            return self.json(200, {"ok": True, "id": cur.lastrowid,
                                   "username": username, "password": password})

        if path.startswith("/api/admin/users/") and method == "DELETE":
            try:
                uid = int(path.rsplit("/", 1)[-1])
            except ValueError:
                return self.err(400, "bad id")
            with db_lock, db() as c:
                row = c.execute("SELECT username, role FROM users WHERE id=?", (uid,)).fetchone()
                if not row:
                    return self.err(404, "user not found")
                if row["role"] == "admin":
                    return self.err(400, "администратора удалить нельзя")
                # машины отвязываем и выдаём новые коды
                devs = c.execute("SELECT id FROM devices WHERE owner_id=?", (uid,)).fetchall()
                for d in devs:
                    c.execute(
                        "UPDATE devices SET owner_id=NULL, status='unclaimed', claim_code=? WHERE id=?",
                        (make_claim_code(), d["id"]),
                    )
                c.execute("DELETE FROM sessions WHERE user_id=?", (uid,))
                c.execute("DELETE FROM fcm_tokens WHERE user_id=?", (uid,))
                c.execute("DELETE FROM users WHERE id=?", (uid,))
                log_event(c, None, "admin_deleted_user",
                          {"username": row["username"], "devices_unbound": len(devs)})
            return self.json(200, {"ok": True, "devices_unbound": len(devs)})

        if path.startswith("/api/admin/devices/") and method == "DELETE":
            try:
                did = int(path.rsplit("/", 1)[-1])
            except ValueError:
                return self.err(400, "bad id")
            with db_lock, db() as c:
                row = c.execute("SELECT login FROM devices WHERE id=?", (did,)).fetchone()
                if not row:
                    return self.err(404, "device not found")
                for table in ("samples", "dev_sessions", "commands", "schedules",
                              "maintenance", "can_logs"):
                    c.execute("DELETE FROM %s WHERE device_id=?" % table, (did,))
                c.execute("DELETE FROM devices WHERE id=?", (did,))
                log_event(c, None, "admin_deleted_device", {"login": row["login"]})
            shutil.rmtree(os.path.join(CAN_DIR, str(did)), ignore_errors=True)
            return self.json(200, {"ok": True})

        if path == "/api/admin/firmware" and method == "GET":
            fw_dir = os.path.join(WEB_DIR, "fw")
            items = []
            if os.path.isdir(fw_dir):
                for name in sorted(os.listdir(fw_dir)):
                    if not name.lower().endswith(".bin"):
                        continue
                    full = os.path.join(fw_dir, name)
                    items.append({
                        "name": name,
                        "size": os.path.getsize(full),
                        "url": SERVER_BASE + "/fw/" + name,
                    })
            return self.json(200, {"items": items, "base": SERVER_BASE})

        if path == "/api/admin/firmware/update" and method == "POST":
            body = self.body()
            dev = self.owned_device(u_ctx := self.require_user(), str(body.get("device", "0")))
            if not dev:
                return self.err(404, "device not found")
            name = (body.get("file") or "").strip()
            if not re.fullmatch(r"(?:FR-2can|FR-TCall)\.\d+\.bin|(?:t2can|tcall)-\d+\.bin", name, re.I):
                return self.err(400, "bad firmware file")
            full = os.path.join(WEB_DIR, "fw", name)
            if not name.lower().endswith(".bin") or not os.path.isfile(full):
                return self.err(404, "firmware not found")
            url = SERVER_BASE + "/fw/" + name
            if body.get("plain"):
                # Older boards run out of RAM inside the TLS session before
                # Update.begin(); the plain device port serves the same bytes
                # without TLS. sha256 rides along for boards that verify it.
                url = plain_fw_url("TCALL" if "tcall" in name.lower() else "T2CAN")
            override = str(body.get("url") or "").strip()
            if override:
                # Explicit download URL (e.g. this server's LAN address while
                # the board is at home). Only our own host or a private network
                # address is accepted, so the command cannot be pointed at a
                # third-party host.
                o = urlparse(override)
                host = (o.hostname or "").lower()
                base_host = SERVER_BASE.split("://", 1)[-1].split("/")[0].lower()
                if o.scheme not in ("http", "https") or not host:
                    return self.err(400, "bad url override")
                same_host = host == base_host or host.endswith("." + base_host)
                try:
                    private = ipaddress.ip_address(host).is_private
                except ValueError:
                    private = False
                if not (same_host or private):
                    return self.err(400, "bad url override")
                url = override
            sha = fw_sha256(full)
            with db_lock, db() as c:
                cur = c.execute(
                    "INSERT INTO commands(device_id,user_id,name,args,status,created_at) VALUES(?,?,?,?,?,?)",
                    (dev["id"], u_ctx["id"], "fw_update",
                     json.dumps({"url": url, "sha256": sha}, ensure_ascii=False),
                     "queued", now()),
                )
                cid = cur.lastrowid
                log_event(c, dev["id"], "fw_update_queued", {"file": name, "by": u_ctx["username"]})
                online = (now() - (dev["last_seen"] or 0)) < ONLINE_WINDOW_S
            return self.json(200, {"ok": True, "id": cid, "url": url, "pushed": online})

        if path == "/api/admin/users" and method == "GET":
            with db_lock, db() as c:
                rows = c.execute(
                    "SELECT u.id,u.username,u.role,u.created_at, "
                    "(SELECT COUNT(*) FROM devices d WHERE d.owner_id=u.id) AS devices, "
                    "(SELECT MAX(d.last_seen) FROM devices d WHERE d.owner_id=u.id) AS last_seen, "
                    "EXISTS(SELECT 1 FROM devices d2 WHERE d2.login=u.username) AS is_device "
                    "FROM users u ORDER BY u.id").fetchall()
                out = []
                for r in rows:
                    item = dict(r)
                    devs = c.execute(
                        "SELECT id, login, name, fw, last_seen, status FROM devices "
                        "WHERE owner_id=? ORDER BY id", (r["id"],)
                    ).fetchall()
                    item["device_list"] = [
                        {"id": d["id"], "login": d["login"], "name": d["name"],
                         "fw": d["fw"], "last_seen": d["last_seen"],
                         "online": (now() - (d["last_seen"] or 0)) < ONLINE_WINDOW_S}
                        for d in devs
                    ]
                    item["feedback_open"] = c.execute(
                        "SELECT COUNT(*) FROM feedback WHERE user_id=? AND status='new'",
                        (r["id"],)).fetchone()[0]
                    out.append(item)
            return self.json(200, {"users": out})

        if path == "/api/admin/feedback" and method == "GET":
            with db_lock, db() as c:
                rows = c.execute(
                    "SELECT f.*, u.username FROM feedback f "
                    "LEFT JOIN users u ON u.id=f.user_id ORDER BY f.id DESC LIMIT 200"
                ).fetchall()
            return self.json(200, {"items": [dict(r) for r in rows]})

        if path.startswith("/api/admin/feedback/") and method == "POST":
            try:
                fid = int(path.rsplit("/", 1)[-1])
            except ValueError:
                return self.err(400, "bad id")
            data = self.body()
            st = data.get("status") or "done"
            notify = bool(data.get("notify"))
            with db_lock, db() as c:
                row = c.execute("SELECT * FROM feedback WHERE id=?", (fid,)).fetchone()
                if not row:
                    return self.err(404, "feedback not found")
                c.execute("UPDATE feedback SET status=? WHERE id=?", (st, fid))
                if notify and row["user_id"]:
                    excerpt = (row["text"] or "").strip().replace("\n", " ")
                    if len(excerpt) > 80:
                        excerpt = excerpt[:80] + "…"
                    text = ("Ваше обращение «%s» рассмотрено — проблема решена. "
                            "Спасибо, что сообщили!" % excerpt)
                    c.execute("INSERT INTO notices(user_id,text,created_at) VALUES(?,?,?)",
                              (row["user_id"], text, now()))
                    log_event(c, None, "feedback_closed_notified",
                              {"feedback": fid, "user_id": row["user_id"]})
            return self.json(200, {"ok": True, "notified": notify})

        if path.startswith("/api/admin/feedback/") and method == "DELETE":
            try:
                fid = int(path.rsplit("/", 1)[-1])
            except ValueError:
                return self.err(400, "bad id")
            with db_lock, db() as c:
                row = c.execute("SELECT user_id,text FROM feedback WHERE id=?", (fid,)).fetchone()
                if not row:
                    return self.err(404, "feedback not found")
                c.execute("DELETE FROM feedback WHERE id=?", (fid,))
                log_event(c, None, "feedback_deleted",
                          {"feedback": fid, "user_id": row["user_id"]})
            return self.json(200, {"ok": True})

        if path == "/api/admin/events" and method == "GET":
            q = parse_qs(urlparse(self.path).query)
            where, args = [], []
            did = (q.get("device") or [None])[0]
            if did and did.isdigit():
                where.append("device_id=?")
                args.append(int(did))
            kinds = [k for k in q.get("kind", []) if k]
            if kinds:
                where.append("kind IN (%s)" % ",".join("?" for _ in kinds))
                args.extend(kinds)
            try:
                limit = max(1, min(int((q.get("limit") or ["200"])[0]), 1000))
            except (TypeError, ValueError):
                limit = 200
            sql = "SELECT * FROM events"
            if where:
                sql += " WHERE " + " AND ".join(where)
            sql += " ORDER BY id DESC LIMIT ?"
            args.append(limit)
            with db_lock, db() as c:
                rows = c.execute(sql, args).fetchall()
            return self.json(200, {"events": [dict(r) for r in rows]})

        if path == "/api/admin/commands" and method == "GET":
            with db_lock, db() as c:
                rows = c.execute("SELECT * FROM commands ORDER BY id DESC LIMIT 100").fetchall()
            return self.json(200, {"commands": [dict(r) for r in rows]})

        if path.startswith("/api/admin/sessions/") and method == "POST":
            # Display-only correction of a stored session (e.g. a trip whose
            # distance was under-counted while the board's CAN receiver was
            # deaf). The row is never deleted; the correction is marked in
            # meta so later audits can tell fact from reconstruction.
            try:
                sid = int(path.rsplit("/", 1)[-1])
            except ValueError:
                return self.err(400, "bad id")
            body = self.body()
            fields = {k: body[k] for k in
                      ("started_at", "ended_at", "duration_s", "distance_km",
                       "energy_kwh", "soc_start", "soc_end") if k in body}
            if not fields:
                return self.err(400, "nothing to correct")
            actor = ((self.user() or {}).get("username")) or "?"
            with db_lock, db() as c:
                row = c.execute("SELECT * FROM dev_sessions WHERE id=?", (sid,)).fetchone()
                if not row:
                    return self.err(404, "session not found")
                meta = json.loads(row["meta"] or "{}")
                meta["corrected"] = {k: v for k, v in fields.items()}
                meta["corrected_at"] = now()
                sets = ", ".join(f"{k}=?" for k in fields)
                params = list(fields.values())
                params.extend([json.dumps(meta, ensure_ascii=False), sid])
                c.execute(f"UPDATE dev_sessions SET {sets}, meta=? WHERE id=?", params)
                log_event(c, row["device_id"], "session_corrected",
                          {"id": sid, "fields": list(fields), "by": actor})
            return self.json(200, {"ok": True, "id": sid})

        return self.err(404, "unknown admin api")


# ---------------------------------------------------------------- фоновые задачи

class PlainDeviceApi(Api):
    """Приём плат по обычному HTTP.

    SIM800 не умеет TLS с SNI, поэтому до сервера ему нужен отдельный порт.
    Здесь открыты только /api/device/* — страницы, вход по паролю и админка
    на этот порт не попадают.

    Исключение: GET / отдаёт последний образ прошивки. Прошивка до FR-2can.215
    включительно обрезает путь при явном порте в URL ("host:8090/путь" → "host"),
    поэтому скачивание по plain-порту приходит именно на "/". Образ публичен и
    по HTTPS (/fw/...), так что раздача его здесь ничего не раскрывает.

    Тот же смысл у GET /fw/<имя>: на Wi-Fi дома плата переписывает OTA-ссылку на
    cfgLan (plain-порт), и до этой правки такой запрос получал 403 — прошивка
    255 отваливала OTA с "http403" именно так, даже при сильном сигнале.
    """

    def route(self, method: str):
        path = urlparse(self.path).path.rstrip("/") or "/"
        if path == "/" and method == "GET":
            q = parse_qs(urlparse(self.path).query)
            board = ((q.get("board") or ["T2CAN"])[0]).upper()
            name = fw_latest_name(board if board in FW_NAME_PATTERNS else "T2CAN")
            if not name:
                return self.err(404, "no firmware")
            data = fw_bytes(name)
            if data is None:
                return self.err(404, "no firmware")
            return self._send(200, data, "application/octet-stream",
                              {"Content-Disposition": "attachment; filename=" + name})
        if method == "GET" and path.startswith("/fw/"):
            name = path[len("/fw/"):]
            if not re.fullmatch(r"(?:FR-2can|FR-TCall|t2can|tcall)[._-]\d+(?:_nui)?\.bin", name, re.I):
                return self.err(404, "bad name")
            data = fw_bytes(name)
            if data is None:
                return self.err(404, "no firmware")
            return self._send(200, data, "application/octet-stream",
                              {"Content-Disposition": "attachment; filename=" + name})
        if not path.startswith("/api/device/"):
            return self.err(403, "https only")
        return super().route(method)


def scheduler_loop():
    while True:
        try:
            with db_lock, db() as c:
                due = c.execute(
                    "SELECT * FROM schedules WHERE status='waiting' AND at_ts<=?", (now(),)
                ).fetchall()
                for s in due:
                    device = c.execute("SELECT status,last_seen FROM devices WHERE id=?",
                                       (s["device_id"],)).fetchone()
                    if (not device or device["status"] != "active"
                            or now() - (device["last_seen"] or 0) > ONLINE_WINDOW_S
                            or now() - s["at_ts"] > 60):
                        c.execute("UPDATE schedules SET status='missed' WHERE id=?", (s["id"],))
                        log_event(c, s["device_id"], "sched_missed", {"id": s["id"]})
                        continue
                    args = json.loads(s["args"]) if s["args"] else {}
                    args["_schedule_expires_at"] = s["at_ts"] + 60
                    c.execute(
                        "INSERT INTO commands(device_id,user_id,name,args,status,created_at)"
                        " VALUES(?,?,?,?,?,?)",
                        (s["device_id"], s["user_id"], "clim_on",
                         json.dumps(args, ensure_ascii=False), "queued", now()),
                    )
                    c.execute("UPDATE schedules SET status='sent' WHERE id=?", (s["id"],))
                    log_event(c, s["device_id"], "sched_triggered", {"id": s["id"], "args": args})
        except Exception as exc:  # noqa: BLE001
            print("scheduler error", repr(exc), flush=True)
        time.sleep(15)


def accounts_cleanup_loop():
    while True:
        try:
            with db_lock, db() as c:
                n = cleanup_unused_accounts(c)
                if n:
                    print("cleanup: removed %d unused accounts" % n, flush=True)
        except Exception as exc:  # noqa: BLE001
            print("accounts cleanup error", repr(exc), flush=True)
        time.sleep(1800)


def can_logs_cleanup():
    """CAN-сессии старше 60 дней и кэш без исходника."""
    keep_days = int(os.environ.get("LEAF_CAN_KEEP_DAYS", "60"))
    while True:
        try:
            limit = now() - keep_days * 86400
            with db_lock, db() as c:
                rows = c.execute("SELECT id, device_id, name FROM can_logs WHERE uploaded_at < ?",
                                 (limit,)).fetchall()
                for r in rows:
                    c.execute("DELETE FROM can_logs WHERE id=?", (r["id"],))
                    full = os.path.join(CAN_DIR, str(r["device_id"]), r["name"])
                    for name in (full,
                                 os.path.join(CAN_DIR, str(r["device_id"]), "cache", r["name"] + ".txt"),
                                 os.path.join(CAN_DIR, str(r["device_id"]), "cache", r["name"] + ".csv")):
                        try:
                            os.remove(name)
                        except OSError:
                            pass
            if rows:
                print("can cleanup: removed %d old sessions" % len(rows), flush=True)
        except Exception as exc:  # noqa: BLE001
            print("can cleanup error", repr(exc), flush=True)
        time.sleep(3600)


def samples_cleanup():
    keep_days = int(os.environ.get("LEAF_KEEP_DAYS", "365"))
    while True:
        try:
            with db_lock, db() as c:
                c.execute("DELETE FROM samples WHERE ts < ?", (now() - keep_days * 86400,))
        except Exception as exc:  # noqa: BLE001
            print("cleanup error", repr(exc), flush=True)
        time.sleep(3600)


TZ_CAR = timezone(timedelta(hours=3))   # Москва, без перехода на летнее время


def _local(ts):
    try:
        return datetime.fromtimestamp(int(ts), tz=TZ_CAR)
    except (TypeError, ValueError, OSError):
        return datetime.fromtimestamp(0, tz=TZ_CAR)


def _xl_ts(ts):
    """Epoch -> серийное число Excel (локальное время машины)."""
    return (int(ts) + 3 * 3600) / 86400.0 + 25569.0


def build_workbook(dev, sessions, days, sample_fn, generated_at):
    """Книга: Обзор -> день -> сессия, со ссылками и диаграммами."""
    wb = xl.Workbook()
    ov = wb.add("Обзор")
    allsh = wb.add("Все записи")

    trips = [s for s in sessions if s.get("kind") == "trip"]
    charges = [s for s in sessions if s.get("kind") == "charge"]
    climates = [s for s in sessions if s.get("kind") == "climate"]

    by_day = {}
    for s in sessions:
        ts = s.get("started_at") or s.get("ended_at") or 0
        by_day.setdefault(_local(ts).date(), []).append(s)
    day_list = sorted(by_day.keys())

    total_km = sum(float(s.get("distance_km") or 0) for s in trips)
    total_kwh = sum(float(s.get("energy_kwh") or 0) for s in trips)
    charged = sum(float(s.get("energy_kwh") or 0) for s in charges)

    # число листов по сессиям ограничено: книга не должна распухать
    MAX_SHEETS = 80
    budget = MAX_SHEETS
    sheet_for = {}      # id сессии -> имя листа
    kind_label = {"trip": "Поездка", "charge": "Зарядка", "climate": "Климат"}

    # ---- дни и сессии
    for d in day_list:
        items = sorted(by_day[d], key=lambda x: x.get("started_at") or 0)
        dsh = wb.add("Д " + d.strftime("%d.%m"))
        dname = dsh.name

        # сначала создаём листы сессий этого дня (они встанут сразу за днём)
        for s in items:
            if s.get("kind") not in ("trip", "charge") or budget <= 0:
                continue
            prefix = "П" if s.get("kind") == "trip" else "З"
            st = int(s.get("started_at") or 0)
            sh = wb.add("%s %s %s" % (prefix, d.strftime("%d.%m"), _local(st).strftime("%H:%M")))
            sheet_for[s.get("id")] = sh.name
            fill_session_sheet(sh, s, dname, dev, sample_fn)
            budget -= 1

        dsh.widths = {1: 16, 2: 16, 3: 11, 4: 9, 5: 12, 6: 15, 7: 11, 8: 10, 10: 9}
        dsh.set(1, 1, d.strftime("%d.%m.%Y"), xl.S_TITLE)
        dsh.link(2, 1, "← Обзор", "'Обзор'!A1")
        dsh.set(3, 1, "Записей за день: %d" % len(items), xl.S_MUTED)
        dhead = ["Начало", "Конец", "Тип", "Длит.", "Пробег, км", "Энергия, кВт·ч",
                 "SOC, %", "Открыть"]
        for i, h in enumerate(dhead, start=1):
            dsh.set(5, i, h, xl.S_HEADER)
        dsh.set(5, 10, "Время", xl.S_HEADER)   # подписи оси диаграммы
        dsh.freeze_rows = 5

        r = 6
        cats = []
        vals = []
        for s in items:
            st = int(s.get("started_at") or 0)
            en = int(s.get("ended_at") or 0)
            if st:
                dsh.set(r, 1, _xl_ts(st), xl.S_DT)
            if en:
                dsh.set(r, 2, _xl_ts(en), xl.S_DT)
            dsh.set(r, 3, kind_label.get(s.get("kind"), s.get("kind")))
            dsh.set(r, 4, int(s.get("duration_s") or 0) / 86400.0, xl.S_HHMM)
            if s.get("kind") == "trip":
                dsh.set(r, 5, float(s.get("distance_km") or 0), xl.S_NUM1)
            kwh = float(s.get("energy_kwh") or 0)
            dsh.set(r, 6, round(kwh, 3), xl.S_NUM3)
            soc = s.get("soc_end") if s.get("soc_end") is not None else s.get("soc_start")
            if soc is not None:
                dsh.set(r, 7, round(float(soc), 1), xl.S_NUM1)
            target = sheet_for.get(s.get("id"))
            if target:
                dsh.link(r, 8, "Открыть", "'%s'!A1" % target)
            # текстовая метка для оси диаграммы (даты в осях выглядят как числа)
            dsh.set(r, 10, _local(st).strftime("%H:%M") if st else "—")
            cats.append(_local(st).strftime("%H:%M") if st else "—")
            vals.append(kwh)
            r += 1

        last = max(6, r - 1)
        if any(vals):
            dsh.add_chart(xl.Chart(
                "Энергия по записям, кВт·ч", (11, 3, 22, 21),
                "'%s'!$J$6:$J$%d" % (dname, last),
                [xl.Series("кВт·ч", cats, vals, "'%s'!$F$5" % dname,
                           "'%s'!$F$6:$F$%d" % (dname, last), "1F7A4D", "bar")],
                kind="bar"))

    # ---- «Все записи»
    allsh.widths = {1: 12, 2: 16, 3: 16, 4: 11, 5: 9, 6: 12, 7: 15, 8: 12, 9: 12, 10: 10}
    allsh.set(1, 1, "Все записи за %d дн." % days, xl.S_TITLE)
    allsh.set(2, 1, "Колонка «Открыть» ведёт на лист сессии (для последних %d записей)." % MAX_SHEETS,
              xl.S_MUTED)
    ahead = ["Дата", "Начало", "Конец", "Тип", "Длит.", "Пробег, км",
             "Энергия, кВт·ч", "SOC нач., %", "SOC кон., %", "Открыть"]
    for i, h in enumerate(ahead, start=1):
        allsh.set(4, i, h, xl.S_HEADER)
    allsh.freeze_rows = 4

    r = 5
    for s in sorted(sessions, key=lambda x: x.get("started_at") or x.get("ended_at") or 0):
        st = int(s.get("started_at") or 0)
        en = int(s.get("ended_at") or 0)
        allsh.set(r, 1, _local(st).strftime("%d.%m.%Y") if st else "—")
        if st:
            allsh.set(r, 2, _xl_ts(st), xl.S_DT)
        if en:
            allsh.set(r, 3, _xl_ts(en), xl.S_DT)
        allsh.set(r, 4, kind_label.get(s.get("kind"), s.get("kind")))
        allsh.set(r, 5, int(s.get("duration_s") or 0) / 86400.0, xl.S_HHMM)
        if s.get("kind") == "trip":
            allsh.set(r, 6, float(s.get("distance_km") or 0), xl.S_NUM1)
        allsh.set(r, 7, round(float(s.get("energy_kwh") or 0), 3), xl.S_NUM3)
        if s.get("soc_start") is not None:
            allsh.set(r, 8, round(float(s["soc_start"]), 1), xl.S_NUM1)
        if s.get("soc_end") is not None:
            allsh.set(r, 9, round(float(s["soc_end"]), 1), xl.S_NUM1)
        target = sheet_for.get(s.get("id"))
        if target:
            allsh.link(r, 10, "Открыть", "'%s'!A1" % target)
        r += 1

    # ---- Обзор
    ov.widths = {1: 26, 2: 13, 3: 14, 4: 14, 5: 12, 6: 16, 7: 17, 8: 10}
    ov.set(1, 1, "LeafControl — история поездок и зарядок", xl.S_TITLE)
    first_day = day_list[0].strftime("%d.%m.%Y") if day_list else "—"
    last_day = day_list[-1].strftime("%d.%m.%Y") if day_list else "—"
    ov.set(2, 1, "Машина: %s · период: %s — %s (%d дн.) · сформировано %s"
           % (dev["name"] or dev["login"], first_day, last_day, days,
              _local(generated_at).strftime("%d.%m.%Y %H:%M")), xl.S_MUTED)

    ov.set(4, 1, "Итого", xl.S_SECTION)
    totals = [
        ("Поездок", len(trips), xl.S_INT),
        ("Пробег, км", round(total_km, 1), xl.S_NUM1),
        ("Энергия в поездках, кВт·ч", round(total_kwh, 3), xl.S_NUM3),
        ("Средний расход, кВт·ч/100 км",
         round(total_kwh * 100.0 / total_km, 2) if total_km > 0.5 else "—", xl.S_NUM2),
        ("Зарядок", len(charges), xl.S_INT),
        ("Заряжено, кВт·ч", round(charged, 3), xl.S_NUM3),
        ("Сессий с климатом", len(climates), xl.S_INT),
    ]
    row = 5
    for label, value, style in totals:
        ov.set(row, 1, label)
        ov.set(row, 2, value, style)
        row += 1

    ov.set(13, 1, "По дням", xl.S_SECTION)
    ohead = ["День", "Поездок", "Пробег, км", "Расход, кВт·ч", "Зарядок",
             "Заряжено, кВт·ч", "кВт·ч/100 км", "Открыть"]
    for i, h in enumerate(ohead, start=1):
        ov.set(14, i, h, xl.S_HEADER)
    ov.freeze_rows = 14

    r = 15
    cats = []
    kms = []
    kwhs = []
    for d in day_list:
        items = by_day[d]
        t = [x for x in items if x.get("kind") == "trip"]
        c = [x for x in items if x.get("kind") == "charge"]
        km = sum(float(x.get("distance_km") or 0) for x in t)
        kwh = sum(float(x.get("energy_kwh") or 0) for x in t)
        ch = sum(float(x.get("energy_kwh") or 0) for x in c)
        ov.set(r, 1, d.strftime("%d.%m.%Y"))
        ov.set(r, 2, len(t), xl.S_INT)
        ov.set(r, 3, round(km, 1), xl.S_NUM1)
        ov.set(r, 4, round(kwh, 3), xl.S_NUM3)
        ov.set(r, 5, len(c), xl.S_INT)
        ov.set(r, 6, round(ch, 3), xl.S_NUM3)
        ov.set(r, 7, round(kwh * 100.0 / km, 2) if km > 0.5 else "—", xl.S_NUM2)
        ov.link(r, 8, "Открыть", "'Д %s'!A1" % d.strftime("%d.%m"))
        cats.append(d.strftime("%d.%m"))
        kms.append(round(km, 1))
        kwhs.append(round(kwh, 3))
        r += 1
    last = max(15, r - 1)

    if cats and (any(kms) or any(kwhs)):
        cats_ref = "'Обзор'!$A$15:$A$%d" % last
        ov.add_chart(xl.Chart(
            "Пробег по дням, км", (10, 3, 20, 22), cats_ref,
            [xl.Series("Пробег, км", cats, kms, "'Обзор'!$C$14",
                       "'Обзор'!$C$15:$C$%d" % last, "1F7A4D", "bar")], kind="bar"))
        ov.add_chart(xl.Chart(
            "Расход по дням, кВт·ч", (10, 23, 20, 42), cats_ref,
            [xl.Series("Расход, кВт·ч", cats, kwhs, "'Обзор'!$D$14",
                       "'Обзор'!$D$15:$D$%d" % last, "1565C0", "line")], kind="line"))
    elif not cats:
        ov.set(15, 1, "За выбранный период записей нет.", xl.S_MUTED)

    if budget < len(trips) + len(charges):
        ov.set(last + 2, 1,
               "Листы по сессиям: показаны последние %d записей. Полный список — на листе «Все записи»."
               % MAX_SHEETS, xl.S_MUTED)

    return wb.save()


def fill_session_sheet(sh, s, dname, dev, sample_fn):
    """Лист одной сессии: сводка, телеметрия и диаграмма."""
    kind = "Поездка" if s.get("kind") == "trip" else "Зарядка"
    st = int(s.get("started_at") or 0)
    en = int(s.get("ended_at") or 0)
    sh.widths = {1: 20, 2: 18, 3: 20, 4: 18, 5: 17, 6: 14}
    sh.set(1, 1, "%s %s" % (kind, _local(st).strftime("%d.%m.%Y")), xl.S_TITLE)
    sh.link(2, 1, "← %s" % dname, "'%s'!A1" % dname)
    sh.link(2, 3, "← Обзор", "'Обзор'!A1")

    sh.set(4, 1, "Начало")
    sh.set(4, 2, _xl_ts(st) if st else "—", xl.S_DT)
    sh.set(4, 3, "Конец")
    sh.set(4, 4, _xl_ts(en) if en else "—", xl.S_DT)

    sh.set(5, 1, "Длительность")
    sh.set(5, 2, int(s.get("duration_s") or 0) / 86400.0, xl.S_HHMM)
    sh.set(5, 3, "Пробег, км")
    if s.get("kind") == "trip":
        sh.set(5, 4, float(s.get("distance_km") or 0), xl.S_NUM1)

    kwh = float(s.get("energy_kwh") or 0)
    sh.set(6, 1, "Энергия, кВт·ч")
    sh.set(6, 2, round(kwh, 3), xl.S_NUM3)
    sh.set(6, 3, "Расход, кВт·ч/100 км")
    km = float(s.get("distance_km") or 0)
    if s.get("kind") == "trip" and km > 0.5:
        sh.set(6, 4, round(kwh * 100.0 / km, 2), xl.S_NUM2)

    sh.set(7, 1, "SOC начало, %")
    if s.get("soc_start") is not None:
        sh.set(7, 2, round(float(s["soc_start"]), 1), xl.S_NUM1)
    sh.set(7, 3, "SOC конец, %")
    if s.get("soc_end") is not None:
        sh.set(7, 4, round(float(s["soc_end"]), 1), xl.S_NUM1)

    sh.set(8, 1, "Средняя скорость, км/ч")
    dur = int(s.get("duration_s") or 0)
    if dur > 60 and km > 0:
        sh.set(8, 2, round(km / (dur / 3600.0), 1), xl.S_NUM1)

    pts = sample_fn(dev["id"], (st or en) - 60, (en or st) + 120) if (st or en) else []
    sh.set(10, 1, "Телеметрия", xl.S_SECTION)
    thead = ["Время", "SOC, %", "Мощность, кВт", "Батарея, °C", "Скорость, км/ч"]
    for i, h in enumerate(thead, start=1):
        sh.set(11, i, h, xl.S_HEADER)
    sh.freeze_rows = 11

    r = 12
    cats = []
    socs = []
    kws = []
    for ts, p in pts:
        cats.append(_local(ts).strftime("%H:%M"))
        soc = p.get("soc")
        kw = p.get("pack_kw")
        batt = p.get("batt")
        spd = p.get("spd")
        sh.set(r, 1, _local(ts).strftime("%H:%M:%S"))
        if isinstance(soc, (int, float)):
            sh.set(r, 2, round(float(soc), 1), xl.S_NUM1)
            socs.append(round(float(soc), 1))
        else:
            socs.append(None)
        if isinstance(kw, (int, float)):
            sh.set(r, 3, round(float(kw), 2), xl.S_NUM2)
            kws.append(round(float(kw), 2))
        else:
            kws.append(None)
        if isinstance(batt, (int, float)):
            sh.set(r, 4, round(float(batt), 1), xl.S_NUM1)
        if isinstance(spd, (int, float)):
            sh.set(r, 5, round(float(spd), 0), xl.S_INT)
        r += 1

    if not pts:
        sh.set(12, 1, "Точек телеметрии за эту сессию нет.", xl.S_MUTED)
        return

    last = r - 1
    charts = []
    if any(v is not None for v in socs):
        charts.append(xl.Series("SOC, %", cats, socs, "'%s'!$B$11" % sh.name,
                                "'%s'!$B$12:$B$%d" % (sh.name, last), "1F7A4D", "line"))
    if any(v is not None for v in kws):
        charts.append(xl.Series("Мощность, кВт", cats, kws, "'%s'!$C$11" % sh.name,
                                "'%s'!$C$12:$C$%d" % (sh.name, last), "1565C0", "line"))
    if charts:
        sh.add_chart(xl.Chart("SOC и мощность", (6, 9, 17, 30),
                              "'%s'!$A$12:$A$%d" % (sh.name, last), charts, kind="line"))


class QuietHTTPServer(ThreadingHTTPServer):
    """Keep-alive makes half-closed client sockets routine (the board drops
    mid-response when its Wi-Fi blips); socketserver would dump a traceback
    for every one of them into boot.log. Real errors still print."""

    def handle_error(self, request, client_address):
        import sys as _sys
        exc = _sys.exc_info()[1]
        if isinstance(exc, (ConnectionError, TimeoutError)):
            return
        super().handle_error(request, client_address)


def backfill_sample_metrics(chunk: int = 50000) -> int:
    """Fill spd/pack_kw/soc on rows written before those columns existed.

    Done in SQL, not Python: a month of samples parses in a second or two and
    the marker keeps it to one pass. Runs before the port opens, so no request
    can observe half-filled columns.
    """
    total = 0
    while True:
        with db_lock, db() as c:
            start = int((c.execute(
                "SELECT value FROM app_settings WHERE key='samples_metrics_upto_v2'"
            ).fetchone() or {"value": "0"})["value"] or 0)
            row = c.execute("SELECT MAX(id) AS m FROM samples WHERE id>?",
                            (start,)).fetchone()
            if not row or not row["m"]:
                return total
            upto = int(row["m"])
            c.execute(
                "UPDATE samples SET"
                " spd=CAST(json_extract(payload,'$.spd') AS REAL),"
                " pack_kw=CAST(json_extract(payload,'$.pack_kw') AS REAL),"
                " soc=CAST(json_extract(payload,'$.soc') AS REAL),"
                " soh=CAST(json_extract(payload,'$.soh') AS REAL),"
                " odo=CAST(json_extract(payload,'$.odo') AS REAL),"
                " amb=CAST(json_extract(payload,'$.amb') AS REAL),"
                " sim_kb=CAST(json_extract(payload,'$.sim_kb') AS REAL)"
                " WHERE id>? AND id<=?",
                (start, upto),
            )
            c.execute("INSERT OR REPLACE INTO app_settings(key,value) VALUES(?,?)",
                      ("samples_metrics_upto_v2", str(upto)))
            total += chunk
    return total


def main():
    init_db()
    fw_prune()
    try:
        backfill_sample_metrics()
    except Exception as exc:  # noqa: BLE001
        print("samples backfill failed:", repr(exc), flush=True)
    threading.Thread(target=scheduler_loop, daemon=True).start()
    threading.Thread(target=connectivity_log_loop, daemon=True).start()
    threading.Thread(target=samples_cleanup, daemon=True).start()
    threading.Thread(target=can_logs_cleanup, daemon=True).start()
    threading.Thread(target=accounts_cleanup_loop, daemon=True).start()
    port = int(os.environ.get("LEAF_PORT", "8080"))
    srv = QuietHTTPServer(("0.0.0.0", port), Api)
    print(f"LeafControl API on :{port}, db={DB_PATH}", flush=True)

    # Порт для плат по обычному HTTP (у контейнера уже проброшен 8090).
    plain_port = int(os.environ.get("LEAF_PLAIN_PORT", "8090"))
    PLAIN_STATE["port"] = plain_port
    if plain_port and plain_port != port:
        try:
            plain = QuietHTTPServer(("0.0.0.0", plain_port), PlainDeviceApi)
            threading.Thread(target=plain.serve_forever, daemon=True).start()
            PLAIN_STATE["ok"] = True
            print(f"plain device HTTP on :{plain_port} (/api/device only)", flush=True)
        except OSError as exc:  # noqa: BLE001
            print("plain listener failed:", repr(exc), flush=True)

    srv.serve_forever()


if __name__ == "__main__":
    main()
