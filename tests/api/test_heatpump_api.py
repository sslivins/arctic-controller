"""
Functional tests for the Heat Pump REST API endpoints.
Tests behavioral correctness of heat pump status, control, parameters,
errors, and demo mode injection — not just schema compliance.

These tests assume demo mode is enabled on the device (the conftest in
tests/device/ enables it at session start). Demo mode lets us inject
known values and verify the API returns them correctly.

Prerequisites:
  - Device reachable at ARCTIC_URL (default http://arctic.local)
  - ARCTIC_API_KEY env var set
  - Demo mode enabled on the device
"""

import http.client
import os
import ssl
import time
import urllib.parse

import pytest
import requests
import urllib3
from pathlib import Path
from requests.adapters import HTTPAdapter
from urllib3.util.retry import Retry

# Load .env from repo root if present (local dev)
_env_file = Path(__file__).resolve().parent.parent.parent / ".env"
if _env_file.exists():
    from dotenv import load_dotenv
    load_dotenv(_env_file)

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

# Disable TLS verification for self-signed device certificate
_OrigSessionInit = requests.Session.__init__
def _session_init_no_verify(self, *args, **kwargs):
    _OrigSessionInit(self, *args, **kwargs)
    self.verify = False
requests.Session.__init__ = _session_init_no_verify

BASE_URL = os.environ.get("ARCTIC_URL", "http://arctic.local")
API_KEY = os.environ.get("ARCTIC_API_KEY")

VALID_MODES = ["cooling", "heating", "hot_water", "hot_water_cooling"]
REPORTED_MODES = VALID_MODES + ["freeze_protection", "mode_3", "mode_4"]
# Old keys still accepted on write, mapped to the current name.
MODE_ALIASES = {"floor_heating": "heating", "auto": "hot_water_cooling"}

# Retry-enabled session for all API calls
_session = requests.Session()
_retry = Retry(total=3, backoff_factor=1, allowed_methods=None,
               status_forcelist=[502, 503, 504])
_session.mount("http://", HTTPAdapter(max_retries=_retry))
_session.mount("https://", HTTPAdapter(max_retries=_retry))


def _headers(api_key=None):
    """Build auth headers."""
    h = {}
    key = api_key if api_key is not None else API_KEY
    if key:
        h["X-API-Key"] = key
    return h


def _get(path, **kwargs):
    """Authenticated GET helper."""
    return _session.get(f"{BASE_URL}{path}", headers=_headers(), timeout=10, **kwargs)


def _put(path, json=None, data=None, **kwargs):
    """Authenticated PUT helper."""
    return _session.put(
        f"{BASE_URL}{path}", headers=_headers(), json=json, data=data, timeout=10, **kwargs
    )


def _patch(path, json=None, **kwargs):
    """Authenticated PATCH helper."""
    return _session.patch(f"{BASE_URL}{path}", headers=_headers(), json=json, timeout=10, **kwargs)


def _post(path, json=None, **kwargs):
    """Authenticated POST helper."""
    return _session.post(f"{BASE_URL}{path}", headers=_headers(), json=json, timeout=10, **kwargs)


def _delete(path, **kwargs):
    """Authenticated DELETE helper."""
    return _session.delete(f"{BASE_URL}{path}", headers=_headers(), timeout=10, **kwargs)


def _inject_demo(fields: dict):
    """Inject demo field values via PATCH /api/heatpump/demo."""
    r = _patch("/api/heatpump/demo", json=fields)
    assert r.status_code == 200, f"Demo inject failed: {r.text}"
    data = r.json()
    assert data["success"], f"Demo inject not successful: {data}"
    return data


def _inject_fault(code: str, active: bool = True):
    """Inject/clear a fault by its Macon code via POST /api/test/inject-fault.

    The (code -> register,bit) mapping is owned by the arctic-macon library so
    tests never hardcode bit positions. A code such as E28/E05 maps to two
    sites; the response reports sites_written.
    """
    r = _post("/api/test/inject-fault", json={"code": code, "active": active})
    assert r.status_code == 200, f"Inject fault failed: {r.text}"
    data = r.json()
    assert data["success"], f"Inject fault not successful: {data}"
    return data


def _clear_faults():
    """Clear all active faults atomically via POST /api/test/clear-faults."""
    r = _post("/api/test/clear-faults")
    assert r.status_code == 200, f"Clear faults failed: {r.text}"
    return r.json()


def _wait_json(path, predicate, description, timeout=5.0, poll=0.1, required=True):
    """Poll GET ``path`` until ``predicate(json)`` is truthy; return that JSON.

    Replaces a fixed sleep after a demo/fault injection: rather than
    guessing a propagation delay, wait for the observable result. Some demo
    fields (component/setpoint values via ``setDemoField``) are applied on the
    demo-sync task's ~500ms tick, not synchronously, which is why the old code
    slept ~1s; polling for the expected condition is both faster (returns as
    soon as it propagates) and race-free (no fixed guess that can be too short
    on a loaded device). Exceptions (e.g. a transient HTTP error) are treated
    as "not ready yet". On timeout, raises ``AssertionError`` naming what it
    waited for and the last response — unless ``required=False`` (best-effort
    teardown), in which case the last response is returned.
    """
    deadline = time.monotonic() + timeout
    last = None
    while True:
        try:
            last = _get(path).json()
            if predicate(last):
                return last
        except Exception:
            pass
        if time.monotonic() >= deadline:
            if required:
                raise AssertionError(
                    f"Timed out after {timeout:.0f}s waiting for {description}; "
                    f"last response={last}"
                )
            return last
        time.sleep(poll)


# ── Fixtures ─────────────────────────────────────────────────────────────


@pytest.fixture(scope="module", autouse=True)
def _check_prerequisites():
    """Verify device is reachable, demo mode is on, and API key is set."""
    if not API_KEY:
        pytest.skip("ARCTIC_API_KEY not set")
    last_err = None
    for attempt in range(3):
        try:
            r = _get("/api/health")
            r.raise_for_status()
            break
        except Exception as e:
            last_err = e
            if attempt < 2:
                time.sleep(2)
    else:
        pytest.skip(f"Device not reachable at {BASE_URL}: {last_err}")

    # Verify demo mode is enabled
    r = _get("/api/heatpump/status")
    if r.status_code == 401:
        pytest.skip("API auth required but key not accepted")
    data = r.json()
    if not data.get("demo_mode"):
        pytest.skip("Demo mode not enabled on device")


