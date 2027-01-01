"""Bounded socket load for tests/api/test_tls_socket_isolation.py (#466).

Kept apart from the test so tests/api/test_tls_isolation_load_selftest.py can
drive the same engine against local fake servers, with no device.

What the engine guarantees, because it runs against shared hardware:
  - Fixed phases (PhasePlan, PhasedRun): preflight (name resolution included),
    load, recovery (which includes draining the load) and a final cleanup
    reserve. Each phase's deadline is the earlier of its own length from when
    it starts and its slot in the schedule counted from the very start, so
    the whole run ends within the plan's total whatever any phase does. Every
    socket operation sets its timeout to min(op cap, time left in its phase),
    on the TLS-wrapped socket as well as the raw one, and raises
    BudgetExpired once the phase is spent. Name resolution runs on a helper
    thread and is abandoned when the preflight runs out.
  - One ConnectGate paces every connection the test makes, in every phase:
    RATE per second with a burst of BURST, and never more than BURST + RATE
    in any rolling 1 s window. It issues the non-blocking connect() (the SYN)
    itself, under its lock, and logs that moment, so what it logs and limits
    are the real connection starts.
  - Every socket is registered (SocketRegister) before it connects. Stopping
    and closing the register are one step under one lock: once stop is set
    nothing can be registered, and a socket that arrives late is closed at
    once. Stopping shuts down and closes every registered socket, which wakes
    any worker blocked on it.
  - A worker that raises anything unexpected records it and stops the run, so
    a bug in a worker ends the run instead of leaving threads behind. Every
    thread is joined (or reported alive) before the load phase returns.
  - Reports never contain a peer's bytes, in any encoding: only a category
    (http, tls-record, text, binary) and the length. This bug hands one
    connection another connection's data.
"""

from __future__ import annotations

import errno
import ipaddress
import json
import os
import select
import socket
import ssl
import struct
import threading
import time
from collections import deque
from dataclasses import dataclass, field

OP_TIMEOUT_S = 3.0
JOIN_GRACE_S = 0.5
CLOSE_MARGIN_S = 0.1
TRAILING_CHECK_S = 0.02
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

_CONNECT_PENDING = {0, errno.EINPROGRESS, errno.EWOULDBLOCK, errno.EALREADY, 10035}


class BudgetExpired(Exception):
    """The phase's wall-clock budget is spent."""


class Stopped(Exception):
    """The run is stopping; the operation was abandoned."""


class BrokenResponse(ValueError):
    """The peer sent part of a response and then failed, or sent more than one
    response's worth: a failure, never a transport error."""


def describe(data: bytes) -> str:
    """How reports show a peer's bytes: a category and the length, never any
    content (this bug hands one connection another connection's data)."""
    if not data:
        category = "empty"
    elif data.startswith(b"HTTP/"):
        category = "http"
    elif len(data) >= 3 and 20 <= data[0] <= 23 and data[1] == 3:
        category = "tls-record"
    elif all(32 <= b < 127 or b in (9, 10, 13) for b in data):
        category = "text"
    else:
        category = "binary"
    return f"{category}, {len(data)} B"


class Budget:
    def __init__(self, total_s: float | None = None, clock=time.monotonic,
                 deadline: float | None = None, op_s: float = OP_TIMEOUT_S):
        self._clock = clock
        self.start = clock()
        self.deadline = deadline if deadline is not None else self.start + total_s
        self.op_s = op_s

    def now(self) -> float:
        return self._clock()

    def remaining(self) -> float:
        return self.deadline - self._clock()

    def elapsed(self) -> float:
        return self._clock() - self.start

    def op_timeout(self, cap: float | None = None) -> float:
        left = self.remaining()
        if left <= 0:
            raise BudgetExpired("phase budget spent")
        return min(self.op_s if cap is None else cap, left)


