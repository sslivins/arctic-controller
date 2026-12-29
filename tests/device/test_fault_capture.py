"""
Test: fault capture and telemetry v3 (#429)

On the 3.17 partition table the controller records every Macon register, one
frame per image refresh, from a few minutes before a fault to a few minutes
after it, and serves it as JSON in the /api/heatpump/raw shape. On the older
table (a unit that only took the OTA) the feature reports itself unavailable
with reason "partition_table" and everything else keeps working.

Windows are shrunk with POST /api/test/fault-capture-config (not persisted)
so a trip completes in seconds. The format, allocator, eviction, retention
policy (#449) and power-loss behaviour are covered natively in
main/tests/test_fault_capture.cpp.
"""

import json
import os
import socket
import ssl
import time
from urllib.parse import urlparse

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


LIST_REQUEST_S = 10.0


def _list(device: DeviceClient, deadline: float | None = None) -> dict:
    """The capture list with every page's captures merged. Each request is
    bounded (LIST_REQUEST_S, and never past `deadline`, a time.monotonic()
    value) so a poll in flight can't overrun its caller's wait."""
    doc: dict = {}
    captures: list = []
    while True:
        budget = LIST_REQUEST_S
        if deadline is not None:
            budget = min(budget, deadline - time.monotonic())
            if budget <= 0:
                raise TimeoutError("capture list poll ran past its deadline")
        r = device.session.get(f"{device.base_url}{BASE}",
                               params={"offset": len(captures), "limit": 64}, timeout=budget)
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
    deadline = time.monotonic() + timeout

    def done():
        new = [c for c in _list(device, deadline)["captures"] if c["id"] not in before]
        if new and not any(c["open"] for c in new):
            found[:] = new
            return True
        return False

    device.wait_until("new capture closed", done, timeout=timeout, poll=1.0)
    return found


SETTLE_REQUEST_S = 40.0   # the device waits up to 25 s for the writer's ack


def _settle(device: DeviceClient, **knobs) -> None:
    """End whatever episode earlier tests left behind (an open capture with
    the production post window would absorb this test's trip as a marker, and
    an episode in progress would number this test's trips after its own).

    The device answers only after the capture writer has handled every trip
    queued before the request, closed any open capture, ended every code's
    episode and published the list; anything but 200 (504: no
    acknowledgement) fails the test rather than passing as idle."""
    r = device.session.post(f"{device.base_url}/api/test/fault-capture-config",
                            json={"settle": True, "close_grace_ms": 0, **knobs},
                            timeout=SETTLE_REQUEST_S)
    assert r.status_code == 200, f"settle not acknowledged: {r.status_code} {r.text}"
    still_open = [c["id"] for c in _list(device)["captures"] if c["open"]]
    assert not still_open, f"capture(s) {still_open} open after the settle acknowledgement"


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
    cfg = _config(device, pre_s=5, post_s=8, keyframe_s=4, close_grace_ms=0, quiet_s=1)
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
    # #454: every trip in the file, at its offset from the file's trip, with
    # its episode and the trip number inside that episode.
    trips = hdr["trips"]
    assert trips and trips[0]["t_ms"] == 0 and trips[0]["code"] == "P06", trips
    for tr in trips:
        assert set(tr) >= {"t_ms", "code", "episode_id", "ordinal"}, tr
        assert isinstance(tr["t_ms"], int) and tr["ordinal"] >= 1
    marks = sorted(m["t_ms"] for m in markers)
    assert sorted(tr["t_ms"] for tr in trips) == marks, (trips, markers)

def test_repeat_trip_within_post_window_extends(device: DeviceClient, capture_on):
    _config(device, pre_s=3, post_s=10, keyframe_s=4, close_grace_ms=0, quiet_s=1)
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

    _settle(device, pre_s=2, post_s=3, keyframe_s=2, quiet_s=1)
    caps = {c["id"]: c for c in _list(device)["captures"]}
    assert len(leftover) == 1 and caps[leftover[0]]["code"] == "P02", leftover
    assert caps[leftover[0]]["open"] is False
    mid = set(caps)
    device.inject_fault("P06", True)
    cap = _wait_new_closed(device, mid, 45.0)
    assert len(cap) == 1 and cap[0]["code"] == "P06", cap


def _active_codes(device: DeviceClient) -> set:
    return {e["code"] for e in device.get_heatpump_errors().get("active", [])}


