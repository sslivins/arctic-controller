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


# ---------------------------------------------------------------------------
# Lock publication (#429 review, blocker 2): exclusive, complete, durable.
# ---------------------------------------------------------------------------
def test_lock_is_exclusive_and_complete(env):
    meta = {"sha256_full": "a" * 64, "created_utc": "t1"}
    um.write_lock(MAC, env.tmp / "first", meta)
    first = um.lock_path(MAC).read_bytes()
    with pytest.raises(um.Abort):
        um.write_lock(MAC, env.tmp / "second", {"sha256_full": "b" * 64, "created_utc": "t2"})
    assert um.lock_path(MAC).read_bytes() == first
    assert json.loads(first)["backup_dir"] == str((env.tmp / "first").resolve())
    assert [p.name for p in um.state_dir().iterdir()] == [um.lock_path(MAC).name]   # no temp files left


def test_lock_taken_between_check_and_publish_stops_before_any_write(env, monkeypatch):
    """An interrupted retry (or a second operator) races past check_no_lock:
    the exclusive publish refuses, the first lock survives, nothing is written,
    and the device is reset into its own firmware."""
    env.use(FakeTool(env.flash))
    um.write_lock(MAC, env.tmp / "earlier", {"sha256_full": "e" * 64, "created_utc": "t0"})
    held = um.lock_path(MAC).read_bytes()
    monkeypatch.setattr(um, "check_no_lock", lambda mac: None)
    assert _migrate(env, env.tmp / "retry") == 1
    assert um.lock_path(MAC).read_bytes() == held
    assert not any(op.startswith(("write", "erase")) for op in env.tool.ops)
    assert env.tool.ops[-1] == "reset"
    assert bytes(env.flash) == env.original


def test_restore_refuses_a_backup_the_lock_does_not_name(env):
    env.use(FakeTool(env.flash))
    other = env.tmp / "other"
    assert _migrate(env, other) == 0
    um.write_lock(MAC, env.tmp / "bk", {"sha256_full": "f" * 64, "created_utc": "t"})
    migrated = bytes(env.flash)
    assert _restore(other) == 1
    assert bytes(env.flash) == migrated
    assert um.lock_path(MAC).exists()

# ---------------------------------------------------------------------------
# CI backup retention (.github/scripts/migration_backup.py).
# ---------------------------------------------------------------------------
_mb_spec = importlib.util.spec_from_file_location("migration_backup",
                                                  ROOT / ".github" / "scripts" / "migration_backup.py")
mb = importlib.util.module_from_spec(_mb_spec)
_mb_spec.loader.exec_module(mb)


@pytest.fixture()
def run(env, monkeypatch, capsys):
    monkeypatch.setenv("GITHUB_RUN_ID", "4242")
    monkeypatch.setenv("GITHUB_RUN_ATTEMPT", "1")
    assert mb.main(["preflight"]) == 0
    assert mb.main(["path"]) == 0
    d = Path(capsys.readouterr().out.strip().splitlines()[-1])
    assert d.is_dir()
    if os.name == "posix":
        assert stat.S_IMODE(d.stat().st_mode) == 0o700
    return d


def _restore_with(env, tool=None):
    def restore(port, backup):
        if tool is not None:
            env.use(tool)
        return _restore(backup)
    return restore


def test_ci_verified_run_deletes_backup(env, run):
    env.use(FakeTool(env.flash))
    assert _migrate(env, run / "backup") == 0
    assert mb.main(["done", "--dir", str(run)]) == 0
    assert mb.finish(run, "/dev/null", restore=_restore_with(env)) == 0
    assert not run.exists()
    assert mb.main(["preflight"]) == 0


def test_ci_no_write_deletes_backup(env, run):
    env.use(FakeTool(env.flash, fail_at="read:0x0"))
    with pytest.raises(Interrupt):
        _migrate(env, run / "backup")
    assert mb.finish(run, "/dev/null", restore=_restore_with(env)) == 0
    assert not run.exists()
    assert bytes(env.flash) == env.original


@pytest.mark.parametrize("cut", ["erase", "write:0x8000", "write:0x50000"])
def test_ci_failure_after_erase_restores_then_deletes(env, run, cut):
    env.use(FakeTool(env.flash, fail_at=cut))
    with pytest.raises(Interrupt):
        _migrate(env, run / "backup")
    assert um.lock_path(MAC).exists()          # the flash may be half written
    assert mb.finish(run, "/dev/null", restore=_restore_with(env, FakeTool(env.flash))) == 0
    assert bytes(env.flash) == env.original
    assert not run.exists() and not um.lock_path(MAC).exists()
    assert mb.main(["preflight"]) == 0