class ConnectGate:
    """Paces and logs every connection start, shared by all runs of a test."""

    def __init__(self, rate: float = RATE_PER_S, burst: int = BURST,
                 window_cap: int | None = None, clock=time.monotonic):
        self.rate = rate
        self.burst = burst
        self.window_cap = window_cap if window_cap is not None else int(burst + rate)
        self._clock = clock
        self._tokens = float(burst)
        self._last = clock()
        self._recent: deque = deque()
        self._lock = threading.Lock()
        self._queue: deque = deque()    # waiting tickets, first come first served
        self._ticket = 0
        self.starts: list[float] = []

    def start(self, sock, addr: tuple, stop: threading.Event, budget: Budget) -> int:
        """Wait for a slot, then issue sock's non-blocking connect under the
        lock. Returns connect_ex's result. Slots go out in arrival order, so
        a fast worker can't starve a slow one."""
        with self._lock:
            self._ticket += 1
            ticket = self._ticket
            self._queue.append(ticket)
        try:
            while True:
                if stop.is_set():
                    raise Stopped("stopping")
                with self._lock:
                    now = self._clock()
                    self._tokens = min(self.burst, self._tokens + (now - self._last) * self.rate)
                    self._last = now
                    while self._recent and now - self._recent[0] >= 1.0:
                        self._recent.popleft()
                    head = self._queue[0] == ticket
                    if head and self._tokens >= 1.0 and len(self._recent) < self.window_cap:
                        # Re-checked at the grant, under the lock: a slot that
                        # comes free after stop or past the deadline is not used.
                        if stop.is_set():
                            raise Stopped("stopping")
                        if budget.remaining() <= 0:
                            raise BudgetExpired("phase budget spent at the grant")
                        self._tokens -= 1.0
                        self._recent.append(now)
                        self.starts.append(now)
                        self._queue.popleft()
                        return sock.connect_ex(addr)
                    wait = 0.001
                    if head and self._tokens < 1.0:
                        wait = max(wait, (1.0 - self._tokens) / self.rate)
                    if head and len(self._recent) >= self.window_cap:
                        wait = max(wait, self._recent[0] + 1.0 - now)
                left = budget.remaining()
                if left <= 0:
                    raise BudgetExpired("phase budget spent waiting to connect")
                stop.wait(min(wait, left))
        finally:
            with self._lock:
                try:
                    self._queue.remove(ticket)
                except ValueError:
                    pass    # already granted

    def max_starts_in_window(self, window_s: float = 1.0) -> int:
        with self._lock:
            starts = sorted(self.starts)
        best = lo = 0
        for hi, t in enumerate(starts):
            while t - starts[lo] >= window_s:
                lo += 1
            best = max(best, hi - lo + 1)
        return best