def test_trip_pending_at_settle_cannot_reopen_the_capture(device: DeviceClient, capture_on):
    """Regression (review of the settle fix): a same-code trip that reached
    the writer's queue just before the settle would extend the production
    post window after the cut, leaving the capture open behind the settle's
    "idle" answer. The settle is acknowledged only after the writer has handled
    every trip queued before it, so nothing is open at the acknowledgement and
    nothing reopens afterwards."""
    _config(device, reset=True)   # production windows: a same-code trip extends
    before = {c["id"] for c in _list(device)["captures"]}
    device.inject_fault("P02", True)
    device.wait_until("production-window capture open", lambda: any(
        c["open"] for c in _list(device)["captures"] if c["id"] not in before), timeout=15.0, poll=0.5)
    device.clear_all_faults()
    device.wait_until("P02 cleared", lambda: "P02" not in _active_codes(device), timeout=10.0, poll=0.25)
    # The edge detector queues the trip microseconds after the state update
    # that reports the fault active (same task), far inside one HTTP round
    # trip, so the settle below is requested with the extension queued or
    # already handled.
    device.inject_fault("P02", True)
    device.wait_until("P02 active again", lambda: "P02" in _active_codes(device), timeout=10.0, poll=0.1)
    _settle(device, pre_s=2, post_s=3, keyframe_s=2, quiet_s=1)
    device.clear_all_faults()
    reopened = device.wait_until("a capture reopens", lambda: any(
        c["open"] for c in _list(device)["captures"]), timeout=6.0, poll=0.5, raise_on_timeout=False)
    assert not reopened, "a trip queued before the settle reopened or extended a capture after the ack"
    new = [c for c in _list(device)["captures"] if c["id"] not in before]
    assert len(new) == 1 and new[0]["code"] == "P02" and not new[0]["open"], new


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
        _config(device, pre_s=2, post_s=3, close_grace_ms=0, quiet_s=1)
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

        _config(device, pre_s=2, post_s=3, keyframe_s=2, close_grace_ms=0, quiet_s=1)
        before = {c["id"] for c in _list(device)["captures"]}
        device.inject_fault("P06", True)
        cap = _wait_new_closed(device, before, 45.0)[0]
        assert cap["code"] == "P06" and cap["frames"] > 0, cap
        assert _list(device)["region_ops"] > ops
    finally:
        if not released:
            s.post(f"{device.base_url}/api/test/ota-hold-commit", json={"hold": False}, timeout=device.timeout)


def test_removed_knobs_are_refused(device: DeviceClient):
    """#449: the 3.17.0 rate-limit knobs are gone; a test still sending them
    must fail loudly rather than run with the defaults."""
    for knob in ("max_full_starts", "rate_window_s", "summary_pre_s", "summary_post_s"):
        r = device.session.post(f"{device.base_url}/api/test/fault-capture-config", json={knob: 5},
                                timeout=device.timeout)
        assert r.status_code == 400, (knob, r.status_code, r.text)
        assert knob in r.json()["error"]


def _p06_trip(device: DeviceClient, before: set, timeout: float = 45.0) -> dict:
    """One P06 trip that gets its own capture: inject, wait for the capture to
    close, clear and wait for the clear (the edge detector needs it)."""
    device.inject_fault("P06", True)
    new = _wait_new_closed(device, before, timeout)
    device.clear_all_faults()
    device.wait_until("P06 cleared", lambda: "P06" not in _active_codes(device), timeout=10.0, poll=0.25)
    return new[-1]


def _groups(cap: dict, code: str) -> list:
    return [g for g in cap.get("groups", []) if g["code"] == code]


