"""
Manual hardware validation of the boot evidence (#459, Stage 1), V1-V10.

NEVER run in CI: every test resets the device. Runs only with
ARCTIC_HW_RESET=1 against test firmware (POST /api/test/hw-reset), in file
order, on a desk unit (.134). Each step waits for the device to come back
with a new boot ID (bounded by HW_RESET_TIMEOUT_S, default 150 s).

    ARCTIC_HW_RESET=1 ARCTIC_URL=http://192.168.1.134 ARCTIC_API_KEY=... \
        python -m pytest tests/api/test_boot_evidence_hw.py -v -p no:timeout

V0 (bootloader identity vs the field units) and V8 (pending OTA image) need
an OTA in between and are run by hand; see the #459 evidence comment.
"""

import os
import time

import pytest
import requests
import urllib3

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

BASE_URL = os.environ.get("ARCTIC_URL", "http://arctic.local")
API_KEY = os.environ.get("ARCTIC_API_KEY")
TIMEOUT_S = float(os.environ.get("HW_RESET_TIMEOUT_S", "150"))
MAGIC = "0x50574d31"

pytestmark = pytest.mark.skipif(
    os.environ.get("ARCTIC_HW_RESET") != "1",
    reason="resets the device; manual only (set ARCTIC_HW_RESET=1)",
)


def _h():
    return {"X-API-Key": API_KEY} if API_KEY else {}


def ev(timeout=10):
    r = requests.get(f"{BASE_URL}/api/boot-evidence", headers=_h(), timeout=timeout, verify=False)
    r.raise_for_status()
    return r.json()


def hw_reset(kind, marker="keep"):
    """Reset the device and return the evidence of the boot that follows."""
    old = ev()["current"]["boot_id"]
    r = requests.post(f"{BASE_URL}/api/test/hw-reset", json={"kind": kind, "marker": marker},
                      headers=_h(), timeout=10, verify=False)
    assert r.status_code == 202, r.text
    return wait_new_boot(old, kind)


def wait_new_boot(old, what):
    deadline = time.monotonic() + TIMEOUT_S
    while time.monotonic() < deadline:
        try:
            e = ev(timeout=4)
        except requests.RequestException:
            continue  # rebooting: each failed connect waits out its own timeout
        cur = e.get("current")
        if cur and cur["boot_id"] != old:
            return e
    pytest.fail(f"device did not come back from {what} within {TIMEOUT_S:.0f} s")


@pytest.fixture(scope="module", autouse=True)
def _prereq():
    if not API_KEY:
        pytest.skip("ARCTIC_API_KEY not set")
    e = ev()
    if not e["marker_write_enabled"]:
        pytest.skip("write-disabled build: run test_boot_evidence_hw_nowrite.py")


def test_hw_reset_needs_the_api_key():
    old = ev()["current"]["boot_id"]
    for headers in ({}, {"X-API-Key": "0" * 32}):
        r = requests.post(f"{BASE_URL}/api/test/hw-reset", json={"kind": "restart"},
                          headers=headers, timeout=10, verify=False)
        assert r.status_code == 401, r.text
    assert ev()["current"]["boot_id"] == old  # nothing was scheduled


def test_hw_reset_one_at_a_time():
    """A second request can't replace the action of an accepted one."""
    old = ev()["current"]["boot_id"]
    url = f"{BASE_URL}/api/test/hw-reset"
    r1 = requests.post(url, json={"kind": "restart", "marker": "keep"}, headers=_h(),
                       timeout=10, verify=False)
    assert r1.status_code == 202, r1.text
    r2 = requests.post(url, json={"kind": "mwdt", "marker": "clear"}, headers=_h(),
                       timeout=10, verify=False)
    assert r2.status_code == 409, r2.text
    cur = wait_new_boot(old, "restart")["current"]
    assert cur["raw_reset"] in (0x03, 0x0C), cur  # the restart, not the mwdt
    assert cur["store15_pre"] == MAGIC, cur       # marker not cleared


def test_v1_readback_is_magic():
    e = ev()
    assert e["marker_now"] == MAGIC
    assert e["current"]["readback_ok"] is True
    assert e["current"]["store15_readback"] == MAGIC


def test_v2_restart_keeps_marker():
    e = hw_reset("restart")
    cur = e["current"]
    assert cur["raw_reset"] in (0x03, 0x0C), cur
    assert cur["store15_pre"] == MAGIC, cur
    assert cur["saved"] == "saved"


def test_v3_mwdt_keeps_marker():
    """Release gate: a real raw 0x07 must find the marker still armed."""
    before = ev()["pin"]
    e = hw_reset("mwdt")
    cur = e["current"]
    assert cur["raw_reset"] == 0x07, cur
    assert cur["reset_reason"] == "other_wdt", cur
    assert cur["store15_pre"] == MAGIC, cur
    assert e["pin"]["pinned"] == before["pinned"]
    assert e["pin"]["hits"] == before["hits"]