class SocketRegister:
    """Live sockets of one run. halt() sets the run's stop event and closes
    everything in the same step, so nothing can be registered after stop."""

    def __init__(self, stop: threading.Event):
        self._stop = stop
        self._lock = threading.Lock()
        self._live: set = set()
        self.opened = 0
        self.every: list = []   # every socket ever registered, for the self-test

    def add(self, sock) -> None:
        with self._lock:
            self.opened += 1
            self.every.append(sock)
            if not self._stop.is_set():
                self._live.add(sock)
                return
        _hard_close(sock)
        raise Stopped("registered after stop")

    def swap(self, old, new) -> None:
        """A raw socket became a TLS socket (the TLS socket owns the fd now)."""
        with self._lock:
            self._live.discard(old)
            self.every.append(new)
            if not self._stop.is_set():
                self._live.add(new)
                return
        _hard_close(new)
        raise Stopped("registered after stop")

    def discard(self, sock) -> None:
        with self._lock:
            self._live.discard(sock)
        _hard_close(sock)

    def halt(self) -> int:
        with self._lock:
            self._stop.set()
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
    """One bounded run: workers loop until stop; every connect goes through
    the gate."""

    def __init__(self, budget: Budget, gate: ConnectGate | None = None):
        self.budget = budget
        self.stop = threading.Event()
        self.sockets = SocketRegister(self.stop)
        self.gate = gate if gate is not None else ConnectGate()
        self.tallies: dict[str, Tally] = {}
        self.worker_errors: list[str] = []
        self.cancelled = 0
        self.alive_after_join: list[str] = []
        self.stopped_at: float | None = None
        self._lock = threading.Lock()
        self._threads: list[threading.Thread] = []

    def halt(self) -> int:
        """Stop and close every socket, as one step."""
        return self.sockets.halt()

    # -- socket helpers used by workers and the recovery check -------------

    def connect(self, addr: tuple, tls: ssl.SSLContext | None = None):
        """A connected socket (TLS-wrapped if tls), registered and bounded."""
        family = socket.AF_INET6 if ":" in addr[0] else socket.AF_INET
        raw = socket.socket(family, socket.SOCK_STREAM)
        self.sockets.add(raw)
        sock = raw
        try:
            raw.setblocking(False)
            err = self.gate.start(raw, addr, self.stop, self.budget)
            if err not in _CONNECT_PENDING:
                raise OSError(err, os.strerror(err))
            if err != 0:
                _, writable, failed = select.select([], [raw], [raw], self.budget.op_timeout())
                if not writable and not failed:
                    raise socket.timeout("connect timed out")
                err = raw.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
                if err:
                    raise OSError(err, os.strerror(err))
            raw.settimeout(self.budget.op_timeout())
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

    def recv(self, sock, n: int, cap: float | None = None) -> bytes:
        sock.settimeout(self.budget.op_timeout(cap))
        return sock.recv(n)

    # -- workers -------------------------------------------------------------

    def add_worker(self, name: str, tally_name: str, op) -> None:
        """op(run) -> (Outcome, detail). Network errors are op's to classify;
        anything it raises is a worker error and stops the run."""
        tally = self.tallies.setdefault(tally_name, Tally())

        def loop():
            try:
                while not self.stop.is_set():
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
                    self.worker_errors.append(f"{name}: {type(exc).__name__}: {exc}")
                self.halt()

        t = threading.Thread(target=loop, name=f"tls-iso-{name}", daemon=True)
        self._threads.append(t)

    def execute(self, load_s: float, drain_s: float) -> None:
        """Run the workers for load_s (or until a worker fails), then stop,
        close every socket and join every thread. The load window ends drain_s
        before the budget does: operations are bounded by the budget, so they
        have all returned by the deadline, and the join waits at most
        JOIN_GRACE_S past it."""
        try:
            for t in self._threads:
                t.start()
            self.stop.wait(max(0.0, min(load_s, self.budget.remaining() - drain_s)))
        finally:
            self.stopped_at = self.budget.now()
            self.halt()
            join_until = self.budget.deadline + JOIN_GRACE_S
            for t in self._threads:
                if t.ident is None:
                    continue
                t.join(max(0.0, join_until - self.budget.now()))
            self.alive_after_join = [t.name for t in self._threads if t.is_alive()]


# ---- phases -------------------------------------------------------------------

@dataclass(frozen=True)
class PhasePlan:
    preflight_s: float
    load_s: float
    recovery_s: float    # includes draining the load (drain_s)
    reserve_s: float     # final cleanup: the heap monitor, leftover sockets
    drain_s: float = OP_TIMEOUT_S
    op_s: float = OP_TIMEOUT_S

    @property
    def total_s(self) -> float:
        return self.preflight_s + self.load_s + self.recovery_s + self.reserve_s


