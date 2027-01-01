"""Bounded socket load for tests/api/test_tls_socket_isolation.py (#466).

Kept apart from the test so tests/api/test_tls_isolation_load_selftest.py can
drive the same engine against local fake servers, with no device.

What the engine guarantees, because it runs against shared hardware:
  - One wall-clock budget (Budget) covers everything from name resolution to
    the recovery check. Every socket operation first sets its timeout to
    min(3 s, time left), on the TLS-wrapped socket as well as the raw one, and
    raises BudgetExpired once the budget is spent.
  - One token bucket (TokenBucket) paces connection starts across all workers:
    RATE per second with a burst of BURST, so no rolling 1 s window can hold
    more than BURST + RATE starts. Its start times are kept so the test can
    assert that.
  - Every socket a worker opens is held in a register (SocketRegister). Once
    stop is set nothing new is registered: a late socket is closed at once.
    Stopping shuts down and closes everything still registered, which wakes
    any worker blocked in I/O.
  - A worker that raises anything unexpected records it and sets stop, so a
    bug in a worker ends the run instead of leaving threads behind. After the
    run every thread has been joined (or the run reports it as alive).
"""

from __future__ import annotations

import json
import socket
import ssl
import struct
import threading
import time
from dataclasses import dataclass, field

OP_TIMEOUT_S = 3.0
DRAIN_RESERVE_S = 1.0
RATE_PER_S = 40.0
BURST = 4
MAX_HEADER_BYTES = 4096
MAX_BODY_BYTES = 4096
MAX_ALERT_READ = 256

# The only bytes a TLS server may send to a ClientHello offering only the null
# cipher: a fatal handshake_failure alert (TLS 1.2 record, 2-byte body).
EXACT_ALERT = bytes.fromhex("15030300020228")

# Record-layer failures mean the client was handed bytes that aren't this
# connection's TLS stream (#466: another connection's plaintext).
TLS_RECORD_ERRORS = (
    "WRONG_VERSION_NUMBER",
    "BAD_RECORD_MAC",
    "DECRYPTION_FAILED",
    "RECORD_LAYER_FAILURE",
    "UNEXPECTED_RECORD",
    "RECORD_LENGTH_MISMATCH",
    "PACKET_LENGTH_TOO_LONG",
    "WRONG_VERSION",
    "HTTP_REQUEST",
)


class BudgetExpired(Exception):
    """The run's wall-clock budget is spent."""


class Stopped(Exception):
    """The run is stopping; the operation was abandoned."""


class Budget:
    def __init__(self, total_s: float, clock=time.monotonic):
        self._clock = clock
        self.start = clock()
        self.deadline = self.start + total_s

    def remaining(self) -> float:
        return self.deadline - self._clock()

    def elapsed(self) -> float:
        return self._clock() - self.start

    def op_timeout(self, cap: float = OP_TIMEOUT_S) -> float:
        left = self.remaining()
        if left <= 0:
            raise BudgetExpired("test budget spent")
        return min(cap, left)


class TokenBucket:
    """Connection starts, RATE per second with a burst of BURST, shared by all
    workers. acquire() waits on the stop event, so stopping wakes it."""

    def __init__(self, rate: float, burst: int, clock=time.monotonic):
        self.rate = rate
        self.burst = burst
        self._clock = clock
        self._tokens = float(burst)
        self._last = clock()
        self._lock = threading.Lock()
        self.starts: list[float] = []

    def acquire(self, stop: threading.Event, budget: Budget) -> bool:
        while not stop.is_set():
            with self._lock:
                now = self._clock()
                self._tokens = min(self.burst, self._tokens + (now - self._last) * self.rate)
                self._last = now
                if self._tokens >= 1.0:
                    self._tokens -= 1.0
                    self.starts.append(now)
                    return True
                wait = (1.0 - self._tokens) / self.rate
            left = budget.remaining()
            if left <= 0:
                return False
            stop.wait(min(wait, left))
        return False

    def max_starts_in_window(self, window_s: float = 1.0) -> int:
        starts = sorted(self.starts)
        best = lo = 0
        for hi, t in enumerate(starts):
            while t - starts[lo] >= window_s:
                lo += 1
            best = max(best, hi - lo + 1)
        return best


