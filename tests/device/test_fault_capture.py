"""
Test: fault capture and telemetry v3 (#429)

On the 3.17 partition table the controller records every Macon register, one
frame per image refresh, from a few minutes before a fault to a few minutes
after it, and serves it as JSON in the /api/heatpump/raw shape. On the older
table (a unit that only took the OTA) the feature reports itself unavailable
with reason "partition_table" and everything else keeps working.

Windows are shrunk with POST /api/test/fault-capture-config (not persisted)
so a trip completes in seconds. The format, allocator, eviction, rate limit
and power-loss behaviour are covered natively in
main/tests/test_fault_capture.cpp.
"""

import os

import pytest
import requests
from device_client import DeviceClient

BASE = "/api/heatpump/fault-captures"
V3_KEYS = ("suc", "dis", "ipm", "hz", "fan", "eev", "eev2", "amps", "vdc")


def _plain(device: DeviceClient) -> requests.Session:
    """A session without the client's retry-on-503 adapter, so a 503 is seen."""
    s = requests.Session()
    s.verify = False
    s.headers.update({k: v for k, v in device.session.headers.items() if k == "X-API-Key"})
    return s


def _info(device: DeviceClient) -> dict:
    r = device.session.get(f"{device.base_url}/api/info", timeout=device.timeout)
    r.raise_for_status()
    return r.json()


def _list(device: DeviceClient) -> dict:
    """The capture list with every page's captures merged."""
    doc: dict = {}
    captures: list = []
    while True:
        r = device.session.get(f"{device.base_url}{BASE}",
                               params={"offset": len(captures), "limit": 64}, timeout=30)
        r.raise_for_status()
        page = r.json()
        doc = page
        captures += page["captures"]
        if not page["captures"] or len(captures) >= page["total"]:
            break
    doc["captures"] = captures
    return doc


def _config(device: DeviceClient, **knobs) -> dict:
    r = device.session.post(f"{device.base_url}/api/test/fault-capture-config", json=knobs,
                            timeout=device.timeout)
    assert r.status_code == 200, r.text
    return r.json()


def _wait_new_closed(device: DeviceClient, before: set, timeout: float) -> list:
    """Captures created since `before`, once none of them is still open."""
    found: list = []

    def done():
        new = [c for c in _list(device)["captures"] if c["id"] not in before]
        if new and not any(c["open"] for c in new):
            found[:] = new
            return True
        return False

    device.wait_until("new capture closed", done, timeout=timeout, poll=1.0)
    return found


def _settle(device: DeviceClient, **knobs) -> None:
    """End whatever episode earlier tests left behind (an open capture with
    the production post window would absorb this test's trip as a marker, and
    a latched or rate-limited code would suppress it), then wait until no
    capture is open."""
    _config(device, settle=True, close_grace_ms=0, **knobs)

    def none_open():
        return not any(c["open"] for c in _list(device)["captures"])

    device.wait_until("no capture open", none_open, timeout=30.0, poll=0.5)


@pytest.fixture
def capture_on(device: DeviceClient):
    info = _info(device)
    if info["history"]["geometry"] == "legacy_2m":
        pytest.skip("fault capture needs the new partition table (legacy table)")
    assert info["fault_capture"]["available"], info["fault_capture"]
    device.clear_all_faults()
    _settle(device)
    yield
    device.clear_all_faults()
    _settle(device)
    _config(device, reset=True)


def test_info_reports_partitions_history_and_capture_state(device: DeviceClient):
    info = _info(device)
    labels = [p["label"] for p in info["partitions"]]
    for label in ("nvs", "otadata", "ota_0", "ota_1", "coredump", "dbglog", "history"):
        assert label in labels, f"{label} missing from {labels}"
    hist = next(p for p in info["partitions"] if p["label"] == "history")
    geo = info["history"]["geometry"]
    if geo == "current":
        assert (hist["offset"], hist["size"]) == (0x910000, 0x6F0000)
        assert "reserved" not in labels
    else:
        assert geo == "legacy_2m", info["history"]
        assert (hist["offset"], hist["size"]) == (0x910000, 0x200000)
    assert info["history"]["telemetry_sectors"] > 0
    # 52-byte v3 records: ~9 days in the legacy 2 MB partition, >= 14 on the new table.
    assert info["history"]["telemetry_retention_days"] >= (14 if geo == "current" else 7)
    fc = info["fault_capture"]
    assert isinstance(fc["available"], bool)
    assert fc["gate"]
    assert info["ota"]["running_partition"].startswith("ota_")
    assert info["ota"]["image_state"] in ("valid", "undefined", "pending_verify", "new")


