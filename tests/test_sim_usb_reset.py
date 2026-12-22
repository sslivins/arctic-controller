"""Host-side tests for the bench simulator's self-heal (tests/rs485/sim_usb_reset.py).

The rs485 conftest gives an unreachable simulator a grace period to rejoin
Wi-Fi, then USB-resets it, before failing the run. It must only act on the
bench (explicit opt-in for the URL under test), only on a transport failure,
only on a port uniquely identified by its USB serial number and not held by
another process, and only report a rescue once the simulator serves a valid
/api/status.
"""

import importlib.util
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
    def __init__(self, ok=True, body=None, bad_json=False):
        self.ok, self._body, self._bad = ok, body, bad_json

    def json(self):
        if self._bad:
            raise ValueError("not json")
        return self._body


@pytest.mark.parametrize("outcome, want", [
    (_Resp(body={"firmware": "arctic-simulator", "version": "0.12.1"}), sur.OK),
    (_Resp(ok=False), sur.BAD),
    (_Resp(bad_json=True), sur.BAD),
    (_Resp(body={"firmware": "something-else"}), sur.BAD),
    (_Resp(body=["arctic-simulator"]), sur.BAD),
    ("connect", sur.TRANSPORT),
    ("timeout", sur.TRANSPORT),
])
def test_probe_classifies_responses(monkeypatch, outcome, want):
    import requests

    def get(url, timeout):
        assert url == URL + "/api/status"
        if outcome == "connect":
            raise requests.ConnectionError("no route")
        if outcome == "timeout":
            raise requests.ConnectTimeout("timed out")
        return outcome

    monkeypatch.setattr(requests, "get", get)
    assert sur.probe(URL + "/") == want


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
    calls = []

    def fake(url, poll):
        calls.append(url)
        return sur.Outcome(True, "rescued")

    monkeypatch.setattr(mod.sim_usb_reset, "ensure_reachable", fake)
    assert mod._sim_reachable(_Client(False))
    assert not mod._sim_reachable(_Client(False))  # once per session
    assert calls == [URL] and mod._sim_heal_notes == ["rescued"]


def test_conftest_unreachable_still_fails_ci(monkeypatch):
    mod = _load_conftest(monkeypatch)
    monkeypatch.setattr(mod.sim_usb_reset, "ensure_reachable",
                        lambda url, poll: sur.Outcome(False))
    assert not mod._sim_reachable(_Client(False))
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
