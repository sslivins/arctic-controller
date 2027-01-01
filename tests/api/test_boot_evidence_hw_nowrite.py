"""
Manual hardware check of a write-disabled build (#459, Stage 1):
CONFIG_ARCTIC_RESET_MARKER_WRITE=n.

NEVER run in CI: it resets the device. Runs only with ARCTIC_HW_RESET=1
against a write-disabled test firmware on a desk unit (.134):

    ARCTIC_HW_RESET=1 ARCTIC_URL=http://192.168.1.134 ARCTIC_API_KEY=... \
        python -m pytest tests/api/test_boot_evidence_hw_nowrite.py -v -p no:timeout

Proves the build never writes STORE15, and that a pin-shaped boot (raw 0x07,
marker 0) after a boot that didn't write the marker is never pinned.
"""

import os

import pytest

from test_boot_evidence_hw import API_KEY, ev, hw_reset

pytestmark = pytest.mark.skipif(
    os.environ.get("ARCTIC_HW_RESET") != "1",
    reason="resets the device; manual only (set ARCTIC_HW_RESET=1)",
)


@pytest.fixture(scope="module", autouse=True)
def _prereq():
    if not API_KEY:
        pytest.skip("ARCTIC_API_KEY not set")
    if ev()["marker_write_enabled"]:
        pytest.skip("write-enabled build: run test_boot_evidence_hw.py")


def test_write_disabled_build_never_writes_or_pins():
    # Make sure the predecessor of the pin-shaped boot is a valid image.
    e = hw_reset("restart")
    prev = e["current"]
    assert prev["marker_written"] is False and prev["store15_readback"] is None, prev
    assert prev["readback_ok"] is False, prev
    before = e["pin"]

    e = hw_reset("mwdt", marker="clear")
    cur = e["current"]
    assert cur["raw_reset"] == 0x07, cur
    assert cur["store15_pre"] == "0x00000000", cur
    assert cur["marker_written"] is False and cur["store15_readback"] is None, cur
    # The test endpoint cleared it and nothing armed it again.
    assert e["marker_now"] == "0x00000000"
    assert prev["ota_state"] in ("valid", "undefined"), prev
    assert e["pin"]["hits"] == before["hits"]
    assert e["pin"]["records"] == before["records"]
