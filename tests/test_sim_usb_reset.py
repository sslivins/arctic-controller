"""Host-side tests for the bench simulator's self-heal (tests/rs485/sim_usb_reset.py).

The rs485 conftest gives an unreachable simulator a grace period to rejoin
Wi-Fi, then USB-resets it, before failing the run. It must only act on the
bench (explicit opt-in for the URL under test), only on a transport failure,
only on a port uniquely identified by its USB serial number and not held by
another process, and only report a rescue once the simulator serves a valid
/api/status.
"""

import importlib.util
import json
import os
import sys
import types
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent / "rs485"))
import sim_usb_reset as sur  # noqa: E402

pytestmark = pytest.mark.hostside

URL = "http://192.168.1.177"
SID = "48:CA:43:B6:50:18"
SIM = f"usb-Espressif_USB_JTAG_serial_debug_unit_{SID}-if00"
CTRL = "usb-Espressif_USB_JTAG_serial_debug_unit_30:ED:A0:E2:ED:B3-if00"


@pytest.fixture(autouse=True)
def _env(monkeypatch):
    monkeypatch.delenv(sur.SERIAL_ID_ENV, raising=False)
    monkeypatch.setenv(sur.ENABLE_ENV, URL)


# --- opt-in ----------------------------------------------------------------

def test_enabled_only_for_the_opted_in_url(monkeypatch):
    assert sur.enabled(URL)
    assert sur.enabled(URL + "/")
    assert not sur.enabled("http://192.168.1.178")
    assert not sur.enabled("http://arctic-sim.local")
    monkeypatch.delenv(sur.ENABLE_ENV)
    assert not sur.enabled(URL)
    monkeypatch.setenv(sur.ENABLE_ENV, "")
    assert not sur.enabled(URL)


# --- port discovery -----------------------------------------------------------

def test_find_port_matches_the_simulator_by_exact_serial(tmp_path):
    for name in (CTRL, SIM):
        (tmp_path / name).touch()
    assert sur.find_port(by_id_dir=str(tmp_path)) == str(tmp_path / SIM)


def test_find_port_accepts_a_port_suffix_and_any_case(tmp_path):
    name = f"usb-Espressif_USB_JTAG_serial_debug_unit_{SID.lower()}-if00-port0"
    (tmp_path / name).touch()
    assert sur.find_port(by_id_dir=str(tmp_path)) == str(tmp_path / name)


def test_find_port_ignores_substring_and_other_serials(tmp_path):
    (tmp_path / CTRL).touch()
    (tmp_path / f"usb-Espressif_x_{SID}:00-if00").touch()      # longer serial
    (tmp_path / f"usb-Espressif_x_0{SID}-if00").touch()        # prefixed serial
    (tmp_path / f"usb-Espressif_{SID}_other-if00").touch()     # serial not last
    assert sur.find_port(by_id_dir=str(tmp_path)) is None


def test_find_port_rejects_ambiguous_matches(tmp_path):
    (tmp_path / SIM).touch()
    (tmp_path / f"usb-Other_Vendor_{SID}-if02").touch()
    with pytest.raises(sur.AmbiguousPort):
        sur.find_port(by_id_dir=str(tmp_path))


def test_find_port_absent_off_the_bench(tmp_path):
    assert sur.find_port(by_id_dir=str(tmp_path / "missing")) is None
    (tmp_path / CTRL).touch()
    assert sur.find_port(by_id_dir=str(tmp_path)) is None


def test_serial_id_is_configurable(tmp_path, monkeypatch):
    other = f"usb-Espressif_USB_JTAG_serial_debug_unit_AA:BB:CC:DD:EE:FF-if00"
    for name in (SIM, other):
        (tmp_path / name).touch()
    monkeypatch.setenv(sur.SERIAL_ID_ENV, "AA:BB:CC:DD:EE:FF")
    assert sur.find_port(by_id_dir=str(tmp_path)) == str(tmp_path / other)


# --- busy detection -----------------------------------------------------------

def _fake_proc(tmp_path, dev, holders):
    proc = tmp_path / "proc"
    for pid, target in holders.items():
        fd = proc / str(pid) / "fd"
        fd.mkdir(parents=True)
        os.symlink(target, fd / "3")
    (proc / "self").mkdir(parents=True)  # non-numeric entries are skipped
    return proc


def _bench(tmp_path):
    by_id = tmp_path / "by-id"
    by_id.mkdir()
    dev = tmp_path / "ttyACM1"
    dev.touch()
    os.symlink(dev, by_id / SIM)
    return by_id, dev


