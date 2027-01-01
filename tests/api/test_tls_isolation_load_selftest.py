"""Self-test for tests/api/tls_isolation_load.py (#466), with no device.

The isolation test drives shared hardware, so its engine must end on time and
leave nothing behind even when the resolver hangs, a worker crashes or the
device stops answering, must pace every connection it makes, and must tell a
failure apart from a network hiccup. These tests run it against local fake
servers and check exactly that.
"""

from __future__ import annotations

import os
import socket
import struct
import threading
import time

import pytest

import test_tls_socket_isolation as iso
from tls_isolation_load import (
    EXACT_ALERT,
    BrokenResponse,
    Budget,
    BudgetExpired,
    ConnectGate,
    LoadRun,
    Outcome,
    PhasePlan,
    PhasedRun,
    Stopped,
    alert_probe,
    client_hello_null_cipher,
    describe,
    health_churn,
    read_http_response,
    resolve,
)

pytestmark = pytest.mark.hostside

SLACK_S = 1.0
HEALTH_BODY = b'{"status":"ok","uptime_ms":1234}'
HEALTH = b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n%s" % (len(HEALTH_BODY), HEALTH_BODY)


class FakeServer:
    """A local TCP server; handler(conn, stop) runs per connection on its own thread."""

    def __init__(self, handler):
        self.handler = handler
        self.lsock = socket.create_server(("127.0.0.1", 0), backlog=128)
        self.lsock.settimeout(0.2)
        self.addr = self.lsock.getsockname()
        self.stop = threading.Event()
        self.conns: list[socket.socket] = []
        self.thread = threading.Thread(target=self._serve, daemon=True)

    def _serve(self):
        while not self.stop.is_set():
            try:
                conn, _ = self.lsock.accept()
            except OSError:
                continue
            self.conns.append(conn)
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _handle(self, conn):
        try:
            self.handler(conn, self.stop)
        except OSError:
            pass

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *exc):
        self.stop.set()
        self.thread.join(2)
        self.lsock.close()
        for c in self.conns:
            try:
                c.close()
            except OSError:
                pass


def _reset(conn):
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    conn.close()


def blackhole(conn, stop):
    """Accept, never answer: forces every client op to time out."""
    stop.wait(30)