# ── Heat Pump Status ─────────────────────────────────────────────────────


class TestHeatpumpStatus:
    """GET /api/heatpump/status — verify response structure and values."""

    def test_status_returns_200(self):
        r = _get("/api/heatpump/status")
        assert r.status_code == 200

    def test_status_has_required_fields(self):
        """All documented top-level fields must be present."""
        r = _get("/api/heatpump/status")
        data = r.json()
        for field in [
            "connected", "demo_mode", "unit_on", "mode", "operation", "defrosting",
            "compressor", "fans", "fan_speed", "pump", "aux_heater",
            "temperatures", "setpoints", "readings", "has_error", "error",
        ]:
            assert field in data, f"Missing field: {field}"

    def test_status_demo_mode_flag(self):
        """demo_mode should be true when demo mode is active."""
        data = _get("/api/heatpump/status").json()
        assert data["demo_mode"] is True

    def test_status_connected_in_demo(self):
        """connected should be true in demo mode."""
        data = _get("/api/heatpump/status").json()
        assert data["connected"] is True

    def test_status_mode_is_valid_string(self):
        data = _get("/api/heatpump/status").json()
        assert data["mode"] in REPORTED_MODES + ["unknown"]
        assert data["operation"] in [
            "off", "idle", "heating", "cooling", "defrost", "fault", "unknown"
        ]

    def test_status_temperatures_structure(self):
        """temperatures object must have all 9 temp fields."""
        data = _get("/api/heatpump/status").json()
        temps = data["temperatures"]
        for key in ["tank", "outlet", "inlet", "outdoor", "discharge",
                     "suction", "outdoor_coil", "indoor_coil", "ipm"]:
            assert key in temps, f"Missing temperature: {key}"
            assert isinstance(temps[key], (int, float)), f"{key} not numeric"

    def test_status_trends_structure(self):
        """trends gives the direction of tank/outlet/inlet for the home arrows."""
        data = _get("/api/heatpump/status").json()
        trends = data["trends"]
        for key in ["tank", "outlet", "inlet"]:
            assert trends.get(key) in ("rising", "falling", "steady", "unknown"), \
                f"trends.{key} = {trends.get(key)!r}"
        """setpoints object must have cooling, heating, hot_water."""
        data = _get("/api/heatpump/status").json()
        sp = data["setpoints"]
        for key in ["cooling", "heating", "hot_water"]:
            assert key in sp, f"Missing setpoint: {key}"
            assert isinstance(sp[key], (int, float)), f"{key} not numeric"

    def test_status_readings_structure(self):
        """readings object must have all documented fields."""
        data = _get("/api/heatpump/status").json()
        readings = data["readings"]
        for key in ["compressor_freq", "fan_rpm", "ac_voltage", "ac_current",
                     "dc_voltage",
                     "primary_eev", "aux_eev", "power_consumption"]:
            assert key in readings, f"Missing reading: {key}"

    def test_status_boolean_fields_are_bools(self):
        """Boolean fields must actually be booleans."""
        data = _get("/api/heatpump/status").json()
        for field in ["connected", "demo_mode", "unit_on", "defrosting",
                       "compressor", "fans", "pump", "aux_heater", "has_error"]:
            assert isinstance(data[field], bool), f"{field} is not a boolean"

    def test_status_error_null_when_no_error(self):
        """error should be null when has_error is false."""
        # Clear errors first
        _clear_faults()
        data = _wait_json("/api/heatpump/status", lambda d: d["has_error"] is False,
                          "faults to clear")
        if not data["has_error"]:
            assert data["error"] is None

    def test_status_fan_speed_range(self):
        """fan_speed should be 0-3."""
        data = _get("/api/heatpump/status").json()
        assert 0 <= data["fan_speed"] <= 3


# ── Raw register diagnostics ─────────────────────────────────────────────


class TestRawRegisterDiagnostics:
    """GET /api/heatpump/raw and /api/heatpump/windows.

    Production, read-only diagnostics used to snapshot every register (decoded
    or not) around field faults. They must answer with the documented shape for
    an authenticated client, refuse anonymous ones, and stay GET-only.
    """

    def test_raw_registers_shape(self):
        r = _get("/api/heatpump/raw")
        assert r.status_code == 200, r.text
        assert r.headers.get("Content-Type", "").startswith("application/json")
        data = r.json()
        assert isinstance(data["now_ms"], int) and data["now_ms"] > 0
        assert isinstance(data["external_feed"], bool)
        assert isinstance(data["base"], int) and data["base"] >= 0
        regs = data["regs"]
        assert isinstance(regs, list)
        # The controller always holds the whole register window, so the
        # snapshot is never empty and count matches what was streamed.
        assert data["count"] == len(regs) > 0
        assert all(isinstance(v, int) and 0 <= v <= 0xFFFF for v in regs)

    def test_observed_windows_shape(self):
        r = _get("/api/heatpump/windows")
        assert r.status_code == 200, r.text
        assert r.headers.get("Content-Type", "").startswith("application/json")
        data = r.json()
        assert isinstance(data["now_ms"], int) and data["now_ms"] > 0
        windows = data["windows"]
        assert isinstance(windows, list)
        assert data["count"] == len(windows) <= 64
        for w in windows:
            assert set(w) >= {"addr", "len", "known", "hits", "last_ms", "payload"}
            assert isinstance(w["known"], bool)
            assert w["hits"] >= 1
            # last_ms and now_ms share the uptime clock.
            assert w["last_ms"] <= data["now_ms"]
            assert len(w["payload"]) <= 64
            assert all(isinstance(b, int) and 0 <= b <= 0xFF for b in w["payload"])

    @pytest.mark.parametrize("path", ["/api/heatpump/raw", "/api/heatpump/windows"])
    def test_requires_auth(self, path):
        r = _session.get(f"{BASE_URL}{path}", timeout=10)
        assert r.status_code == 401, f"{path} answered {r.status_code} without auth"

    @pytest.mark.parametrize("path", ["/api/heatpump/raw", "/api/heatpump/windows"])
    def test_rejects_wrong_api_key(self, path):
        r = _session.get(f"{BASE_URL}{path}", headers=_headers("0" * 32), timeout=10)
        assert r.status_code == 401, f"{path} answered {r.status_code} to a wrong key"

    @pytest.mark.parametrize("path", ["/api/heatpump/raw", "/api/heatpump/windows"])
    def test_read_only(self, path):
        r = _session.post(f"{BASE_URL}{path}", headers=_headers(), json={}, timeout=10)
        assert r.status_code == 405, f"POST {path} answered {r.status_code}"


