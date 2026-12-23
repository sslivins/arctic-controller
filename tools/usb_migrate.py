#!/usr/bin/env python3
"""USB partition-table migration for the Arctic Controller (#429).

Moves a unit from the 3.16 table (history 2 MiB + reserved) to the 3.17
table (history 0x6F0000) over USB, keeping NVS (Wi-Fi, credentials,
pairing, settings, energy) and never writing the bootloader. The whole
procedure is in docs/usb-migration.md; CI runs the same script.

  migrate  --port P --expect-mac MAC --backup-dir DIR
           (--source release --tag vX.Y.Z | --source artifact --dir D
            --expect-app-sha SHA)
  restore  --port P --backup-dir DIR

Every step checks the tool's exit code and parsed output and aborts before
the first write on any failure. The backup directory holds a full flash
image with credentials in it: it is created mode 0700, never uploaded, and
only sha256 values are printed.

Works with esptool v5 (`esptool`, `read-flash`, `default-reset`) and v4
(`esptool.py`, `read_flash`, `default_reset`); the version is detected.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import partition_gate as gate  # noqa: E402

FLASH_SIZE = 16 * 1024 * 1024
OTADATA_OFF = 0x49000
OTADATA_LEN = 0x2000
APP_OFF = 0x50000
TABLE_OFF = 0x8000
TABLE_LEN = 0xC00
NVS_OFF, NVS_LEN = 0x9000, 0x40000
BOOTLOADER_OFF = 0x2000
BOOTLOADER_LEN = TABLE_OFF - BOOTLOADER_OFF
HISTORY_OFF, HISTORY_LEN = 0x910000, 0x6F0000
# sha256 of ota_data_initial.bin: 8192 bytes of 0xFF.
OTADATA_INITIAL_SHA = hashlib.sha256(b"\xff" * OTADATA_LEN).hexdigest()
REPO = "sslivins/arctic-controller"
APP_ASSET = "arctic_controller.bin"


class Abort(Exception):
    pass


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def log(msg: str) -> None:
    print(f"[usb_migrate] {msg}", flush=True)


# ---------------------------------------------------------------------------
# esptool / espefuse, v4 or v5
# ---------------------------------------------------------------------------
class Tool:
    def __init__(self, port: str, baud: int, esptool: str | None, espefuse: str | None):
        self.port = port
        self.baud = baud
        self.esptool = (esptool or self._find("esptool", "esptool.py")).split()
        self.espefuse = (espefuse or self._find("espefuse", "espefuse.py")).split()
        out = self._run(self.esptool + ["version"], check=True)
        m = re.search(r"(?:esptool(?:\.py)?\s+v?|^)(\d+)\.(\d+)", out, re.M)
        if not m:
            raise Abort(f"cannot tell the esptool version from: {out.strip()[:200]}")
        self.major = int(m.group(1))
        log(f"esptool {m.group(1)}.{m.group(2)} ({' '.join(self.esptool)})")

    @staticmethod
    def _find(*names: str) -> str:
        for n in names:
            if shutil.which(n):
                return n
        return f"{sys.executable} -m esptool" if names[0] == "esptool" else f"{sys.executable} -m espefuse"

    def _run(self, cmd: list[str], check: bool = True) -> str:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if check and p.returncode != 0:
            tail = "\n".join(p.stdout.strip().splitlines()[-15:])
            raise Abort(f"command failed ({p.returncode}): {' '.join(cmd)}\n{tail}")
        return p.stdout

    def spell(self, v5: str) -> str:
        return v5 if self.major >= 5 else v5.replace("-", "_")

    def esp(self, *args: str, after: str = "no-reset") -> str:
        cmd = self.esptool + [
            "--chip", "esp32p4", "-p", self.port, "-b", str(self.baud),
            "--before", self.spell("default-reset"), "--after", self.spell(after),
        ]
        sub, *rest = args
        return self._run(cmd + [self.spell(sub)] + [self._opt(r) for r in rest])

    def _opt(self, arg: str) -> str:
        # v4 spells long options with underscores (--flash_mode).
        if self.major < 5 and arg.startswith("--"):
            return arg.replace("-", "_").replace("__", "--", 1)
        return arg

    def efuse_summary(self) -> dict:
        out = self._run(self.espefuse + ["--chip", "esp32p4", "-p", self.port, "summary", "--format", "json"])
        start, end = out.find("{"), out.rfind("}")
        if start < 0 or end < start:
            raise Abort("espefuse summary printed no JSON")
        try:
            return json.loads(out[start:end + 1])
        except ValueError as exc:
            raise Abort(f"espefuse summary JSON did not parse: {exc}") from exc

    def write_keep(self, *pairs: str) -> None:
        self.esp("write-flash", "--flash-mode", "keep", "--flash-freq", "keep", "--flash-size", "keep", *pairs)

    def verify(self, *pairs: str) -> None:
        out = self.esp("verify-flash", *pairs)
        if "-- verify OK" not in out and "Verification successful" not in out and "verified" not in out.lower():
            raise Abort("verify-flash did not report success")

    def read(self, off: int, length: int, path: Path) -> None:
        self.esp("read-flash", hex(off), hex(length), str(path))
        if path.stat().st_size != length:
            raise Abort(f"read-flash {hex(off)} returned {path.stat().st_size} bytes, expected {length}")


# ---------------------------------------------------------------------------
# Checks
# ---------------------------------------------------------------------------
def identity(tool: Tool) -> dict:
    out = tool.esp("read-mac")
    if not re.search(r"ESP32-P4", out):
        raise Abort("the chip is not an ESP32-P4")
    macs = re.findall(r"MAC:\s*([0-9a-fA-F:]{17})", out)
    if not macs:
        raise Abort("could not read the MAC")
    out = tool.esp("flash-id")
    size = re.search(r"Detected flash size:\s*(\S+)", out)
    if not size or size.group(1) != "16MB":
        raise Abort(f"flash size is {size.group(1) if size else 'unknown'}, expected 16MB")
    man = re.search(r"Manufacturer:\s*(\S+)", out)
    dev = re.search(r"Device:\s*(\S+)", out)
    return {"chip": "esp32p4", "mac": macs[0].lower(), "flash_size": "16MB",
            "flash_id": f"{man.group(1) if man else '?'}:{dev.group(1) if dev else '?'}"}


def efuses_off(tool: Tool) -> dict:
    s = tool.efuse_summary()
    try:
        crypt = s["SPI_BOOT_CRYPT_CNT"]["value"]
        secure = s["SECURE_BOOT_EN"]["value"]
    except (KeyError, TypeError) as exc:
        raise Abort(f"eFuse summary lacks {exc}") from exc
    # Two independent positive checks: either one unexpected aborts.
    # espefuse renders this 3-bit counter as text: "Disable" means 0 (an odd
    # number of set bits would read "Enable"). Accept only those two spellings of off.
    if not (crypt == 0 or (isinstance(crypt, str) and crypt.strip().lower() == "disable")):
        raise Abort(f"SPI_BOOT_CRYPT_CNT is {crypt!r}: flash encryption may be on")
    if secure is not False:
        raise Abort(f"SECURE_BOOT_EN is {secure!r}: secure boot may be on")
    return {"SPI_BOOT_CRYPT_CNT": crypt, "SECURE_BOOT_EN": secure}


def fetch_release(tag: str, dest: Path) -> dict:
    for pattern in ("partition-table.bin", "ota_data_initial.bin", APP_ASSET, APP_ASSET + ".sha256"):
        p = subprocess.run(["gh", "release", "download", tag, "--repo", REPO, "-p", pattern, "-D", str(dest),
                            "--clobber"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if p.returncode != 0:
            raise Abort(f"could not download {pattern} from {tag}: {p.stdout.strip()[:300]}")
    want = (dest / (APP_ASSET + ".sha256")).read_text().split()[0].lower()
    return {"dir": dest, "expect_app_sha": want}


def check_artifacts(d: Path, expect_app_sha: str, manifest: dict) -> dict:
    # A release download is flat; an IDF build dir (the CI artifact) keeps the
    # table in partition_table/. Exactly one of the two must exist.
    flat, nested = d / "partition-table.bin", d / "partition_table" / "partition-table.bin"
    if flat.is_file() and nested.is_file():
        raise Abort(f"both {flat} and {nested} exist: ambiguous artifact directory")
    table = nested if nested.is_file() else flat
    otadata, app = d / "ota_data_initial.bin", d / APP_ASSET
    for f in (table, otadata, app):
        if not f.is_file():
            raise Abort(f"missing artifact {f}")
    t_sha = sha256_file(table)
    if t_sha != manifest["expected"]:
        raise Abort(f"partition-table.bin is {t_sha}, not the approved table {manifest['expected']}")
    if otadata.stat().st_size != OTADATA_LEN or sha256_file(otadata) != OTADATA_INITIAL_SHA:
        raise Abort("ota_data_initial.bin is not 8192 bytes of 0xFF")
    a_sha = sha256_file(app)
    if a_sha != expect_app_sha.lower():
        raise Abort(f"app sha256 {a_sha} != expected {expect_app_sha}")
    parts = {p["label"]: p for p in gate.parse_table(table.read_bytes())}
    if parts.get("ota_0", {}).get("offset") != APP_OFF:
        raise Abort("the new table has no ota_0 at 0x50000")
    if app.stat().st_size > parts["ota_0"]["size"]:
        raise Abort("the app does not fit in ota_0")
    hist = parts.get("history", {})
    if hist.get("offset") != HISTORY_OFF or hist.get("size") != HISTORY_LEN:
        raise Abort("the new table's history partition is not 0x910000 + 0x6F0000")
    log(f"artifacts ok: table {t_sha[:16]}, app {a_sha[:16]}, otadata initial")
    return {"table": table, "otadata": otadata, "app": app, "table_sha": t_sha, "app_sha": a_sha}


def make_backup_dir(path: Path) -> Path:
    path.mkdir(parents=True, exist_ok=True)
    os.chmod(path, 0o700)
    return path


# ---------------------------------------------------------------------------
# migrate / restore
# ---------------------------------------------------------------------------
def migrate(a) -> int:
    manifest = gate.load_manifest(a.manifest)
    transitions = [t for t in manifest["transitions"] if t["id"] == a.transition]
    if not transitions:
        raise Abort(f"transition {a.transition} is not in the manifest")
    trans = transitions[0]

    # 1. Artifacts (no device access yet).
    if a.source == "release":
        if not a.tag:
            raise Abort("--source release needs --tag")
        dl = Path(tempfile.mkdtemp(prefix="arctic-release-"))
        r = fetch_release(a.tag, dl)
        art = check_artifacts(dl, r["expect_app_sha"], manifest)
    else:
        if not a.dir or not a.expect_app_sha:
            raise Abort("--source artifact needs --dir and --expect-app-sha")
        art = check_artifacts(Path(a.dir), a.expect_app_sha, manifest)

    tool = Tool(a.port, a.baud, a.esptool, a.espefuse)
    # 2. Identity.
    ident = identity(tool)
    if ident["mac"] != a.expect_mac.lower():
        raise Abort(f"device MAC {ident['mac']} is not --expect-mac {a.expect_mac}")
    log(f"device {ident['mac']} esp32p4, flash 16MB ({ident['flash_id']})")
    # 3. eFuses.
    ef = efuses_off(tool)
    log("eFuses: flash encryption off, secure boot off")
    # 4. Source layout.
    bdir = make_backup_dir(Path(a.backup_dir))
    cur = bdir / "cur_table.bin"
    tool.read(TABLE_OFF, TABLE_LEN, cur)
    cur_sha = sha256_file(cur)
    if cur_sha == manifest["expected"]:
        log("already migrated: the device has the approved table; nothing written")
        return 0
    if cur_sha != trans["from"]:
        raise Abort(f"the device's table {cur_sha} is not this transition's source {trans['from']}")
    log(f"source table ok ({cur_sha[:16]} = transition {trans['id']} from)")
    # 5. Full backup, proven equal to flash.
    full = bdir / "full.bin"
    log("reading the whole flash (16 MiB, about 6 minutes at 460800 baud)...")
    tool.read(0, FLASH_SIZE, full)
    tool.verify("0x0", str(full))
    blob = full.read_bytes()
    nvs = bdir / "nvs_slice.bin"
    boot = bdir / "bootloader_slice.bin"
    nvs.write_bytes(blob[NVS_OFF:NVS_OFF + NVS_LEN])
    boot.write_bytes(blob[BOOTLOADER_OFF:BOOTLOADER_OFF + BOOTLOADER_LEN])
    if hashlib.sha256(blob[TABLE_OFF:TABLE_OFF + TABLE_LEN]).hexdigest() != cur_sha:
        raise Abort("the backup's table differs from the table just read")
    meta = {
        **ident, "efuse": ef, "size": len(blob), "sha256_full": hashlib.sha256(blob).hexdigest(),
        "sha256_nvs": sha256_file(nvs), "sha256_bootloader": sha256_file(boot),
        "source_table_sha": cur_sha, "transition": trans["id"],
        "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    }
    (bdir / "backup.json").write_text(json.dumps(meta, indent=2, sort_keys=True))
    del blob
    log(f"backup verified: full {meta['sha256_full'][:16]}, nvs {meta['sha256_nvs'][:16]}, "
        f"bootloader {meta['sha256_bootloader'][:16]}")

    # Mutation. The bootloader is not written; image header fields are kept.
    restore_hint = (f"python tools/usb_migrate.py restore --port {a.port} --backup-dir {bdir}")
    try:
        log("erasing the history region and writing table, otadata and app...")
        tool.esp("erase-region", hex(HISTORY_OFF), hex(HISTORY_LEN))
        tool.write_keep(hex(TABLE_OFF), str(art["table"]), hex(OTADATA_OFF), str(art["otadata"]),
                        hex(APP_OFF), str(art["app"]))
        tool.verify(hex(TABLE_OFF), str(art["table"]), hex(OTADATA_OFF), str(art["otadata"]),
                    hex(APP_OFF), str(art["app"]))
        tool.verify(hex(NVS_OFF), str(nvs))
        tool.verify(hex(BOOTLOADER_OFF), str(boot))
    except Abort:
        log("FAILED after the first write. The device is in download mode. Restore with:")
        log(f"  {restore_hint}")
        raise
    log("verified: new table/otadata/app on flash, NVS and bootloader unchanged")
    tool.esp("read-mac", after="hard-reset")
    log("migration done; the device is booting ota_0")
    result = {"ok": True, "transition": trans["id"], "source_table_sha": cur_sha,
              "target_table_sha": art["table_sha"], "app_sha": art["app_sha"],
              "sha256_nvs": meta["sha256_nvs"], "sha256_bootloader": meta["sha256_bootloader"],
              "sha256_full_backup": meta["sha256_full"]}
    if a.result:
        Path(a.result).write_text(json.dumps(result, indent=2, sort_keys=True))
    print(json.dumps(result, sort_keys=True))
    return 0


def restore(a) -> int:
    bdir = Path(a.backup_dir)
    meta = json.loads((bdir / "backup.json").read_text())
    full = bdir / "full.bin"
    if full.stat().st_size != FLASH_SIZE or meta.get("size") != FLASH_SIZE:
        raise Abort("full.bin is not 16 MiB")
    if sha256_file(full) != meta["sha256_full"]:
        raise Abort("full.bin does not match backup.json")
    tool = Tool(a.port, a.baud, a.esptool, a.espefuse)
    ident = identity(tool)
    if ident["mac"] != meta["mac"]:
        raise Abort(f"device MAC {ident['mac']} is not the backup's {meta['mac']}")
    if ident["flash_id"] != meta["flash_id"]:
        raise Abort("the flash chip differs from the backup's")
    efuses_off(tool)
    log("restoring the full backup...")
    tool.write_keep("0x0", str(full))
    tool.verify("0x0", str(full))
    tool.esp("read-mac", after="hard-reset")
    log(f"restored {meta['sha256_full'][:16]} and verified; the device is booting")
    print(json.dumps({"ok": True, "restored_sha256": meta["sha256_full"]}, sort_keys=True))
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("migrate", "restore"):
        p = sub.add_parser(name)
        p.add_argument("--port", required=True)
        p.add_argument("--baud", type=int, default=460800)
        p.add_argument("--backup-dir", required=True)
        p.add_argument("--esptool", help="esptool command (default: esptool, esptool.py or python -m esptool)")
        p.add_argument("--espefuse", help="espefuse command")
        if name == "migrate":
            p.add_argument("--expect-mac", required=True)
            p.add_argument("--source", choices=("release", "artifact"), required=True)
            p.add_argument("--tag")
            p.add_argument("--dir")
            p.add_argument("--expect-app-sha")
            p.add_argument("--manifest", type=Path, default=gate.DEFAULT_MANIFEST)
            p.add_argument("--transition", default="usb-history-0x6F0000")
            p.add_argument("--result", help="write the result JSON (hashes only) here")
    a = ap.parse_args(argv)
    try:
        return migrate(a) if a.cmd == "migrate" else restore(a)
    except (Abort, gate.GateError) as exc:
        print(f"::error::usb_migrate: {exc}", flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
