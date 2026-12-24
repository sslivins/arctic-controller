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
image with credentials in it: it must not exist yet, it is created mode 0700
(files 0400, written to a temporary name and renamed), never uploaded, and
only sha256 values are printed. backup.json is written last: a directory
without it is not a backup.

The backup is the only way back, so it is never overwritten. Before the
first write to flash, migrate records the unit's backup in a lock file
(~/.arctic-usb-migrate/<mac>.json, or $ARCTIC_MIGRATE_STATE). While it
exists, migrate refuses to run on that unit: an interrupted migration may
already have erased history, and a new backup would capture the damage.
Run restore from the recorded backup first; a verified restore or a
verified migration removes the lock.

Needs esptool 5.x (the version bundled with ESP-IDF v6.1, and the only one
tested on hardware): `pip install "esptool>=5,<6"`. Any other major is refused.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import stat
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
# esptool / espefuse 5.x
# ---------------------------------------------------------------------------
ESPTOOL_INSTALL = 'pip install "esptool>=5,<6"'


def esptool_version(out: str) -> tuple[int, int]:
    """Parse `esptool version` output; accept only 5.x (the tested contract)."""
    m = re.search(r"(?:esptool(?:\.py)?\s+v?|^)(\d+)\.(\d+)", out, re.M)
    if not m:
        raise Abort(f"cannot tell the esptool version from: {out.strip()[:200]}\n"
                    f"Install esptool 5.x: {ESPTOOL_INSTALL}")
    major, minor = int(m.group(1)), int(m.group(2))
    if major != 5:
        raise Abort(f"esptool {major}.{minor} is not supported: this tool needs esptool 5.x "
                    f"(the version bundled with ESP-IDF v6.1). Install it with: {ESPTOOL_INSTALL}")
    return major, minor


class Tool:
    def __init__(self, port: str, baud: int, esptool: str | None, espefuse: str | None):
        self.port = port
        self.baud = baud
        self.esptool = (esptool or self._find("esptool", "esptool.py")).split()
        self.espefuse = (espefuse or self._find("espefuse", "espefuse.py")).split()
        out = self._run(self.esptool + ["version"], check=True)
        self.major, minor = esptool_version(out)
        log(f"esptool {self.major}.{minor} ({' '.join(self.esptool)})")

    @staticmethod
    def _find(*names: str) -> str:
        # esptool 5 still installs the deprecated `esptool.py` alias, which is
        # what some environments put on PATH; the version check above refuses
        # a 4.x behind either name.
        for n in names:
            if shutil.which(n):
                return n
        return f"{sys.executable} -m {names[0]}"

    def _run(self, cmd: list[str], check: bool = True) -> str:
        try:
            p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        except OSError as exc:
            raise Abort(f"could not run {' '.join(cmd)}: {exc}") from exc
        if check and p.returncode != 0:
            tail = "\n".join(p.stdout.strip().splitlines()[-15:])
            raise Abort(f"command failed ({p.returncode}): {' '.join(cmd)}\n{tail}")
        return p.stdout

    def esp(self, *args: str, after: str = "no-reset") -> str:
        cmd = self.esptool + [
            "--chip", "esp32p4", "-p", self.port, "-b", str(self.baud),
            "--before", "default-reset", "--after", after,
        ]
        return self._run(cmd + list(args))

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


def reset_untouched(tool: Tool) -> None:
    """Best-effort hard reset when nothing was written, so the unit boots its own
    firmware again. espefuse leaves the ESP32-P4 in download mode."""
    try:
        tool.esp("read-mac", after="hard-reset")
        log("nothing was written; the device was reset into its own firmware")
    except (Abort, OSError) as exc:
        log(f"nothing was written, but the reset failed ({exc}); power-cycle the unit")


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
    """A new private directory. An existing path is refused: it may hold the
    only good backup of a unit whose migration was interrupted. Every
    directory it creates is fsynced into its parent (seal_backup re-syncs
    the whole chain before the lock authorizes the first write)."""
    missing = []
    p = path.parent.absolute()
    while not p.exists():
        missing.append(p)
        p = p.parent
    for d in reversed(missing):
        try:
            d.mkdir()
        except FileExistsError:
            pass
        _fsync_dir(d.parent)
    try:
        path.mkdir(mode=0o700)
    except FileExistsError:
        raise Abort(f"{path} already exists; use a new --backup-dir (an earlier backup is never overwritten)")
    os.chmod(path, 0o700)
    check_private(path, 0o700)
    _fsync_dir(path.parent)
    return path