# ── Demo Mode Injection ──────────────────────────────────────────────────


class TestDemoModeInjection:
    """PATCH /api/heatpump/demo — inject values and verify in status."""

    def test_inject_temperature(self):
        """Injecting water_tank_temp should be reflected in status."""
        _inject_demo({"water_tank_temp": 77})
        data = _wait_json("/api/heatpump/status",
                          lambda d: d["temperatures"]["tank"] == 77,
                          "tank temp to reflect 77")
        assert data["temperatures"]["tank"] == 77

    def test_inject_multiple_temperatures(self):
        """Inject multiple temperatures at once."""
        _inject_demo({
            "water_tank_temp": 50,
            "outlet_water_temp": 48,
            "inlet_water_temp": 35,
            "outdoor_ambient_temp": 22,
        })
        data = _wait_json("/api/heatpump/status",
                          lambda d: d["temperatures"]["tank"] == 50,
                          "injected temperatures to reflect")
        temps = data["temperatures"]
        assert temps["tank"] == 50
        assert temps["outlet"] == 48
        assert temps["inlet"] == 35
        assert temps["outdoor"] == 22

    def test_inject_compressor_readings(self):
        """Inject compressor freq and fan speed and verify in readings."""
        # fan_speed is the fan RPM (raw ×10). 450 RPM falls in the
        # "medium" bucket (300..599 => 2 bars).
        _inject_demo({"compressor_freq": 75, "fan_speed": 450})
        data = _wait_json("/api/heatpump/status",
                          lambda d: d["readings"]["compressor_freq"] == 75,
                          "compressor readings to reflect")
        assert data["readings"]["compressor_freq"] == 75
        assert data["readings"]["fan_rpm"] == 450

    def test_inject_electrical_readings(self):
        """Inject voltage/current and verify they are reflected in status."""
        # Demo fields are expressed in NATURAL units; the macon library applies
        # any wire scaling internally. AC voltage is in volts, current in amps.
        _inject_demo({"ac_voltage": 230, "ac_current": 50})
        data = _wait_json("/api/heatpump/status",
                          lambda d: d["readings"]["ac_voltage"] == 230,
                          "electrical readings to reflect")
        assert data["readings"]["ac_voltage"] == 230
        assert data["readings"]["ac_current"] == 50
        # power_consumption is sourced from the unit's real-time power reading,
        # not derived from V*I, so it is reported independently.
        assert isinstance(data["readings"]["power_consumption"], (int, float))

    def test_inject_setpoints(self):
        """Injecting setpoint registers should be reflected in status."""
        _inject_demo({
            "cooling_setpoint": 24,
            "heating_setpoint": 40,
            "hot_water_setpoint": 48,
        })
        data = _wait_json("/api/heatpump/status",
                          lambda d: d["setpoints"]["cooling"] == 24,
                          "setpoints to reflect")
        assert data["setpoints"]["cooling"] == 24
        assert data["setpoints"]["heating"] == 40
        assert data["setpoints"]["hot_water"] == 48

    def test_inject_errors(self):
        """Injecting a fault should set has_error and error string."""
        _clear_faults()
        _inject_fault("E19")  # inlet water temp sensor
        data = _wait_json("/api/heatpump/status", lambda d: d["has_error"] is True,
                          "E19 fault to set has_error")
        assert data["has_error"] is True
        assert data["error"] is not None

    def test_clear_errors(self):
        """Clearing faults should clear error state."""
        _clear_faults()
        data = _wait_json("/api/heatpump/status", lambda d: d["has_error"] is False,
                          "faults to clear")
        assert data["has_error"] is False
        assert data["error"] is None

    def test_inject_unit_on_off(self):
        """Injecting unit_on field controls power state."""
        _inject_demo({"unit_on": 1})
        data = _wait_json("/api/heatpump/status", lambda d: d["unit_on"] is True,
                          "unit_on=1 to reflect")
        assert data["unit_on"] is True

        _inject_demo({"unit_on": 0})
        data = _wait_json("/api/heatpump/status", lambda d: d["unit_on"] is False,
                          "unit_on=0 to reflect")
        assert data["unit_on"] is False

    def test_inject_working_mode(self):
        """Injecting working_mode changes reported mode."""
        modes = {0: "cooling", 1: "heating", 2: "freeze_protection", 3: "mode_3", 4: "mode_4",
                 5: "hot_water", 6: "hot_water_cooling"}
        for mode_val, mode_name in modes.items():
            _inject_demo({"working_mode": mode_val})
            data = _wait_json("/api/heatpump/status",
                              lambda d, m=mode_name: d["mode"] == m,
                              f"working_mode {mode_val} to report {mode_name}")
            assert data["mode"] == mode_name, f"Expected {mode_name} for value {mode_val}, got {data['mode']}"

    def test_inject_unknown_field_fails(self):
        """Injecting an unknown field should report failure."""
        r = _patch("/api/heatpump/demo", json={"nonexistent_field": 42})
        assert r.status_code == 200
        data = r.json()
        assert data["failed"] > 0

    def test_inject_non_numeric_value_fails(self):
        """Non-numeric values should be rejected."""
        r = _patch("/api/heatpump/demo", json={"water_tank_temp": "hot"})
        assert r.status_code == 200
        data = r.json()
        assert data["failed"] > 0

    def test_demo_not_available_when_disabled(self):
        """If demo mode were disabled, PATCH should return 403."""
        # We can't actually disable demo mode in these tests because
        # other tests depend on it. Just verify the endpoint exists.
        r = _patch("/api/heatpump/demo", json={"water_tank_temp": 30})
        assert r.status_code in (200, 403)


