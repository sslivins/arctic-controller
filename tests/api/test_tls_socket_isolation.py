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
    JSON, exactly Content-Length bytes, and nothing after it. A TLS
    record-layer error on 443 is another connection's data.
What counts as what:
  - Violation (fails the test): any wrong byte; a response cut off, reset or
    timed out after its first byte; bytes after a complete response; the
    alert followed by a timeout or a reset instead of EOF.
  - Device close (at most MAX_SERVER_CLOSES over the whole run): a reset or a
    close before the first response byte. That is what the stray close()
    does (stock v6.1 produced 3-23 per run on .134; the fix produced none in
    thousands of connections).
  - Timeouts and unreachable errors before the first byte: what a Wi-Fi
    glitch looks like, allowed up to 2% per listener.
Each listener needs a minimum of successes (fewer on 443, where every
connection is a full TLS handshake).

Bench safety (tests/api/tls_isolation_load.py, self-tested off-device by
test_tls_isolation_load_selftest.py). PLAN fixes the phases, 29 s in all:
  preflight  2 s   name resolution (on a helper thread, abandoned if late),
                   the test-firmware check and the heap-window start
  load      16 s   the workers
  recovery  10 s   counted from the moment the load stops: draining the load
                   (in-flight operations end within 3 s, then every thread is
                   joined), stopping the heap window, and checking that every
                   listener still answers
  reserve    1 s   final cleanup: retry a heap-window stop the device hasn't
                   confirmed (up to 3 tries), ending 0.1 s early so closing
                   every socket also fits. The test fails past 29.0 s.