class PhasedRun:
    """Hands out one LoadRun per phase, all sharing one ConnectGate, with
    deadlines fixed against the schedule from t0."""

    def __init__(self, plan: PhasePlan, gate: ConnectGate | None = None, clock=time.monotonic):
        if plan.drain_s + JOIN_GRACE_S > plan.recovery_s:
            raise ValueError("the drain must fit inside the recovery phase")
        self.plan = plan
        self._clock = clock
        self.t0 = clock()
        self.gate = gate if gate is not None else ConnectGate(clock=clock)
        self.runs: list[LoadRun] = []

    def elapsed(self) -> float:
        return self._clock() - self.t0

    def _run(self, start: float, length: float, slot_end: float) -> LoadRun:
        deadline = min(start + length, self.t0 + slot_end)
        run = LoadRun(Budget(clock=self._clock, deadline=deadline, op_s=self.plan.op_s), self.gate)
        self.runs.append(run)
        return run

    def preflight(self) -> LoadRun:
        p = self.plan
        return self._run(self._clock(), p.preflight_s, p.preflight_s)

    def load(self) -> LoadRun:
        """Its budget covers the window plus the drain; run it with
        execute(plan.load_s, plan.drain_s)."""
        p = self.plan
        return self._run(self._clock(), p.load_s + p.drain_s, p.preflight_s + p.load_s + p.drain_s)

    def recovery(self, load: LoadRun | None) -> LoadRun:
        """Counted from the moment the load stopped, so the drain is part of it."""
        p = self.plan
        start = load.stopped_at if load is not None and load.stopped_at is not None else self._clock()
        return self._run(start, p.recovery_s, p.preflight_s + p.load_s + p.recovery_s)

    def reserve(self) -> LoadRun:
        """Ends CLOSE_MARGIN_S before the plan's total, so closing the last
        sockets and stopping the clock also fit inside it."""
        p = self.plan
        return self._run(self._clock(), p.reserve_s, p.total_s - CLOSE_MARGIN_S)

    def close(self) -> None:
        for run in self.runs:
            run.halt()


def resolve(host: str, port: int, budget: Budget, getaddrinfo=socket.getaddrinfo) -> str:
    """The host's address, within budget. An IP literal needs no lookup; a
    name is resolved on a helper thread that's abandoned if it runs over."""
    try:
        ipaddress.ip_address(host)
        return host
    except ValueError:
        pass
    box: dict = {}

    def work():
        try:
            box["ip"] = getaddrinfo(host, port, type=socket.SOCK_STREAM)[0][4][0]
        except BaseException as exc:  # noqa: BLE001 - handed to the caller
            box["err"] = exc

    t = threading.Thread(target=work, name="tls-iso-resolve", daemon=True)
    t.start()
    t.join(max(0.0, budget.remaining()))
    if t.is_alive():
        raise BudgetExpired(f"resolving {host} took longer than the preflight phase")
    if "err" in box:
        raise box["err"]
    return box["ip"]


# ---- operations -------------------------------------------------------------

def client_hello_null_cipher(rand: bytes) -> bytes:
    """A TLS 1.2 ClientHello offering only TLS_NULL_WITH_NULL_NULL, which no
    server may accept: the handshake fails in open_fn, the path #466 is about."""
    body = b"\x03\x03" + rand + b"\x00" + b"\x00\x02\x00\x00" + b"\x01\x00"
    hs = b"\x01" + struct.pack(">I", len(body))[1:] + body
    return b"\x16\x03\x01" + struct.pack(">H", len(hs)) + hs


def _transport_kind(exc: BaseException) -> str:
    if isinstance(exc, (socket.timeout, TimeoutError)):
        return "timeout"
    return type(exc).__name__


def alert_probe(addr: tuple, rand_source):
    """Send the null-cipher ClientHello, read to EOF. Exactly EXACT_ALERT then
    EOF is right. An error before any byte is a transport failure; anything
    else (other bytes, or the alert followed by a timeout or a reset instead
    of EOF) is a violation."""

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
            if got:
                return Outcome.VIOLATION, f"{addr[1]}: {_transport_kind(exc)} after {describe(got)}"
            return Outcome.TRANSPORT, _transport_kind(exc)
        finally:
            if sock is not None:
                run.release(sock)
        if got == EXACT_ALERT:
            return Outcome.OK, ""
        if not got:
            return Outcome.TRANSPORT, "eof"
        return Outcome.VIOLATION, f"{addr[1]}: {describe(got)} instead of the alert"

    return op