class TestDemoFaultControlViaDemoEndpoint:
    """PATCH /api/heatpump/demo — opaque fault control on the production path.

    Faults are set/cleared by their canonical OEM code through the always-on
    demo endpoint (no CONFIG_TEST_ENDPOINTS build required). The code ->
    register/bit mapping is owned by the arctic-macon library, so no protocol
    knowledge is exposed on the wire.
    """

    def teardown_method(self):
        # Leave the device with no active faults for subsequent tests.
        _inject_demo({"clear_faults": 1})
        _wait_json("/api/heatpump/status", lambda d: d["has_error"] is False,
                   "faults cleared (teardown)", timeout=3, required=False)

    def test_set_fault_by_code(self):
        """{"fault:P02": 1} activates the high-pressure fault."""
        _inject_demo({"clear_faults": 1})
        _inject_demo({"fault:P02": 1})
        errors = _wait_json("/api/heatpump/errors",
                            lambda d: "P02" in [e["code"] for e in d["active"]],
                            "P02 to appear in active errors")
        assert _get("/api/heatpump/status").json()["has_error"] is True
        codes = [e["code"] for e in errors["active"]]
        assert "P02" in codes

    def test_clear_single_fault_by_code(self):
        """{"fault:P02": 0} clears only that fault, leaving others active."""
        _inject_demo({"clear_faults": 1})
        _inject_demo({"fault:P02": 1, "fault:E19": 1})
        _wait_json("/api/heatpump/errors",
                   lambda d: {"P02", "E19"} <= {e["code"] for e in d["active"]},
                   "P02+E19 to become active")
        _inject_demo({"fault:P02": 0})
        errors = _wait_json(
            "/api/heatpump/errors",
            lambda d: "P02" not in {e["code"] for e in d["active"]}
            and "E19" in {e["code"] for e in d["active"]},
            "P02 to clear while E19 remains",
        )
        codes = [e["code"] for e in errors["active"]]
        assert "P02" not in codes
        assert "E19" in codes

    def test_clear_all_faults(self):
        """{"clear_faults": 1} clears every active fault."""
        _inject_demo({"fault:P02": 1, "fault:E19": 1})
        _wait_json("/api/heatpump/errors",
                   lambda d: {"P02", "E19"} <= {e["code"] for e in d["active"]},
                   "P02+E19 to become active")
        _inject_demo({"clear_faults": 1})
        _wait_json("/api/heatpump/errors", lambda d: d["error_count"] == 0,
                   "all faults to clear")
        assert _get("/api/heatpump/status").json()["has_error"] is False
        assert _get("/api/heatpump/errors").json()["error_count"] == 0

    def test_unknown_fault_code_reports_failure(self):
        """An unknown fault code is reported as failed, not silently applied."""
        r = _patch("/api/heatpump/demo", json={"fault:ZZ99": 1})
        assert r.status_code == 200
        assert r.json()["failed"] > 0

    def test_fault_key_non_numeric_value_fails(self):
        """A non-numeric value for a fault key is rejected."""
        r = _patch("/api/heatpump/demo", json={"fault:P02": "on"})
        assert r.status_code == 200
        assert r.json()["failed"] > 0


# ── Component State Manipulation ─────────────────────────────────────────
#
# The unit's run-state is decoded natively by arctic-macon from the real Tuya
# registers — there is no fictional "status1" bitfield any more. Component
# flags map to:
#   compressor -> compressor_freq > 0
#   fans       -> fan_on icon bit; fan_speed sets level
#   pump       -> pump_on status bit
#   aux_heater -> not currently mapped from any Tuya register (always false)
# We drive each via the named demo fields so tests never touch raw bit layout.

# fan_speed is the fan RPM (raw ×10). getFanSpeedLevel buckets it as a
# percentage of the library-provided max (fan_speed_max = 1000 RPM):
#   0 -> 0, <33% -> 1, 33..65% -> 2, >=66% -> 3. Demo values below are RPM.
_FAN_OFF, _FAN_LOW, _FAN_MED, _FAN_HIGH = 0, 200, 450, 700


class TestComponentStateManipulation:
    """Drive component demo fields and verify component flags in status."""

    def _read(self, predicate, description):
        """Wait for the component status to settle to the expected condition.

        Demo component fields (compressor_freq/fan_speed/pump_on/…) are applied
        on the demo-sync task's ~500ms tick, not synchronously, so poll for the
        expected observable state instead of sleeping a fixed interval.
        """
        return _wait_json("/api/heatpump/status", predicate, description)

    def _all_off(self):
        _inject_demo({"compressor_freq": 0, "fan_on": 0, "fan_speed": 0,
                      "pump_on": 0})

    def test_all_components_off(self):
        """No components driven → all flags false, fan_speed=0."""
        self._all_off()
        data = self._read(
            lambda d: not d["compressor"] and not d["fans"]
            and d["fan_speed"] == 0 and not d["pump"],
            "all components off",
        )
        assert data["compressor"] is False
        assert data["fans"] is False
        assert data["fan_speed"] == 0
        assert data["pump"] is False
        assert data["aux_heater"] is False

    def test_compressor_only(self):
        """compressor_freq>0 → compressor=true, others false."""
        self._all_off()
        _inject_demo({"compressor_freq": 60})
        data = self._read(lambda d: d["compressor"] is True, "compressor on")
        assert data["compressor"] is True
        assert data["fans"] is False
        assert data["pump"] is False
        assert data["aux_heater"] is False

    def test_water_pump_only(self):
        """pump_on → pump=true, others false."""
        self._all_off()
        _inject_demo({"pump_on": 1})
        data = self._read(lambda d: d["pump"] is True, "pump on")
        assert data["pump"] is True
        assert data["compressor"] is False
        assert data["fans"] is False
        assert data["aux_heater"] is False

    @pytest.mark.skip(reason="Backup/aux heater is not mapped from any Tuya "
                             "register yet; always false. See sun-peaks TODO "
                             "(fan/aux-heater register rework).")
    def test_backup_heater_only(self):
        """aux_heater has no register mapping today — skipped until one exists."""

    def test_fan_speed_low(self):
        """fan_on + low fan_speed → fans=true, fan_speed=1."""
        self._all_off()
        _inject_demo({"fan_on": 1, "fan_speed": _FAN_LOW})
        data = self._read(lambda d: d["fans"] and d["fan_speed"] == 1, "fan low")
        assert data["fans"] is True
        assert data["fan_speed"] == 1

    def test_fan_speed_medium(self):
        """fan_on + medium fan_speed → fans=true, fan_speed=2."""
        self._all_off()
        _inject_demo({"fan_on": 1, "fan_speed": _FAN_MED})
        data = self._read(lambda d: d["fans"] and d["fan_speed"] == 2, "fan medium")
        assert data["fans"] is True
        assert data["fan_speed"] == 2

    def test_fan_speed_high(self):
        """fan_on + high fan_speed → fans=true, fan_speed=3."""
        self._all_off()
        _inject_demo({"fan_on": 1, "fan_speed": _FAN_HIGH})
        data = self._read(lambda d: d["fans"] and d["fan_speed"] == 3, "fan high")
        assert data["fans"] is True
        assert data["fan_speed"] == 3

    def test_all_components_on(self):
        """All mappable components driven on at once."""
        _inject_demo({"unit_on": 1, "compressor_freq": 60, "fan_on": 1,
                      "fan_speed": _FAN_HIGH, "pump_on": 1})
        data = self._read(
            lambda d: d["compressor"] and d["fans"] and d["fan_speed"] == 3
            and d["pump"],
            "all components on",
        )
        assert data["compressor"] is True
        assert data["fans"] is True
        assert data["fan_speed"] == 3
        assert data["pump"] is True

    def test_restore_demo_default(self):
        """Restore the default demo running state after manipulation tests."""
        _inject_demo({"unit_on": 1, "compressor_freq": 60, "fan_on": 1,
                      "fan_speed": _FAN_MED, "pump_on": 1})
        data = self._read(
            lambda d: d["compressor"] and d["fans"] and d["fan_speed"] == 2
            and d["pump"],
            "demo default running state",
        )
        assert data["compressor"] is True
        assert data["fans"] is True
        assert data["fan_speed"] == 2  # medium
        assert data["pump"] is True