@pytest.mark.skipif(sys.platform == "win32", reason="needs symlinks")
def test_busy_port_is_reported_and_not_pulsed(tmp_path):
    by_id, dev = _bench(tmp_path)
    other = tmp_path / "ttyACM0"
    other.touch()
    proc = _fake_proc(tmp_path, dev, {4242: dev, 4343: other})
    pulsed = []
    status, detail = sur.try_reset(str(by_id), str(proc), pulsed.append)
    assert status == "busy" and "4242" in detail and "4343" not in detail
    assert pulsed == []


@pytest.mark.skipif(sys.platform == "win32", reason="needs symlinks")
def test_free_port_is_pulsed(tmp_path):
    by_id, dev = _bench(tmp_path)
    proc = _fake_proc(tmp_path, dev, {os.getpid(): dev})  # our own fd doesn't count
    pulsed = []
    assert sur.try_reset(str(by_id), str(proc), pulsed.append) == ("reset", str(by_id / SIM))
    assert pulsed == [str(by_id / SIM)]


def test_try_reset_reports_absent_and_ambiguous(tmp_path):
    pulsed = []
    assert sur.try_reset(str(tmp_path), str(tmp_path), pulsed.append)[0] == "absent"
    (tmp_path / SIM).touch()
    (tmp_path / f"usb-Other_{SID}-if00").touch()
    assert sur.try_reset(str(tmp_path), str(tmp_path), pulsed.append)[0] == "ambiguous"
    assert pulsed == []


@pytest.mark.parametrize("exc, status", [
    (ImportError("No module named 'serial'"), "no-pyserial"),
    (PermissionError(13, "Permission denied"), "error"),
    (OSError(16, "Device or resource busy"), "error"),
])
def test_try_reset_reports_open_failures(tmp_path, exc, status):
    (tmp_path / SIM).touch()

    def boom(port):
        raise exc

    got, detail = sur.try_reset(str(tmp_path), str(tmp_path / "noproc"), boom)
    assert got == status
    if status == "error":
        assert str(exc.strerror) in detail


def test_reset_without_pyserial_raises_import_error(monkeypatch):
    monkeypatch.setitem(sys.modules, "serial", None)
    with pytest.raises(ImportError):
        sur.reset("/dev/null")


def test_reset_pulses_rts_and_leaves_a_normal_boot(monkeypatch):
    events = []

    class FakeSerial:
        def __init__(self, port, baud, **kw):
            events.append(("open", port, baud, kw.get("exclusive")))

        def __enter__(self):
            return self

        def __exit__(self, *exc):
            events.append(("close",))

        def __setattr__(self, name, value):
            events.append((name, value))

    monkeypatch.setitem(sys.modules, "serial", types.SimpleNamespace(Serial=FakeSerial))
    monkeypatch.setattr(sur.time, "sleep", lambda s: events.append(("sleep", s)))
    sur.reset("/dev/x")
    assert events == [("open", "/dev/x", 115200, True), ("dtr", False), ("rts", True),
                      ("sleep", 0.2), ("rts", False), ("close",)]


# --- probe --------------------------------------------------------------------

class _Resp:
    """A urllib3 response as probe() sees it (preload_content=False)."""

    def __init__(self, status=200, body=None, raw=None, read_exc=None):
        self.status, self._exc = status, read_exc
        self._raw = raw if raw is not None else json.dumps(body).encode()
        self.reads = 0
        self.closed = False

    def read(self):
        self.reads += 1
        if self._exc:
            raise self._exc
        return self._raw

    def close(self):
        self.closed = True


SIM_STATUS = {"firmware": "arctic-simulator", "version": "0.12.1"}


def _probe_cases():
    import urllib3.exceptions as ue
    return [
        ("valid", _Resp(body=SIM_STATUS), sur.OK),
        ("http-500", _Resp(500), sur.BAD),
        ("http-404", _Resp(404, body=SIM_STATUS), sur.BAD),
        ("redirect-302", _Resp(302, body=SIM_STATUS), sur.BAD),
        ("redirect-301", _Resp(301), sur.BAD),
        ("no-content-204", _Resp(204), sur.BAD),
        ("not-json", _Resp(raw=b"<html>hi</html>"), sur.BAD),
        ("empty", _Resp(raw=b""), sur.BAD),
        ("undecodable", _Resp(raw=b"\xff\xfe\xff\xff"), sur.BAD),
        ("other-firmware", _Resp(body={"firmware": "something-else"}), sur.BAD),
        ("not-a-dict", _Resp(body=["arctic-simulator"]), sur.BAD),
        # Body-read failures after the headers are in
        ("body-read-timeout", _Resp(read_exc=ue.ReadTimeoutError(None, URL, "timed out")), sur.BAD),
        ("body-cut", _Resp(read_exc=ue.ProtocolError("IncompleteRead")), sur.BAD),
        ("bad-encoding", _Resp(read_exc=ue.DecodeError("gzip")), sur.BAD),
        # Before any response
        ("bad-url", ue.LocationParseError("x"), sur.BAD),
        ("unexpected", RuntimeError("boom"), sur.BAD),
        ("connect", ue.NewConnectionError(None, "refused"), sur.TRANSPORT),
        ("connect-timeout", ue.ConnectTimeoutError("timed out"), sur.TRANSPORT),
        ("header-timeout", ue.ReadTimeoutError(None, URL, "timed out"), sur.TRANSPORT),
        ("dropped", ue.ProtocolError("Connection aborted"), sur.TRANSPORT),
    ]


