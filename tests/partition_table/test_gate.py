"""Partition-table gate (#429): the table changes only through an approved
USB migration, pinned in tests/partition_table/manifest.json.

These tests exercise tools/partition_gate.py, which device-tests.yml and
create-release.yml call. Every negative case must fail closed.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "tests" / "partition_table" / "manifest.json"

_spec = importlib.util.spec_from_file_location("partition_gate", ROOT / "tools" / "partition_gate.py")
gate = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gate)

SDKCONFIG_H_OK = (
    "#define CONFIG_PARTITION_TABLE_OFFSET 0x8000\n"
    '#define CONFIG_ESPTOOLPY_FLASHSIZE "16MB"\n'
)
LEGACY_CSV = """\
nvs,data,nvs,0x9000,256K,
otadata,data,ota,0x49000,8K,
phy_init,data,phy,0x4B000,4K,
ota_0,app,ota_0,0x50000,4M,
ota_1,app,ota_1,0x450000,4M,
coredump,data,coredump,0x850000,256K,
dbglog,data,0x40,0x890000,512K,
history,data,0x40,0x910000,2M,
reserved,data,0x40,0xB10000,0x4F0000,
"""


def _manifest() -> dict:
    return gate.load_manifest(MANIFEST)


def _current_table() -> bytes:
    return gate.table_from_csv((ROOT / "partitions.csv").read_text(encoding="utf-8"))


def _legacy_table() -> bytes:
    return gate.table_from_csv(LEGACY_CSV)


# --- the tree -------------------------------------------------------------

def test_partitions_csv_builds_the_expected_table():
    # A CSV edit changes this digest and fails here, before any build.
    assert gate.sha256(_current_table()) == _manifest()["expected"]


def test_the_transition_starts_at_the_3_16_table():
    m = _manifest()
    assert [t["id"] for t in m["transitions"]] == ["usb-history-0x6F0000"]
    assert m["transitions"][0]["from"] == gate.sha256(_legacy_table())
    assert m["transitions"][0]["to"] == m["expected"]


def test_generator_matches_known_idf_digests():
    # Digests of the binaries IDF v6.1 built (v3.16.0 release asset and the
    # 3.17 build); the generator must reproduce gen_esp32part byte for byte.
    assert gate.sha256(_legacy_table()) == "c789a9d6bd458c63ab48f166b60c7bebde446f9457c92c58ccfb45f3bc102b79"
    assert gate.sha256(_current_table()) == "417aa3ed14614f587e045a12be6d34bda7f0259c8fcfd18c53c8dcc5c0f19f13"


def test_current_table_layout():
    parts = {p["label"]: p for p in gate.parse_table(_current_table())}
    assert parts["history"]["offset"] == 0x910000
    assert parts["history"]["size"] == 0x6F0000
    assert "reserved" not in parts
    legacy = {p["label"]: p for p in gate.parse_table(_legacy_table())}
    for label in ("nvs", "otadata", "phy_init", "ota_0", "ota_1", "coredump", "dbglog"):
        assert parts[label] == legacy[label], label


# --- build gate -----------------------------------------------------------

def test_build_passes_on_the_expected_table():
    assert gate.check_build(_manifest(), _current_table(), SDKCONFIG_H_OK) == _manifest()["expected"]


def test_build_fails_on_an_edited_csv():
    edited = (ROOT / "partitions.csv").read_text(encoding="utf-8").replace("0x6F0000", "0x6E0000")
    with pytest.raises(gate.GateError, match="not the approved one"):
        gate.check_build(_manifest(), gate.table_from_csv(edited), SDKCONFIG_H_OK)


def test_build_fails_on_a_custom_table_file():
    # A custom table path in sdkconfig builds some other table: same check.
    with pytest.raises(gate.GateError, match="not the approved one"):
        gate.check_build(_manifest(), _legacy_table(), SDKCONFIG_H_OK)


def test_build_fails_on_a_moved_table_offset():
    h = SDKCONFIG_H_OK.replace("0x8000", "0x9000")
    with pytest.raises(gate.GateError, match="0x8000"):
        gate.check_build(_manifest(), _current_table(), h)


def test_build_fails_on_another_flash_size():
    h = SDKCONFIG_H_OK.replace('"16MB"', '"8MB"')
    with pytest.raises(gate.GateError, match="16MB"):
        gate.check_build(_manifest(), _current_table(), h)


def test_cli_build_gate(tmp_path):
    table = tmp_path / "partition-table.bin"
    table.write_bytes(_current_table())
    h = tmp_path / "sdkconfig.h"
    h.write_text(SDKCONFIG_H_OK)
    assert gate.main(["build", "--table", str(table), "--sdkconfig-h", str(h)]) == 0
    table.write_bytes(_legacy_table())
    assert gate.main(["build", "--table", str(table), "--sdkconfig-h", str(h)]) == 1
    assert gate.main(["build", "--table", str(tmp_path / "missing"), "--sdkconfig-h", str(h)]) == 1


# --- manifest -------------------------------------------------------------

def _write(tmp_path, obj) -> Path:
    p = tmp_path / "manifest.json"
    p.write_text(obj if isinstance(obj, str) else json.dumps(obj))
    return p


def test_missing_manifest_fails(tmp_path):
    with pytest.raises(gate.GateError, match="missing"):
        gate.load_manifest(tmp_path / "nope.json")


@pytest.mark.parametrize("bad", [
    "{not json",
    {"transitions": []},
    {"expected": "ABC", "transitions": []},
    {"expected": "0" * 64, "transitions": {}},
    {"expected": "0" * 64, "transitions": [{"id": "x", "from": "1" * 64}]},
    {"expected": "0" * 64, "transitions": [{"id": "x", "from": "1" * 64, "to": "2" * 64}]},
    {"expected": "0" * 64, "transitions": [{"id": "x", "from": "0" * 64, "to": "0" * 64}]},
    {"expected": "0" * 64, "transitions": [{"id": "x", "from": "1" * 64, "to": "0" * 64},
                                           {"id": "x", "from": "2" * 64, "to": "0" * 64}]},
])
def test_malformed_manifest_fails(tmp_path, bad):
    with pytest.raises(gate.GateError):
        gate.load_manifest(_write(tmp_path, bad))


# --- field baseline mode ---------------------------------------------------

def test_mode_migrate_from_the_3_16_table():
    assert gate.resolve_mode(_manifest(), gate.sha256(_legacy_table())) == ("migrate", "usb-history-0x6F0000")


def test_mode_same_after_the_release():
    assert gate.resolve_mode(_manifest(), _manifest()["expected"]) == ("same", None)


def test_mode_fails_on_an_unapproved_latest_table():
    with pytest.raises(gate.GateError, match="neither"):
        gate.resolve_mode(_manifest(), hashlib.sha256(b"other").hexdigest())


def test_cli_mode(tmp_path, monkeypatch):
    out = tmp_path / "out"
    monkeypatch.setenv("GITHUB_OUTPUT", str(out))
    latest = tmp_path / "latest.bin"
    latest.write_bytes(_legacy_table())
    assert gate.main(["mode", "--latest", str(latest)]) == 0
    assert "mode=migrate" in out.read_text()
    latest.write_bytes(b"\xff" * 0xC00)
    assert gate.main(["mode", "--latest", str(latest)]) == 1


# --- attestation ------------------------------------------------------------

def _att(**over) -> dict:
    m = _manifest()
    block = {
        "baseline_tag": "v3.16.0", "baseline_digest": m["transitions"][0]["from"],
        "target_digest": m["expected"], "mode": "migrate",
        "migration_id": "usb-history-0x6F0000", "ota_ok": True, "migration_ok": True,
        "fallback_used": False,
    }
    block.update(over)
    return {"partition_table": block}


def _from() -> str:
    return _manifest()["transitions"][0]["from"]


def _same_att() -> dict:
    m = _manifest()
    return _att(mode="same", baseline_digest=m["expected"], migration_id=None, migration_ok="skipped")


def test_attestation_migrate_ok():
    gate.check_attestation_block(_att(), _manifest(), _from(), _manifest()["expected"])


def test_attestation_same_ok():
    m = _manifest()
    gate.check_attestation_block(_same_att(), m, m["expected"])


def test_migrate_evidence_does_not_cover_a_same_baseline():
    """Made while 3.16 was the field baseline; consumed after 3.17 released."""
    m = _manifest()
    with pytest.raises(gate.GateError, match="needs 'same'"):
        gate.check_attestation_block(_att(), m, m["expected"])


def test_same_evidence_does_not_cover_a_migrate_baseline():
    with pytest.raises(gate.GateError, match="needs 'migrate'"):
        gate.check_attestation_block(_same_att(), _manifest(), _from())


def test_attestation_needs_an_approved_current_baseline():
    with pytest.raises(gate.GateError, match="neither"):
        gate.check_attestation_block(_att(), _manifest(), "2" * 64)
    with pytest.raises(gate.GateError, match="digest is required"):
        gate.check_attestation_block(_att(), _manifest(), "")


def test_handoff_after_release():
    """After 3.17 ships, the transition stays in the manifest; a new build's
    evidence is `same` and the old migrate evidence stops being reusable."""
    m = _manifest()
    assert gate.resolve_mode(m, m["expected"]) == ("same", None)
    gate.check_attestation_block(_same_att(), m, m["expected"], m["expected"])
    with pytest.raises(gate.GateError):
        gate.check_attestation_block(_att(), m, m["expected"], m["expected"])


@pytest.mark.parametrize("over, match", [
    ({"target_digest": "1" * 64}, "target_digest"),
    ({"ota_ok": False}, "OTA proof"),
    ({"fallback_used": True}, "fallback"),
    ({"migration_ok": False}, "migration did not pass"),
    ({"migration_ok": "skipped"}, "migration did not pass"),
    ({"migration_id": "other"}, "not the transition"),
    ({"baseline_digest": "1" * 64}, "current field baseline"),
    ({"mode": "both"}, "does not match"),
    ({"mode": "same", "migration_ok": "skipped", "migration_id": None}, "does not match"),
])
def test_attestation_rejects(over, match):
    with pytest.raises(gate.GateError, match=match):
        gate.check_attestation_block(_att(**over), _manifest(), _from())


def test_attestation_same_with_a_migration_fails():
    m = _manifest()
    with pytest.raises(gate.GateError, match="skipped"):
        gate.check_attestation_block(_att(mode="same", baseline_digest=m["expected"]), m, m["expected"])


def test_attestation_missing_block_fails():
    with pytest.raises(gate.GateError, match="no partition_table"):
        gate.check_attestation_block({}, _manifest(), _from())


def test_release_rejects_a_build_on_another_table():
    with pytest.raises(gate.GateError, match="not the built table"):
        gate.check_attestation_block(_att(), _manifest(), _from(), built_digest="1" * 64)


def test_cli_attest_round_trip(tmp_path, capsys):
    m = _manifest()
    assert gate.main([
        "attest", "--mode", "migrate", "--baseline-tag", "v3.16.0",
        "--baseline-digest", m["transitions"][0]["from"], "--target-digest", m["expected"],
        "--ota-ok", "true", "--migration-ok", "true", "--fallback-used", "false",
        "--migration-id", "usb-history-0x6F0000",
    ]) == 0
    block = json.loads(capsys.readouterr().out)
    att = tmp_path / "att.json"
    att.write_text(json.dumps({"partition_table": block}))
    legacy = tmp_path / "legacy.bin"
    legacy.write_bytes(_legacy_table())
    current = tmp_path / "current.bin"
    current.write_bytes(_current_table())
    assert gate.main(["check-attestation", "--attestation", str(att), "--baseline-table", str(legacy),
                      "--built-digest", m["expected"]]) == 0
    # The same evidence once the field baseline already has the new table.
    assert gate.main(["check-attestation", "--attestation", str(att), "--baseline-table", str(current),
                      "--built-digest", m["expected"]]) == 1
    # No baseline table: fail closed.
    assert gate.main(["check-attestation", "--attestation", str(att),
                      "--baseline-table", str(tmp_path / "missing.bin")]) == 1


# --- device proofs ----------------------------------------------------------

def _info_for(table: bytes, **over) -> dict:
    info = {
        "partitions": [dict(p) for p in gate.parse_table(table)],
        "history": {"geometry": "legacy_2m"},
        "fault_capture": {"available": False, "reason": "partition_table", "gate": "valid"},
        "ota": {"image_state": "valid", "running_partition": "ota_1", "hold": False},
    }
    info.update(over)
    return info


def test_ota_proof_on_the_old_table():
    gate.check_ota_proof("migrate", _info_for(_legacy_table()), _legacy_table())


@pytest.mark.parametrize("over, match", [
    ({"ota": {"image_state": "pending_verify"}}, "image_state"),
    ({"history": {"geometry": "current"}}, "legacy_2m"),
    ({"fault_capture": {"available": True, "reason": None}}, "partition_table"),
    ({"fault_capture": {"available": False, "reason": "no_memory"}}, "partition_table"),
])
def test_ota_proof_rejects(over, match):
    with pytest.raises(gate.GateError, match=match):
        gate.check_ota_proof("migrate", _info_for(_legacy_table(), **over), _legacy_table())


def test_ota_proof_rejects_other_partitions():
    info = _info_for(_current_table())
    with pytest.raises(gate.GateError, match="release's table"):
        gate.check_ota_proof("migrate", info, _legacy_table())


def test_ota_proof_same_mode():
    info = _info_for(_current_table(), history={"geometry": "current"},
                     fault_capture={"available": True, "reason": None, "gate": "valid"})
    gate.check_ota_proof("same", info, _current_table())


def test_migrated():
    ok = _info_for(_current_table(), history={"geometry": "current"},
                   fault_capture={"available": True, "ready": True, "recording": True,
                                  "reason": None, "gate": "usb_initial"},
                   ota={"image_state": "undefined", "running_partition": "ota_0", "hold": False})
    gate.check_migrated(ok, _current_table())
    with pytest.raises(gate.GateError, match="approved table"):
        gate.check_migrated(_info_for(_legacy_table(), history={"geometry": "current"}), _current_table())
    # The bootloader writes ota_seq into blank otadata on first boot: valid is the usual gate.
    gate.check_migrated(dict(ok, fault_capture=dict(ok["fault_capture"], gate="valid")), _current_table())
    bad = dict(ok, fault_capture={"available": False, "reason": "partition_table", "gate": "usb_initial"})
    with pytest.raises(gate.GateError, match="usb_initial"):
        gate.check_migrated(bad, _current_table())
    pending = dict(ok, fault_capture=dict(ok["fault_capture"], gate="pending_verify"))
    with pytest.raises(gate.GateError, match="pending_verify"):
        gate.check_migrated(pending, _current_table())


def test_cli_ota_proof_rejects_garbage(tmp_path):
    t = tmp_path / "t.bin"
    t.write_bytes(_legacy_table())
    assert gate.main(["ota-proof", "--mode", "migrate", "--baseline-table", str(t), "--info-json", ""]) == 1
    assert gate.main(["ota-proof", "--mode", "migrate", "--baseline-table", str(t),
                      "--info-json", json.dumps(_info_for(_legacy_table()))]) == 0


def _migrated_ok() -> dict:
    return _info_for(_current_table(), version="3.17.0", history={"geometry": "current"},
                     fault_capture={"available": True, "ready": True, "recording": True,
                                    "reason": None, "gate": "valid"},
                     ota={"image_state": "valid", "running_partition": "ota_0", "hold": False})


OTA_OK = {"commit_status": "not_pending", "running_partition": "ota_0", "build_sha": "abc1234"}


def test_migrated_with_the_build_fingerprint():
    gate.check_migrated(_migrated_ok(), _current_table(), OTA_OK, "ota_0", "abc1234", "3.17.0")


@pytest.mark.parametrize("info_over, ota_over, match", [
    ({"fault_capture": {"available": True, "ready": False, "recording": False, "gate": "valid"}}, {}, "ready"),
    ({"fault_capture": {"available": True, "ready": True, "recording": False, "gate": "valid"}}, {}, "recording"),
    ({"ota": {"image_state": "valid", "running_partition": "ota_1", "hold": False}}, {}, "running from"),
    ({"ota": {"image_state": "valid", "running_partition": "ota_0", "hold": True}}, {}, "hold"),
    ({"version": "3.16.0"}, {}, "runs"),
    ({}, {"build_sha": "0000000"}, "build_sha"),
    ({}, {"commit_status": "waiting_for_ui"}, "commit_status"),
])
def test_migrated_needs_positive_evidence(info_over, ota_over, match):
    info = dict(_migrated_ok(), **info_over)
    with pytest.raises(gate.GateError, match=match):
        gate.check_migrated(info, _current_table(), dict(OTA_OK, **ota_over), "ota_0", "abc1234", "3.17.0")


def test_ota_proof_needs_the_flipped_slot_and_a_commit():
    ota = {"commit_status": "committed", "running_partition": "ota_1", "build_sha": "abc1234"}
    info = _info_for(_legacy_table())
    gate.check_ota_proof("migrate", info, _legacy_table(), ota, "ota_1", "abc1234")
    with pytest.raises(gate.GateError, match="running from"):
        gate.check_ota_proof("migrate", info, _legacy_table(), dict(ota, running_partition="ota_0"), "ota_0x")
    with pytest.raises(gate.GateError, match="commit_status"):
        gate.check_ota_proof("migrate", info, _legacy_table(), dict(ota, commit_status="not_pending"), "ota_1")
    with pytest.raises(gate.GateError, match="needs /api/ota/status"):
        gate.check_ota_proof("migrate", info, _legacy_table(), None, "ota_1", "abc1234")