def test_p06_flood_keeps_onset_and_latest_with_the_ledger(device: DeviceClient, capture_on):
    """#449, HP2's Dec 22 P06 lockout shape (6 trips in one episode), shrunk:
    trips 1-3 keep their onset captures, the rolling latest moves to trip 6
    once it has been read back, the superseded latests (4, 5) go, and the
    latest's ledger counts all 6. Every kept capture downloads whole."""
    _settle(device, pre_s=2, post_s=3, keyframe_s=2, quiet_s=900, ledger_gap_s=1)
    before = {c["id"] for c in _list(device)["captures"]}
    seen = set(before)
    for _ in range(6):
        cap = _p06_trip(device, seen)
        seen.add(cap["id"])

    def mine():
        return sorted((c for c in _list(device)["captures"] if c["id"] not in before and c["code"] == "P06"),
                      key=lambda c: c["id"])

    # The stale sweep runs after the newest latest verifies.
    device.wait_until("stale latests swept", lambda: (lambda caps: len(caps) == 4 and all(
        c["verified"] for c in caps))(mine()), timeout=30.0, poll=1.0)
    caps = mine()
    ords = [g["captured"] for c in caps for g in _groups(c, "P06")]
    assert ords == [[1], [2], [3], [6]], ords
    assert [c["role"] for c in caps] == ["onset", "onset", "onset", "latest"], caps
    assert len({g["episode_id"] for c in caps for g in _groups(c, "P06")}) == 1
    latest = _groups(caps[-1], "P06")[0]
    assert latest["ledger"] and latest["ledger"]["trips"] == 6, latest
    assert latest["ledger"]["not_recorded"] == 0
    assert all(c["complete"] and c["format"] == 2 for c in caps), caps
    body = device.session.get(f"{device.base_url}{BASE}/{caps[-1]['id']}", timeout=120).json()
    assert body["end"]["truncated"] is False
    [ep] = [e for e in body["header"]["episodes"] if e["code"] == "P06"]
    assert ep["trips"] == 6 and ep["captured"] == [1, 2, 3, 6], ep
    assert sorted(ep["kept"]) == [c["id"] for c in caps]


def _set_register(device: DeviceClient, addr: int, value: int) -> None:
    r = device.session.post(f"{device.base_url}/api/test/set-demo-register",
                            json={"addr": addr, "value": value}, timeout=device.timeout)
    assert r.status_code == 200, r.text


def test_lockout_pseudo_codes_are_captured(device: DeviceClient, capture_on):
    """#449 (provisional register @36 bit 0): the lockout latch setting and
    clearing are captured as `lockout_set` and `lockout_cleared`, with no
    user-facing event of their own."""
    _settle(device, pre_s=2, post_s=3, keyframe_s=2, quiet_s=1)
    r = device.session.get(f"{device.base_url}/api/heatpump/raw", timeout=device.timeout)
    r.raise_for_status()
    raw = r.json()
    reg36 = raw["regs"][36 - raw.get("base", 0)]
    before = {c["id"] for c in _list(device)["captures"]}
    seen = set(before)
    try:
        _set_register(device, 36, reg36 | 1)
        cap = _wait_new_closed(device, before, 45.0)
        assert [c["code"] for c in cap] == ["lockout_set"], cap
        assert _groups(cap[0], "lockout_set")[0]["captured"] == [1]
        seen |= {c["id"] for c in cap}
    finally:
        _set_register(device, 36, reg36 & ~1)
    cap = _wait_new_closed(device, seen, 45.0)
    assert [c["code"] for c in cap] == ["lockout_cleared"], cap


def test_freeze_protection_is_not_captured(device: DeviceClient, capture_on):
    """#454: entering freeze protection (@3 = 2) no longer opens a capture.
    A lockout_set trip afterwards is the sentinel: once its capture closes,
    any freeze_protection capture would already be listed."""
    _settle(device, pre_s=2, post_s=3, keyframe_s=2, quiet_s=1)
    r = device.session.get(f"{device.base_url}/api/heatpump/raw", timeout=device.timeout)
    r.raise_for_status()
    raw = r.json()
    reg3 = raw["regs"][3 - raw.get("base", 0)]
    reg36 = raw["regs"][36 - raw.get("base", 0)]
    before = {c["id"] for c in _list(device)["captures"]}
    try:
        _set_register(device, 3, 2)
        _set_register(device, 36, reg36 | 1)
        cap = _wait_new_closed(device, before, 45.0)
    finally:
        _set_register(device, 36, reg36 & ~1)
        _set_register(device, 3, reg3)
    assert [c["code"] for c in cap] == ["lockout_set"], cap
    assert all(c["code"] != "freeze_protection" for c in _list(device)["captures"] if c["id"] not in before)


PSEUDO_SITES = {0x8001, 0x8002, 0x8003}   # lockout_set, lockout_cleared, freeze_protection (no longer fired)