Every connection in every phase goes through one gate: 40 starts/s with a
burst of 4, and never more than 44 in any rolling second (asserted on the
logged connect() calls). The internal-heap minimum over the load comes from
/api/test/heap-window (IDF's local-minimum monitor), started in preflight and
always stopped in recovery or the reserve.

When it runs: always in CI (GITHUB_ACTIONS), where the API job runs it in
HTTPS mode and .github/scripts/check_test_floor.py requires it to have
passed; elsewhere only with ARCTIC_TLS_ISOLATION_STRESS=1, since it loads
the device. When it runs, a failed preflight is a failure, not a skip.
"""

import json
import os
from urllib.parse import urlsplit

import pytest

from tls_isolation_load import (
    BURST,
    RATE_PER_S,
    BudgetExpired,
    PhasePlan,
    PhasedRun,
    Stopped,
    alert_probe,
    check_health,
    describe,
    health_churn,
    http_get,
    http_request,
    insecure_tls,
    resolve,
)

PLAN = PhasePlan(preflight_s=2.0, load_s=16.0, recovery_s=10.0, reserve_s=1.0)
TOTAL_BUDGET_S = 29.0
MAX_STARTS_PER_S = 44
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
IN_CI = os.environ.get("GITHUB_ACTIONS") == "true"
STRESS = os.environ.get("ARCTIC_TLS_ISOLATION_STRESS") == "1"

NET_ERRORS = (OSError, ValueError, BudgetExpired, Stopped)


@pytest.mark.hostside
def test_plan_adds_up():
    assert PLAN.total_s == TOTAL_BUDGET_S
    assert MAX_STARTS_PER_S == BURST + RATE_PER_S


def _base():
    parts = urlsplit(ARCTIC_URL)
    https = parts.scheme == "https"
    return parts.hostname, parts.port or (443 if https else 80), https


HEAP_FIELDS = ("internal_min", "internal_free", "internal_largest")
STOP_ATTEMPTS = 3   # in the reserve, if recovery's stop wasn't confirmed


def heap_fields(body: bytes):
    """The whitelisted numeric fields of a confirmed stop, or None. Nothing
    else from the device's answer reaches the report."""
    try:
        data = json.loads(body)
    except ValueError:
        return None
    if not isinstance(data, dict) or data.get("window") != "stopped":
        return None
    out = {}
    for key in HEAP_FIELDS:
        v = data.get(key)
        if type(v) is not int or not 0 <= v < 1 << 32:
            return None
        out[key] = v
    return out


class HeapWindow:
    """/api/test/heap-window, started in preflight and always stopped.
    state: off, started, ambiguous (a start that may have taken effect),
    stopped (the device confirmed the window ended), or incomplete
    (firmware without the endpoint). Only a confirmation clears a pending
    window: a 200 whose body says window "stopped" with the window's
    numbers, or a 409 (no window running). Anything else (a malformed or
    unconfirmed 200, a 423, a 5xx, an error) leaves it pending for a retry."""

    def __init__(self, ip, host, port, https):
        self.target = (ip, port)
        self.host = host
        self.tls = insecure_tls() if https else None
        self.state = "off"
        self.result = None
        self.problems: list[str] = []         # failures that stand
        self.failed_attempts: list[str] = []  # stop attempts that didn't confirm

    def _post(self, run, action):
        return http_request(run, self.target, self.host, "POST",
                            f"/api/test/heap-window?action={action}", self.tls, API_KEY)

    def start(self, run):
        self.state = "ambiguous"
        try:
            status, _, body = self._post(run, "start")
        except NET_ERRORS as exc:
            return f"heap-window start failed: {type(exc).__name__}: {exc}"
        if status == 200:
            self.state = "started"
            return None
        if status == 404 and not IN_CI:
            # Firmware without the endpoint (the stock build in a red run).
            self.state = "incomplete"
            self.result = "incomplete: firmware has no /api/test/heap-window"
            return None
        return f"heap-window start answered {status}"

    @property
    def pending(self):
        return self.state in ("started", "ambiguous")

    @property
    def problem(self):
        """What failed, or None. A window still pending at the end is
        unresolved: reported with every failed stop attempt. A stop that
        failed and then was confirmed by a retry is not a failure (the
        attempts are in the report)."""
        if self.pending:
            tail = "; ".join(self.failed_attempts) or "no stop was confirmed"
            return f"heap-window cleanup unresolved (monitor may still be running): {tail}"
        return "; ".join(self.problems) or None

    def stop(self, run):
        """One stop attempt for a window that may be running; a no-op
        otherwise (e.g. the stock firmware's 404 left nothing to stop)."""
        if not self.pending:
            return
        try:
            status, _, body = self._post(run, "stop")
        except NET_ERRORS as exc:
            self.failed_attempts.append(f"stop failed: {type(exc).__name__}: {exc}")
            return
        if status == 200:
            # Only a body that says the window ended (window == "stopped"
            # plus valid heap fields) confirms it. A malformed or
            # unconfirmed 200 leaves it pending for a retry, like a rejection.
            fields = heap_fields(body)
            if fields is None:
                self.failed_attempts.append(
                    f"stop answered 200 without a confirmation ({describe(body)})")
                return
            self.state = "stopped"
            self.result = fields
        elif status == 409:
            # The device says no window is running: it has ended.
            if self.state == "started":
                self.problems.append("heap-window had already ended (409): no minimum")
            self.state = "stopped"
        else:
            self.failed_attempts.append(f"stop answered {status}")

    def stop_in_reserve(self, run):
        """Retry a pending stop within the reserve phase's budget."""
        for _ in range(STOP_ATTEMPTS):
            if not self.pending:
                return
            try:
                run.budget.op_timeout()
            except BudgetExpired:
                return
            self.stop(run)


def _recovery(run, ip, host, port, https):
    """The device still serves every listener, within the recovery phase."""
    problems = []
    checks = [("health :80", lambda: http_get(run, (ip, 80), host, "/api/health"))]
    if https:
        checks.append(("health :443",
                       lambda: http_get(run, (ip, port), host, "/api/health", insecure_tls())))
    checks.append(("/api/info", lambda: http_get(run, (ip, port), host, "/api/info",
                                                 insecure_tls() if https else None, API_KEY)))
    checks.append(("8443 capabilities",
                   lambda: http_get(run, (ip, HA_PORT), host, "/api/v1/capabilities",
                                    insecure_tls())))
    for name, fn in checks:
        try:
            status, _, body = fn()
        except NET_ERRORS as exc:
            problems.append(f"{name}: {type(exc).__name__}: {exc}")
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


def _cleanup(phases, heap):
    """The reserve phase: retry a heap-window stop that recovery couldn't
    confirm, then close every socket of every phase."""
    try:
        if heap is not None and heap.pending:
            heap.stop_in_reserve(phases.reserve())
    finally:
        phases.close()


def _cleanup_after_failure(exc, phases, heap):
    """Clean up after a failure without replacing it: an unresolved heap
    window is added to the original exception as a note."""
    _cleanup(phases, heap)
    if heap is not None and heap.problem and hasattr(exc, "add_note"):
        exc.add_note(heap.problem)


def test_failed_tls_handshakes_do_not_cross_connections(record_property):
    if not (IN_CI or STRESS):
        pytest.skip("opt-in stress test: set ARCTIC_TLS_ISOLATION_STRESS=1 to run it "
                    "against ARCTIC_URL (CI always runs it)")
    if not ARCTIC_URL:
        pytest.fail("ARCTIC_URL is not set: this test needs a test device")
    host, port, https = _base()
    if IN_CI and not https:
        pytest.fail("CI runs the API suite in HTTPS mode; ARCTIC_URL is plain HTTP")

    phases = PhasedRun(PLAN)
    heap = None
    run = None
    load_problems = []
    recovery_problems = []
    try:
        pre = phases.preflight()
        try:
            ip = resolve(host, port, pre.budget)
            status, _, _ = http_get(pre, (ip, port), host, "/api/test/screen",
                                    insecure_tls() if https else None)
        except NET_ERRORS as exc:
            pytest.fail(f"preflight: device not answering: {type(exc).__name__}: {exc}")
        if not 200 <= status < 300:
            pytest.fail(f"preflight: /api/test/screen answered {status} "
                        "(needs firmware built with CONFIG_TEST_ENDPOINTS)")
        heap = HeapWindow(ip, host, port, https)
        problem = heap.start(pre)
        if problem:
            pytest.fail(f"preflight: {problem}")

        run = phases.load()
        rand = os.urandom
        run.add_worker("alert-1", f"alert :{HA_PORT}", alert_probe((ip, HA_PORT), rand))
        run.add_worker("alert-2", f"alert :{HA_PORT}", alert_probe((ip, HA_PORT), rand))
        run.add_worker("health80", "health :80", health_churn((ip, 80), host))
        if https:
            run.add_worker("health443", f"health :{port}",
                           health_churn((ip, port), host, insecure_tls()))
            run.add_worker("health443-2", f"health :{port}",
                           health_churn((ip, port), host, insecure_tls()))
        else:
            run.add_worker("health80-2", "health :80", health_churn((ip, 80), host))
        run.execute(PLAN.load_s, PLAN.drain_s)

        rec = phases.recovery(run)
        heap.stop(rec)
        recovery_problems = _recovery(rec, ip, host, port, https)
    except BaseException as exc:
        _cleanup_after_failure(exc, phases, heap)
        raise
    _cleanup(phases, heap)
    elapsed = phases.elapsed()

    gate = phases.gate
    report = {
        "mode": "https" if https else "http",
        "elapsed_s": round(elapsed, 3),
        "listeners": {k: v.summary() for k, v in run.tallies.items()},
        "connection_starts": len(gate.starts),
        "max_starts_in_1s": gate.max_starts_in_window(1.0),
        "cancelled_at_stop": run.cancelled,
        "worker_errors": run.worker_errors,
        "threads_alive": run.alive_after_join,
        "sockets_left": sum(r.sockets.live_count() for r in phases.runs),
        "heap_window": heap.result,
        "heap_stop_failed_attempts": heap.failed_attempts,
        "recovery": recovery_problems,
    }
    record_property("tls_isolation", report)
    print(f"tls isolation: {report}")

    server_closes = 0
    for name, t in run.tallies.items():
        if t.violations:
            load_problems.append(f"{name}: {len(t.violations)} connection(s) got another "
                                 f"connection's bytes or a broken response, "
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
    if report["sockets_left"]:
        load_problems.append(f"{report['sockets_left']} sockets left open")
    if report["max_starts_in_1s"] > MAX_STARTS_PER_S:
        load_problems.append(f"{report['max_starts_in_1s']} connection starts in one second "
                             f"(ceiling {MAX_STARTS_PER_S})")
    if elapsed > TOTAL_BUDGET_S:
        load_problems.append(f"took {report['elapsed_s']} s (budget {TOTAL_BUDGET_S} s)")
    if heap.problem:
        load_problems.append(heap.problem)
    elif isinstance(heap.result, dict):
        low = heap.result.get("internal_min")
        if not isinstance(low, int) or low < HEAP_FLOOR:
            load_problems.append(f"internal heap minimum {low} (floor {HEAP_FLOOR})")

    assert not (load_problems or recovery_problems), (
        "\n".join(load_problems + [f"recovery: {p}" for p in recovery_problems])
        + f"\nreport: {report}")
