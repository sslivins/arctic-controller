"""Self-test for tests/api/tls_isolation_load.py (#466), with no device.

The isolation test drives shared hardware, so its engine must end on time and
leave nothing behind even when a worker hangs or crashes. These tests run it
against local fake servers and check exactly that: every socket closed, every
thread joined, the budget kept and the connection rate capped.
"""

from __future__ import annotations

import os
import socket
import threading

import pytest

from tls_isolation_load import (
    BURST,
    EXACT_ALERT,
    RATE_PER_S,
    Budget,
    LoadRun,
    Outcome,
    Stopped,
    alert_probe,
    client_hello_null_cipher,
    health_churn,
    read_http_response,
)

pytestmark = pytest.mark.hostside

SLACK_S = 1.5


class FakeServer:
    """A local TCP server; handler(conn) runs per connection on its own thread."""

    def __init__(self, handler):
        self.handler = handler
        self.lsock = socket.create_server(("127.0.0.1", 0))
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


def blackhole(conn, stop):
    """Accept, never answer: forces every client op to time out."""
    stop.wait(30)


def alert_server(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    conn.sendall(EXACT_ALERT)
    conn.close()


def wrong_bytes_server(conn, stop):
    conn.settimeout(2)
    conn.recv(512)
    conn.sendall(b"HTTP/1.1 200 OK\r\n")
    conn.close()


def health_server(conn, stop):
    conn.settimeout(2)
    conn.recv(1024)
    body = b'{"status":"ok","uptime_ms":1234}'
    conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n%s" % (len(body), body))
    conn.close()


def assert_clean(run: LoadRun):
    assert run.alive_after_join == [], run.alive_after_join
    assert run.sockets.live_count() == 0
    open_socks = [s for s in run.sockets.every if s.fileno() != -1]
    assert open_socks == [], f"{len(open_socks)} sockets left open"


def test_timeout_path_closes_everything_within_budget():
    """Every op blocks on a server that never answers; the run still ends
    inside its budget with all sockets closed and threads joined."""
    with FakeServer(blackhole) as srv:
        budget = Budget(4.0)
        run = LoadRun(budget)
        for i in range(3):
            run.add_worker(f"bh{i}", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=2.0)
        assert budget.elapsed() <= 4.0 + SLACK_S
        assert_clean(run)
        assert run.worker_errors == []
        assert run.sockets.opened >= 3


def test_budget_expiry_ends_blocked_ops():
    """A load window longer than the budget is cut at the budget."""
    with FakeServer(blackhole) as srv:
        budget = Budget(1.5)
        run = LoadRun(budget)
        run.add_worker("bh", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=30.0)
        assert budget.elapsed() <= 1.5 + SLACK_S
        assert_clean(run)


def test_worker_error_stops_the_run_and_cleans_up():
    """A worker that raises after opening a socket stops every worker, and the
    socket it leaked is still closed by the register."""
    with FakeServer(blackhole) as srv, FakeServer(alert_server) as alert:
        budget = Budget(10.0)
        run = LoadRun(budget)

        def crashing(r: LoadRun):
            r.connect(srv.addr)          # registered, never released
            raise RuntimeError("worker bug")

        run.add_worker("crash", "crash", crashing)
        run.add_worker("a0", "alert", alert_probe(alert.addr, os.urandom))
        run.add_worker("bh", "bh", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=8.0)
        assert any("worker bug" in e for e in run.worker_errors), run.worker_errors
        assert budget.elapsed() < 5.0, "the error should stop the run early"
        assert_clean(run)


def test_late_registration_is_closed_at_once():
    run = LoadRun(Budget(5.0))
    run.sockets.close_all()
    late = socket.socket()
    with pytest.raises(Stopped):
        run.sockets.add(late)
    assert late.fileno() == -1
    run2 = LoadRun(Budget(5.0))
    raw = socket.socket()
    run2.sockets.add(raw)
    run2.sockets.close_all()
    new = socket.socket()
    with pytest.raises(Stopped):
        run2.sockets.swap(raw, new)
    assert new.fileno() == -1 and raw.fileno() == -1


def test_rate_ceiling_holds():
    """Three workers against a fast server are held to the bucket: no rolling
    1 s window has more than BURST + RATE starts."""
    with FakeServer(alert_server) as srv:
        run = LoadRun(Budget(5.0))
        for i in range(3):
            run.add_worker(f"a{i}", "alert", alert_probe(srv.addr, os.urandom))
        run.execute(load_s=2.5)
        assert_clean(run)
        assert run.bucket.max_starts_in_window(1.0) <= BURST + RATE_PER_S
        tally = run.tallies["alert"]
        assert tally.ok > 0 and tally.violations == []
        # Paced, not starved: about RATE per second.
        assert len(run.bucket.starts) >= RATE_PER_S


def test_alert_probe_flags_foreign_bytes():
    with FakeServer(wrong_bytes_server) as srv:
        run = LoadRun(Budget(5.0))
        outcome, detail = alert_probe(srv.addr, os.urandom)(run)
        assert outcome == Outcome.VIOLATION and "HTTP/1.1" in detail
        run.sockets.close_all()
        assert_clean(run)


def test_health_churn_ok_and_classifies_garbage():
    with FakeServer(health_server) as srv:
        run = LoadRun(Budget(5.0))
        assert health_churn(srv.addr, "x")(run) == (Outcome.OK, "")
    with FakeServer(alert_server) as srv:
        run = LoadRun(Budget(5.0))
        outcome, _ = health_churn(srv.addr, "x")(run)
        assert outcome == Outcome.VIOLATION   # TLS alert bytes where HTTP belongs


def test_client_hello_shape():
    hello = client_hello_null_cipher(b"\x00" * 32)
    assert hello[:3] == b"\x16\x03\x01"
    assert int.from_bytes(hello[3:5], "big") == len(hello) - 5
    assert hello[5] == 1                         # ClientHello
    assert b"\x00\x02\x00\x00" in hello          # only TLS_NULL_WITH_NULL_NULL


class _Feed:
    """Stands in for LoadRun.recv in read_http_response."""

    def __init__(self, data: bytes):
        self.data = data

    def recv(self, _sock, n):
        chunk, self.data = self.data[:n], self.data[n:]
        return chunk


@pytest.mark.parametrize("data,why", [
    (b"\x15\x03\x03\x00\x02\x02\x28", "closed mid-headers"),
    (b"\x15\x03\x03\x00\x02\x02\x28\r\n\r\n", "not an HTTP status line"),
    (b"HTTP/1.1 200 OK\r\n\r\n", "no Content-Length"),
    (b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nab", "closed after"),
    (b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nabXYZ", "past Content-Length"),
])
def test_read_http_response_rejects(data, why):
    with pytest.raises(ValueError, match=why):
        read_http_response(_Feed(data), None)


def test_read_http_response_accepts():
    status, headers, body = read_http_response(
        _Feed(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"), None)
    assert (status, headers["content-length"], body) == (200, "2", b"ok")