def test_catalog_names_capture_registers(device: DeviceClient):
    """#454: the catalog keeps `fields` and adds the register, bit and poll
    window tables the fault report labels captures with."""
    r = device.session.get(f"{device.base_url}/api/heatpump/catalog", timeout=device.timeout)
    assert r.status_code == 200, r.text
    assert r.elapsed.total_seconds() < 3.0
    cat = r.json()
    assert cat["fields"], "the field catalog is still there"
    windows = cat["windows"]
    assert {w["bit"] for w in windows} == {0, 1}

    def polled(addr):
        return any(w["base"] <= addr < w["base"] + w["count"] for w in windows)

    addrs = [x["addr"] for x in cat["registers"]]
    assert len(addrs) == len(set(addrs)), "each register once"
    assert all(polled(a) for a in addrs)
    assert any(x.get("name") for x in cat["registers"])
    bits = [(b["addr"], b["bit"]) for b in cat["bits"]]
    assert len(bits) == len(set(bits)), "each bit once"
    assert all(polled(a) and 0 <= b < 16 and n for (a, b), n in zip(bits, (x["name"] for x in cat["bits"])))


def _pseudo_events(device: DeviceClient) -> list:
    r = device.session.get(f"{device.base_url}/api/events", timeout=device.timeout)
    r.raise_for_status()
    return [e for e in r.json()["events"] if e.get("payload") in PSEUDO_SITES]


def test_pseudo_codes_log_no_user_event(device: DeviceClient, capture_on):
    """#449 UX ruling: the pseudo-codes live only in the capture store. Firing
    them repeatedly (the valve suppresses all but the first of each) logs no
    event of any kind in /api/events, while the ledger still counts them."""
    _settle(device, pre_s=2, post_s=3, keyframe_s=2, quiet_s=900, ledger_gap_s=1,
            valve_trips_per_h=1, valve_window_s=3600, valve_gap_s=3600)
    assert _pseudo_events(device) == []
    r = device.session.get(f"{device.base_url}/api/heatpump/raw", timeout=device.timeout)
    r.raise_for_status()
    raw = r.json()
    reg36 = raw["regs"][36 - raw.get("base", 0)]
    before = {c["id"] for c in _list(device)["captures"]}

    def trips(code):
        """Trips of `code` this test made: the episode ledger, or the highest
        trip number held by a capture before the ledger is first written."""
        n = 0
        for c in _list(device)["captures"]:
            if c["id"] in before:
                continue
            for g in _groups(c, code):
                n = max(n, (g.get("ledger") or {}).get("trips", 0), *(g["captured"] or [0]))
        return n

    try:
        for i in range(1, 4):
            # Each edge must be seen before the register flips back.
            _set_register(device, 36, reg36 | 1)
            device.wait_until(f"lockout_set trip {i}", lambda: trips("lockout_set") >= i, timeout=30.0, poll=0.5)
            _set_register(device, 36, reg36 & ~1)
            device.wait_until(f"lockout_cleared trip {i}", lambda: trips("lockout_cleared") >= i,
                              timeout=30.0, poll=0.5)
    finally:
        _set_register(device, 36, reg36 & ~1)
    assert trips("lockout_set") == 3 and trips("lockout_cleared") == 3
    assert _pseudo_events(device) == []


def _raw_get(device: DeviceClient, path: str, rcvbuf: int = 4096) -> socket.socket:
    """A GET on its own socket with a small receive window, so the test
    decides when the server can send more."""
    u = urlparse(device.base_url)
    https = u.scheme == "https"
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.settimeout(15)
    s.connect((u.hostname, u.port or (443 if https else 80)))
    if https:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        s = ctx.wrap_socket(s, server_hostname=u.hostname)
    key = device.session.headers.get("X-API-Key", "")
    s.sendall(f"GET {path} HTTP/1.1\r\nHost: {u.hostname}\r\nX-API-Key: {key}\r\n"
              f"Connection: close\r\n\r\n".encode())
    return s


def _drain(s: socket.socket, buf: bytes, timeout: float) -> bytes:
    """Read to EOF (or `timeout` with no data, which fails the caller)."""
    s.settimeout(timeout)
    while True:
        chunk = s.recv(65536)
        if not chunk:
            return buf
        buf += chunk


def _body(raw: bytes) -> bytes:
    """The chunked body as far as it goes (a cut stream just stops)."""
    head, _, rest = raw.partition(b"\r\n\r\n")
    assert head.startswith(b"HTTP/1.1 200"), head[:80]
    if b"chunked" not in head.lower():
        return rest
    out = b""
    while rest:
        line, sep, rest = rest.partition(b"\r\n")
        if not sep:
            break
        n = int(line.split(b";")[0] or b"0", 16)
        if n == 0:
            break
        out += rest[:n]
        rest = rest[n + 2:]
    return out