# ── Heat Pump Control ─────────────────────────────────────────────────────


class TestHeatpumpPower:
    """PUT /api/heatpump/power — power on/off control."""

    def test_power_on(self):
        r = _put("/api/heatpump/power", json={"on": True})
        assert r.status_code == 200
        data = r.json()
        assert data["success"] is True
        assert data["on"] is True
        assert "demo_mode" in data

    def test_power_off(self):
        r = _put("/api/heatpump/power", json={"on": False})
        assert r.status_code == 200
        data = r.json()
        assert data["success"] is True
        assert data["on"] is False

    def test_power_missing_field(self):
        """Missing 'on' field should return 400."""
        r = _put("/api/heatpump/power", json={})
        assert r.status_code == 400

    def test_power_invalid_type(self):
        """Non-boolean 'on' should return 400."""
        r = _put("/api/heatpump/power", json={"on": "maybe"})
        assert r.status_code == 400

    def test_status_advertises_power_control(self):
        """Demo mode can switch the unit, and says so (#433)."""
        data = _get("/api/heatpump/status").json()
        assert data["power_control"] is True


# A refused write must not be retried by the shared session (it retries 502/503).
_plain = requests.Session()


def _put_once(path, json=None, data=None, api_key=None):
    return _plain.put(f"{BASE_URL}{path}", headers=_headers(api_key), json=json,
                      data=data, timeout=15)


def _set_power_hooks(unsupported=None, write_fails=None):
    fields = {}
    if unsupported is not None:
        fields["power_unsupported"] = 1 if unsupported else 0
    if write_fails is not None:
        fields["writes_fail"] = 1 if write_fails else 0
    r = _post("/api/test/set-demo-field", json=fields)
    assert r.status_code == 200, r.text
    assert r.json()["success"] is True, r.text


class TestHeatpumpPowerRefused:
    """#433: a power write that can't or didn't happen is never a 200.

    HP2's web Power off silently "succeeded" because the handler answered
    200 {success:false} in master mode. The test-firmware hooks force the two
    refusal paths on the demo bench controller.
    """

    @pytest.fixture(autouse=True)
    def _reset_hooks(self):
        yield
        _set_power_hooks(unsupported=False, write_fails=False)

    def test_unavailable_is_409_with_reason_and_capability_false(self):
        before = _get("/api/heatpump/status").json()["unit_on"]
        _set_power_hooks(unsupported=True)
        status = _get("/api/heatpump/status").json()
        assert status["power_control"] is False
        r = _put_once("/api/heatpump/power", json={"on": not before})
        assert r.status_code == 409, r.text
        assert r.json()["error"].startswith("Power control isn't available on this unit.")
        assert _get("/api/heatpump/status").json()["unit_on"] == before

    def test_rejected_write_is_502_and_state_unchanged(self):
        before = _get("/api/heatpump/status").json()["unit_on"]
        _set_power_hooks(write_fails=True)
        assert _get("/api/heatpump/status").json()["power_control"] is True
        r = _put_once("/api/heatpump/power", json={"on": not before})
        assert r.status_code == 502, r.text
        assert r.json()["error"] == "The heat pump didn't accept the power command."
        assert _get("/api/heatpump/status").json()["unit_on"] == before


class TestControlWritesRefused:
    """#433: every web control write the unit refuses answers 502 with a reason
    and changes nothing. Before, mode, setpoints and advanced parameters
    answered 200 {success:false}, which the web UI showed as saved."""

    @pytest.fixture(autouse=True)
    def _reset_hooks(self):
        yield
        _set_power_hooks(write_fails=False)

    def test_mode_refused_is_502_and_mode_unchanged(self):
        before = _get("/api/heatpump/status").json()["mode"]
        target = "cooling" if before != "cooling" else "heating"
        _set_power_hooks(write_fails=True)
        r = _put_once("/api/heatpump/mode", json={"mode": target})
        assert r.status_code == 502, r.text
        assert r.json()["error"] == "The heat pump didn't accept the change."
        assert _get("/api/heatpump/status").json()["mode"] == before

    @pytest.mark.parametrize("key", ["cooling", "heating", "hot_water"])
    def test_setpoint_refused_is_502_and_setpoint_unchanged(self, key):
        before = _get("/api/heatpump/status").json()["setpoints"][key]
        _set_power_hooks(write_fails=True)
        r = _put_once("/api/heatpump/setpoints", json={key: before + 1})
        assert r.status_code == 502, r.text
        body = r.json()
        assert body["success"] is False
        assert body["error"] == "The heat pump didn't accept the change."
        assert _get("/api/heatpump/status").json()["setpoints"][key] == before

    def test_advanced_refused_is_502_and_value_unchanged(self):
        params = _get("/api/heatpump/advanced").json()["params"]
        key, param = next((k, p) for k, p in params.items()
                          if p.get("writable") and not p.get("sign_flag")
                          and not p.get("options") and p["max"] > p["min"])
        before = param["value"]
        target = param["min"] if before != param["min"] else param["max"]
        _set_power_hooks(write_fails=True)
        r = _put_once(f"/api/heatpump/advanced/{key}", data=str(target))
        assert r.status_code == 502, r.text
        assert r.json()["error"] == "The heat pump didn't accept the change."
        assert _get(f"/api/heatpump/advanced/{key}").json()["value"] == before


