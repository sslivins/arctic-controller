"""
Contract tests for the boot evidence views (#459, Stage 1, observation only).

Covers:
  - GET /api/boot-evidence: auth, shape, platform identity, ring and pin
  - GET /api/status: the RAM-only `boot_evidence` summary agrees with it

Read-only: never clears the pin or resets the device (that is the manual
tests/api/test_boot_evidence_hw.py, gated by ARCTIC_HW_RESET=1).

Prerequisites:
  - Device reachable at ARCTIC_URL (default http://arctic.local)
  - ARCTIC_API_KEY env var set
"""

import os
import re
from pathlib import Path

import pytest
import requests
import urllib3

urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)

BASE_URL = os.environ.get("ARCTIC_URL", "http://arctic.local")
API_KEY = os.environ.get("ARCTIC_API_KEY")

HEX32 = re.compile(r"^0x[0-9a-f]{8}$")
SAVE_STATES = {"pending", "saved", "failed", "uncertain"}
STORED_STATES = {"saved", "uncertain", "unknown"}
HEX64 = re.compile(r"^[0-9a-f]{64}$")
OTA_STATES = {"new", "pending_verify", "valid", "invalid", "aborted", "undefined", "unknown"}


def _get(path, key=True):
    headers = {"X-API-Key": API_KEY} if key and API_KEY else {}
    return requests.get(f"{BASE_URL}{path}", headers=headers, timeout=10, verify=False)


@pytest.fixture(scope="module", autouse=True)
def _check_prerequisites():
    if not API_KEY:
        pytest.skip("ARCTIC_API_KEY not set")
    try:
        requests.get(f"{BASE_URL}/api/health", timeout=10, verify=False).raise_for_status()
    except Exception as e:  # noqa: BLE001
        pytest.skip(f"Device not reachable at {BASE_URL}: {e}")


@pytest.fixture(scope="module")
def evidence():
    r = _get("/api/boot-evidence")
    assert r.status_code == 200, r.text
    assert r.headers.get("Cache-Control") == "no-store"
    return r.json()


BOOTLOADER_PROBLEMS = {"no_segments", "bad_layout", "no_memory", "read_failed", "hash_failed",
                       "sha256_mismatch", "no_descriptor", "not_run", "incomplete"}


def check_bootloader(bl):
    """The documented shapes of platform.bootloader; raises on anything else."""
    assert bl["offset"] == 0x2000
    assert bl["status"] in {"ok", "partial", "unknown"}, bl
    if bl["status"] == "ok":
        # Fully verified: the appended digest was recomputed by the firmware
        # (IDF doesn't check it for a non-secure bootloader) and the
        # date-independent code hash, the identity units are compared by, exists.
        assert HEX64.match(bl["sha256"]), bl
        assert bl["sha256_verified"] is True, bl
        assert isinstance(bl["code_sha256"], str) and HEX64.match(bl["code_sha256"]), bl
        assert bl["code_sha256"] != bl["sha256"], bl
        assert bl["image_len"] > 0
        assert bl.get("error") is None, bl
    elif bl["status"] == "partial":
        # The image is structurally valid (sha256 is the appended digest as
        # read) but a hashing step failed: never reported as ok.
        assert HEX64.match(bl["sha256"]), bl
        assert bl["image_len"] > 0
        assert bl["error"] in BOOTLOADER_PROBLEMS, bl
        assert isinstance(bl["sha256_verified"], bool), bl
        assert bl["code_sha256"] is None or HEX64.match(bl["code_sha256"]), bl
        assert not (bl["sha256_verified"] and bl["code_sha256"]), "complete result must be ok"
        if bl["error"] == "sha256_mismatch":
            assert bl["sha256_verified"] is False, bl
    else:
        # Unavailable is explicit: nulls plus an error, never a stale hash.
        assert bl["sha256"] is None and bl["code_sha256"] is None, bl
        assert bl["sha256_verified"] is False and bl["error"], bl


def _check_record(rec):
    for k in ("seq", "boot_id", "raw_reset"):
        assert isinstance(rec[k], int), (k, rec)
    assert isinstance(rec["reset_reason"], str) and rec["reset_reason"]
    assert HEX32.match(rec["store15_pre"]), rec
    if rec["marker_written"]:
        assert HEX32.match(rec["store15_readback"]), rec
    else:
        assert rec["store15_readback"] is None, rec
        assert rec["readback_ok"] is False, rec
    assert rec["ota_state"] in OTA_STATES
    assert rec["slot"] in {"factory", "ota_0", "ota_1", "unknown"}
    assert re.match(r"^[0-9a-f]{16}$", rec["elf_sha8"]), rec
    assert isinstance(rec["version"], str)


def test_requires_api_key():
    r = _get("/api/boot-evidence", key=False)
    assert r.status_code == 401