def test_ci_failed_restore_keeps_backup_and_blocks(env, run, capsys):
    env.use(FakeTool(env.flash, fail_at="erase"))
    with pytest.raises(Interrupt):
        _migrate(env, run / "backup")
    good = (run / "backup" / "full.bin").read_bytes()

    def broken_restore(port, backup):
        env.use(FakeTool(env.flash, fail_at="write:0x0"))
        try:
            return _restore(backup)
        except Interrupt:
            return 1

    assert mb.finish(run, "/dev/null", restore=broken_restore) == 1
    assert (run / "backup" / "full.bin").read_bytes() == good      # kept, intact
    assert um.lock_path(MAC).exists()
    capsys.readouterr()
    assert mb.main(["preflight"]) == 1                              # blocks destructive work
    assert "Bench needs recovery" in capsys.readouterr().out
    # Explicit recovery: restore from the kept backup, then the directory goes.
    env.use(FakeTool(env.flash))
    assert _restore(run / "backup") == 0
    assert bytes(env.flash) == env.original
    assert mb.finish(run, "/dev/null", restore=_restore_with(env)) == 1   # not verified by a job: kept
    mb._remove(run)
    assert mb.main(["preflight"]) == 0


def test_ci_cancelled_after_migration_keeps_backup(env, run, capsys):
    """Cancelled (or a check failed) after a verified migration but before
    the job's own checks passed: nothing to auto-restore, so keep and block."""
    env.use(FakeTool(env.flash))
    assert _migrate(env, run / "backup") == 0
    assert mb.finish(run, "/dev/null", restore=_restore_with(env)) == 1
    assert (run / "backup" / "backup.json").is_file()
    capsys.readouterr()
    assert mb.main(["preflight"]) == 1


def test_ci_killed_runner_blocks_the_next_run(env, run, monkeypatch, capsys):
    """No finish step at all (runner killed): the next run's preflight sees
    the leftover directory and lock."""
    env.use(FakeTool(env.flash, fail_at="write:0x8000"))
    with pytest.raises(Interrupt):
        _migrate(env, run / "backup")
    monkeypatch.setenv("GITHUB_RUN_ID", "4243")
    capsys.readouterr()
    assert mb.main(["preflight"]) == 1
    out = capsys.readouterr().out
    assert str(run) in out and "unit lock" in out


def test_ci_run_dir_is_never_reused(env, run, capsys):
    assert mb.main(["path"]) == 1
    assert run.is_dir()

# ---------------------------------------------------------------------------
# Durability order (#429 review delta, blocker 2): the verified backup's data,
# its directory and every ancestor are fsynced before the lock (the marker
# that authorizes the first flash write) is published.
# ---------------------------------------------------------------------------
def _trace_syncs(env, monkeypatch, fail=None):
    """Record fsyncs, lock publication and flash ops in one ordered log;
    optionally make the sync of `fail` (a path) raise."""
    log: list[tuple[str, str]] = []
    real_dir, real_file, real_lock = um._fsync_dir, um._fsync_file, um.write_lock

    def sync_dir(p):
        log.append(("dir", str(Path(p).absolute())))
        if fail is not None and Path(p).absolute() == Path(fail).absolute():
            raise OSError(5, "EIO")
        real_dir(p)

    def sync_file(p):
        log.append(("file", str(Path(p).absolute())))
        if fail is not None and Path(p).absolute() == Path(fail).absolute():
            raise OSError(5, "EIO")
        real_file(p)

    def lock(*a, **k):
        log.append(("lock", ""))
        return real_lock(*a, **k)

    monkeypatch.setattr(um, "_fsync_dir", sync_dir)
    monkeypatch.setattr(um, "_fsync_file", sync_file)
    monkeypatch.setattr(um, "write_lock", lock)
    tool = FakeTool(env.flash)
    orig_op = tool._op

    def op(name):
        log.append(("flash", name))
        orig_op(name)

    tool._op = op
    env.use(tool)
    return log


