"""
Tick Data API  -  Firebase login -> paid check -> daily limit -> tick data

Flow for every request:
  app logs in with Firebase  ->  sends  Authorization: Bearer <Firebase ID token>
  -> server verifies token (signature, expiry, project)  -> finds user in DB
  -> checks active + paid_until  -> atomically counts today's call (limit)
  -> returns the data
"""
import os
import re
import secrets
import sqlite3
import threading
import time
from collections import defaultdict, deque
from contextlib import contextmanager
from datetime import date, datetime, timedelta
from pathlib import Path
from zoneinfo import ZoneInfo

import firebase_admin
from fastapi import Depends, FastAPI, Header, HTTPException, Query, Request, Response
from fastapi.middleware.gzip import GZipMiddleware
from fastapi.middleware.trustedhost import TrustedHostMiddleware
from fastapi.responses import StreamingResponse
from firebase_admin import auth as fb_auth
from pydantic import BaseModel, Field

# ---------------- config ----------------
DATA_DIR = Path(os.environ.get("DATA_DIR", "/data/tick_data_angel"))
DB_PATH = os.environ.get("DB_PATH", "/data/users.db")
FIREBASE_PROJECT_ID = os.environ["FIREBASE_PROJECT_ID"]
ADMIN_TOKEN = os.environ["ADMIN_TOKEN"]
ALLOWED_HOSTS = [h.strip() for h in os.environ.get("ALLOWED_HOSTS", "*").split(",") if h.strip()]

if len(ADMIN_TOKEN) < 32:
    raise RuntimeError("ADMIN_TOKEN must be at least 32 characters")

DEFAULT_DAILY_LIMIT = 1000
PER_MINUTE_LIMIT = 30            # burst protection per user (in-memory, per process)
MAX_ROWS_PER_CALL = 50_000
LOG_RETENTION_DAYS = 90
IST = ZoneInfo("Asia/Kolkata")
EXPIRED = "1970-01-01"           # paid_until for users who never paid

# Only needs the project id: ID-token verification uses Google's public certificates,
# so NO service-account key file is required on the server.
firebase_admin.initialize_app(options={"projectId": FIREBASE_PROJECT_ID})

# Docs/openapi disabled: don't advertise the API surface publicly.
app = FastAPI(title="Tick Data API", docs_url=None, redoc_url=None, openapi_url=None)
app.add_middleware(GZipMiddleware, minimum_size=1024)
app.add_middleware(TrustedHostMiddleware, allowed_hosts=ALLOWED_HOSTS)


@app.middleware("http")
async def security_headers(request: Request, call_next):
    resp = await call_next(request)
    resp.headers["Cache-Control"] = "no-store"
    resp.headers["X-Content-Type-Options"] = "nosniff"
    resp.headers["Strict-Transport-Security"] = "max-age=31536000"
    return resp


FILE_RE = re.compile(r"^[A-Za-z]+_[A-Za-z0-9&\-]+\.csv$")   # skips *.oldformat_*.csv files
COLUMNS = ["time", "ltp", "top_bid", "top_ask", "ask_vol", "bid_vol", "type", "trade_qty", "recv_ts"]
TIME_PATTERN = r"^([01]\d|2[0-3]):[0-5]\d:[0-5]\d$"
TS_LEN = 19                      # "YYYY-MM-DD HH:MM:SS"
CHUNK = 1024 * 1024


def today_ist() -> date:
    return datetime.now(IST).date()


# ---------------- database ----------------
@contextmanager
def db():
    """One short transaction. Commits on success, rolls back on any exception."""
    conn = sqlite3.connect(DB_PATH, timeout=10, isolation_level=None)
    conn.row_factory = sqlite3.Row
    try:
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("PRAGMA busy_timeout=10000")
        conn.execute("BEGIN IMMEDIATE")
        yield conn
        conn.execute("COMMIT")
    except BaseException:
        if conn.in_transaction:
            conn.execute("ROLLBACK")
        raise
    finally:
        conn.close()


def init_db():
    with db() as c:
        c.execute("""CREATE TABLE IF NOT EXISTS users (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            firebase_uid TEXT UNIQUE,
            email TEXT UNIQUE,
            paid_until TEXT NOT NULL,
            active INTEGER NOT NULL DEFAULT 1,
            daily_limit INTEGER NOT NULL DEFAULT 1000)""")
        c.execute("""CREATE TABLE IF NOT EXISTS usage (
            user_id INTEGER NOT NULL,
            day TEXT NOT NULL,
            calls INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY (user_id, day))""")
        c.execute("""CREATE TABLE IF NOT EXISTS call_log (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            user_id INTEGER, endpoint TEXT, detail TEXT,
            at TEXT DEFAULT CURRENT_TIMESTAMP)""")
        c.execute("DELETE FROM call_log WHERE at < datetime('now', ?)",
                  (f"-{LOG_RETENTION_DAYS} days",))


