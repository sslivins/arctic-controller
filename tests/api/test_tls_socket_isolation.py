"""A failed TLS handshake must not close another connection's socket (#466).

Stock ESP-IDF v6.1 closed the socket of a failed TLS handshake twice: once
when the session was deleted and again in the accept path. lwIP reuses
socket numbers at once, so the second close() hit whatever socket had just
been given that number: another server's connection, or the Wi-Fi
supervisor's ping socket. Clients then read other connections' bytes (the CI
failure was `SSL: WRONG_VERSION_NUMBER` on an HTTPS POST; on the bench a
plain HTTP "400" arrived on the TLS port). components/esp_http_server now
carries the upstream fix.

The test makes handshakes fail on purpose while other connections churn, and
checks that every connection only ever sees its own bytes:
  - alert probe (8443, the Home Assistant server, TLS in every mode): a
    ClientHello offering only the null cipher. The one right answer is the
    7-byte handshake_failure alert, then EOF. Each probe is a failed
    handshake on the server, the path under test.
  - health churn on port 80 (both modes) and on 443 (HTTPS mode): a fresh
    connection per GET /api/health; the answer must be 200 with the health
    JSON and exactly Content-Length bytes. A TLS record-layer error on 443 is
    another connection's data; a response cut off part-way means the server
    closed a socket that wasn't done.
Failures without a wrong byte are split in two. A reset, or a close before
the first response byte, comes from the device's own TCP stack closing the
socket: that's what the stray close() does (stock v6.1 produced several per
run on .134; the fix produced none in thousands of connections), so at most
MAX_SERVER_CLOSES are allowed over the whole run. Timeouts and unreachable
errors are what a Wi-Fi glitch looks like: allowed up to 2% per listener,
since they aren't what this test is about. Each listener needs a minimum of
successes (fewer on 443, where every connection is a full TLS handshake).

Bench safety: one 29 s budget covers name resolution through the recovery
check, every socket operation is bounded by it, connection starts are paced
(40/s, burst 4; asserted), and every socket and thread is cleaned up even if
a worker fails (tests/api/tls_isolation_load.py, self-tested off-device by
test_tls_isolation_load_selftest.py). The internal-heap minimum over the load
comes from /api/test/heap-window, read before and after the load only.
"""

import json
import os
import socket
from urllib.parse import urlsplit

import pytest

from tls_isolation_load import (
    BURST,
    RATE_PER_S,
    Budget,
    BudgetExpired,
    LoadRun,
    alert_probe,
    check_health,
    health_churn,
    http_get,
    read_http_response,
    insecure_tls,
)

TOTAL_BUDGET_S = 29.0
LOAD_S = 16.0
MIN_OK_PER_LISTENER = 50
MIN_OK_TLS_CHURN = 20
MAX_TRANSPORT_SHARE = 0.02
MAX_SERVER_CLOSES = 1
SERVER_CLOSE_KINDS = ("ConnectionResetError", "ConnectionAbortedError",
                      "BrokenPipeError", "eof", "ssl:UNEXPECTED_EOF_WHILE_READING",
                      "ssl:SSLEOFError")
HEAP_FLOOR = 8192
HA_PORT = 8443

ARCTIC_URL = os.environ.get("ARCTIC_URL")
API_KEY = os.environ.get("ARCTIC_API_KEY")


def _base():
    parts = urlsplit(ARCTIC_URL)
    https = parts.scheme == "https"
    return parts.hostname, parts.port or (443 if https else 80), https


def _get(run, ip, host, port, https, path, key=None):
    return http_get(run, (ip, port), host, path, insecure_tls() if https else None, key)


def _post_heap_window(run, ip, host, port, https, action):
    """POST /api/test/heap-window; (status, body)."""
    sock = run.connect((ip, port), insecure_tls() if https else None)
    try:
        req = (f"POST /api/test/heap-window?action={action} HTTP/1.1\r\nHost: {host}\r\n"
               "Connection: close\r\nContent-Length: 0\r\n\r\n")
        run.send(sock, req.encode())
        status, _, body = read_http_response(run, sock)
        return status, body
    finally:
        run.release(sock)


def _recovery(run, ip, host, port, https):
    """The device still serves every listener, with the budget left."""
    problems = []
    checks = [("health :80", lambda: _get(run, ip, host, 80, False, "/api/health"))]
    if https:
        checks.append(("health :443", lambda: _get(run, ip, host, port, True, "/api/health")))
    checks.append(("/api/info", lambda: _get(run, ip, host, port, https, "/api/info", API_KEY)))
    checks.append(("8443 capabilities",
                   lambda: _get(run, ip, host, HA_PORT, True, "/api/v1/capabilities")))
    for name, fn in checks:
        try:
            status, _, body = fn()
        except (OSError, ValueError, BudgetExpired) as exc:
            problems.append(f"{name}: {exc!r}")
            continue
        if name.startswith("health"):
            problem = check_health(status, body)
            if problem:
                problems.append(f"{name}: {problem}")
        elif name == "/api/info" and status != 200:
            problems.append(f"{name}: status {status}")
        elif name == "8443 capabilities" and status not in (200, 401, 403):
            problems.append(f"{name}: status {status}")
    return problems