def _fake_open(monkeypatch, outcome):
    calls = []

    def fake(url, timeout):
        calls.append(url)
        if isinstance(outcome, BaseException):
            raise outcome
        return outcome

    monkeypatch.setattr(sur, "_open", fake)
    return calls


@pytest.mark.parametrize("name", [c[0] for c in _probe_cases()])
def test_probe_classifies_responses(monkeypatch, name):
    _, outcome, want = next(c for c in _probe_cases() if c[0] == name)
    calls = _fake_open(monkeypatch, outcome)
    assert sur.probe(URL + "/") == want
    assert calls == [URL + "/api/status"]
    if isinstance(outcome, _Resp):
        assert outcome.closed
        if outcome.status != 200:
            assert outcome.reads == 0  # body never read on a bad status


@pytest.mark.parametrize("name", [c[0] for c in _probe_cases() if c[2] == sur.BAD])
def test_non_transport_failures_never_pulse_usb(monkeypatch, name):
    # The real probe end to end: a redirect, bad status, broken body or an
    # unexpected exception fails as before and never touches USB.
    _, outcome, _ = next(c for c in _probe_cases() if c[0] == name)
    _fake_open(monkeypatch, outcome)
    resets = []
    out = sur.ensure_reachable(URL, lambda fn, t: fn(),
                               try_reset_fn=lambda: resets.append(1) or ("reset", "x"))
    assert not out.reachable and resets == []
    assert "not resetting" in out.note


# --- probe against a real loopback server ------------------------------------

def _loopback_server(reply):
    """A loopback HTTP server. Each connection gets `reply` (bytes), then the
    connection is held open, so a body shorter than its Content-Length
    stalls. reply=None sends nothing at all (no headers). Returns
    (url, hits, stop); hits counts requests received."""
    import socket
    import threading

    srv = socket.socket()
    srv.bind(("127.0.0.1", 0))
    srv.listen(8)
    srv.settimeout(0.2)
    release = threading.Event()
    hits = []

    def handle(conn):
        with conn:
            conn.recv(4096)
            hits.append(1)
            if reply is not None:
                conn.sendall(reply)
            release.wait(10)  # stall

    def serve():
        while not release.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            # One thread per connection, so every probe gets its reply at once.
            threading.Thread(target=handle, args=(conn,), daemon=True).start()

    t = threading.Thread(target=serve, daemon=True)
    t.start()

    def stop():
        release.set()
        t.join(5)
        srv.close()

    return f"http://127.0.0.1:{srv.getsockname()[1]}", hits, stop


def _head(status, extra=""):
    return (f"HTTP/1.1 {status} X\r\nContent-Type: application/json\r\n{extra}"
            f"Content-Length: 1000\r\n\r\n").encode()


def _opted_in_check(monkeypatch, url):
    """ensure_reachable with reset opted in for `url` and the real probe
    (short timeout); returns (outcome, resets)."""
    import functools
    monkeypatch.setenv(sur.ENABLE_ENV, url)
    resets = []
    out = sur.ensure_reachable(url, lambda fn, t: fn(),
                               probe_fn=functools.partial(sur.probe, timeout=0.5),
                               try_reset_fn=lambda: resets.append(1) or ("reset", "x"))
    return out, resets


@pytest.mark.parametrize("name", ["500-then-stall", "200-half-body-then-stall",
                                  "302-then-stall"])