init_db()
os.chmod(DB_PATH, 0o600)


# ---------------- per-minute burst limiter ----------------
_hits: dict[str, deque] = defaultdict(deque)
_hits_lock = threading.Lock()


def burst_limit(uid: str):
    now = time.monotonic()
    with _hits_lock:
        q = _hits[uid]
        while q and now - q[0] > 60:
            q.popleft()
        if len(q) >= PER_MINUTE_LIMIT:
            raise HTTPException(429, "Too many requests, slow down.",
                                headers={"Retry-After": "60"})
        q.append(now)


# ---------------- auth: Firebase token -> user -> paid -> daily limit ----------------
def verify_firebase_token(authorization: str) -> dict:
    scheme, _, token = authorization.partition(" ")
    if scheme.lower() != "bearer" or not token:
        raise HTTPException(401, "Send 'Authorization: Bearer <Firebase ID token>'",
                            headers={"WWW-Authenticate": "Bearer"})
    try:
        claims = fb_auth.verify_id_token(token)
    except fb_auth.CertificateFetchError:
        raise HTTPException(503, "Auth service temporarily unavailable")
    except Exception:
        raise HTTPException(401, "Invalid or expired token",
                            headers={"WWW-Authenticate": "Bearer"})

    if claims.get("firebase", {}).get("sign_in_provider") == "anonymous":
        raise HTTPException(403, "Anonymous sign-in not allowed")
    if claims.get("email") and not claims.get("email_verified"):
        raise HTTPException(403, "Verify your email first")
    return claims


def find_or_create_user(c, uid: str, email: str | None):
    row = c.execute("SELECT * FROM users WHERE firebase_uid=?", (uid,)).fetchone()
    if row:
        return row
    # Admin may have pre-paid this email before the user ever logged in -> bind it.
    if email:
        row = c.execute("SELECT * FROM users WHERE email=? AND firebase_uid IS NULL",
                        (email,)).fetchone()
        if row:
            c.execute("UPDATE users SET firebase_uid=? WHERE id=?", (uid, row["id"]))
            return c.execute("SELECT * FROM users WHERE id=?", (row["id"],)).fetchone()
    try:
        c.execute("INSERT INTO users (firebase_uid, email, paid_until) VALUES (?,?,?)",
                  (uid, email, EXPIRED))
    except sqlite3.IntegrityError:
        raise HTTPException(409, "This email is already linked to another login")
    return c.execute("SELECT * FROM users WHERE firebase_uid=?", (uid,)).fetchone()


def current_user(response: Response, authorization: str = Header(...)):
    claims = verify_firebase_token(authorization)
    uid = claims["uid"]
    email = (claims.get("email") or "").strip().lower() or None
    burst_limit(uid)

    day = today_ist()
    error = None
    with db() as c:
        user = find_or_create_user(c, uid, email)
        if not user["active"]:
            error = (403, "Account disabled")
        elif date.fromisoformat(user["paid_until"]) < day:
            error = (402, "Subscription expired or not purchased")
        else:
            # atomic: WHERE clause makes the daily limit race-proof
            c.execute("INSERT OR IGNORE INTO usage (user_id, day, calls) VALUES (?, ?, 0)",
                      (user["id"], day.isoformat()))
            cur = c.execute("UPDATE usage SET calls = calls + 1 "
                            "WHERE user_id=? AND day=? AND calls < ?",
                            (user["id"], day.isoformat(), user["daily_limit"]))
            if cur.rowcount == 0:
                error = (429, "Daily call limit reached. Resets at midnight IST.")
            else:
                used = c.execute("SELECT calls FROM usage WHERE user_id=? AND day=?",
                                 (user["id"], day.isoformat())).fetchone()["calls"]
    # raise AFTER the with-block so a new user row is still committed
    if error:
        raise HTTPException(*error)

    remaining = user["daily_limit"] - used
    response.headers["X-Calls-Used-Today"] = str(used)
    response.headers["X-Calls-Remaining-Today"] = str(remaining)
    return {**dict(user), "calls_used_today": used, "calls_remaining_today": remaining}


