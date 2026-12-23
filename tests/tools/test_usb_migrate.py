"""tools/usb_migrate.py safety (#429 review finding 2): the backup is the
only way back, so it is never overwritten, it is complete only with
backup.json, and an interrupted migration blocks a second one until the
unit is restored. Runs against an in-memory fake of esptool/espefuse."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import stat
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
_spec = importlib.util.spec_from_file_location("usb_migrate", ROOT / "tools" / "usb_migrate.py")
um = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(um)
gate = um.gate

MAC = "30:ed:a0:e2:ed:b3"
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

# espefuse `summary --format json` shapes: {NAME: {"value": ..., ...}}.
# Field fixtures captured from espefuse v4 and v5 on the bench unit live in
# tests/tools/efuse_*.json; these synthetic ones cover the edge cases.
EFUSE_OK = {"SPI_BOOT_CRYPT_CNT": {"value": "Disable"}, "SECURE_BOOT_EN": {"value": False}}


class Interrupt(Exception):
    """Simulated power/USB loss: not an Abort, so nothing catches it."""


class FakeTool:
    def __init__(self, flash: bytearray, efuse: dict | None = None, fail_at: str | None = None):
        self.flash = flash
        self.efuse = efuse if efuse is not None else EFUSE_OK
        self.fail_at = fail_at
        self.ops: list[str] = []
        self.major = 5

    def _op(self, name: str) -> None:
        self.ops.append(name)
        if self.fail_at == name:
            raise Interrupt(name)

    def esp(self, sub, *args, after="no-reset"):
        if after == "hard-reset":
            self.ops.append("reset")
        if sub == "read-mac":
            return f"Chip is ESP32-P4\nMAC: {MAC}\n"
        if sub == "flash-id":
            return "Manufacturer: c8\nDevice: 4018\nDetected flash size: 16MB\n"
        if sub == "erase-region":
            self._op("erase")
            off, ln = int(args[0], 16), int(args[1], 16)
            self.flash[off:off + ln] = b"\xff" * ln
            return ""
        raise AssertionError(sub)

    def efuse_summary(self):
        return self.efuse

    def read(self, off, length, path):
        self._op(f"read:{hex(off)}")
        Path(path).write_bytes(bytes(self.flash[off:off + length]))

    def _pairs(self, pairs):
        it = iter(pairs)
        return [(int(o, 16), Path(f).read_bytes()) for o, f in zip(it, it)]

    def write_keep(self, *pairs):
        for off, data in self._pairs(pairs):
            self._op(f"write:{hex(off)}")
            self.flash[off:off + len(data)] = data

    def verify(self, *pairs):
        for off, data in self._pairs(pairs):
            if bytes(self.flash[off:off + len(data)]) != data:
                raise um.Abort(f"verify {hex(off)} failed")


@pytest.fixture()
def env(tmp_path, monkeypatch):
    monkeypatch.setenv("ARCTIC_MIGRATE_STATE", str(tmp_path / "state"))
    legacy = gate.table_from_csv(LEGACY_CSV)
    new = gate.table_from_csv((ROOT / "partitions.csv").read_text())
    manifest = gate.load_manifest(gate.DEFAULT_MANIFEST)
    assert hashlib.sha256(legacy).hexdigest() == manifest["transitions"][0]["from"]
    assert hashlib.sha256(new).hexdigest() == manifest["expected"]
    flash = bytearray(os.urandom(um.FLASH_SIZE))
    flash[um.TABLE_OFF:um.TABLE_OFF + len(legacy)] = legacy
    flash[um.TABLE_OFF + len(legacy):um.TABLE_OFF + um.TABLE_LEN] = b"\xff" * (um.TABLE_LEN - len(legacy))
    art = tmp_path / "art"
    art.mkdir()
    (art / "partition-table.bin").write_bytes(new)
    (art / "ota_data_initial.bin").write_bytes(b"\xff" * um.OTADATA_LEN)
    app = os.urandom(0x200000)
    (art / um.APP_ASSET).write_bytes(app)
    original = bytes(flash)
    ns = SimpleNamespace(flash=flash, original=original, art=art, app_sha=hashlib.sha256(app).hexdigest(),
                         tmp=tmp_path, tool=None)

    def use(tool):
        ns.tool = tool
        monkeypatch.setattr(um, "make_tool", lambda a: tool)
        return tool

    ns.use = use
    return ns


def _migrate(env, bdir: Path):
    return um.main(["migrate", "--port", "/dev/null", "--expect-mac", MAC, "--backup-dir", str(bdir),
                    "--source", "artifact", "--dir", str(env.art), "--expect-app-sha", env.app_sha])


def _restore(bdir: Path):
    return um.main(["restore", "--port", "/dev/null", "--backup-dir", str(bdir)])


def test_migrate_keeps_nvs_and_bootloader(env):
    env.use(FakeTool(env.flash))
    bdir = env.tmp / "bk1"
    assert _migrate(env, bdir) == 0
    f, o = env.flash, env.original
    assert f[um.NVS_OFF:um.NVS_OFF + um.NVS_LEN] == o[um.NVS_OFF:um.NVS_OFF + um.NVS_LEN]
    assert f[um.BOOTLOADER_OFF:um.TABLE_OFF] == o[um.BOOTLOADER_OFF:um.TABLE_OFF]
    assert not any(op.startswith("write:0x2000") for op in env.tool.ops)   # bootloader never written
    assert set(f[um.HISTORY_OFF:um.HISTORY_OFF + um.HISTORY_LEN]) == {0xFF}
    meta = json.loads((bdir / "backup.json").read_text())
    assert meta["sha256_full"] == hashlib.sha256(env.original).hexdigest()
    assert not um.lock_path(MAC).exists()
    if os.name == "posix":
        assert stat.S_IMODE(bdir.stat().st_mode) == 0o700
        for p in bdir.iterdir():
            assert stat.S_IMODE(p.stat().st_mode) == 0o400, p
    assert not list(bdir.glob("*.part")) and not list(bdir.glob("*.read"))


def test_existing_backup_dir_is_refused(env):
    env.use(FakeTool(env.flash))
    bdir = env.tmp / "bk"
    bdir.mkdir()
    (bdir / "full.bin").write_bytes(b"keep me")
    assert _migrate(env, bdir) == 1
    assert (bdir / "full.bin").read_bytes() == b"keep me"
    assert env.tool.ops == ["reset"]   # no read or write, and back to its own firmware
    assert bytes(env.flash) == env.original


@pytest.mark.parametrize("cut", ["read:0x8000", "read:0x0"])
def test_interrupted_backup_leaves_device_untouched_and_no_backup(env, cut):
    env.use(FakeTool(env.flash, fail_at=cut))
    bdir = env.tmp / "bk"
    with pytest.raises(Interrupt):
        _migrate(env, bdir)
    assert bytes(env.flash) == env.original
    assert not (bdir / "backup.json").exists()
    assert _restore(bdir) == 1                       # not a backup
    assert not um.lock_path(MAC).exists()            # nothing was written, so no lock
    env.use(FakeTool(env.flash))
    assert _migrate(env, env.tmp / "bk2") == 0       # a fresh directory works


@pytest.mark.parametrize("artifact", ["cur_table.bin", "full.bin", "nvs_slice.bin", "bootloader_slice.bin",
                                      "backup.json"])
def test_interrupted_artifact_write(env, monkeypatch, artifact):
    env.use(FakeTool(env.flash))
    real = um.write_private

    def cut(path, data):
        if Path(path).name == artifact:
            raise Interrupt(artifact)
        real(path, data)

    monkeypatch.setattr(um, "write_private", cut)
    bdir = env.tmp / "bk"
    with pytest.raises(Interrupt):
        _migrate(env, bdir)
    assert bytes(env.flash) == env.original
    assert not (bdir / "backup.json").exists()
    assert not um.lock_path(MAC).exists()
    monkeypatch.setattr(um, "write_private", real)
    assert _migrate(env, bdir) == 1                  # the same directory is never reused


@pytest.mark.parametrize("cut", ["erase", "write:0x8000", "write:0x49000", "write:0x50000"])
def test_interrupted_flash_write_blocks_a_new_backup_until_restore(env, cut):
    env.use(FakeTool(env.flash, fail_at=cut))
    bdir = env.tmp / "bk"
    with pytest.raises(Interrupt):
        _migrate(env, bdir)
    assert um.lock_path(MAC).exists()
    good = (bdir / "full.bin").read_bytes()
    # A retry would back up erased history: refused before any device access.
    env.use(FakeTool(env.flash))
    assert _migrate(env, env.tmp / "retry") == 1
    assert env.tool.ops == []
    assert not (env.tmp / "retry").exists()
    assert (bdir / "full.bin").read_bytes() == good
    # Restore puts the original back and clears the lock; then migration works.
    assert _restore(bdir) == 0
    assert bytes(env.flash) == env.original
    assert not um.lock_path(MAC).exists()
    assert _migrate(env, env.tmp / "bk3") == 0


def test_tampered_backup_is_not_restored(env):
    env.use(FakeTool(env.flash))
    bdir = env.tmp / "bk"
    assert _migrate(env, bdir) == 0
    os.chmod(bdir / "full.bin", 0o600)
    with open(bdir / "full.bin", "r+b") as fh:
        fh.seek(um.NVS_OFF)
        fh.write(b"\x00")
    migrated = bytes(env.flash)
    assert _restore(bdir) == 1
    assert bytes(env.flash) == migrated


@pytest.mark.parametrize("efuse,ok", [
    (EFUSE_OK, True),
    ({"SPI_BOOT_CRYPT_CNT": {"value": 0}, "SECURE_BOOT_EN": {"value": False}}, True),
    ({"SPI_BOOT_CRYPT_CNT": {"value": "Enable"}, "SECURE_BOOT_EN": {"value": False}}, False),
    ({"SPI_BOOT_CRYPT_CNT": {"value": 1}, "SECURE_BOOT_EN": {"value": False}}, False),
    ({"SPI_BOOT_CRYPT_CNT": {"value": "Disable"}, "SECURE_BOOT_EN": {"value": True}}, False),
    ({"SPI_BOOT_CRYPT_CNT": {"value": "Disable"}, "SECURE_BOOT_EN": {"value": "False"}}, False),
    ({"SPI_BOOT_CRYPT_CNT": {"value": "Disable"}}, False),               # missing field
    ({"SECURE_BOOT_EN": {"value": False}}, False),
    ({"SPI_BOOT_CRYPT_CNT": "Disable", "SECURE_BOOT_EN": False}, False),  # unrecognised shape
    ({"SPI_BOOT_CRYPT_CNT": {"value": None}, "SECURE_BOOT_EN": {"value": None}}, False),
    ({}, False),
])
def test_efuse_checks(efuse, ok):
    tool = FakeTool(bytearray(), efuse=efuse)
    if ok:
        um.efuses_off(tool)
    else:
        with pytest.raises(um.Abort):
            um.efuses_off(tool)


@pytest.mark.parametrize("name", sorted(p.name for p in (ROOT / "tests" / "tools").glob("efuse_*.json")))
def test_real_espefuse_output(name):
    """Summaries captured from espefuse v4 and v5 on the bench unit."""
    doc = json.loads((ROOT / "tests" / "tools" / name).read_text())
    um.efuses_off(FakeTool(bytearray(), efuse=doc))


def test_efuse_abort_resets_the_untouched_device(env):
    # espefuse leaves the P4 in download mode: an abort before the first write
    # must reset it into its own firmware, and nothing may be written.
    env.use(FakeTool(env.flash, efuse={"SPI_BOOT_CRYPT_CNT": {"value": "Enable"}, "SECURE_BOOT_EN": {"value": False}}))
    assert _migrate(env, env.tmp / "bk") == 1
    assert env.tool.ops[-1] == "reset"
    assert not any(op.startswith(("write", "erase")) for op in env.tool.ops)
    assert bytes(env.flash) == env.original
    assert not um.lock_path(MAC).exists()


def test_already_migrated_resets_the_device(env):
    env.use(FakeTool(env.flash))
    assert _migrate(env, env.tmp / "bk1") == 0
    tool = env.use(FakeTool(env.flash))
    assert _migrate(env, env.tmp / "bk2") == 0
    assert tool.ops[-1] == "reset"
    assert not any(op.startswith(("write", "erase")) for op in tool.ops)


def test_restore_efuse_abort_resets(env):
    env.use(FakeTool(env.flash))
    bdir = env.tmp / "bk"
    assert _migrate(env, bdir) == 0
    tool = env.use(FakeTool(env.flash, efuse={"SPI_BOOT_CRYPT_CNT": {"value": "Disable"}, "SECURE_BOOT_EN": {"value": True}}))
    assert _restore(bdir) == 1
    assert tool.ops[-1] == "reset"
    assert not any(op.startswith("write") for op in tool.ops)