def read_http_response(run: LoadRun, sock) -> tuple[int, dict, bytes]:
    """A bounded HTTP/1.1 response read: headers up to 4 KB, then exactly
    Content-Length body bytes (at most 4 KB), then nothing more for
    TRAILING_CHECK_S (the server keeps the connection open). An error before
    the first byte is raised as is; anything else that isn't exactly one
    well-formed response raises ValueError (BrokenResponse for an error or
    extra bytes after the response started)."""
    received = 0

    def more(n: int) -> bytes:
        nonlocal received
        try:
            chunk = run.recv(sock, n)
        except (Stopped, BudgetExpired):
            raise
        except OSError as exc:
            if received:
                raise BrokenResponse(
                    f"{_transport_kind(exc)} after {received} response bytes") from None
            raise
        received += len(chunk)
        return chunk

    buf = b""
    while b"\r\n\r\n" not in buf:
        if len(buf) > MAX_HEADER_BYTES:
            raise ValueError(f"headers over {MAX_HEADER_BYTES} bytes: {describe(buf)}")
        chunk = more(1024)
        if not chunk:
            if not buf:
                raise ConnectionAbortedError("closed before any response byte")
            raise BrokenResponse(f"closed mid-headers after {describe(buf)}")
        buf += chunk
    head, _, body = buf.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    parts = lines[0].split(b" ", 2)
    if len(parts) < 2 or not parts[0].startswith(b"HTTP/1.") or len(parts[1]) != 3 \
            or not parts[1].isdigit():
        raise ValueError(f"not an HTTP status line: {describe(lines[0])}")
    headers = {}
    for line in lines[1:]:
        k, sep, v = line.partition(b":")
        if not sep:
            raise ValueError(f"bad header line: {describe(line)}")
        headers[k.strip().lower().decode("latin-1")] = v.strip().decode("latin-1")
    if "content-length" not in headers or not headers["content-length"].isdigit():
        raise ValueError(f"no Content-Length in {describe(head)}")
    if len(headers["content-length"]) > 5 or int(headers["content-length"]) > MAX_BODY_BYTES:
        raise ValueError(f"Content-Length over {MAX_BODY_BYTES}")
    length = int(headers["content-length"])
    while len(body) < length:
        chunk = more(length - len(body))
        if not chunk:
            raise BrokenResponse(f"closed after {len(body)}/{length} body bytes")
        body += chunk
    if len(body) != length:
        raise BrokenResponse(f"{describe(body[length:])} past Content-Length")
    try:
        extra = run.recv(sock, 64, cap=TRAILING_CHECK_S)
    except (Stopped, BudgetExpired):
        raise
    except (socket.timeout, TimeoutError):
        extra = b""      # nothing more: right
    except OSError as exc:
        raise BrokenResponse(f"{_transport_kind(exc)} after a complete response") from None
    if extra:
        raise BrokenResponse(f"{describe(extra)} after a complete response")
    return int(parts[1]), headers, body


def http_request(run: LoadRun, addr: tuple, host: str, method: str, path: str,
                 tls: ssl.SSLContext | None = None,
                 api_key: str | None = None) -> tuple[int, dict, bytes]:
    sock = run.connect(addr, tls)
    try:
        req = f"{method} {path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n"
        if api_key:
            req += f"X-API-Key: {api_key}\r\n"
        if method != "GET":
            req += "Content-Length: 0\r\n"
        run.send(sock, (req + "\r\n").encode())
        return read_http_response(run, sock)
    finally:
        run.release(sock)


def http_get(run: LoadRun, addr: tuple, host: str, path: str, tls: ssl.SSLContext | None = None,
             api_key: str | None = None) -> tuple[int, dict, bytes]:
    return http_request(run, addr, host, "GET", path, tls, api_key)


def check_health(status: int, body: bytes) -> str | None:
    """None if this is /api/health's answer, else what's wrong with it."""
    if status != 200:
        return f"status {status}: {describe(body)}"
    try:
        data = json.loads(body)
    except ValueError:
        return f"not JSON: {describe(body)}"
    if not isinstance(data, dict) or data.get("status") != "ok" or \
            not isinstance(data.get("uptime_ms"), int):
        return f"not a health answer: {describe(body)}"
    return None


def health_churn(addr: tuple, host: str, tls: ssl.SSLContext | None = None):
    """GET /api/health on a fresh connection. A reset, timeout or close with
    no response byte is transport; a handshake that fails at the record layer,
    or any response that isn't exactly this connection's health answer, is a
    violation."""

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
                return Outcome.VIOLATION, f"{addr[1]}: TLS {exc.reason or type(exc).__name__}"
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