def _fsync_file(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def backup_chain(bdir: Path) -> list[Path]:
    """The backup directory and every ancestor up to the filesystem root:
    each holds a directory entry the backup's names depend on."""
    d = bdir.absolute()
    return [d, *d.parents]


def seal_backup(bdir: Path) -> None:
    """Make the verified backup durable before anything authorizes a flash
    write (#429 review, blocker 2): every file, then the backup directory,
    then each ancestor, bottom-up. The unit lock is written only after this
    returns, so a host power loss can never leave a lock naming a backup
    whose data or names did not reach disk. Any failure aborts the
    migration before the first write; the backup is kept."""
    try:
        for f in sorted(bdir.iterdir()):
            _fsync_file(f)
        for d in backup_chain(bdir):
            _fsync_dir(d)
    except OSError as e:
        raise Abort(f"could not make the backup in {bdir} durable ({e}); nothing written, backup kept")


def check_private(path: Path, mode: int) -> None:
    """POSIX: the mode must be exactly `mode`. Windows has no mode bits; the
    directory inherits the profile's ACL, so keep backups under the user's
    profile there (docs/usb-migration.md)."""
    if os.name != "posix":
        return
    got = stat.S_IMODE(path.stat().st_mode)
    if got != mode:
        raise Abort(f"{path} has mode {oct(got)}, expected {oct(mode)}")


def write_private(path: Path, data: bytes) -> None:
    """Write via a temporary name, fsync, rename, then make it read-only."""
    tmp = path.with_name(path.name + ".part")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as fh:
        fh.write(data)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, path)
    os.chmod(path, 0o400)
    check_private(path, 0o400)
    _fsync_dir(path.parent)


def state_dir() -> Path:
    return Path(os.environ.get("ARCTIC_MIGRATE_STATE") or Path.home() / ".arctic-usb-migrate")


def lock_path(mac: str) -> Path:
    return state_dir() / (mac.lower().replace(":", "") + ".json")


def check_no_lock(mac: str) -> None:
    lp = lock_path(mac)
    if lp.exists():
        try:
            info = json.loads(lp.read_text())
        except ValueError:
            info = {}
        raise Abort(f"an earlier migration of {mac} did not finish (lock {lp}). Its backup is "
                    f"{info.get('backup_dir', '?')}: run restore from it first")


def _fsync_dir(path: Path) -> None:
    """Make a create/rename/unlink in `path` durable (POSIX; Windows has no
    directory handles to sync)."""
    if os.name != "posix":
        return
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def write_lock(mac: str, bdir: Path, meta: dict) -> None:
    """Publish the lock exclusively and durably before the first write: the
    complete record goes to a private temporary file, is fsynced, then
    hard-linked to its name (fails if a lock exists, so a concurrent or
    retried run can never replace it, and a reader never sees a partial
    record), and the directory is fsynced."""
    lp = lock_path(mac)
    try:
        if not lp.parent.exists():
            lp.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
            _fsync_dir(lp.parent.parent)
    except OSError as exc:
        raise Abort(f"could not create the lock directory {lp.parent} ({exc}); nothing written") from exc
    body = json.dumps({"mac": mac, "backup_dir": str(bdir.resolve()),
                       "sha256_full": meta["sha256_full"], "started_utc": meta["created_utc"]},
                      indent=2, sort_keys=True).encode()
    tmp = lp.with_name(f"{lp.name}.{os.getpid()}.tmp")
    published = False
    try:
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try:
            with os.fdopen(fd, "wb") as fh:
                fh.write(body)
                fh.flush()
                os.fsync(fh.fileno())
            try:
                os.link(tmp, lp)
            except FileExistsError:
                raise Abort(f"another migration of {mac} holds the lock {lp}; nothing written")
            published = True
        finally:
            try:
                tmp.unlink()
            except FileNotFoundError:
                pass
        _fsync_dir(lp.parent)
    except OSError as exc:
        # Nothing is written to the device yet. Withdraw the lock only if it
        # is this run's own record; never remove another owner's.
        if published:
            _withdraw_own_lock(lp, body)
        raise Abort(f"could not publish the lock {lp} durably ({exc}); nothing written") from exc
    try:
        mine = json.loads(lp.read_bytes()) == json.loads(body)
    except (OSError, ValueError) as exc:
        raise Abort(f"could not read back the lock {lp} ({exc}); nothing written") from exc
    if not mine:
        raise Abort(f"the lock {lp} does not hold this run's record; nothing written")