def test_headers_then_stalled_body_is_bad_and_never_pulses_usb(monkeypatch, name):
    # A 302 with a Location is the case requests got wrong: it reads a
    # redirect's body even with allow_redirects=False, so the stall surfaced
    # as a ConnectionError (TRANSPORT) and would have reset the simulator.
    target, target_hits, stop_target = _loopback_server(_head(200) + b"{}")
    reply = {
        "500-then-stall": _head(500),
        "200-half-body-then-stall": _head(200) + b'{"firmware": "arctic-',
        "302-then-stall": _head(302, f"Location: {target}/api/status\r\n"),
    }[name]
    url, hits, stop = _loopback_server(reply)
    try:
        assert sur.probe(url, timeout=0.5) == sur.BAD
        out, resets = _opted_in_check(monkeypatch, url)
        assert not out.reachable and resets == []
        assert "not resetting" in out.note
        assert len(hits) == 2 and target_hits == []  # one hop each, never redirected
    finally:
        stop()
        stop_target()


def test_loopback_valid_status_is_ok(monkeypatch):
    # Positive control for the real request path.
    body = json.dumps(SIM_STATUS).encode()
    reply = (f"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
             f"Content-Length: {len(body)}\r\n\r\n").encode() + body
    url, _, stop = _loopback_server(reply)
    try:
        out, resets = _opted_in_check(monkeypatch, url)
        assert out.reachable and out.note is None and resets == []
    finally:
        stop()


def test_loopback_no_headers_is_transport():
    # Contrast: a server that accepts but never answers is a transport failure.
    url, _, stop = _loopback_server(None)
    try:
        assert sur.probe(url, timeout=0.5) == sur.TRANSPORT
    finally:
        stop()


def test_loopback_no_listener_is_transport():
    # Contrast: nothing listening (connection refused) is a transport failure.
    import socket
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    assert sur.probe(f"http://127.0.0.1:{port}", timeout=0.5) == sur.TRANSPORT


# --- ensure_reachable ---------------------------------------------------------

class Bench:
    """Scripted simulator: probe results in order (the last one repeats), a fake
    clock that the poll advances 2 s per attempt, and a recorded reset."""

    def __init__(self, probes, reset_result=("reset", "/dev/serial/by-id/" + SIM)):
        self.probes = list(probes)
        self.now = 0.0
        self.resets = []
        self.reset_result = reset_result
        self.reset_at = None

    def probe(self, url):
        return self.probes.pop(0) if len(self.probes) > 1 else self.probes[0]

    def poll(self, fn, timeout):
        end = self.now + timeout
        while True:
            v = fn()
            if v:
                return v
            if self.now >= end:
                return None
            self.now += 2.0

    def try_reset(self):
        self.resets.append(self.now)
        return self.reset_result

    def run(self):
        return sur.ensure_reachable(URL, self.poll, self.probe, self.try_reset,
                                    clock=lambda: self.now)


T, OK, BAD = sur.TRANSPORT, sur.OK, sur.BAD


def test_self_recovering_sim_is_not_reset():
    b = Bench([T] * 12 + [OK])  # back ~22 s into the grace period
    out = b.run()
    assert out.reachable and b.resets == []
    assert "recovered on its own" in out.note and "no reset" in out.note


def test_grace_covers_the_firmware_backoff():
    # 30 s max backoff + association/DHCP must fit before any reset.
    assert sur.GRACE_S >= 45
    b = Bench([T] * 25 + [OK])  # back after ~48 s
    assert b.run().reachable and b.resets == []


def test_stuck_sim_is_reset_after_the_grace_and_rescued():
    b = Bench([T] * 40 + [OK])
    out = b.run()
    assert out.reachable
    assert b.resets == [sur.GRACE_S]
    assert "USB reset" in out.note and "brought it back" in out.note


def test_rescue_needs_a_valid_simulator_status():
    # After the reset something answers, but not with a valid simulator status.
    b = Bench([T] * 32 + [BAD])
    out = b.run()
    assert not out.reachable and len(b.resets) == 1
    assert "invalid" in out.note


def test_still_unreachable_after_reset_fails():
    b = Bench([T])
    out = b.run()
    assert not out.reachable and len(b.resets) == 1
    assert "still unreachable" in out.note


@pytest.mark.parametrize("first", [BAD])
def test_http_or_json_errors_never_reset(first):
    b = Bench([first])
    out = b.run()
    assert not out.reachable and b.resets == []
    assert "not resetting" in out.note


def test_bad_status_during_grace_does_not_reset():
    b = Bench([T, T, BAD])
    out = b.run()
    assert not out.reachable and b.resets == []


def test_not_opted_in_keeps_the_old_failure_path(monkeypatch):
    monkeypatch.delenv(sur.ENABLE_ENV)
    b = Bench([T])
    out = b.run()
    assert out == sur.Outcome(False) and b.resets == [] and b.now == 0.0