@pytest.mark.skipif(os.name != "posix", reason="directory fsync is POSIX-only")
def test_backup_is_durable_before_the_lock(env, monkeypatch):
    bdir = env.tmp / "nested" / "deeper" / "bk"
    log = _trace_syncs(env, monkeypatch)
    assert _migrate(env, bdir) == 0
    lock_at = log.index(("lock", ""))
    first_write = next(i for i, e in enumerate(log) if e[0] == "flash" and e[1].startswith(("erase", "write")))
    assert lock_at < first_write
    before = log[:lock_at]
    seal_start = max(i for i, e in enumerate(before) if e == ("file", str((bdir / "backup.json").absolute())))
    sealed = before[seal_start:]
    for name in ("backup.json", "bootloader_slice.bin", "cur_table.bin", "full.bin", "nvs_slice.bin"):
        assert ("file", str((bdir / name).absolute())) in sealed, name
    chain = [("dir", str(d)) for d in um.backup_chain(bdir)]
    assert sealed[-len(chain):] == chain                     # bottom-up, right before the lock
    # The new directories were fsynced into their parents when created.
    for d in (env.tmp / "nested", env.tmp / "nested" / "deeper", bdir):
        assert ("dir", str(d.parent.absolute())) in log[:lock_at]


@pytest.mark.skipif(os.name != "posix", reason="directory fsync is POSIX-only")
@pytest.mark.parametrize("which", ["full.bin", "backup.json", "bdir", "parent", "root"])
def test_failed_backup_sync_never_writes_flash(env, monkeypatch, which):
    bdir = env.tmp / "p" / "bk"
    target = {"full.bin": bdir / "full.bin", "backup.json": bdir / "backup.json", "bdir": bdir,
              "parent": bdir.parent, "root": Path("/")}[which]
    # Fail only inside seal_backup: let the creation-time syncs pass.
    real_seal = um.seal_backup

    def seal(b):
        log_fail[0] = True
        return real_seal(b)

    log_fail = [False]
    log = _trace_syncs(env, monkeypatch)
    real_dir, real_file = um._fsync_dir, um._fsync_file

    def failing(real):
        def f(p):
            if log_fail[0] and Path(p).absolute() == target.absolute():
                raise OSError(5, "EIO")
            real(p)
        return f

    monkeypatch.setattr(um, "_fsync_dir", failing(real_dir))
    monkeypatch.setattr(um, "_fsync_file", failing(real_file))
    monkeypatch.setattr(um, "seal_backup", seal)
    assert _migrate(env, bdir) == 1
    assert ("lock", "") not in log
    assert not um.lock_path(MAC).exists()
    assert not any(e[0] == "flash" and e[1].startswith(("erase", "write")) for e in log)
    assert env.tool.ops[-1] == "reset"                       # back to its own firmware
    assert bytes(env.flash) == env.original
    assert (bdir / "backup.json").is_file() and (bdir / "full.bin").is_file()   # backup kept

# ---------------------------------------------------------------------------
# #429 review (minor on blocker 2): host errors before the first write never
# escape as tracebacks with the P4 left in download mode, and a failed lock
# publication never removes another owner's lock.
# ---------------------------------------------------------------------------
@pytest.mark.skipif(os.name != "posix", reason="directory fsync is POSIX-only")
@pytest.mark.parametrize("which", ["new_parent", "bdir_parent", "artifact_dir"])
def test_early_backup_dir_sync_error_resets_and_exits_1(env, monkeypatch, capsys, which):
    bdir = env.tmp / "new" / "bk"
    target = {"new_parent": env.tmp, "bdir_parent": bdir.parent, "artifact_dir": bdir}[which]
    real_dir = um._fsync_dir
    calls = []

    def sync_dir(p):
        calls.append(Path(p).absolute())
        # bdir itself is only synced as the parent of a written artifact.
        if Path(p).absolute() == target.absolute():
            raise OSError(5, "EIO")
        real_dir(p)

    monkeypatch.setattr(um, "_fsync_dir", sync_dir)
    env.use(FakeTool(env.flash))
    assert _migrate(env, bdir) == 1                      # no traceback: main() returned
    assert target.absolute() in calls
    assert "::error::usb_migrate: host error before the first write" in capsys.readouterr().out
    assert env.tool.ops[-1] == "reset"
    assert not any(op.startswith(("write", "erase")) for op in env.tool.ops)
    assert bytes(env.flash) == env.original
    assert not um.lock_path(MAC).exists()


def test_artifact_write_error_resets_and_exits_1(env, monkeypatch):
    def broken(path, data):
        raise OSError(28, "ENOSPC")

    monkeypatch.setattr(um, "write_private", broken)
    env.use(FakeTool(env.flash))
    assert _migrate(env, env.tmp / "bk") == 1
    assert env.tool.ops[-1] == "reset"
    assert bytes(env.flash) == env.original
    assert not um.lock_path(MAC).exists()