def admin_only(x_admin_token: str = Header(...)):
    if not secrets.compare_digest(x_admin_token.encode(), ADMIN_TOKEN.encode()):
        raise HTTPException(403, "Forbidden")


def log_call(user_id: int, endpoint: str, detail: str = ""):
    with db() as c:
        c.execute("INSERT INTO call_log (user_id, endpoint, detail) VALUES (?,?,?)",
                  (user_id, endpoint, detail))


# ---------------- symbols ----------------
def symbol_files() -> dict:
    out = {}
    for p in DATA_DIR.glob("*.csv"):
        if FILE_RE.match(p.name):
            out[p.stem.replace("_", ":", 1)] = p
    return out


def resolve_symbol(symbol: str) -> Path:
    key = symbol.strip().upper().replace("_", ":", 1)
    path = symbol_files().get(key)          # whitelist lookup: no path traversal
    if path is None:
        raise HTTPException(404, "Unknown symbol")   # don't echo user input back
    return path


# ---------------- fast time lookup in a time-sorted CSV ----------------
def _data_start(f) -> int:
    f.seek(0)
    f.readline()                       # skip header
    return f.tell()


def _safe_end(f) -> int:
    """Offset just after the last COMPLETE line (collector may be mid-write)."""
    size = f.seek(0, 2)
    back = min(size, 65536)
    f.seek(size - back)
    i = f.read(back).rfind(b"\n")
    return size - back + i + 1 if i != -1 else 0


def _next_line_start(f, pos: int, data_start: int) -> int:
    """First line-start offset >= pos."""
    if pos <= data_start:
        return data_start
    f.seek(pos - 1)
    f.readline()                       # finishes the line containing pos-1
    return f.tell()


def lower_bound(f, key: bytes, data_start: int, end: int) -> int:
    """Byte offset of the first line whose timestamp prefix is >= key (or `end`).
    Binary search on byte offsets: O(log n) seeks.
    Invariant: lo is always a line start; hi is a line start or `end`."""
    n = len(key)
    lo, hi = data_start, end
    while lo < hi:
        mid = (lo + hi) // 2
        s = _next_line_start(f, mid, data_start)
        if s >= hi:                    # no line starts in [mid, hi): test the line at lo
            s = lo
        f.seek(s)
        line = f.readline()
        if line[:n] < key:
            lo = s + len(line)         # this line and everything before it is too early
        else:
            hi = s
    return min(lo, end)


# ---------------- public ----------------
@app.get("/healthz")
def healthz():
    return {"ok": True}


# ---------------- user endpoints (each = 1 call) ----------------
@app.get("/me")
def me(user=Depends(current_user)):
    log_call(user["id"], "me")
    return {"email": user["email"], "paid_until": user["paid_until"],
            "daily_limit": user["daily_limit"],
            "calls_used_today": user["calls_used_today"],
            "calls_remaining_today": user["calls_remaining_today"]}


@app.get("/symbols")
def symbols(user=Depends(current_user)):
    log_call(user["id"], "symbols")
    return sorted(symbol_files())


@app.get("/ticks/{symbol}")
def ticks(symbol: str,
          day: date = Query(..., alias="date", description="YYYY-MM-DD"),
          from_time: str = Query("00:00:00", pattern=TIME_PATTERN),
          to_time: str = Query("23:59:59", pattern=TIME_PATTERN),
          cursor: int | None = Query(None, ge=0, description="next_cursor from previous page"),
          limit: int = Query(MAX_ROWS_PER_CALL, ge=1, le=MAX_ROWS_PER_CALL),
          user=Depends(current_user)):
    if from_time > to_time:
        raise HTTPException(422, "from_time must be <= to_time")
    path = resolve_symbol(symbol)
    log_call(user["id"], "ticks", f"{path.stem} {day} {from_time}-{to_time} cur={cursor}")

    start_key = f"{day.isoformat()} {from_time}".encode()
    end_key = f"{day.isoformat()} {to_time}".encode()
    rows, next_cursor = [], None

    with open(path, "rb") as f:
        data_start, end = _data_start(f), _safe_end(f)
        if cursor is None:
            pos = lower_bound(f, start_key, data_start, end)
        else:
            if cursor < data_start or cursor > end:
                raise HTTPException(422, "Bad cursor")
            if cursor > data_start:
                f.seek(cursor - 1)
                if f.read(1) != b"\n":
                    raise HTTPException(422, "Bad cursor")
            pos = cursor

        f.seek(pos)
        while pos < end:
            line = f.readline()
            if not line.endswith(b"\n") or line[:TS_LEN] > end_key:
                break
            if len(rows) >= limit:
                next_cursor = pos          # more data exists in range
                break
            pos += len(line)
            p = line.decode().rstrip("\r\n").split(",")
            try:
                rows.append([p[0], float(p[1]), float(p[2]), float(p[3]),
                             int(p[4]), int(p[5]), int(p[6]), int(p[7]),
                             float(p[8]) if len(p) > 8 else None])
            except (ValueError, IndexError):
                continue                   # skip a corrupt line

    return {"symbol": path.stem.replace("_", ":", 1), "date": day.isoformat(),
            "columns": COLUMNS, "rows": rows, "count": len(rows),
            "next_cursor": next_cursor}