class SocketRegister:
    """Live sockets of all workers. After close_all() nothing new is kept."""

    def __init__(self):
        self._lock = threading.Lock()
        self._live: set = set()
        self._closed_all = False
        self.opened = 0
        self.every: list = []   # every socket ever registered, for the self-test

    def add(self, sock) -> None:
        with self._lock:
            self.opened += 1
            self.every.append(sock)
            if not self._closed_all:
                self._live.add(sock)
                return
        _hard_close(sock)
        raise Stopped("registered after stop")

    def swap(self, old, new) -> None:
        """A raw socket became a TLS socket (the TLS socket owns the fd now)."""
        with self._lock:
            self._live.discard(old)
            self.every.append(new)
            if not self._closed_all:
                self._live.add(new)
                return
        _hard_close(new)
        raise Stopped("registered after stop")

    def discard(self, sock) -> None:
        with self._lock:
            self._live.discard(sock)
        _hard_close(sock)

    def close_all(self) -> int:
        with self._lock:
            self._closed_all = True
            live = list(self._live)
            self._live.clear()
        for s in live:
            _hard_close(s)
        return len(live)

    def live_count(self) -> int:
        with self._lock:
            return len(self._live)


def _hard_close(sock) -> None:
    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass
    try:
        sock.close()
    except OSError:
        pass


@dataclass
class Tally:
    attempts: int = 0
    ok: int = 0
    transport: int = 0
    violations: list = field(default_factory=list)
    transport_kinds: dict = field(default_factory=dict)

    def add_transport(self, kind: str) -> None:
        self.transport += 1
        self.transport_kinds[kind] = self.transport_kinds.get(kind, 0) + 1

    def summary(self) -> dict:
        return {
            "attempts": self.attempts,
            "ok": self.ok,
            "transport": self.transport,
            "transport_kinds": dict(self.transport_kinds),
            "violations": len(self.violations),
            "violation_samples": self.violations[:5],
        }


class Outcome:
    OK = "ok"
    TRANSPORT = "transport"
    VIOLATION = "violation"