def test_v4_cleared_marker_then_mwdt_pins():
    r = requests.post(f"{BASE_URL}/api/brownout/clear", headers=_h(), timeout=10, verify=False)
    assert r.status_code == 200 and r.json()["pin_cleared"] is True, r.text
    events_before = requests.get(f"{BASE_URL}/api/events?limit=1", headers=_h(), timeout=10,
                                 verify=False).json()
    e = hw_reset("mwdt", marker="clear")
    cur = e["current"]
    assert cur["raw_reset"] == 0x07 and cur["store15_pre"] == "0x00000000", cur
    pin = e["pin"]
    assert pin["pinned"] is True and pin["hits"] == 0 and pin["saved"] == "saved", pin
    assert pin["records"][1]["boot_id"] == cur["boot_id"]
    assert pin["records"][0]["store15_readback"] == MAGIC
    # Behaviour unchanged: still the ordinary watchdog_reset event.
    events = requests.get(f"{BASE_URL}/api/events?limit=20", headers=_h(), timeout=10,
                          verify=False).json()
    assert events["current_boot_id"] != events_before["current_boot_id"]
    mine = [x for x in events["events"] if x.get("boot_id") == cur["boot_id"]]
    assert any(x["type"] == "watchdog_reset" for x in mine), mine
    assert not any(x["type"] == "power_interrupted" for x in events["events"])


def test_v5_unexpected_value_recorded():
    e = hw_reset("restart", marker="0x12345678")
    cur = e["current"]
    assert cur["store15_pre"] == "0x12345678", cur
    assert cur["readback_ok"] is True


def test_v6_rwdt_system():
    e = hw_reset("rwdt_system")
    cur = e["current"]
    assert cur["raw_reset"] == 0x09, cur
    assert cur["store15_pre"] == MAGIC, cur  # LP domain not reset


def test_v7_rwdt_rtc_resets_lp_domain():
    # Observed on .134 (ESP32-P4 rev 1.3): an RTC watchdog RESET_RTC clears the
    # LP domain (STORE15 reads 0) and the next boot reports raw 0x07, not 0x10:
    # the same signature as the field power blips. Run both the spinning and
    # the non-spinning variant so the IWDT can't be what produced the 0x07.
    for kind in ("rwdt_rtc", "rwdt_rtc_nospin"):
        before = ev()
        e = hw_reset(kind)
        cur = e["current"]
        print(f"V7 {kind}: raw=0x{cur['raw_reset']:02x} store15_pre={cur['store15_pre']}")
        assert cur["store15_pre"] == "0x00000000", cur  # LP domain was reset
        assert cur["raw_reset"] in (0x07, 0x10), cur
        assert cur["readback_ok"] is True, cur
        prev = before["current"]
        if cur["raw_reset"] == 0x07 and prev["ota_state"] in ("valid", "undefined"):
            # Indistinguishable from a power loss: Stage 1 pins (or counts) it.
            assert e["pin"]["pinned"] is True
            if before["pin"]["pinned"]:
                assert e["pin"]["hits"] == before["pin"]["hits"] + 1
                assert e["pin"]["records"] == before["pin"]["records"]
        else:
            assert e["pin"]["hits"] == before["pin"]["hits"]
            assert e["pin"]["records"] == before["pin"]["records"]


def test_v9_ring_wraps_and_restarts_dont_count():
    before = ev()
    for _ in range(9):
        e = hw_reset("restart")
    assert len(e["ring"]) == 8
    seqs = [r["seq"] for r in e["ring"]]
    assert seqs == list(range(seqs[0], seqs[0] + 8)), seqs
    assert e["pin"]["records"] == before["pin"]["records"]
    assert e["pin"]["hits"] == before["pin"]["hits"]


def test_v10_brownout_clear_clears_pin_keeps_ring():
    before = ev()
    assert before["pin"]["pinned"] is True, "V4 should have left a pin"
    r = requests.post(f"{BASE_URL}/api/brownout/clear", headers=_h(), timeout=10, verify=False)
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["pin_cleared"] is True and body["counters_cleared"] is True
    assert body["pin"] == "cleared", body
    after = ev()
    assert after["pin"]["pinned"] is False and after["pin"]["records"] == []
    assert after["ring"] == before["ring"]
    # A second clear finds nothing to clear and writes nothing.
    r = requests.post(f"{BASE_URL}/api/brownout/clear", headers=_h(), timeout=10, verify=False)
    assert r.status_code == 200 and r.json()["pin"] == "already_empty", r.text
    # Persisted across a reboot.
    e = hw_reset("restart")
    assert e["pin"]["pinned"] is False