@app.get("/history/{symbol}")
def history(symbol: str,
            from_date: date | None = Query(None),
            to_date: date | None = Query(None),
            user=Depends(current_user)):
    """Stream the raw CSV: whole history, or from_date..to_date (inclusive). Counts as 1 call."""
    if from_date and to_date and from_date > to_date:
        raise HTTPException(422, "from_date must be <= to_date")
    path = resolve_symbol(symbol)
    log_call(user["id"], "history", f"{path.stem} {from_date}..{to_date}")

    def stream():
        with open(path, "rb") as f:
            data_start, end = _data_start(f), _safe_end(f)
            start = (lower_bound(f, f"{from_date.isoformat()} 00:00:00".encode(), data_start, end)
                     if from_date else data_start)
            stop = (lower_bound(f, f"{(to_date + timedelta(days=1)).isoformat()} 00:00:00".encode(),
                                data_start, end)
                    if to_date else end)
            f.seek(0)
            yield f.readline()             # header
            f.seek(start)
            remaining = stop - start
            while remaining > 0:
                chunk = f.read(min(CHUNK, remaining))
                if not chunk:
                    break
                remaining -= len(chunk)
                yield chunk

    return StreamingResponse(
        stream(), media_type="text/csv",
        headers={"Content-Disposition": f'attachment; filename="{path.stem}.csv"'})


# ---------------- admin endpoints ----------------
# NOT exposed to the internet (Caddyfile blocks /admin/*). Call them from your payment
# webhook handler running on the same server via http://127.0.0.1:8000
class GrantIn(BaseModel):
    email: str = Field(min_length=3, max_length=254, pattern=r"^[^@\s]+@[^@\s]+\.[^@\s]+$")
    days: int = Field(30, ge=1, le=3660)
    daily_limit: int | None = Field(None, ge=1, le=1_000_000)


class EmailIn(BaseModel):
    email: str = Field(min_length=3, max_length=254)


class LimitIn(EmailIn):
    daily_limit: int = Field(ge=1, le=1_000_000)


@app.post("/admin/grant", dependencies=[Depends(admin_only)])
def grant(body: GrantIn):
    """Create-or-extend a paid subscription. Works before the user's first login."""
    email = body.email.strip().lower()
    with db() as c:
        row = c.execute("SELECT * FROM users WHERE email=?", (email,)).fetchone()
        if row:
            base = max(today_ist(), date.fromisoformat(row["paid_until"]))
            new_until = (base + timedelta(days=body.days)).isoformat()
            c.execute("UPDATE users SET paid_until=?, active=1, "
                      "daily_limit=COALESCE(?, daily_limit) WHERE id=?",
                      (new_until, body.daily_limit, row["id"]))
        else:
            new_until = (today_ist() + timedelta(days=body.days)).isoformat()
            c.execute("INSERT INTO users (email, paid_until, daily_limit) VALUES (?,?,?)",
                      (email, new_until, body.daily_limit or DEFAULT_DAILY_LIMIT))
    return {"email": email, "paid_until": new_until}


@app.post("/admin/set_limit", dependencies=[Depends(admin_only)])
def set_limit(body: LimitIn):
    with db() as c:
        cur = c.execute("UPDATE users SET daily_limit=? WHERE email=?",
                        (body.daily_limit, body.email.strip().lower()))
        if cur.rowcount == 0:
            raise HTTPException(404, "No such user")
    return {"email": body.email, "daily_limit": body.daily_limit}


@app.post("/admin/deactivate", dependencies=[Depends(admin_only)])
def deactivate(body: EmailIn):
    with db() as c:
        cur = c.execute("UPDATE users SET active=0 WHERE email=?", (body.email.strip().lower(),))
        if cur.rowcount == 0:
            raise HTTPException(404, "No such user")
    return {"email": body.email, "active": False}