class LoadRun:
    """One bounded run: workers loop on the shared bucket until stop."""

    def __init__(self, budget: Budget, rate: float = RATE_PER_S, burst: int = BURST):
        self.budget = budget
        self.stop = threading.Event()
        self.sockets = SocketRegister()
        self.bucket = TokenBucket(rate, burst)
        self.tallies: dict[str, Tally] = {}
        self.worker_errors: list[str] = []
        self.cancelled = 0
        self.alive_after_join: list[str] = []
        self._lock = threading.Lock()
        self._threads: list[threading.Thread] = []

    # -- socket helpers used by workers and the recovery check -------------

    def connect(self, addr: tuple, tls: ssl.SSLContext | None = None):
        """A connected socket (TLS-wrapped if tls), registered and bounded."""
        family = socket.AF_INET6 if ":" in addr[0] else socket.AF_INET
        raw = socket.socket(family, socket.SOCK_STREAM)
        self.sockets.add(raw)
        sock = raw
        try:
            raw.settimeout(self.budget.op_timeout())
            raw.connect(addr)
            if tls is None:
                return raw
            sock = tls.wrap_socket(raw, server_hostname=None, do_handshake_on_connect=False)
            self.sockets.swap(raw, sock)
            sock.settimeout(self.budget.op_timeout())
            sock.do_handshake()
            return sock
        except BaseException:
            self.sockets.discard(sock)
            raise

    def release(self, sock) -> None:
        self.sockets.discard(sock)

    def send(self, sock, data: bytes) -> None:
        sock.settimeout(self.budget.op_timeout())
        sock.sendall(data)

    def recv(self, sock, n: int) -> bytes:
        sock.settimeout(self.budget.op_timeout())
        return sock.recv(n)

    # -- workers -------------------------------------------------------------

    def add_worker(self, name: str, tally_name: str, op) -> None:
        """op(run) -> (Outcome, detail). Network errors are op's to classify;
        anything it raises is a worker error and stops the run."""
        tally = self.tallies.setdefault(tally_name, Tally())

        def loop():
            try:
                while not self.stop.is_set():
                    if not self.bucket.acquire(self.stop, self.budget):
                        break
                    try:
                        outcome, detail = op(self)
                    except (Stopped, BudgetExpired):
                        break
                    except Exception:
                        if self.stop.is_set():
                            # A socket closed under it by the shutdown.
                            with self._lock:
                                self.cancelled += 1
                            break
                        raise
                    with self._lock:
                        if self.stop.is_set():
                            self.cancelled += 1
                            break
                        tally.attempts += 1
                        if outcome == Outcome.OK:
                            tally.ok += 1
                        elif outcome == Outcome.TRANSPORT:
                            tally.add_transport(detail)
                        else:
                            tally.violations.append(detail)
            except BaseException as exc:  # noqa: BLE001 - any failure must stop the run
                with self._lock:
                    self.worker_errors.append(f"{name}: {exc!r}")
                self.stop.set()

        t = threading.Thread(target=loop, name=f"tls-iso-{name}", daemon=True)
        self._threads.append(t)

    def execute(self, load_s: float, drain_s: float = DRAIN_RESERVE_S) -> None:
        """Run the workers for load_s (or until a worker fails), then stop,
        close every socket and join every thread within the budget. The load
        window ends drain_s before the budget does, so the join always has
        time left: closing the sockets wakes any worker blocked in I/O."""
        try:
            for t in self._threads:
                t.start()
            self.stop.wait(max(0.0, min(load_s, self.budget.remaining() - drain_s)))
        finally:
            self.stop.set()
            self.sockets.close_all()
            for t in self._threads:
                if t.ident is None:
                    continue
                t.join(max(0.0, self.budget.remaining()))
            self.alive_after_join = [t.name for t in self._threads if t.is_alive()]


# ---- operations -------------------------------------------------------------

def client_hello_null_cipher(rand: bytes) -> bytes:
    """A TLS 1.2 ClientHello offering only TLS_NULL_WITH_NULL_NULL, which no
    server may accept: the handshake fails in open_fn, the path #466 is about."""
    body = b"\x03\x03" + rand + b"\x00" + b"\x00\x02\x00\x00" + b"\x01\x00"
    hs = b"\x01" + struct.pack(">I", len(body))[1:] + body
    return b"\x16\x03\x01" + struct.pack(">H", len(hs)) + hs


def _transport_kind(exc: BaseException) -> str:
    if isinstance(exc, socket.timeout):
        return "timeout"
    return type(exc).__name__


def alert_probe(addr: tuple, rand_source):
    """Send the null-cipher ClientHello, read to EOF. Exactly EXACT_ALERT then
    EOF is right; nothing at all is a transport failure; any other byte is a
    violation (another connection's data)."""

    def op(run: LoadRun):
        got = b""
        sock = None
        try:
            sock = run.connect(addr)
            run.send(sock, client_hello_null_cipher(rand_source(32)))
            while len(got) < MAX_ALERT_READ:
                chunk = run.recv(sock, MAX_ALERT_READ - len(got))
                if not chunk:
                    break
                got += chunk
        except (Stopped, BudgetExpired):
            raise
        except OSError as exc:
            if got == EXACT_ALERT:
                return Outcome.OK, ""   # the alert, then a reset instead of a FIN
            if got and not EXACT_ALERT.startswith(got):
                return Outcome.VIOLATION, f"{addr[1]}: {got[:48]!r} then {_transport_kind(exc)}"
            return Outcome.TRANSPORT, _transport_kind(exc)
        finally:
            if sock is not None:
                run.release(sock)
        if got == EXACT_ALERT:
            return Outcome.OK, ""
        if not got:
            return Outcome.TRANSPORT, "eof"
        return Outcome.VIOLATION, f"{addr[1]}: {got[:48]!r}"

    return op