def test_missing_esptool_is_an_abort_not_a_traceback(env, capsys):
    tool = um.Tool.__new__(um.Tool)
    with pytest.raises(um.Abort):
        tool._run(["/nonexistent/esptool-xyz", "version"])


@pytest.mark.skipif(os.name != "posix", reason="directory fsync is POSIX-only")
def test_lock_publish_sync_error_withdraws_only_its_own_lock(env, monkeypatch):
    """The lock is linked but its directory sync fails: the run withdraws its
    own record (the device is unchanged) and resets the device."""
    real_dir = um._fsync_dir
    state = um.state_dir()

    def sync_dir(p):
        if Path(p).absolute() == state.absolute() and um.lock_path(MAC).exists():
            raise OSError(5, "EIO")
        real_dir(p)

    monkeypatch.setattr(um, "_fsync_dir", sync_dir)
    env.use(FakeTool(env.flash))
    assert _migrate(env, env.tmp / "bk") == 1
    assert not um.lock_path(MAC).exists()
    assert env.tool.ops[-1] == "reset"
    assert not any(op.startswith(("write", "erase")) for op in env.tool.ops)
    assert bytes(env.flash) == env.original
    assert (env.tmp / "bk" / "backup.json").is_file()            # backup kept


def test_lock_publish_error_never_removes_another_owners_lock(env, monkeypatch):
    """Another run's lock replaced ours between publish and withdrawal: the
    withdrawal compares the record and leaves it."""
    meta = {"sha256_full": "a" * 64, "created_utc": "t1"}
    other = {"sha256_full": "b" * 64, "created_utc": "t2"}
    real_dir = um._fsync_dir
    lp = um.lock_path(MAC)

    def sync_dir(p):
        if lp.exists() and json.loads(lp.read_bytes())["sha256_full"] == "a" * 64:
            # Simulate the other owner's lock appearing in place of ours.
            os.unlink(lp)
            lp.write_text(json.dumps({"mac": MAC, "backup_dir": "/elsewhere", **other}))
            raise OSError(5, "EIO")
        real_dir(p)

    monkeypatch.setattr(um, "_fsync_dir", sync_dir)
    with pytest.raises(um.Abort):
        um.write_lock(MAC, env.tmp / "mine", meta)
    assert json.loads(lp.read_bytes())["backup_dir"] == "/elsewhere"


def test_lock_dir_create_error_is_an_abort(env, monkeypatch):
    state = um.state_dir()
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text("not a directory")                  # mkdir under it fails
    monkeypatch.setattr(um, "lock_path", lambda mac: state / "sub" / "x.json")
    with pytest.raises(um.Abort):
        um.write_lock(MAC, env.tmp / "bk", {"sha256_full": "a" * 64, "created_utc": "t"})
    assert state.read_text() == "not a directory"


def test_restore_lock_clear_error_still_resets(env, monkeypatch):
    env.use(FakeTool(env.flash, fail_at="write:0x8000"))
    bdir = env.tmp / "bk"
    with pytest.raises(Interrupt):
        _migrate(env, bdir)
    tool = env.use(FakeTool(env.flash))

    def broken(mac):
        raise OSError(30, "EROFS")

    monkeypatch.setattr(um, "clear_lock", broken)
    assert _restore(bdir) == 1
    assert bytes(env.flash) == env.original              # restored and verified
    assert tool.ops[-1] == "reset"                       # not left in download mode
    assert um.lock_path(MAC).exists()                    # kept; reported for removal by hand

# ---------------------------------------------------------------------------
# esptool 5.x only, and the documented manual sequence
# ---------------------------------------------------------------------------
@pytest.mark.parametrize("out", ["esptool v5.2.0\n5.2.0\n", "5.1.0\n",
                                 "WARNING: DEPRECATED: 'esptool.py' is deprecated. Please use 'esptool' "
                                 "instead.\nesptool v5.4.0\n"])
def test_esptool_5_is_accepted(out):
    assert um.esptool_version(out)[0] == 5


@pytest.mark.parametrize("out", ["esptool.py v4.12.0\n4.12.0\n", "esptool.py v3.3\n",
                                 "esptool v6.0.0\n6.0.0\n"])
def test_other_esptool_majors_are_refused_with_the_install_line(out):
    with pytest.raises(um.Abort) as exc:
        um.esptool_version(out)
    assert 'pip install "esptool>=5,<6"' in str(exc.value)


def test_unparseable_esptool_version_is_refused():
    with pytest.raises(um.Abort):
        um.esptool_version("command not found\n")


