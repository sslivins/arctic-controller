#!/usr/bin/env python3
"""Partition-table gate (#429).

A unit that only takes app OTAs keeps the partition table it was flashed
with. The table changes only through an approved USB migration
(docs/usb-migration.md), so CI and the release pin it:

  tests/partition_table/manifest.json
    {"expected": "<sha256 of the table this tree builds>",
     "transitions": [{"id": "...", "from": "<sha256>", "to": "<expected>"}]}

Subcommands (all fail closed, exit 1 with a ::error:: line):

  csv-digest PARTITIONS.csv      digest of the table IDF would build from the CSV
  build      --table BIN --sdkconfig-h H [--manifest M]
                                 the built table must be `expected`, at 0x8000, 16MB flash
  mode       --latest BIN [--manifest M]
                                 field baseline -> "migrate" (it is a transition's
                                 `from`) or "same" (it is `expected`); anything else fails
  ota-proof  --mode M --baseline-table BIN --info-json J [fingerprint]
                                 after the OTA: committed, on the field's table, capture state right
  migrated   --table BIN --info-json J [fingerprint]
                                 after the USB migration: approved table, capture ready and recording
             fingerprint: --ota-status-json J --running LABEL --build-sha SHA --version V
  attest     --mode ... --baseline-tag ... --baseline-digest ... --target-digest ...
             --ota-ok ... --migration-ok ... --fallback-used ...
                                 prints the attestation's partition_table block (JSON)
  check-attestation --attestation FILE --baseline-table BIN [--manifest M] [--built-digest X]
                                 validates that block against the manifest and the
                                 latest release's table as it is now

Writes `key=value` lines to $GITHUB_OUTPUT when it is set.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_MANIFEST = ROOT / "tests" / "partition_table" / "manifest.json"
TABLE_OFFSET = 0x8000
TABLE_MAX_LEN = 0xC00
FLASH_SIZE = 16 * 1024 * 1024
SHA_RE = re.compile(r"^[0-9a-f]{64}$")


class GateError(Exception):
    pass


# ---------------------------------------------------------------------------
# Partition table generation (the subset of gen_esp32part.py this repo uses)
# ---------------------------------------------------------------------------
_TYPES = {"app": 0x00, "data": 0x01}
_SUBTYPES = {
    0x00: {"factory": 0x00, "test": 0x20, **{f"ota_{i}": 0x10 + i for i in range(16)}},
    0x01: {
        "ota": 0x00, "phy": 0x01, "nvs": 0x02, "coredump": 0x03, "nvs_keys": 0x04,
        "efuse": 0x05, "undefined": 0x06, "esphttpd": 0x80, "fat": 0x81,
        "spiffs": 0x82, "littlefs": 0x83,
    },
}


def _num(text: str) -> int:
    text = text.strip()
    mult = 1
    if text[-1:].upper() == "K":
        mult, text = 1024, text[:-1]
    elif text[-1:].upper() == "M":
        mult, text = 1024 * 1024, text[:-1]
    return int(text, 0) * mult


def table_from_csv(csv_text: str) -> bytes:
    entries = b""
    for raw in csv_text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        fields = [f.strip() for f in line.split(",")]
        if len(fields) < 5:
            raise GateError(f"partition line has too few fields: {raw!r}")
        name, ptype, subtype, offset, size = fields[:5]
        flags = fields[5] if len(fields) > 5 else ""
        if flags:
            raise GateError(f"partition flags are not supported here: {raw!r}")
        if not offset:
            raise GateError(f"partition {name} has no explicit offset")
        t = _TYPES[ptype] if ptype in _TYPES else int(ptype, 0)
        if subtype in _SUBTYPES.get(t, {}):
            st = _SUBTYPES[t][subtype]
        else:
            st = int(subtype, 0)
        label = name.encode()
        if len(label) > 16:
            raise GateError(f"partition name too long: {name}")
        entries += struct.pack("<2sBBLL16sL", b"\xaa\x50", t, st, _num(offset), _num(size),
                               label.ljust(16, b"\x00"), 0)
    entries += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(entries).digest()
    if len(entries) > TABLE_MAX_LEN:
        raise GateError("partition table too long")
    return entries + b"\xff" * (TABLE_MAX_LEN - len(entries))


def parse_table(blob: bytes) -> list[dict]:
    """Entries of a binary table (label, type, subtype, offset, size)."""
    out = []
    for i in range(0, min(len(blob), TABLE_MAX_LEN), 32):
        e = blob[i:i + 32]
        if e[:2] != b"\xaa\x50":
            break
        _, t, st, off, size, label, _flags = struct.unpack("<2sBBLL16sL", e)
        out.append({"label": label.rstrip(b"\x00").decode(), "type": t, "subtype": st,
                    "offset": off, "size": size})
    return out


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# ---------------------------------------------------------------------------
# Manifest
# ---------------------------------------------------------------------------
def load_manifest(path: Path) -> dict:
    if not path.is_file():
        raise GateError(f"partition-table manifest missing: {path}")
    try:
        m = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise GateError(f"partition-table manifest is malformed: {exc}") from exc
    if not isinstance(m, dict) or not SHA_RE.match(str(m.get("expected", ""))):
        raise GateError("partition-table manifest: `expected` must be a lowercase sha256")
    trans = m.get("transitions", [])
    if not isinstance(trans, list):
        raise GateError("partition-table manifest: `transitions` must be a list")
    ids = set()
    for t in trans:
        if not isinstance(t, dict):
            raise GateError("partition-table manifest: transition must be an object")
        tid, frm, to = t.get("id"), str(t.get("from", "")), str(t.get("to", ""))
        if not tid or not isinstance(tid, str) or tid in ids:
            raise GateError("partition-table manifest: transition ids must be unique strings")
        ids.add(tid)
        if not SHA_RE.match(frm) or not SHA_RE.match(to):
            raise GateError(f"partition-table manifest: transition {tid} needs sha256 from/to")
        if to != m["expected"]:
            raise GateError(f"partition-table manifest: transition {tid} `to` is not `expected`")
        if frm == to:
            raise GateError(f"partition-table manifest: transition {tid} is a no-op")
    return m


def resolve_mode(manifest: dict, latest_digest: str) -> tuple[str, str | None]:
    if latest_digest == manifest["expected"]:
        return "same", None
    for t in manifest.get("transitions", []):
        if t["from"] == latest_digest:
            return "migrate", t["id"]
    raise GateError(
        f"The latest release's partition table ({latest_digest}) is neither this tree's "
        f"table nor an approved transition's `from`. Fielded devices cannot get this build.")


def check_build(manifest: dict, table: bytes, sdkconfig_h: str) -> str:
    digest = sha256(table)
    if not re.search(r"^#define CONFIG_PARTITION_TABLE_OFFSET 0x8000$", sdkconfig_h, re.M):
        raise GateError("CONFIG_PARTITION_TABLE_OFFSET is not 0x8000. Fielded devices have "
                        "their table at 0x8000 and can never move it.")
    if not re.search(r'^#define CONFIG_ESPTOOLPY_FLASHSIZE "16MB"$', sdkconfig_h, re.M):
        raise GateError("The flash size is not 16MB.")
    if digest != manifest["expected"]:
        raise GateError(
            f"The built partition table ({digest}) is not the approved one "
            f"({manifest['expected']}). The table changes only through an approved USB "
            f"migration: see docs/usb-migration.md and tests/partition_table/manifest.json.")
    return digest


def check_attestation_block(att: dict, manifest: dict, baseline_digest: str,
                            built_digest: str | None = None) -> dict:
    """The attestation must prove the path *today's* field baseline takes.

    baseline_digest is the digest of the latest release's table, read when
    the attestation is consumed (reuse or release), not when it was made. An
    attestation for a `migrate` run does not cover a build whose baseline is
    already the new table, and the other way round."""
    pt = att.get("partition_table")
    if not isinstance(pt, dict):
        raise GateError("attestation has no partition_table block")
    if not SHA_RE.match(str(baseline_digest or "")):
        raise GateError("the current field baseline's table digest is required")
    want_mode, want_tid = resolve_mode(manifest, baseline_digest)
    if pt.get("mode") != want_mode:
        raise GateError(f"attestation mode {pt.get('mode')!r} does not match the current field "
                        f"baseline, which needs {want_mode!r}")
    if pt.get("baseline_digest") != baseline_digest:
        raise GateError("attestation baseline_digest is not the current field baseline's table")
    if want_mode == "migrate" and pt.get("migration_id") != want_tid:
        raise GateError(f"attestation migration_id {pt.get('migration_id')!r} is not the "
                        f"transition for the current baseline ({want_tid})")
    exp = manifest["expected"]
    if pt.get("target_digest") != exp:
        raise GateError("attestation target_digest is not the manifest's expected table")
    if built_digest is not None and pt.get("target_digest") != built_digest:
        raise GateError("attestation target_digest is not the built table")
    if pt.get("ota_ok") is not True:
        raise GateError("attestation: the OTA proof did not pass")
    if pt.get("fallback_used") is not False:
        raise GateError("attestation: the USB fallback was used")
    mode = pt.get("mode")
    if mode == "migrate":
        tid = pt.get("migration_id")
        match = [t for t in manifest.get("transitions", []) if t["id"] == tid]
        if not match:
            raise GateError(f"attestation migration_id {tid!r} is not in the manifest")
        t = match[0]
        if pt.get("baseline_digest") != t["from"] or t["to"] != exp:
            raise GateError("attestation baseline/target do not match the transition")
        if pt.get("migration_ok") is not True:
            raise GateError("attestation: the USB migration did not pass")
    elif mode == "same":
        if pt.get("baseline_digest") != exp:
            raise GateError("attestation mode same but baseline is not the expected table")
        if pt.get("migration_ok") != "skipped" or pt.get("migration_id") is not None:
            raise GateError("attestation mode same must have migration_ok 'skipped'")
    else:
        raise GateError(f"attestation partition_table mode {mode!r} is invalid")
    return pt


def check_reusable(att: dict, tree_sha: str) -> None:
    """What reuse-attestation requires besides the table block: the record is
    for this exact tree and every hardware suite passed."""
    if att.get("tree_sha") != tree_sha:
        raise GateError(f"attestation tree_sha {att.get('tree_sha')!r} is not this tree ({tree_sha})")
    for suite in ("ui", "api", "web"):
        if att.get("suites", {}).get(suite) != "success":
            raise GateError(f"attestation suite {suite!r} did not pass")


def _info(info_json: str) -> dict:
    try:
        d = json.loads(info_json)
    except ValueError as exc:
        raise GateError(f"/api/info did not parse: {exc}; got {info_json[:200]!r}") from exc
    if not isinstance(d, dict):
        raise GateError("/api/info is not an object")
    return d


def _same_partitions(info: dict, table: bytes, what: str) -> None:
    want = sorted((p["label"], p["type"], p["subtype"], p["offset"], p["size"]) for p in parse_table(table))
    got = sorted((p.get("label"), p.get("type"), p.get("subtype"), p.get("offset"), p.get("size"))
                 for p in info.get("partitions") or [])
    if got != want:
        raise GateError(f"the device's partitions are not {what}: device {got}, expected {want}")


def _build_and_commit(info: dict, ota_status: dict | None, running: str | None,
                      build_sha: str | None, version: str | None,
                      states: tuple = ("valid",), commits: tuple = ("committed",)) -> None:
    ota = info.get("ota") or {}
    if ota.get("image_state") not in states:
        raise GateError(f"ota.image_state is {ota.get('image_state')!r}, expected one of {states}")
    if running is not None and ota.get("running_partition") != running:
        raise GateError(f"running from {ota.get('running_partition')!r}, expected {running!r}")
    if version is not None and info.get("version") != version:
        raise GateError(f"the device runs {info.get('version')!r}, expected {version!r}")
    if ota_status is not None:
        if ota_status.get("commit_status") not in commits:
            raise GateError(f"commit_status is {ota_status.get('commit_status')!r}, expected one of {commits}")
        if ota_status.get("running_partition") not in (None, ota.get("running_partition")):
            raise GateError("/api/ota/status and /api/info disagree on the running partition")
        if build_sha is not None and ota_status.get("build_sha") != build_sha:
            raise GateError(f"the device's build_sha is {ota_status.get('build_sha')!r}, "
                            f"expected {build_sha!r}")
    elif build_sha is not None:
        raise GateError("a build fingerprint check needs /api/ota/status")


def check_ota_proof(mode: str, info: dict, baseline_table: bytes, ota_status: dict | None = None,
                    running: str | None = None, build_sha: str | None = None,
                    version: str | None = None) -> None:
    """After the OTA: this build, committed, from the slot the OTA wrote, on
    the field's table, with the capture state that table implies.

    The baseline install erases flash and boots ota_0, so an OTA that really
    happened runs from ota_1 (running='ota_1')."""
    _build_and_commit(info, ota_status, running, build_sha, version)
    _same_partitions(info, baseline_table, "the release's table")
    geo = (info.get("history") or {}).get("geometry")
    fc = info.get("fault_capture") or {}
    if mode == "migrate":
        if geo != "legacy_2m":
            raise GateError(f"history.geometry is {geo!r} on the old table, expected 'legacy_2m'")
        if fc.get("available") is not False or fc.get("reason") != "partition_table":
            raise GateError(f"fault_capture on the old table is {fc!r}, expected "
                            "available false, reason partition_table")
    elif mode == "same":
        if geo != "current":
            raise GateError(f"history.geometry is {geo!r}, expected 'current'")
    else:
        raise GateError(f"unknown mode {mode!r}")


MIGRATED_GATES = ("usb_initial", "valid")


def check_migrated(info: dict, table: bytes, ota_status: dict | None = None,
                   running: str | None = None, build_sha: str | None = None,
                   version: str | None = None) -> None:
    """After the USB migration: the approved table, and capture open.

    The gate reads usb_initial only if otadata is still blank. The IDF 6.1
    bootloader writes ota_seq into blank otadata on the first boot (state
    valid), so a migrated unit normally reports valid. Both mean a committed
    image with nothing pending; anything else (pending_verify, ...) fails.

    Positive evidence only: the scan finished (ready) and new trips are
    written (recording), no commit hold, and (when given) this build running
    from ota_0, where the migration put it. A USB-written image has nothing
    to commit: image_state valid (or undefined with blank otadata) and
    commit_status committed or not_pending."""
    _build_and_commit(info, ota_status, running, build_sha, version,
                      states=("valid", "undefined"), commits=("committed", "not_pending"))
    if (info.get("ota") or {}).get("hold") is True:
        raise GateError("an OTA commit hold is active after the migration")
    _same_partitions(info, table, "the approved table")
    geo = (info.get("history") or {}).get("geometry")
    if geo != "current":
        raise GateError(f"history.geometry is {geo!r} after the migration, expected 'current'")
    fc = info.get("fault_capture") or {}
    if (fc.get("available") is not True or fc.get("gate") not in MIGRATED_GATES
            or fc.get("ready") is not True or fc.get("recording") is not True):
        raise GateError(f"fault_capture after the migration is {fc!r}, expected available, "
                        "ready and recording true with gate usb_initial or valid")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def _out(**kv) -> None:
    path = os.environ.get("GITHUB_OUTPUT")
    for k, v in kv.items():
        print(f"{k}={v}")
    if path:
        with open(path, "a", encoding="utf-8") as fh:
            for k, v in kv.items():
                fh.write(f"{k}={v}\n")


def _bool(text: str):
    if text in ("true", "True", "1"):
        return True
    if text in ("false", "False", "0"):
        return False
    if text == "skipped":
        return "skipped"
    raise GateError(f"not a boolean: {text!r}")


def _fingerprint_args(p) -> None:
    p.add_argument("--ota-status-json", help="/api/ota/status body (commit + build_sha)")
    p.add_argument("--running", help="expected running partition label")
    p.add_argument("--build-sha", help="expected /api/ota/status build_sha")
    p.add_argument("--version", help="expected /api/info version")


def _fingerprint(a) -> tuple:
    ota = _info(a.ota_status_json) if a.ota_status_json else None
    return ota, a.running, a.build_sha, a.version


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("csv-digest")
    p.add_argument("csv", type=Path)
    p = sub.add_parser("build")
    p.add_argument("--table", type=Path, required=True)
    p.add_argument("--sdkconfig-h", type=Path, required=True)
    p.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    p = sub.add_parser("mode")
    p.add_argument("--latest", type=Path, required=True)
    p.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    p = sub.add_parser("ota-proof")
    p.add_argument("--mode", required=True)
    p.add_argument("--baseline-table", type=Path, required=True)
    p.add_argument("--info-json", required=True)
    _fingerprint_args(p)
    p = sub.add_parser("migrated")
    p.add_argument("--table", type=Path, required=True)
    p.add_argument("--info-json", required=True)
    _fingerprint_args(p)
    p = sub.add_parser("attest")
    for name in ("mode", "baseline-tag", "baseline-digest", "target-digest", "ota-ok",
                 "migration-ok", "fallback-used"):
        p.add_argument(f"--{name}", required=True)
    p.add_argument("--migration-id", default="")
    p = sub.add_parser("check-attestation")
    p.add_argument("--attestation", type=Path, required=True)
    p.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    p.add_argument("--baseline-table", type=Path, required=True,
                   help="the latest release's partition-table.bin, read now")
    p.add_argument("--built-digest")
    p.add_argument("--tree-sha", help="also require this tree and passing ui/api/web suites")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "csv-digest":
            print(sha256(table_from_csv(a.csv.read_text(encoding="utf-8"))))
        elif a.cmd == "build":
            m = load_manifest(a.manifest)
            if not a.table.is_file():
                raise GateError(f"built table missing: {a.table}")
            d = check_build(m, a.table.read_bytes(), a.sdkconfig_h.read_text(encoding="utf-8"))
            _out(table_digest=d)
            print(f"OK: the built partition table is the approved one ({d})")
        elif a.cmd == "mode":
            m = load_manifest(a.manifest)
            if not a.latest.is_file():
                raise GateError(f"latest release table missing: {a.latest}")
            d = sha256(a.latest.read_bytes())
            mode, tid = resolve_mode(m, d)
            _out(digest=d, mode=mode, migration_id=tid or "")
        elif a.cmd == "ota-proof":
            check_ota_proof(a.mode, _info(a.info_json), a.baseline_table.read_bytes(),
                            *_fingerprint(a))
            print(f"OK: OTA proof ({a.mode})")
        elif a.cmd == "migrated":
            check_migrated(_info(a.info_json), a.table.read_bytes(), *_fingerprint(a))
            print("OK: migrated to the approved table; fault capture open")
        elif a.cmd == "attest":
            block = {
                "baseline_tag": a.baseline_tag, "baseline_digest": a.baseline_digest,
                "target_digest": a.target_digest, "mode": a.mode,
                "migration_id": a.migration_id or None, "ota_ok": _bool(a.ota_ok),
                "migration_ok": _bool(a.migration_ok), "fallback_used": _bool(a.fallback_used),
            }
            print(json.dumps(block, sort_keys=True))
        elif a.cmd == "check-attestation":
            m = load_manifest(a.manifest)
            att = json.loads(a.attestation.read_text(encoding="utf-8"))
            if not a.baseline_table.is_file():
                raise GateError(f"latest release table missing: {a.baseline_table}")
            if a.tree_sha is not None:
                check_reusable(att, a.tree_sha)
            pt = check_attestation_block(att, m, sha256(a.baseline_table.read_bytes()), a.built_digest)
            print(f"OK: partition_table attestation ({pt['mode']})")
    except GateError as exc:
        print(f"::error::{exc}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