def test_legacy_table_reports_capture_unavailable(device: DeviceClient):
    info = _info(device)
    if info["history"]["geometry"] != "legacy_2m":
        pytest.skip("legacy-table check: device is on the current partition table")
    assert info["fault_capture"]["available"] is False
    assert info["fault_capture"]["reason"] == "partition_table"
    listing = _list(device)
    assert listing["available"] is False and listing["reason"] == "partition_table"
    assert listing["captures"] == []
    r = _plain(device).get(f"{device.base_url}{BASE}/1", timeout=device.timeout)
    assert r.status_code == 503
    assert r.json() == {"available": False, "reason": "partition_table"}


def test_telemetry_v3_fields_present(device: DeviceClient):
    samples: list = []

    def have_samples():
        r = device.session.get(f"{device.base_url}/api/heatpump/temperature-history", timeout=30)
        r.raise_for_status()
        samples[:] = r.json()["samples"]
        return bool(samples)

    device.wait_until("a telemetry sample", have_samples, timeout=45.0, poll=3.0)
    for s in samples[-5:]:
        for k in V3_KEYS:
            assert k in s, f"sample lacks {k}: {s}"


def test_download_rejects_bad_ids_and_needs_a_key(device: DeviceClient):
    s = _plain(device)
    assert s.get(f"{device.base_url}{BASE}/abc", timeout=device.timeout).status_code == 400
    assert s.get(f"{device.base_url}{BASE}/0", timeout=device.timeout).status_code == 400
    anon = requests.get(f"{device.base_url}{BASE}", verify=False, timeout=device.timeout)
    assert anon.status_code == 401
    if _info(device)["fault_capture"]["available"]:
        assert s.get(f"{device.base_url}{BASE}/999999", timeout=device.timeout).status_code == 404


def test_trip_is_recorded_before_and_after(device: DeviceClient, capture_on):
    cfg = _config(device, pre_s=5, post_s=8, keyframe_s=4, close_grace_ms=0, max_full_starts=100, quiet_s=1)
    assert (cfg["pre_s"], cfg["post_s"]) == (5, 8)
    before = {c["id"] for c in _list(device)["captures"]}
    # The pre-window ring fills continuously from the demo's image refreshes.
    device.inject_fault("P06", True)
    cap = _wait_new_closed(device, before, 45.0)[0]
    assert cap["code"] == "P06"
    assert cap["complete"] is True and cap["damaged"] is False
    assert cap["kind"] == "full"
    assert cap["frames"] >= 8, cap
    assert cap["bytes"] > 0

    r = device.session.get(f"{device.base_url}{BASE}/{cap['id']}", timeout=120)
    assert r.status_code == 200, r.text[:200]
    body = r.json()
    hdr = body["header"]
    assert hdr["code"] == "P06" and hdr["complete"] is True and hdr["open"] is False
    assert body["end"]["truncated"] is False
    frames = [f for f in body["frames"] if "regs" in f]
    markers = [f for f in body["frames"] if "marker" in f]
    assert any(m["marker"]["code"] == "P06" for m in markers), markers
    assert len(frames) == body["end"]["frames"] == cap["frames"]
    assert any(f["t_ms"] < 0 for f in frames), "no frames from before the trip"
    assert any(f["t_ms"] > 0 for f in frames), "no frames after the trip"
    t = [f["t_ms"] for f in body["frames"]]
    assert t == sorted(t), "frames out of order"
    for f in frames:
        assert f["count"] == len(f["regs"]) > 0
        assert isinstance(f["base"], int) and isinstance(f["mask"], int)


def test_repeat_trip_within_post_window_extends(device: DeviceClient, capture_on):
    _config(device, pre_s=3, post_s=10, keyframe_s=4, close_grace_ms=0, max_full_starts=100, quiet_s=1)
    before = {c["id"] for c in _list(device)["captures"]}
    device.inject_fault("P06", True)
    device.wait_until("capture open", lambda: any(
        c["open"] for c in _list(device)["captures"] if c["id"] not in before), timeout=15.0, poll=0.5)
    device.inject_fault("P02", True)
    new = _wait_new_closed(device, before, 60.0)
    assert len(new) == 1, f"a trip inside the post window should extend, not start a file: {new}"
    body = device.session.get(f"{device.base_url}{BASE}/{new[0]['id']}", timeout=120).json()
    codes = [f["marker"]["code"] for f in body["frames"] if "marker" in f]
    assert "P06" in codes and "P02" in codes, codes