def _withdraw_own_lock(lp: Path, body: bytes) -> None:
    """Best effort: remove `lp` only while it still holds exactly `body`."""
    try:
        if lp.read_bytes() == body:
            lp.unlink()
            _fsync_dir(lp.parent)
    except OSError as exc:
        log(f"could not withdraw this run's lock {lp} ({exc}); the device is unchanged, "
            f"remove it by hand after checking it names this run's backup")


def read_lock(mac: str) -> dict | None:
    try:
        return json.loads(lock_path(mac).read_text())
    except FileNotFoundError:
        return None
    except ValueError:
        return {}


def clear_lock(mac: str) -> None:
    lp = lock_path(mac)
    try:
        lp.unlink()
    except FileNotFoundError:
        return
    _fsync_dir(lp.parent)


def make_tool(a) -> "Tool":
    return Tool(a.port, a.baud, a.esptool, a.espefuse)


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

    check_no_lock(a.expect_mac)
    tool = make_tool(a)
    # Until the first write the device is unchanged: any abort resets it
    # into its own firmware instead of leaving it in download mode (the
    # espefuse and esptool reads below don't reset it).
    try:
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
        cur = bdir / "cur_table.bin.part"
        tool.read(TABLE_OFF, TABLE_LEN, cur)
        cur_bytes = cur.read_bytes()
        cur.unlink()
        write_private(bdir / "cur_table.bin", cur_bytes)
        cur_sha = hashlib.sha256(cur_bytes).hexdigest()
        if cur_sha == manifest["expected"]:
            log("already migrated: the device has the approved table; nothing written")
            reset_untouched(tool)
            return 0
        if cur_sha != trans["from"]:
            raise Abort(f"the device's table {cur_sha} is not this transition's source {trans['from']}")
        log(f"source table ok ({cur_sha[:16]} = transition {trans['id']} from)")
        # 5. Full backup, proven equal to flash.
        full = bdir / "full.bin"
        raw = bdir / "full.bin.read"
        log("reading the whole flash (16 MiB, about 6 minutes at 460800 baud)...")
        tool.read(0, FLASH_SIZE, raw)
        tool.verify("0x0", str(raw))
        blob = raw.read_bytes()
        raw.unlink()
        write_private(full, blob)
        nvs = bdir / "nvs_slice.bin"
        boot = bdir / "bootloader_slice.bin"
        write_private(nvs, blob[NVS_OFF:NVS_OFF + NVS_LEN])
        write_private(boot, blob[BOOTLOADER_OFF:BOOTLOADER_OFF + BOOTLOADER_LEN])
        if hashlib.sha256(blob[TABLE_OFF:TABLE_OFF + TABLE_LEN]).hexdigest() != cur_sha:
            raise Abort("the backup's table differs from the table just read")
        meta = {
            **ident, "efuse": ef, "size": len(blob), "sha256_full": hashlib.sha256(blob).hexdigest(),
            "sha256_nvs": sha256_file(nvs), "sha256_bootloader": sha256_file(boot),
            "source_table_sha": cur_sha, "transition": trans["id"],
            "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        }
        # Re-read what landed on disk: the backup is proven from the files, not memory.
        if sha256_file(full) != meta["sha256_full"]:
            raise Abort("full.bin on disk differs from the image read")
        write_private(bdir / "backup.json", json.dumps(meta, indent=2, sort_keys=True).encode())
        del blob
        # Durable before the lock (the marker that authorizes writing) exists.
        seal_backup(bdir)
        log(f"backup verified: full {meta['sha256_full'][:16]}, nvs {meta['sha256_nvs'][:16]}, "
            f"bootloader {meta['sha256_bootloader'][:16]}")
    except Abort:
        reset_untouched(tool)
        raise
    except OSError as exc:
        # A host-side failure (backup directory, file write, fsync) before the
        # lock: the device is unchanged and the lock was never published.
        reset_untouched(tool)
        raise Abort(f"host error before the first write ({exc}); nothing written") from exc

    # Mutation. The bootloader is not written; image header fields are kept.
    restore_hint = (f"python tools/usb_migrate.py restore --port {a.port} --backup-dir {bdir}")
    try:
        write_lock(ident["mac"], bdir, meta)
    except Abort:
        reset_untouched(tool)
        raise
    try:
        log("erasing the history region and writing table, otadata and app...")
        tool.esp("erase-region", hex(HISTORY_OFF), hex(HISTORY_LEN))
        tool.write_keep(hex(TABLE_OFF), str(art["table"]), hex(OTADATA_OFF), str(art["otadata"]),
                        hex(APP_OFF), str(art["app"]))
        tool.verify(hex(TABLE_OFF), str(art["table"]), hex(OTADATA_OFF), str(art["otadata"]),
                    hex(APP_OFF), str(art["app"]))
        tool.verify(hex(NVS_OFF), str(nvs))
        tool.verify(hex(BOOTLOADER_OFF), str(boot))
    except (Abort, OSError) as exc:
        log("FAILED after the first write. The device is in download mode. Restore with:")
        log(f"  {restore_hint}")
        if isinstance(exc, OSError):
            raise Abort(f"host error after the first write ({exc}); the lock and backup are kept") from exc
        raise
    log("verified: new table/otadata/app on flash, NVS and bootloader unchanged")
    try:
        clear_lock(ident["mac"])
    except OSError as exc:
        tool.esp("read-mac", after="hard-reset")
        raise Abort(f"migrated and verified, but the lock {lock_path(ident['mac'])} could not be "
                    f"removed ({exc}); the device is booting. Remove the lock by hand") from exc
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
    if not (bdir / "backup.json").is_file():
        raise Abort(f"{bdir} has no backup.json: not a complete backup")
    meta = json.loads((bdir / "backup.json").read_text())
    full = bdir / "full.bin"
    if full.stat().st_size != FLASH_SIZE or meta.get("size") != FLASH_SIZE:
        raise Abort("full.bin is not 16 MiB")
    if sha256_file(full) != meta["sha256_full"]:
        raise Abort("full.bin does not match backup.json")
    lock = read_lock(meta["mac"])
    if lock is not None and lock.get("sha256_full") != meta["sha256_full"]:
        raise Abort(f"the unit's lock {lock_path(meta['mac'])} names another backup "
                    f"({lock.get('backup_dir', '?')}); restore from that one")
    tool = make_tool(a)
    ident = identity(tool)
    if ident["mac"] != meta["mac"]:
        raise Abort(f"device MAC {ident['mac']} is not the backup's {meta['mac']}")
    if ident["flash_id"] != meta["flash_id"]:
        raise Abort("the flash chip differs from the backup's")
    try:
        efuses_off(tool)
    except Abort:
        reset_untouched(tool)
        raise
    log("restoring the full backup...")
    tool.write_keep("0x0", str(full))
    tool.verify("0x0", str(full))
    try:
        clear_lock(meta["mac"])
    except OSError as exc:
        tool.esp("read-mac", after="hard-reset")
        raise Abort(f"restored and verified, but the lock {lock_path(meta['mac'])} could not be "
                    f"removed ({exc}); the device is booting. Remove the lock by hand") from exc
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
        p.add_argument("--esptool", help="esptool command (5.x; default: esptool, esptool.py or python -m esptool)")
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
    except (Abort, gate.GateError, OSError) as exc:
        print(f"::error::usb_migrate: {exc}", flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