APPENDIX = "## Appendix: raw esptool sequence (recovery reference only, not a field procedure)"
V4_SPELLINGS = ("esptool.py", "hard_reset", "no_reset", "read_mac", "flash_id", "read_flash",
                "write_flash", "verify_flash", "erase_region", "--flash_mode")


def _doc() -> tuple[str, str]:
    """docs/usb-migration.md split into (field procedure, appendix)."""
    text = (ROOT / "docs" / "usb-migration.md").read_text(encoding="utf-8").replace("\r\n", "\n")
    assert f"\n{APPENDIX}\n" in text
    main, appendix = text.split(f"\n{APPENDIX}\n", 1)
    return main, appendix


def _bash_blocks(text: str) -> list[list[str]]:
    """Lines of every ```bash block: continuations joined, comments and blank
    lines dropped, whitespace normalised."""
    blocks = []
    for raw in text.split("```bash\n")[1:]:
        code = raw.split("```", 1)[0].replace("\\\n", " ")
        lines = []
        for line in code.splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            lines.append(" ".join(line.split()))
        blocks.append(lines)
    return blocks


def test_field_procedure_is_the_script_only():
    """The field procedure never pastes raw esptool flash mutations; those
    live only in the recovery appendix."""
    main, _ = _doc()
    joined = "\n".join(line for block in _bash_blocks(main) for line in block)
    for op in ("erase-region", "write-flash", "erase-flash", "erase_region", "write_flash", "erase_flash"):
        assert op not in joined, op
    assert "usb_migrate.py migrate" in joined and "usb_migrate.py restore" in joined
    assert "Recovery reference only, not a field procedure" in _doc()[1]


def test_appendix_blocks_fail_closed():
    """Each appendix block is one fail-fast script: set -euo pipefail first,
    every esptool step in download mode, only the last command resets."""
    _, appendix = _doc()
    blocks = _bash_blocks(appendix)
    assert len(blocks) == 2                               # migrate, restore
    for lines in blocks:
        assert lines[0] == "set -euo pipefail"
        e_def = next(l for l in lines if l.startswith("E=("))
        assert "--after no-reset" in e_def
        direct = [l for l in lines if l.startswith("esptool ")]
        assert direct and direct[-1].startswith("esptool --chip esp32p4 -p \"$P\" --after hard-reset")
        assert lines.index(direct[-1]) >= len(lines) - 2   # the reset is the last step
        for l in lines:
            if l.startswith('"${E[@]}"') or l.startswith("esptool ") or l.startswith("espefuse "):
                assert not any(v in l for v in V4_SPELLINGS), l
        flash_ops = [i for i, l in enumerate(lines) if l.startswith('"${E[@]}" erase-region')
                     or l.startswith('"${E[@]}" write-flash')]
        assert flash_ops
        # identity is checked before anything is written
        mac = next(i for i, l in enumerate(lines) if "read-mac" in l and "MAC" in l)
        assert mac < flash_ops[0]


def test_appendix_migration_stops_before_the_erase():
    lines = _bash_blocks(_doc()[1])[0]
    idx = {k: next(i for i, l in enumerate(lines) if l.startswith(f'"${{E[@]}}" {k}'))
           for k in ("read-flash 0 0x1000000", "verify-flash 0x0", "erase-region", "write-flash",
                     "verify-flash 0x8000", "verify-flash 0x9000")}
    assert (idx["read-flash 0 0x1000000"] < idx["verify-flash 0x0"] < idx["erase-region"]
            < idx["write-flash"] < idx["verify-flash 0x8000"] < idx["verify-flash 0x9000"])
    # the backup verify has an explicit stop, and the pre-write reset trap is
    # dropped only after it, so a failed backup never reaches the erase
    assert "|| die" in lines[idx["verify-flash 0x0"]]
    trap_off = lines.index("trap - EXIT")
    assert idx["verify-flash 0x0"] < trap_off < idx["erase-region"]
    assert any(l.startswith("mkdir -m 700") and "|| die" in l for l in lines[:idx["read-flash 0 0x1000000"]])
    assert '"$BK/boot.bin"' in lines[idx["verify-flash 0x9000"]]
    assert not any("bootloader.bin" in l for l in lines)


def test_appendix_restore_checks_before_writing():
    lines = _bash_blocks(_doc()[1])[1]
    write = next(i for i, l in enumerate(lines) if l.startswith('"${E[@]}" write-flash'))
    assert any("sha256sum -c" in l and "|| die" in l for l in lines[:write])
    assert "|| die" in lines[write + 1] and lines[write + 1].startswith('"${E[@]}" verify-flash 0x0')