def test_failed_tls_handshakes_do_not_cross_connections(record_property):
    if not ARCTIC_URL:
        pytest.skip("device not reachable: ARCTIC_URL not set (this test only runs against a named test device)")
    budget = Budget(TOTAL_BUDGET_S)
    host, port, https = _base()
    # Resolve once, inside the budget; every connection uses this address.
    ip = socket.getaddrinfo(host, port, type=socket.SOCK_STREAM)[0][4][0]

    preflight = LoadRun(budget)
    status, _, _ = _get(preflight, ip, host, port, https, "/api/test/screen")
    if not 200 <= status < 300:
        pytest.skip(f"firmware not built with CONFIG_TEST_ENDPOINTS (/api/test/screen answered {status})")
    heap_status, _ = _post_heap_window(preflight, ip, host, port, https, "start")
    heap_window = heap_status == 200   # 404 on firmware without the endpoint

    run = LoadRun(budget, RATE_PER_S, BURST)
    rand = os.urandom
    run.add_worker("alert-1", f"alert :{HA_PORT}", alert_probe((ip, HA_PORT), rand))
    run.add_worker("alert-2", f"alert :{HA_PORT}", alert_probe((ip, HA_PORT), rand))
    run.add_worker("health80", "health :80", health_churn((ip, 80), host))
    if https:
        run.add_worker("health443", f"health :{port}", health_churn((ip, port), host, insecure_tls()))
        run.add_worker("health443-2", f"health :{port}", health_churn((ip, port), host, insecure_tls()))
    else:
        run.add_worker("health80-2", "health :80", health_churn((ip, 80), host))

    load_problems = []
    recovery_problems = []
    heap = None
    try:
        run.execute(LOAD_S)
    finally:
        # Recovery always runs, on what's left of the budget, after the load's
        # sockets and threads are gone.
        after = LoadRun(budget)
        if heap_window:
            try:
                st, body = _post_heap_window(after, ip, host, port, https, "stop")
                heap = body.decode(errors="replace") if st == 200 else f"status {st}"
            except (OSError, ValueError, BudgetExpired) as exc:
                heap = repr(exc)
        recovery_problems = _recovery(after, ip, host, port, https)
        after.sockets.close_all()
        preflight.sockets.close_all()

    report = {
        "mode": "https" if https else "http",
        "elapsed_s": round(budget.elapsed(), 2),
        "listeners": {k: v.summary() for k, v in run.tallies.items()},
        "max_starts_in_1s": run.bucket.max_starts_in_window(1.0),
        "starts": len(run.bucket.starts),
        "cancelled_at_stop": run.cancelled,
        "worker_errors": run.worker_errors,
        "threads_alive": run.alive_after_join,
        "sockets_left": run.sockets.live_count(),
        "heap_window": heap,
        "recovery": recovery_problems,
    }
    record_property("tls_isolation", report)
    print(f"tls isolation: {report}")

    server_closes = 0
    for name, t in run.tallies.items():
        if t.violations:
            load_problems.append(f"{name}: {len(t.violations)} connection(s) were cut off "
                                 f"mid-response or got another connection's bytes, "
                                 f"e.g. {t.violations[:3]}")
        need = MIN_OK_TLS_CHURN if (https and name == f"health :{port}") else MIN_OK_PER_LISTENER
        if t.ok < need:
            load_problems.append(f"{name}: only {t.ok} successes (need {need})")
        closes = sum(n for kind, n in t.transport_kinds.items() if kind in SERVER_CLOSE_KINDS)
        server_closes += closes
        if t.transport - closes > MAX_TRANSPORT_SHARE * max(t.attempts, need):
            load_problems.append(f"{name}: {t.transport - closes}/{t.attempts} timeouts or "
                                 f"network errors {t.transport_kinds}")
    if server_closes > MAX_SERVER_CLOSES:
        load_problems.append(
            f"{server_closes} connections reset or closed by the device before answering "
            f"(allowed {MAX_SERVER_CLOSES}): "
            + str({k: v.transport_kinds for k, v in run.tallies.items() if v.transport_kinds}))
    if run.worker_errors:
        load_problems.append(f"worker errors: {run.worker_errors}")
    if run.alive_after_join:
        load_problems.append(f"threads still running: {run.alive_after_join}")
    if report["max_starts_in_1s"] > BURST + RATE_PER_S:
        load_problems.append(f"{report['max_starts_in_1s']} connection starts in one second "
                             f"(ceiling {BURST + RATE_PER_S:.0f})")
    if heap_window and heap is not None:
        try:
            low = json.loads(heap)["internal_min"]
            if low < HEAP_FLOOR:
                load_problems.append(f"internal heap fell to {low} bytes (floor {HEAP_FLOOR})")
        except (ValueError, KeyError, TypeError):
            load_problems.append(f"heap window: {heap}")

    assert not (load_problems or recovery_problems), (
        "\n".join(load_problems + [f"recovery: {p}" for p in recovery_problems])
        + f"\nreport: {report}")