WRITE_UNAVAILABLE = ("This controller is set up to monitor only, so it can't change the "
                     "heat pump's settings. Use the heat pump's own controller instead.")


def _set_passive(on: bool):
    r = _post("/api/test/set-demo-field", json={"force_passive": 1 if on else 0})
    assert r.status_code == 200, r.text
    assert r.json()["success"] is True, r.text


class TestPassiveWritesRefused:
    """#433 review: with demo off and no active master (LISTEN), the controller
    sends nothing. Mode, setpoints and advanced parameters used to update the
    local image and answer success; now each is a 409 and nothing changes.
    The test-firmware ``force_passive`` hook gives the demo bench that mode."""

    @pytest.fixture(autouse=True)
    def _passive(self):
        _set_passive(True)
        yield
        _set_passive(False)

    def test_mode_is_409_and_unchanged(self):
        before = _get("/api/heatpump/status").json()["mode"]
        target = "cooling" if before != "cooling" else "heating"
        r = _put_once("/api/heatpump/mode", json={"mode": target})
        assert r.status_code == 409, r.text
        assert r.json()["error"] == WRITE_UNAVAILABLE
        assert _get("/api/heatpump/status").json()["mode"] == before

    @pytest.mark.parametrize("key", ["cooling", "heating", "hot_water"])
    def test_setpoint_is_409_and_unchanged(self, key):
        before = _get("/api/heatpump/status").json()["setpoints"][key]
        r = _put_once("/api/heatpump/setpoints", json={key: before + 1})
        assert r.status_code == 409, r.text
        assert r.json()["error"] == WRITE_UNAVAILABLE
        assert _get("/api/heatpump/status").json()["setpoints"][key] == before

    def test_advanced_is_409_and_unchanged(self):
        params = _get("/api/heatpump/advanced").json()["params"]
        key, param = next((k, p) for k, p in params.items()
                          if p.get("writable") and not p.get("sign_flag")
                          and not p.get("options") and p["max"] > p["min"])
        before = param["value"]
        target = param["min"] if before != param["min"] else param["max"]
        r = _put_once(f"/api/heatpump/advanced/{key}", data=str(target))
        assert r.status_code == 409, r.text
        assert r.json()["error"] == WRITE_UNAVAILABLE
        assert _get(f"/api/heatpump/advanced/{key}").json()["value"] == before

    def test_power_is_409_and_capability_false(self):
        status = _get("/api/heatpump/status").json()
        assert status["power_control"] is False
        r = _put_once("/api/heatpump/power", json={"on": not status["unit_on"]})
        assert r.status_code == 409, r.text
        assert r.json()["error"].startswith("Power control isn't available on this unit.")
        assert _get("/api/heatpump/status").json()["unit_on"] == status["unit_on"]


class TestHeatpumpRawWrite:
    """PUT /api/heatpump/raw-write — admin single-register write (#433).

    The demo bench has no bus, so every well-formed, allowlisted request ends
    at 409 (not the bus master). Validation, auth and the allowlist all run
    before that check, so they are fully covered here; the ACK/re-read path is
    covered by the native test_raw_write_diag and the RS-485 bench.
    """

    def test_requires_api_key(self):
        r = _plain.put(f"{BASE_URL}/api/heatpump/raw-write", json={"addr": 36, "value": 0},
                       timeout=10)
        assert r.status_code == 401

    def test_wrong_api_key(self):
        r = _put_once("/api/heatpump/raw-write", json={"addr": 36, "value": 0},
                      api_key="not-the-key")
        assert r.status_code == 401

    @pytest.mark.parametrize("path", ["/api/heatpump/raw-write",
                                      "/api/heatpump/diag/pause-polling"])
    def test_oversized_body_gets_413_not_a_reset(self, path):
        # The rejected body is drained (bounded) before the reply, so the
        # client sees the 413 rather than a TCP reset; same for a 401.
        body = '{"addr": 36, "value": 1, "pad": "' + "x" * 1000 + '"}'
        r = _put_once(path, data=body)
        assert r.status_code == 413, r.text
        r = _put_once(path, data=body, api_key="not-the-key")
        assert r.status_code == 401, r.text

    @pytest.mark.parametrize("path,body", [
        ("/api/heatpump/raw-write", {"addr": 36, "value": 1, "extra": 1}),
        ("/api/heatpump/raw-write", [36, 1]),
        ("/api/heatpump/diag/pause-polling", {"seconds": 20, "extra": 1}),
        ("/api/heatpump/diag/pause-polling", [20]),
    ])
    def test_unknown_key_or_non_object_is_400(self, path, body):
        # Closed schema (additionalProperties: false): refused before the
        # master check, so the bench gets 400 rather than 409.
        r = _put_once(path, json=body)
        assert r.status_code == 400, r.text
        assert r.json()["error"] in ("Unknown field in request body",
                                     "Request body must be a JSON object")

    @pytest.mark.parametrize("path", ["/api/heatpump/raw-write",
                                      "/api/heatpump/diag/pause-polling"])
    def test_413_after_drain_keeps_connection_open(self, path):
        # A body up to 4096 bytes is drained, so the SAME keep-alive socket
        # serves the next request (openapi 413 description). Transport follows
        # ARCTIC_URL (CI runs HTTPS). auto_open=0 stops http.client from
        # silently reconnecting, and the socket object and local port must be
        # unchanged after the second response.
        u = urllib.parse.urlsplit(BASE_URL)
        if u.scheme == "https":
            ctx = ssl.create_default_context()
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
            conn = http.client.HTTPSConnection(u.hostname, u.port or 443, timeout=15, context=ctx)
        else:
            conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=15)
        try:
            conn.connect()
            conn.auto_open = 0
            sock = conn.sock
            local = sock.getsockname()
            body = ('{"pad": "' + "x" * 1000 + '"}').encode()
            hdrs = {"Content-Type": "application/json", "X-API-Key": API_KEY or ""}
            conn.request("PUT", path, body=body, headers=hdrs)
            r = conn.getresponse()
            r.read()
            assert r.status == 413
            assert not r.will_close, "413 announced Connection: close"
            assert conn.sock is sock, "client dropped the socket after the 413"
            conn.request("GET", "/api/heatpump/status", headers=hdrs)
            r = conn.getresponse()
            r.read()
            assert r.status == 200
            assert conn.sock is sock and sock.getsockname() == local, "second request used a new socket"
        finally:
            conn.close()

    @pytest.mark.parametrize("addr", [0, 34, 38, 50, 56, 58, 107, 300])
    def test_address_outside_allowlist_is_400(self, addr):
        r = _put_once("/api/heatpump/raw-write", json={"addr": addr, "value": 0})
        assert r.status_code == 400, r.text
        assert "35, 36, 37 or 57" in r.json()["error"]

    @pytest.mark.parametrize("body", [
        {"addr": 36, "value": 256},
        {"addr": 36, "value": -1},
        {"addr": 36, "value": 1.5},
        {"addr": 36, "value": "0"},
        {"addr": "36", "value": 0},
        {"addr": -36, "value": 0},
        {"addr": 36},
        {"value": 0},
        {},
    ])
    def test_bad_body_is_400(self, body):
        r = _put_once("/api/heatpump/raw-write", json=body)
        assert r.status_code == 400, r.text
        assert r.json()["error"]

    def test_invalid_json_is_400(self):
        r = _put_once("/api/heatpump/raw-write", data="{not json")
        assert r.status_code == 400
        assert r.json()["error"] == "Invalid JSON"

    @pytest.mark.parametrize("addr", [35, 36, 37, 57])
    def test_not_master_is_409_and_nothing_logged(self, addr):
        r = _put_once("/api/heatpump/raw-write", json={"addr": addr, "value": 0})
        assert r.status_code == 409, r.text
        assert "bus master" in r.json()["error"]
        # Refused before the bus: no raw-write record (param_changed + diag).
        events = _get("/api/events?limit=5").json()["events"]
        assert all(e.get("diag") != "register_written" for e in events)