DEVICE_SNDBUF = 8640      # the controller's TCP send buffer (CONFIG_LWIP_TCP_SND_BUF_DEFAULT)


def _log_seq(device: DeviceClient) -> int:
    r = device.session.get(f"{device.base_url}/api/logs", params={"limit": 1}, timeout=device.timeout)
    r.raise_for_status()
    return r.json()["latest_seq"]


def _logs_since(device: DeviceClient, seq: int) -> str:
    r = device.session.get(f"{device.base_url}/api/logs", params={"since": seq}, timeout=device.timeout)
    r.raise_for_status()
    return r.text


def test_screenshot_during_a_download_preempts_it(device: DeviceClient, capture_on):
    """#454 R6: a screenshot asked for while a capture download is in flight
    (the client has stopped reading, so the worker is blocked mid-stream)
    is answered promptly, and the download gives way: it ends with
    end.reason "preempted", or the server cuts it and logs
    "fault capture <id> download cut: preempted". Either proves the two
    overlapped; anything else (a whole body, a cut for another reason) fails."""
    _settle(device, pre_s=45, post_s=45, keyframe_s=1, quiet_s=1)
    before = {c["id"] for c in _list(device)["captures"]}
    cap = _p06_trip(device, before, timeout=100.0)

    # The body on the wire must be bigger than everything that can sit in
    # buffers between the worker and this test, or the send never blocks.
    whole = device.session.get(f"{device.base_url}{BASE}/{cap['id']}", timeout=60)
    assert whole.status_code == 200, whole.status_code
    wire = len(whole.content)

    shot = f"{device.base_url}/api/screenshot?format=jpeg"
    t0 = time.monotonic()
    assert device.session.get(shot, timeout=30).status_code == 200
    alone = time.monotonic() - t0
    seq = _log_seq(device)
    s = _raw_get(device, f"{BASE}/{cap['id']}")
    try:
        rcvbuf = s.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
        assert wire > rcvbuf + DEVICE_SNDBUF + 8192, \
            f"capture body {wire} B can't stall the stream (rcvbuf {rcvbuf} + device {DEVICE_SNDBUF} + slack)"
        got = b""
        while b'"regs"' not in got:
            chunk = s.recv(4096)
            assert chunk, f"download ended before the first frame: {got[:300]!r}"
            got += chunk
        # Stop reading: the server's send blocks once the windows fill.
        # It waits at most a few seconds for the download to give way.
        t0 = time.monotonic()
        r = device.session.get(shot, timeout=alone + 8)
        took = time.monotonic() - t0
        assert r.status_code == 200 and took < alone + 8.0, (r.status_code, took, alone)
        assert r.content[:2] == b"\xff\xd8", r.content[:8]
        got = _drain(s, got, 30)
    finally:
        s.close()
    body = _body(got)
    try:
        doc = json.loads(body)
    except ValueError:
        doc = None
    if doc is not None:
        assert doc["end"]["truncated"] is True and doc["end"]["reason"] == "preempted", doc["end"]
    else:
        logs = _logs_since(device, seq)
        assert f"fault capture {cap['id']} download cut: preempted" in logs, \
            f"download cut ({len(body)} of {wire} B) but not by the screenshot"


def test_stalled_catalog_reader_does_not_hold_the_server(device: DeviceClient):
    """#454 R9: the catalog is sent on the server thread, so a client that
    stops reading must not stall other requests, and the server gives up on
    it after its 3 s budget."""
    s = _raw_get(device, "/api/heatpump/catalog", rcvbuf=2048)
    try:
        t0 = time.monotonic()
        polls: list = []

        def status_ok():
            t = time.monotonic()
            r = device.session.get(f"{device.base_url}/api/status", timeout=4)
            polls.append(time.monotonic() - t)
            assert r.status_code == 200, r.status_code
            return time.monotonic() - t0 > 5.0   # past the 3 s budget and some grace

        device.wait_until("status answered while the catalog stalls", status_ok, timeout=20.0, poll=0.5)
        assert max(polls) < 4.0, polls
        # The server has given up by now: what is left drains and ends at once.
        t = time.monotonic()
        got = _drain(s, b"", 5)
        assert time.monotonic() - t < 3.0
    finally:
        s.close()
    body = _body(got)
    full = device.session.get(f"{device.base_url}/api/heatpump/catalog", timeout=device.timeout)
    assert full.status_code == 200
    if len(full.content) > 16 * 1024:
        assert len(body) < len(full.content), "the stalled catalog should have been cut"