def test_custom_url_is_not_reset(monkeypatch):
    monkeypatch.setenv(sur.ENABLE_ENV, "http://arctic-sim.local")
    b = Bench([T])
    out = b.run()
    assert not out.reachable and b.resets == [] and out.note is None


@pytest.mark.parametrize("status", ["absent", "ambiguous", "busy", "no-pyserial", "error"])
def test_reset_problems_are_reported_without_waiting(status):
    b = Bench([T], reset_result=(status, f"{status} detail"))
    out = b.run()
    assert not out.reachable and len(b.resets) == 1
    assert b.now == sur.GRACE_S  # no post-reset poll
    assert f"{status} detail" in out.note


def test_reachable_on_first_probe_needs_nothing():
    b = Bench([OK])
    assert b.run() == sur.Outcome(True)


# --- conftest wiring ------------------------------------------------------------

def _load_conftest(monkeypatch, ci=True):
    monkeypatch.setenv("ARCTIC_SIM_URL", URL)
    if ci:
        monkeypatch.setenv("CI", "true")
    else:
        monkeypatch.delenv("CI", raising=False)
    path = Path(__file__).resolve().parent / "rs485" / "conftest.py"
    spec = importlib.util.spec_from_file_location("rs485_conftest_under_test", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class _Client:
    def __init__(self, reachable):
        self.reachable = reachable
        self.calls = 0

    def is_reachable(self):
        self.calls += 1
        return self.reachable


def test_conftest_heals_once_and_records_the_note(monkeypatch):
    mod = _load_conftest(monkeypatch)
    monkeypatch.setattr(mod, "_poll", lambda fn, timeout: fn() or None)
    calls = []

    def fake(url, poll):
        calls.append(url)
        return sur.Outcome(True, "rescued")

    monkeypatch.setattr(mod.sim_usb_reset, "ensure_reachable", fake)
    monkeypatch.setattr(mod.sim_usb_reset, "probe", lambda url: sur.TRANSPORT)
    client = _Client(True)
    assert mod._sim_reachable(client)
    # Later checks only re-probe (briefly); never a second heal.
    assert not mod._sim_reachable(client)
    monkeypatch.setattr(mod.sim_usb_reset, "probe", lambda url: sur.OK)
    assert mod._sim_reachable(client)
    assert calls == [URL] and mod._sim_heal_notes == ["rescued"]
    # Opted in: the probe is the only authority, the client's check unused.
    assert client.calls == 0


def test_conftest_opted_in_rejects_a_non_simulator_answer(monkeypatch):
    # Something that isn't the simulator answers at the URL: the client's
    # lenient check would pass, the opted-in path must not, and no reset.
    mod = _load_conftest(monkeypatch)
    monkeypatch.setattr(mod.sim_usb_reset, "_open",
                        lambda url, timeout: _Resp(body={"firmware": "something-else"}))
    resets = []
    monkeypatch.setattr(mod.sim_usb_reset, "try_reset",
                        lambda *a, **k: resets.append(1) or ("reset", "x"))
    assert not mod._sim_reachable(_Client(True))
    assert resets == []


def test_conftest_not_opted_in_uses_the_client_check(monkeypatch):
    monkeypatch.delenv(sur.ENABLE_ENV)
    mod = _load_conftest(monkeypatch)
    monkeypatch.setattr(mod.sim_usb_reset, "ensure_reachable",
                        lambda *a, **k: pytest.fail("must not heal"))
    assert mod._sim_reachable(_Client(True))
    assert not mod._sim_reachable(_Client(False))


def test_conftest_unreachable_still_fails_ci(monkeypatch):
    mod = _load_conftest(monkeypatch)
    monkeypatch.setattr(mod.sim_usb_reset, "ensure_reachable",
                        lambda url, poll: sur.Outcome(False))
    assert not mod._sim_reachable(_Client(True))
    with pytest.raises(pytest.exit.Exception):
        mod._unavailable(f"Simulator not reachable at {URL}")


def test_conftest_poll_returns_none_at_timeout(monkeypatch):
    mod = _load_conftest(monkeypatch)
    monkeypatch.setattr(mod.time, "sleep", lambda s: None)
    assert mod._poll(lambda: None, 0.0) is None
    assert mod._poll(lambda: "ok", 0.0) == "ok"


def test_conftest_summary_emits_a_github_warning(monkeypatch):
    mod = _load_conftest(monkeypatch)
    monkeypatch.setenv("GITHUB_ACTIONS", "true")
    mod._sim_heal_notes.append("rescued")
    lines = []
    mod.pytest_terminal_summary(types.SimpleNamespace(write_line=lines.append))
    assert "::warning title=RS-485 simulator::rescued" in lines