def test_capture_left_open_by_an_earlier_test_is_settled(device: DeviceClient, capture_on):
    """Regression (PR #445 CI): an earlier device test injected a fault with
    the production windows, so a capture with a 5-minute post window was still
    open when this module ran and every trip here was absorbed into it as a
    marker. The fixture's settle must close such a capture so the next trip
    starts its own file. Run in the middle of the module so the tests after it
    also prove the clean state."""
    _config(device, reset=True)   # production windows, as other tests leave them
    before = {c["id"] for c in _list(device)["captures"]}
    device.inject_fault("P02", True)
    device.wait_until("production-window capture open", lambda: any(
        c["open"] for c in _list(device)["captures"] if c["id"] not in before), timeout=15.0, poll=0.5)
    device.clear_all_faults()
    leftover = [c["id"] for c in _list(device)["captures"] if c["id"] not in before]

    _settle(device, pre_s=2, post_s=3, keyframe_s=2, max_full_starts=100, quiet_s=1)
    caps = {c["id"]: c for c in _list(device)["captures"]}
    assert len(leftover) == 1 and caps[leftover[0]]["code"] == "P02", leftover
    assert caps[leftover[0]]["open"] is False
    mid = set(caps)
    device.inject_fault("P06", True)
    cap = _wait_new_closed(device, mid, 45.0)
    assert len(cap) == 1 and cap[0]["code"] == "P06", cap


@pytest.mark.skipif(not os.environ.get("ARCTIC_FIRMWARE_BIN"),
                    reason="needs ARCTIC_FIRMWARE_BIN (this build) to OTA with the commit held")
def test_capture_waits_for_ota_commit(device: DeviceClient, capture_on):
    """Captures are written only after the OTA commits (the gate). With the
    commit held the image runs pending_verify: the region is present
    (available) but not recording, a trip is counted in gate_dropped and the
    writer performs no region operation at all. Releasing the hold commits
    the image, the gate opens on positive evidence (ready + recording), and a
    trip after that is written."""
    s = device.session
    r = s.post(f"{device.base_url}/api/test/ota-hold-commit", json={"hold": True}, timeout=device.timeout)
    assert r.status_code == 200, r.text
    released = False
    try:
        with open(os.environ["ARCTIC_FIRMWARE_BIN"], "rb") as fh:
            r = s.post(f"{device.base_url}/api/ota/upload", data=fh,
                       headers={"Content-Type": "application/octet-stream"}, timeout=300)
        assert r.status_code == 200, r.text[:200]
        device.wait_until("pending_verify after OTA", lambda: _info(device)["fault_capture"]["gate"]
                          == "pending_verify", timeout=180.0, poll=3.0)
        info = _info(device)
        fc = info["fault_capture"]
        assert info["ota"]["image_state"] == "pending_verify"
        assert info["ota"]["hold"] is True
        assert fc["available"] is True and fc["recording"] is False, fc
        assert fc["reason"], fc
        device.wait_until("region scan finished", lambda: _list(device)["ready"], timeout=60.0, poll=1.0)
        listing = _list(device)
        assert listing["recording"] is False
        used, dropped, ops = listing["region"]["used"], listing["gate_dropped"], listing["region_ops"]
        _config(device, pre_s=2, post_s=3, close_grace_ms=0, max_full_starts=100, quiet_s=1)
        device.inject_fault("P06", True)
        device.wait_until("trip dropped by the gate",
                          lambda: _list(device)["gate_dropped"] > dropped, timeout=20.0, poll=1.0)
        after = _list(device)
        assert after["region_ops"] == ops, "the writer touched the region before the commit"
        assert after["region"]["used"] == used
        assert not any(c["open"] for c in after["captures"])
        device.clear_all_faults()

        r = s.post(f"{device.base_url}/api/test/ota-hold-commit", json={"hold": False}, timeout=device.timeout)
        assert r.status_code == 200, r.text
        released = True
        device.wait_until("committed and recording", lambda: (lambda i: i["ota"]["image_state"] == "valid"
                          and i["fault_capture"]["recording"] is True)(_info(device)), timeout=120.0, poll=2.0)
        assert _info(device)["fault_capture"]["gate"] == "valid"

        _config(device, pre_s=2, post_s=3, keyframe_s=2, close_grace_ms=0, max_full_starts=100, quiet_s=1)
        before = {c["id"] for c in _list(device)["captures"]}
        device.inject_fault("P06", True)
        cap = _wait_new_closed(device, before, 45.0)[0]
        assert cap["code"] == "P06" and cap["frames"] > 0, cap
        assert _list(device)["region_ops"] > ops
    finally:
        if not released:
            s.post(f"{device.base_url}/api/test/ota-hold-commit", json={"hold": False}, timeout=device.timeout)