class TestHeatpumpMode:
    """PUT /api/heatpump/mode — operating mode control."""

    @pytest.mark.parametrize("mode", VALID_MODES)
    def test_set_valid_mode(self, mode):
        """Each valid mode should be accepted."""
        r = _put("/api/heatpump/mode", json={"mode": mode})
        assert r.status_code == 200
        data = r.json()
        assert data["success"] is True
        assert data["mode"] == mode

    @pytest.mark.parametrize("alias,mode", list(MODE_ALIASES.items()))
    def test_legacy_mode_alias(self, alias, mode):
        r = _put("/api/heatpump/mode", json={"mode": alias})
        assert r.status_code == 200
        assert r.json()["mode"] == mode

    @pytest.mark.parametrize("mode", ["turbo", "freeze_protection", "mode_2", "mode_3", "mode_4",
                                      "fan_coil_heating"])
    def test_invalid_mode_returns_400(self, mode):
        r = _put("/api/heatpump/mode", json={"mode": mode})
        assert r.status_code == 400

    def test_missing_mode_returns_400(self):
        r = _put("/api/heatpump/mode", json={})
        assert r.status_code == 400


class TestHeatpumpSetpoints:
    """PUT /api/heatpump/setpoints — temperature setpoint control."""

    def test_set_all_setpoints(self):
        r = _put("/api/heatpump/setpoints", json={
            "cooling": 18, "heating": 45, "hot_water": 55
        })
        assert r.status_code == 200
        data = r.json()
        assert data["success"] is True
        sp = data["setpoints"]
        assert sp["cooling"] == 18
        assert sp["heating"] == 45
        assert sp["hot_water"] == 55

    def test_set_single_setpoint(self):
        """Setting only one setpoint should work; others unchanged."""
        r = _put("/api/heatpump/setpoints", json={"cooling": 20})
        assert r.status_code == 200
        data = r.json()
        assert data["success"] is True
        assert data["setpoints"]["cooling"] == 20
        # heating and hot_water should not appear in response
        # (only set fields are returned)

    def test_empty_setpoints_returns_400(self):
        """No setpoint fields should return 400."""
        r = _put("/api/heatpump/setpoints", json={})
        assert r.status_code == 400


# ── Heat Pump Errors ──────────────────────────────────────────────────────


class TestHeatpumpErrors:
    """GET /api/heatpump/errors — error info and history."""

    def test_errors_response_structure(self):
        r = _get("/api/heatpump/errors")
        assert r.status_code == 200
        data = r.json()
        for field in ["demo_mode", "connected", "has_errors", "error_count",
                       "highest_severity", "active", "history"]:
            assert field in data, f"Missing field: {field}"

    def test_errors_with_no_active_errors(self):
        """When no errors injected, error_count should be 0."""
        _clear_faults()
        data = _wait_json("/api/heatpump/errors", lambda d: d["error_count"] == 0,
                          "error_count to reach 0")
        assert data["error_count"] == 0
        assert data["has_errors"] is False
        assert isinstance(data["active"], list)

    def test_errors_with_injected_error(self):
        """Injecting a fault should appear in active errors."""
        _clear_faults()
        _inject_fault("E19")
        data = _wait_json("/api/heatpump/errors", lambda d: d["has_errors"],
                          "injected E19 to propagate")
        assert data["has_errors"] is True
        assert data["error_count"] > 0
        assert len(data["active"]) > 0

        # Each active error should have expected fields
        err = data["active"][0]
        for field in ["code", "name", "description", "severity"]:
            assert field in err, f"Missing error field: {field}"

        # Clean up
        _clear_faults()
        _wait_json("/api/heatpump/errors", lambda d: d["error_count"] == 0,
                   "faults cleared (cleanup)", timeout=3, required=False)

    def test_error_severity_values(self):
        """highest_severity should be a valid severity string."""
        data = _get("/api/heatpump/errors").json()
        assert data["highest_severity"] in ["info", "warning", "error", "critical", "none"]

    def test_error_history_is_list(self):
        data = _get("/api/heatpump/errors").json()
        assert isinstance(data["history"], list)