def alert_server(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    conn.sendall(EXACT_ALERT)
    conn.close()


def alert_then_hold(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    conn.sendall(EXACT_ALERT)
    stop.wait(30)


def alert_then_reset(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    conn.sendall(EXACT_ALERT)
    stop.wait(0.3)       # let the client read the alert first
    _reset(conn)


def reset_at_once(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    _reset(conn)


def wrong_bytes_server(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    conn.sendall(b"HTTP/1.1 200 OK\r\n")
    conn.close()


def health_server(conn, stop):
    """Answers and keeps the connection open, as esp_http_server does."""
    conn.settimeout(2)
    conn.recv(1024)
    conn.sendall(HEALTH)
    stop.wait(30)


def health_partial_then_reset(conn, stop):
    conn.settimeout(2)
    conn.recv(1024)
    conn.sendall(HEALTH[:20])
    stop.wait(0.3)
    _reset(conn)


def health_with_trailer(conn, stop):
    conn.settimeout(2)
    conn.recv(1024)
    conn.sendall(HEALTH + b"\x08\x00ABCDEFGH")
    stop.wait(30)


def status_server(codes):
    """Answers the n-th request with codes[n] (the last code repeats)."""
    seen = []

    def handler(conn, stop):
        conn.settimeout(2)
        conn.recv(1024)
        code = codes[min(len(seen), len(codes) - 1)]
        seen.append(code)
        body = b"{}"
        conn.sendall(b"HTTP/1.1 %d X\r\nContent-Length: %d\r\n\r\n%s" % (code, len(body), body))
        stop.wait(30)

    handler.seen = seen
    return handler


def assert_clean(*runs: LoadRun):
    for run in runs:
        assert run.alive_after_join == [], run.alive_after_join
        assert run.sockets.live_count() == 0
        open_socks = [s for s in run.sockets.every if s.fileno() != -1]
        assert open_socks == [], f"{len(open_socks)} sockets left open"


# ---- deadlines and cleanup --------------------------------------------------

def test_timeout_path_closes_everything_within_budget():
    """Every op blocks on a server that never answers; the run still ends
    inside its budget with all sockets closed and threads joined."""
    with FakeServer(blackhole) as srv:
        budget = Budget(3.0, op_s=1.0)
        run = LoadRun(budget)
        for i in range(3):
            run.add_worker(f"bh{i}", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=2.0, drain_s=1.0)
        assert budget.elapsed() <= 3.0 + SLACK_S
        assert_clean(run)
        assert run.worker_errors == []
        assert run.sockets.opened >= 3


def test_budget_expiry_ends_blocked_ops():
    """A load window longer than the budget is cut at the budget."""
    with FakeServer(blackhole) as srv:
        budget = Budget(1.5, op_s=1.0)
        run = LoadRun(budget)
        run.add_worker("bh", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=30.0, drain_s=1.0)
        assert budget.elapsed() <= 1.5 + SLACK_S
        assert_clean(run)


def test_worker_error_stops_the_run_and_cleans_up():
    """A worker that raises after opening a socket stops every worker, and the
    socket it leaked is still closed by the register."""
    with FakeServer(blackhole) as srv, FakeServer(alert_server) as alert:
        budget = Budget(10.0, op_s=1.0)
        run = LoadRun(budget)

        def crashing(r: LoadRun):
            r.connect(srv.addr)          # registered, never released
            raise RuntimeError("worker bug")

        run.add_worker("crash", "crash", crashing)
        run.add_worker("a0", "alert", alert_probe(alert.addr, os.urandom))
        run.add_worker("bh", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=8.0, drain_s=1.0)
        assert any("worker bug" in e for e in run.worker_errors), run.worker_errors
        assert budget.elapsed() < 4.0, "the error should stop the run early"
        assert_clean(run)


def test_nothing_registers_after_stop():
    run = LoadRun(Budget(5.0))
    run.halt()
    late = socket.socket()
    with pytest.raises(Stopped):
        run.sockets.add(late)
    assert late.fileno() == -1
    run2 = LoadRun(Budget(5.0))
    raw = socket.socket()
    run2.sockets.add(raw)
    run2.halt()
    new = socket.socket()
    with pytest.raises(Stopped):
        run2.sockets.swap(raw, new)
    assert new.fileno() == -1 and raw.fileno() == -1


def test_stop_and_registration_race():
    """Threads register sockets as fast as they can while the run halts: once
    halt() returns, every socket ever registered is closed, whichever side of
    the cutoff it landed on."""
    run = LoadRun(Budget(5.0))
    go = threading.Event()

    def spam():
        go.wait()
        while True:
            try:
                run.sockets.add(socket.socket())
            except Stopped:
                return

    threads = [threading.Thread(target=spam) for _ in range(4)]
    for t in threads:
        t.start()
    go.set()
    while run.sockets.opened < 200:
        run.stop.wait(0.001)
    run.halt()
    for t in threads:
        t.join(5)
    assert not any(t.is_alive() for t in threads)
    assert run.sockets.live_count() == 0
    assert [s for s in run.sockets.every if s.fileno() != -1] == []


def test_resolver_is_bounded():
    release = threading.Event()

    def slow_getaddrinfo(*args, **kwargs):
        release.wait(10)
        return [(0, 0, 0, "", ("127.0.0.1", 0))]

    budget = Budget(0.5)
    with pytest.raises(BudgetExpired):
        resolve("controller.invalid", 80, budget, slow_getaddrinfo)
    assert budget.elapsed() <= 0.5 + SLACK_S
    release.set()
    assert resolve("192.0.2.1", 80, Budget(0.1), slow_getaddrinfo) == "192.0.2.1"


SMALL = PhasePlan(preflight_s=0.5, load_s=1.0, recovery_s=2.0, reserve_s=0.5,
                  drain_s=0.5, op_s=0.5)


def test_phases_keep_the_total_against_a_dead_device():
    """Preflight with a resolver that hangs, load, recovery and reserve against
    a device that never answers: each phase ends on its deadline and the whole
    run within the plan's total, with nothing left open."""
    with FakeServer(blackhole) as srv:
        phases = PhasedRun(SMALL)
        pre = phases.preflight()
        hang = threading.Event()
        with pytest.raises(BudgetExpired):
            resolve("controller.invalid", 80, pre.budget,
                    lambda *a, **k: hang.wait(10))
        assert phases.elapsed() <= SMALL.preflight_s + 0.3
        run = phases.load()
        for i in range(3):
            run.add_worker(f"bh{i}", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(SMALL.load_s, SMALL.drain_s)
        rec = phases.recovery(run)
        assert rec.budget.deadline - run.stopped_at <= SMALL.recovery_s + 1e-6
        for _ in range(10):      # recovery checks that all time out
            with pytest.raises((OSError, BudgetExpired)):
                sock = rec.connect(srv.addr)
                try:
                    rec.recv(sock, 1)
                finally:
                    rec.release(sock)
            if rec.budget.remaining() <= 0:
                break
        res = phases.reserve()
        with pytest.raises((OSError, BudgetExpired)):
            sock = res.connect(srv.addr)
            try:
                res.recv(sock, 1)
            finally:
                res.release(sock)
        phases.close()
        assert phases.elapsed() <= SMALL.total_s + 0.3
        hang.set()
        assert_clean(*phases.runs)


def test_early_stop_does_not_stretch_recovery():
    """A run that stops early still gives recovery only its own length."""
    phases = PhasedRun(SMALL)
    run = phases.load()

    def crash(r):
        raise RuntimeError("worker bug")

    run.add_worker("crash", "crash", crash)
    run.execute(SMALL.load_s, SMALL.drain_s)
    rec = phases.recovery(run)
    assert rec.budget.deadline - run.stopped_at <= SMALL.recovery_s + 1e-6
    phases.close()
    assert_clean(*phases.runs)


# ---- connection rate ----------------------------------------------------------

class _FakeSock:
    def connect_ex(self, addr):
        return 0


def test_gate_caps_the_rolling_window():
    """Even with a huge bucket, the window cap holds."""
    gate = ConnectGate(rate=1000, burst=100, window_cap=10)
    stop = threading.Event()
    budget = Budget(0.6)
    with pytest.raises(BudgetExpired):
        while True:
            gate.start(_FakeSock(), None, stop, budget)
    assert len(gate.starts) == 10
    assert gate.max_starts_in_window(1.0) == 10


class _NamedSock:
    def __init__(self, name, order):
        self.name, self.order = name, order

    def connect_ex(self, addr):
        self.order.append(self.name)
        return 0


def test_gate_serves_waiters_in_arrival_order():
    """A saturated gate hands out slots first come, first served, so a fast
    worker can't starve a slower one (e.g. the :80 health worker)."""
    gate = ConnectGate(rate=20, burst=1, window_cap=100)
    stop = threading.Event()
    budget = Budget(5.0)
    order: list[str] = []
    gate.start(_NamedSock("first", order), None, stop, budget)   # spends the token
    threads = []
    for name in ("a", "b", "c"):
        t = threading.Thread(target=gate.start,
                             args=(_NamedSock(name, order), None, stop, budget))
        t.start()
        threads.append(t)
        while len(gate._queue) < len(threads) and len(order) == 1:
            stop.wait(0.001)        # until this one has queued
    for t in threads:
        t.join(2.0)
    assert order == ["first", "a", "b", "c"]
    assert not gate._queue


def test_gate_drops_a_stopped_waiter():
    gate = ConnectGate(rate=0.001, burst=1, window_cap=100)
    stop = threading.Event()
    gate.start(_FakeSock(), None, stop, Budget(5.0))
    stop.set()
    with pytest.raises(Stopped):
        gate.start(_FakeSock(), None, stop, Budget(5.0))
    assert not gate._queue


class _MustNotConnect:
    def connect_ex(self, addr):
        raise AssertionError("connect issued after the deadline or stop")


def test_gate_expired_head_with_a_free_slot_does_not_connect():
    """A slot is free and the caller is at the head, but its phase is over:
    no connect, no logged start, the ticket is retired."""
    gate = ConnectGate(rate=40, burst=4, window_cap=44)
    stopped = threading.Event()
    with pytest.raises(BudgetExpired):
        gate.start(_MustNotConnect(), None, stopped, Budget(0.0))
    assert gate.starts == [] and not gate._queue
    assert gate._tokens == 4        # the slot was not spent


class _StopsBetweenChecks(threading.Event):
    """An event that reads clear at the first check and set after that: stop
    arriving between the loop's check and the grant."""

    def __init__(self):
        super().__init__()
        self.calls = 0

    def is_set(self):
        self.calls += 1
        return self.calls > 1


def test_gate_stop_at_the_grant_does_not_connect():
    gate = ConnectGate(rate=40, burst=4, window_cap=44)
    with pytest.raises(Stopped):
        gate.start(_MustNotConnect(), None, _StopsBetweenChecks(), Budget(5.0))
    assert gate.starts == [] and not gate._queue


def test_rate_ceiling_holds_and_counts_every_phase():
    """Three workers against a fast server are held to the gate, and the
    preflight and recovery connections are started through the same gate."""
    with FakeServer(alert_server) as srv:
        phases = PhasedRun(PhasePlan(preflight_s=0.5, load_s=2.5, recovery_s=2.0,
                                     reserve_s=0.5, drain_s=1.0, op_s=1.0))
        pre = phases.preflight()
        for _ in range(3):
            assert alert_probe(srv.addr, os.urandom)(pre) == (Outcome.OK, "")
        assert len(phases.gate.starts) == 3
        run = phases.load()
        for i in range(3):
            run.add_worker(f"a{i}", "alert", alert_probe(srv.addr, os.urandom))
        run.execute(2.5, 1.0)
        after_load = len(phases.gate.starts)
        assert after_load - 3 >= run.tallies["alert"].attempts
        rec = phases.recovery(run)
        for _ in range(3):
            assert alert_probe(srv.addr, os.urandom)(rec) == (Outcome.OK, "")
        assert len(phases.gate.starts) == after_load + 3
        phases.close()
        assert_clean(*phases.runs)
        assert phases.gate.max_starts_in_window(1.0) <= iso.MAX_STARTS_PER_S
        tally = run.tallies["alert"]
        assert tally.ok > 0 and tally.violations == []
        assert len(phases.gate.starts) >= 40     # paced, not starved


# ---- classification -----------------------------------------------------------

def _one(handler, op_factory):
    with FakeServer(handler) as srv:
        run = LoadRun(Budget(5.0, op_s=1.0))
        result = op_factory(srv.addr)(run)
        run.halt()
        assert_clean(run)
        return result


def _probe(addr):
    return alert_probe(addr, os.urandom)


def _health(addr):
    return health_churn(addr, "x")


def test_alert_then_eof_is_ok():
    assert _one(alert_server, _probe) == (Outcome.OK, "")


def test_alert_then_timeout_is_a_violation():
    outcome, detail = _one(alert_then_hold, _probe)
    assert outcome == Outcome.VIOLATION and "timeout" in detail


def test_alert_then_reset_is_a_violation():
    outcome, detail = _one(alert_then_reset, _probe)
    assert outcome == Outcome.VIOLATION and "Reset" in detail


def test_reset_before_any_byte_is_transport():
    assert _one(reset_at_once, _probe) == (Outcome.TRANSPORT, "ConnectionResetError")
    assert _one(reset_at_once, _health) == (Outcome.TRANSPORT, "ConnectionResetError")


def test_foreign_bytes_are_reported_without_the_payload():
    outcome, detail = _one(wrong_bytes_server, _probe)
    assert outcome == Outcome.VIOLATION
    assert detail.endswith("http, 17 B instead of the alert")
    assert "HTTP" not in detail and b"HTTP/"[:4].hex() not in detail


SECRET = b"SECRETxPAYLOADx0123456789abcdefSECRET"


def _leaks(text: str) -> list[str]:
    """Any trace of SECRET in text: raw, hex (either case), base64, or any
    4-byte window of it in hex."""
    import base64
    low = text.lower()
    found = [w for w in ("secret", "payload", "0123456789abcdef") if w in low]
    if SECRET.hex() in low or base64.b64encode(SECRET).decode() in text:
        found.append("encoded")
    found += [f"hex@{i}" for i in range(len(SECRET) - 3) if SECRET[i:i + 4].hex() in low]
    return found


def _sends(payload):
    def handler(conn, stop):
        conn.settimeout(2)
        conn.recv(1024)
        conn.sendall(payload)
        stop.wait(30)
    return handler


@pytest.mark.parametrize("payload,op", [
    (SECRET, _probe),                                                   # instead of the alert
    (EXACT_ALERT[:3] + SECRET, _probe),
    (SECRET + b"\r\n\r\n", _health),                                    # bad status line
    (b"HTTP/1.1 200 OK\r\n" + SECRET + b"\r\n\r\n", _health),           # bad header
    (b"HTTP/1.1 200 OK\r\nX: " + SECRET + b"\r\n\r\n", _health),        # no Content-Length
    (b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n%s" % (len(SECRET), SECRET), _health),
    (b"HTTP/1.1 500 X\r\nContent-Length: %d\r\n\r\n%s" % (len(SECRET), SECRET), _health),
    (HEALTH + SECRET, _health),                                         # trailing bytes
    (b"HTTP/1.1 200 OK\r\nContent-Length: 99" + SECRET[:8].hex().encode() + b"\r\n\r\n",
     _health),                                                          # digits from the peer
])
def test_no_peer_payload_reaches_a_report(payload, op):
    outcome, detail = _one(_sends(payload), op)
    assert outcome == Outcome.VIOLATION
    assert _leaks(detail) == [], detail


def test_no_peer_payload_reaches_the_run_summary():
    """End to end through a worker: the tally a report is built from holds
    no trace of what a wrong peer sent."""
    with FakeServer(_sends(SECRET)) as a, FakeServer(_sends(HEALTH + SECRET)) as h:
        run = LoadRun(Budget(3.0, op_s=0.5))
        run.add_worker("a", "alert", alert_probe(a.addr, os.urandom))
        run.add_worker("h", "health", health_churn(h.addr, "x"))
        run.execute(1.0, 1.0)
        text = str({k: t.summary() for k, t in run.tallies.items()}) + str(run.worker_errors)
        assert run.tallies["alert"].violations and run.tallies["health"].violations
        assert _leaks(text) == [], text
        assert_clean(run)


def test_describe_is_category_and_length_only():
    assert describe(b"") == "empty, 0 B"
    assert describe(b"HTTP/1.1 400 Bad Request") == "http, 24 B"
    assert describe(EXACT_ALERT) == "tls-record, 7 B"
    assert describe(b"\x08\x00\x12\x34ABCDEFGH") == "binary, 12 B"
    assert describe(SECRET) == f"text, {len(SECRET)} B"


def test_health_ok_with_the_connection_left_open():
    assert _one(health_server, _health) == (Outcome.OK, "")


def test_reset_mid_response_is_a_violation():
    outcome, detail = _one(health_partial_then_reset, _health)
    assert outcome == Outcome.VIOLATION and "after 20 response bytes" in detail


def test_trailing_bytes_are_a_violation_without_the_payload():
    outcome, detail = _one(health_with_trailer, _health)
    # Caught in the body read ("past Content-Length") or just after it.
    assert outcome == Outcome.VIOLATION
    assert "past Content-Length" in detail or "after a complete response" in detail
    assert "ABCDEFGH" not in detail


def test_tls_alert_on_http_port_is_a_violation():
    outcome, _ = _one(alert_server, _health)
    assert outcome == Outcome.VIOLATION


def test_client_hello_shape():
    hello = client_hello_null_cipher(b"\x00" * 32)
    assert hello[:3] == b"\x16\x03\x01"
    assert int.from_bytes(hello[3:5], "big") == len(hello) - 5
    assert hello[5] == 1                         # ClientHello
    assert b"\x00\x02\x00\x00" in hello          # only TLS_NULL_WITH_NULL_NULL


class _Feed:
    """Stands in for LoadRun.recv in read_http_response. Items are bytes
    (b"" is EOF) or exceptions; when the script runs out it times out, like a
    server that keeps the connection open."""

    def __init__(self, *items):
        self.items = list(items)

    def recv(self, _sock, n, cap=None):
        if not self.items:
            raise socket.timeout("timed out")
        item = self.items[0]
        if isinstance(item, BaseException):
            self.items.pop(0)
            raise item
        chunk, rest = item[:n], item[n:]
        if rest:
            self.items[0] = rest
        else:
            self.items.pop(0)
        return chunk


@pytest.mark.parametrize("items,error,why", [
    ((b"\x15\x03\x03\x00\x02\x02\x28", b""), BrokenResponse, "closed mid-headers"),
    ((b"\x15\x03\x03\x00\x02\x02\x28\r\n\r\n",), ValueError, "not an HTTP status line"),
    ((b"HTTP/1.1 200 OK\r\n\r\n",), ValueError, "no Content-Length"),
    ((b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nab", b""), BrokenResponse, "closed after"),
    ((b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nabXYZ",), BrokenResponse, "past Content-Length"),
    ((b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nab", ConnectionResetError()),
     BrokenResponse, "ConnectionResetError after"),
    ((b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", b"XYZ"),
     BrokenResponse, "after a complete response"),
    ((b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", ConnectionResetError()),
     BrokenResponse, "after a complete response"),
])
def test_read_http_response_rejects(items, error, why):
    with pytest.raises(error, match=why):
        read_http_response(_Feed(*items), None)


def test_read_http_response_reset_before_any_byte_is_raised_as_is():
    with pytest.raises(ConnectionResetError):
        read_http_response(_Feed(ConnectionResetError()), None)


@pytest.mark.parametrize("tail", [(), (b"",)])
def test_read_http_response_accepts(tail):
    status, headers, body = read_http_response(
        _Feed(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", *tail), None)
    assert (status, headers["content-length"], body) == (200, "2", b"ok")


# ---- heap window ----------------------------------------------------------------

def test_heap_window_failed_start_is_reported_and_cleaned_up():
    """A start that answers 500 is a failure, and it's treated as possibly
    running: the stop still goes out (and a 409 then is fine)."""
    handler = status_server([500, 409])
    with FakeServer(handler) as srv:
        run = LoadRun(Budget(5.0, op_s=1.0))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        assert heap.start(run) == "heap-window start answered 500"
        assert heap.pending
        heap.stop(run)
        assert not heap.pending and heap.problem is None
        run.halt()
        assert handler.seen == [500, 409]


def test_heap_window_missing_endpoint_is_incomplete_and_not_stopped(monkeypatch):
    """Outside CI a 404 (firmware without the endpoint) marks the minimum
    incomplete; there's nothing to stop, so no stop goes out."""
    monkeypatch.setattr(iso, "IN_CI", False)
    handler = status_server([404, 500])
    with FakeServer(handler) as srv:
        run = LoadRun(Budget(5.0, op_s=1.0))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        assert heap.start(run) is None
        assert not heap.pending and heap.result.startswith("incomplete")
        heap.stop(run)
        assert heap.problem is None
        run.halt()
        assert handler.seen == [404]


def test_heap_window_missing_endpoint_fails_in_ci(monkeypatch):
    monkeypatch.setattr(iso, "IN_CI", True)
    handler = status_server([404, 409])
    with FakeServer(handler) as srv:
        run = LoadRun(Budget(5.0, op_s=1.0))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        assert heap.start(run) == "heap-window start answered 404"
        run.halt()


def test_heap_window_start_timeout_stays_pending_until_stopped():
    with FakeServer(blackhole) as srv:
        run = LoadRun(Budget(2.0, op_s=0.5))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        assert "start failed" in heap.start(run)
        assert heap.pending
        heap.stop(run)                   # the device still doesn't answer
        assert heap.pending and "stop failed" in heap.problem
        run.halt()
        assert_clean(run)


def _json_server(bodies):
    """Answers the n-th request with bodies[n] = (status, body)."""
    seen = []

    def handler(conn, stop):
        conn.settimeout(2)
        conn.recv(1024)
        status, body = bodies[min(len(seen), len(bodies) - 1)]
        seen.append(status)
        conn.sendall(b"HTTP/1.1 %d X\r\nContent-Length: %d\r\n\r\n%s" % (status, len(body), body))
        stop.wait(30)

    handler.seen = seen
    return handler


GOOD_STOP = (200, b'{"window":"stopped","internal_min":150000,"internal_free":160000,'
                  b'"internal_largest":100000,"note":"SECRETxPAYLOAD","extra":[1,2]}')


def test_heap_window_stop_reports_only_the_whitelisted_fields():
    with FakeServer(_json_server([GOOD_STOP])) as srv:
        run = LoadRun(Budget(5.0, op_s=1.0))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        heap.state = "started"
        heap.stop(run)
        assert heap.result == {"internal_min": 150000, "internal_free": 160000,
                               "internal_largest": 100000}
        assert heap.problem is None and not heap.pending
        run.halt()


@pytest.mark.parametrize("body", [
    b'{"window":"stopped","internal_min":"150000","internal_free":1,"internal_largest":1}',
    b'{"window":"stopped","internal_min":true,"internal_free":1,"internal_largest":1}',
    b'{"window":"stopped","internal_min":-1,"internal_free":1,"internal_largest":1}',
    b'{"window":"running","internal_min":1,"internal_free":1,"internal_largest":1}',
    b'{"window":"stopped","internal_min":1}',
    b'SECRETxPAYLOAD',
    b'',
])
def test_heap_window_malformed_200_is_not_a_confirmation(body):
    """A 200 whose body doesn't confirm the window ended leaves it pending
    (retried like a rejection), with no payload in the report."""
    with FakeServer(_json_server([(200, body)])) as srv:
        run = LoadRun(Budget(5.0, op_s=1.0))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        heap.state = "started"
        heap.stop(run)
        assert heap.pending and heap.state == "started" and heap.result is None
        assert "unresolved" in heap.problem and "200 without a confirmation" in heap.problem
        assert "SECRET" not in heap.problem
        run.halt()


def test_heap_window_malformed_200_is_retried_until_confirmed():
    handler = _json_server([(200, b'{"window":"running"}'), (200, b"not json"), GOOD_STOP])
    with FakeServer(handler) as srv:
        phases = PhasedRun(PhasePlan(preflight_s=0.5, load_s=0.5, recovery_s=1.5,
                                     reserve_s=1.0, drain_s=0.5, op_s=0.5))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        heap.state = "started"
        heap.stop(phases.recovery(None))
        assert heap.pending
        iso._cleanup(phases, heap)
        assert handler.seen == [200, 200, 200]
        assert not heap.pending and heap.problem is None
        assert heap.result["internal_min"] == 150000
        assert len(heap.failed_attempts) == 2
        assert all("200 without a confirmation" in a for a in heap.failed_attempts)
        assert_clean(*phases.runs)


def test_heap_window_rejected_stop_stays_pending_and_the_reserve_retries():
    """A 423 (the handler never ran) doesn't clear the window; the reserve's
    retry does, once the device confirms."""
    handler = _json_server([(423, b"{}"), (503, b"{}"), GOOD_STOP])
    with FakeServer(handler) as srv:
        phases = PhasedRun(PhasePlan(preflight_s=0.5, load_s=0.5, recovery_s=1.5,
                                     reserve_s=1.0, drain_s=0.5, op_s=0.5))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        heap.state = "started"
        heap.stop(phases.recovery(None))
        assert heap.pending and "unresolved" in heap.problem and "423" in heap.problem
        iso._cleanup(phases, heap)
        assert handler.seen == [423, 503, 200]
        assert not heap.pending and heap.problem is None
        assert heap.failed_attempts == ["stop answered 423", "stop answered 503"]
        assert_clean(*phases.runs)
        assert phases.elapsed() <= phases.plan.total_s


def test_heap_window_unconfirmed_after_the_reserve_is_unresolved():
    handler = _json_server([(423, b"{}")])
    with FakeServer(handler) as srv:
        phases = PhasedRun(PhasePlan(preflight_s=0.5, load_s=0.5, recovery_s=1.5,
                                     reserve_s=1.0, drain_s=0.5, op_s=0.5))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        heap.state = "started"
        heap.stop(phases.recovery(None))
        iso._cleanup(phases, heap)
        assert handler.seen == [423] * (1 + iso.STOP_ATTEMPTS)
        assert heap.pending
        assert heap.problem.startswith("heap-window cleanup unresolved")
        assert heap.problem.count("stop answered 423") == 1 + iso.STOP_ATTEMPTS
        assert_clean(*phases.runs)


def test_cleanup_failure_is_noted_on_the_original_failure(monkeypatch):
    """A failure before recovery keeps its own message, with the unresolved
    cleanup added as a note."""
    monkeypatch.setattr(iso, "IN_CI", False)
    handler = _json_server([(200, b"{}"), (423, b"{}")])

    class Boom(Exception):
        pass

    with FakeServer(handler) as srv:
        phases = PhasedRun(PhasePlan(preflight_s=0.5, load_s=0.5, recovery_s=1.5,
                                     reserve_s=1.0, drain_s=0.5, op_s=0.5))
        heap = iso.HeapWindow(srv.addr[0], "x", srv.addr[1], False)
        with pytest.raises(Boom) as info:
            try:
                assert heap.start(phases.preflight()) is None
                raise Boom("load failed")
            except BaseException as exc:
                iso._cleanup_after_failure(exc, phases, heap)
                raise
        assert str(info.value) == "load failed"
        assert any("cleanup unresolved" in n for n in info.value.__notes__)
        assert_clean(*phases.runs)


def test_reserve_ends_before_the_total():
    phases = PhasedRun(PhasePlan(preflight_s=0.5, load_s=0.5, recovery_s=1.5, reserve_s=1.0,
                                 drain_s=0.5, op_s=0.5))
    reserve = phases.reserve()
    assert reserve.budget.deadline <= phases.t0 + phases.plan.total_s - 0.1 + 1e-9