def read_http_response(run: LoadRun, sock) -> tuple[int, dict, bytes]:
    """A bounded HTTP/1.1 response read: headers up to 4 KB, then exactly
    Content-Length body bytes (at most 4 KB). Raises ValueError on anything
    that isn't a well-formed response of that shape."""
    buf = b""
    while b"\r\n\r\n" not in buf:
        if len(buf) > MAX_HEADER_BYTES:
            raise ValueError(f"headers over {MAX_HEADER_BYTES} bytes: {buf[:48]!r}")
        chunk = run.recv(sock, 1024)
        if not chunk:
            if not buf:
                raise ConnectionAbortedError("closed before any response byte")
            raise ValueError(f"closed mid-headers: {buf[:48]!r}")
        buf += chunk
    head, _, body = buf.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    parts = lines[0].split(b" ", 2)
    if len(parts) < 2 or not parts[0].startswith(b"HTTP/1.") or not parts[1].isdigit():
        raise ValueError(f"not an HTTP status line: {lines[0][:48]!r}")
    headers = {}
    for line in lines[1:]:
        k, sep, v = line.partition(b":")
        if not sep:
            raise ValueError(f"bad header line: {line[:48]!r}")
        headers[k.strip().lower().decode("latin-1")] = v.strip().decode("latin-1")
    if "content-length" not in headers or not headers["content-length"].isdigit():
        raise ValueError(f"no Content-Length: {head[:64]!r}")
    length = int(headers["content-length"])
    if length > MAX_BODY_BYTES:
        raise ValueError(f"Content-Length {length} over {MAX_BODY_BYTES}")
    while len(body) < length:
        chunk = run.recv(sock, length - len(body))
        if not chunk:
            raise ValueError(f"closed after {len(body)}/{length} body bytes")
        body += chunk
    if len(body) != length:
        raise ValueError(f"{len(body) - length} bytes past Content-Length: {body[length:length + 32]!r}")
    return int(parts[1]), headers, body


def http_get(run: LoadRun, addr: tuple, host: str, path: str, tls: ssl.SSLContext | None = None,
             api_key: str | None = None) -> tuple[int, dict, bytes]:
    sock = run.connect(addr, tls)
    try:
        req = f"GET {path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n"
        if api_key:
            req += f"X-API-Key: {api_key}\r\n"
        run.send(sock, (req + "\r\n").encode())
        return read_http_response(run, sock)
    finally:
        run.release(sock)


def check_health(status: int, body: bytes) -> str | None:
    """None if this is /api/health's answer, else what's wrong with it."""
    if status != 200:
        return f"status {status}: {body[:48]!r}"
    try:
        data = json.loads(body)
    except ValueError:
        return f"not JSON: {body[:48]!r}"
    if not isinstance(data, dict) or data.get("status") != "ok" or \
            not isinstance(data.get("uptime_ms"), int):
        return f"not a health answer: {body[:48]!r}"
    return None


def health_churn(addr: tuple, host: str, tls: ssl.SSLContext | None = None):
    """GET /api/health on a fresh connection. A reset, timeout or close with
    no response byte is transport; a handshake that fails at the record layer,
    or any response that isn't this connection's health answer, is a violation."""

    def op(run: LoadRun):
        try:
            status, _, body = http_get(run, addr, host, "/api/health", tls)
        except (Stopped, BudgetExpired):
            raise
        except ValueError as exc:
            return Outcome.VIOLATION, f"{addr[1]}: {exc}"
        except ssl.SSLError as exc:
            text = f"{exc.reason or ''} {exc}"
            if any(code in text for code in TLS_RECORD_ERRORS):
                return Outcome.VIOLATION, f"{addr[1]}: TLS {exc.reason or exc}"
            return Outcome.TRANSPORT, f"ssl:{exc.reason or type(exc).__name__}"
        except OSError as exc:
            return Outcome.TRANSPORT, _transport_kind(exc)
        problem = check_health(status, body)
        if problem:
            return Outcome.VIOLATION, f"{addr[1]}: {problem}"
        return Outcome.OK, ""

    return op


def insecure_tls() -> ssl.SSLContext:
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    return ctx