# ── Heat Pump Parameters ─────────────────────────────────────────────────


class TestHeatpumpParams:
    """GET/PUT /api/heatpump/advanced — AP (advanced) parameter management."""

    def test_get_all_params(self):
        """GET /api/heatpump/advanced returns params object."""
        r = _get("/api/heatpump/advanced")
        assert r.status_code == 200
        data = r.json()
        assert "connected" in data
        assert "demo_mode" in data
        assert "params" in data
        assert isinstance(data["params"], dict)
        assert len(data["params"]) > 0

    def test_param_structure(self):
        """Each AP parameter should have the expected metadata fields."""
        data = _get("/api/heatpump/advanced").json()
        first_key = list(data["params"].keys())[0]
        param = data["params"][first_key]
        for field in ["ap", "value", "name", "unit", "min", "max", "category",
                      "temperature_kind", "read_only", "is_trigger", "writable"]:
            assert field in param, f"Missing param field: {field}"
        assert param["temperature_kind"] in ("none", "absolute", "differential")

    def test_temperature_parameters_expose_conversion_kind(self):
        data = _get("/api/heatpump/advanced").json()["params"]
        assert data["AP24"]["temperature_kind"] == "absolute"
        assert data["AP32"]["temperature_kind"] == "differential"
        assert data["AP42"]["temperature_kind"] == "differential"

    def test_param_keys_are_ap_prefixed(self):
        """Advanced-parameter keys are AP-prefixed (e.g. AP13)."""
        data = _get("/api/heatpump/advanced").json()
        for key in data["params"]:
            assert key.startswith("AP"), f"Unexpected key: {key}"

    def test_get_single_param_by_key(self):
        """GET /api/heatpump/advanced/:key returns a single parameter."""
        all_data = _get("/api/heatpump/advanced").json()
        key = list(all_data["params"].keys())[0]

        r = _get(f"/api/heatpump/advanced/{key}")
        assert r.status_code == 200
        data = r.json()
        assert data["key"] == key
        assert "ap" in data
        assert "value" in data

    def test_get_single_param_by_number(self):
        """Parameters can also be fetched by bare AP number (e.g. 13)."""
        all_data = _get("/api/heatpump/advanced").json()
        first_key = list(all_data["params"].keys())[0]
        ap = all_data["params"][first_key]["ap"]

        r = _get(f"/api/heatpump/advanced/{ap}")
        assert r.status_code == 200
        data = r.json()
        assert data["ap"] == ap

    def test_get_unknown_param_returns_404(self):
        r = _get("/api/heatpump/advanced/AP250")
        assert r.status_code == 404

    def test_set_param_value(self):
        """PUT /api/heatpump/advanced/:key sets the value (in demo mode)."""
        all_data = _get("/api/heatpump/advanced").json()
        # Pick a writable parameter (read-only/trigger params reject writes).
        writable = [(k, p) for k, p in all_data["params"].items() if p.get("writable")]
        if not writable:
            import pytest
            pytest.skip("No writable AP parameters available")
        key, param = writable[0]
        test_val = param["min"]

        r = _put(f"/api/heatpump/advanced/{key}", data=str(test_val))
        assert r.status_code == 200
        data = r.json()
        assert data["success"] is True
        assert data["value"] == test_val

    def test_set_param_out_of_range(self):
        """Setting a value outside min/max should return 400."""
        all_data = _get("/api/heatpump/advanced").json()
        writable = [(k, p) for k, p in all_data["params"].items() if p.get("writable")]
        if not writable:
            import pytest
            pytest.skip("No writable AP parameters available")
        key, param = writable[0]
        bad_val = param["max"] + 1000

        r = _put(f"/api/heatpump/advanced/{key}", data=str(bad_val))
        assert r.status_code == 400

    def test_glycol_loop_sign_flag(self):
        """AP40's sign is exposed as a "Glycol loop" toggle plus a magnitude."""
        p = _get("/api/heatpump/advanced/AP40").json()
        sf = p["sign_flag"]
        assert sf["name"] == "Glycol loop"
        assert (sf["on_label"], sf["off_label"]) == ("Glycol", "Water")
        assert (sf["magnitude_min"], sf["magnitude_max"]) == (1, 45)
        assert (sf["default"], sf["default_magnitude"]) == (False, 15)
        if p["value"] is not None:
            assert sf["value"] == (p["value"] < 0)
            assert sf["magnitude"] == abs(p["value"])
        assert "sign_flag" not in _get("/api/heatpump/advanced/AP29").json()

    def test_set_glycol_loop_by_flag_and_magnitude(self):
        """PUT {"flag","magnitude"} writes the signed value and logs both parts."""
        original = _get("/api/heatpump/advanced/AP40").json()["value"]
        assert original is not None, "AP40 unread (unit disconnected and not in demo mode)"
        try:
            r = _put("/api/heatpump/advanced/AP40", json={"flag": True, "magnitude": 3})
            assert r.status_code == 200, r.text
            assert r.json()["value"] == -3
            p = _get("/api/heatpump/advanced/AP40").json()
            assert p["value"] == -3
            assert (p["sign_flag"]["value"], p["sign_flag"]["magnitude"]) == (True, 3)
            events = _get("/api/events?limit=5").json()["events"]
            logged = [e for e in events if e["type"] == "param_changed" and e.get("param") == "AP40"]
            assert logged, events
            assert (logged[0]["to"], logged[0]["to_magnitude"], logged[0]["to_flag_label"]) == (-3, 3, "Glycol")

            # A magnitude of 0 can't carry the sign; JSON is only for sign-flag params.
            assert _put("/api/heatpump/advanced/AP40", json={"flag": True, "magnitude": 0}).status_code == 400
            assert _put("/api/heatpump/advanced/AP40", json={"flag": False, "magnitude": 46}).status_code == 400
            assert _put("/api/heatpump/advanced/AP40", json={"flag": "yes", "magnitude": 3}).status_code == 400
            assert _put("/api/heatpump/advanced/AP29", json={"flag": True, "magnitude": 3}).status_code == 400
        finally:
            _put("/api/heatpump/advanced/AP40", data=str(original))