def test_shape_and_platform(evidence):
    assert evidence["marker_magic"] == "0x50574d31"
    assert isinstance(evidence["marker_write_enabled"], bool)
    assert HEX32.match(evidence["marker_now"])
    if evidence["marker_write_enabled"]:
        # Armed at boot and nothing in the firmware clears it.
        assert evidence["marker_now"] == evidence["marker_magic"]

    platform = evidence["platform"]
    assert isinstance(platform["chip_revision"], int)
    bl = platform["bootloader"]
    assert bl["offset"] == 0x2000
    check_bootloader(bl)
    # Strict on a known-good unit (the default, and what the .134 run uses):
    # fully verified with both hashes. Only a deliberate degraded-unit run
    # sets ARCTIC_ALLOW_BOOTLOADER_PARTIAL=1.
    if os.environ.get("ARCTIC_ALLOW_BOOTLOADER_PARTIAL") != "1":
        assert bl["status"] == "ok", bl
        assert bl["sha256_verified"] is True and isinstance(bl["code_sha256"], str), bl
    expected = os.environ.get("ARCTIC_BOOTLOADER_CODE_SHA256")
    if expected:
        assert bl["code_sha256"] == expected.lower(), bl
    assert platform["evidence_step_us"] >= 0
    assert 0 <= platform["bootloader_check_us"] <= platform["evidence_step_us"]

    assert evidence["history"] in {"ok", "empty", "unavailable", "invalid"}
    assert evidence["stored"] in STORED_STATES
    if evidence["history"] == "unavailable":
        assert evidence["stored"] == "unknown" and evidence["pin"]["saved"] == "unknown"
        assert evidence["ring"] == [] and evidence["current"]["saved"] == "failed"


def test_current_boot_is_the_newest_record(evidence):
    cur = evidence["current"]
    assert cur is not None
    _check_record(cur)
    assert cur["saved"] in SAVE_STATES
    events = _get("/api/events?limit=1").json()
    assert cur["boot_id"] == events["current_boot_id"]
    if cur["saved"] == "saved":
        assert evidence["ring"], "a saved boot must be in the ring"
        assert evidence["ring"][-1]["seq"] == cur["seq"]
        assert evidence["ring"][-1]["boot_id"] == cur["boot_id"]
    else:
        # The ring shows confirmed history only: never an unsaved attempt.
        assert all(r["boot_id"] != cur["boot_id"] for r in evidence["ring"]), evidence["ring"]
        assert cur["error"], cur
    if evidence["marker_write_enabled"]:
        assert cur["marker_written"] is True
        assert cur["readback_ok"] is True


def test_ring_and_pin(evidence):
    ring = evidence["ring"]
    assert len(ring) <= 8
    for rec in ring:
        _check_record(rec)
    seqs = [r["seq"] for r in ring]
    assert seqs == sorted(seqs) and len(set(seqs)) == len(seqs), seqs

    pin = evidence["pin"]
    assert isinstance(pin["pinned"], bool)
    assert isinstance(pin["hits"], int)
    assert pin["saved"] in STORED_STATES
    if evidence["stored"] == "saved":
        assert pin["saved"] == "saved", pin
    assert isinstance(pin["records"], list)
    if pin["pinned"]:
        prev, cand = pin["records"]
        _check_record(prev)
        _check_record(cand)
        assert cand["raw_reset"] == 0x07 and cand["store15_pre"] == "0x00000000"
        assert prev["readback_ok"] is True
        assert cand["seq"] == prev["seq"] + 1
        assert prev["elf_sha8"] == cand["elf_sha8"] and prev["slot"] == cand["slot"]
        for rec in (prev, cand):
            assert rec["ota_state"] in {"valid", "undefined"}
    else:
        assert pin["records"] == []
        assert pin["hits"] == 0


def test_status_summary_matches(evidence):
    status = _get("/api/status").json()
    be = status["boot_evidence"]
    cur = evidence["current"]
    assert be["boot_id"] == cur["boot_id"]
    assert be["raw_reset"] == cur["raw_reset"]
    assert be["store15_pre"] == cur["store15_pre"]
    assert be["store15_readback"] == cur["store15_readback"]


def test_spec_documents_the_endpoint():
    import yaml

    spec = yaml.safe_load(
        (Path(__file__).resolve().parents[2] / "docs" / "openapi.yaml").read_text(encoding="utf-8"))
    op = spec["paths"]["/api/boot-evidence"]["get"]
    schema = op["responses"]["200"]["content"]["application/json"]["schema"]
    assert {"platform", "pin", "ring", "current", "stored"} <= set(schema["required"])
    props = schema["properties"]
    assert set(props["stored"]["enum"]) == STORED_STATES
    assert set(props["pin"]["properties"]["saved"]["enum"]) == STORED_STATES
    assert "history_resets" not in props
    bl = props["platform"]["properties"]["bootloader"]["properties"]
    for k in ("sha256", "code_sha256"):
        assert bl[k]["nullable"] is True
    assert bl["sha256_verified"]["type"] == "boolean"

    clear = spec["paths"]["/api/brownout/clear"]["post"]["responses"]
    for code in ("200", "500"):
        p = clear[code]["content"]["application/json"]["schema"]["properties"]
        assert set(p["pin"]["enum"]) == {"cleared", "already_empty", "unavailable", "failed",
                                         "uncertain"}
