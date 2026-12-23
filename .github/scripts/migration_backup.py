#!/usr/bin/env python3
"""Keep the CI migration backup until the bench is proven recoverable (#429).

The USB migration's full-flash backup (tools/usb_migrate.py) is the only way
back if a migration or reverse restore fails, and it holds credentials. So CI
keeps it in a private directory keyed to the run, on the runner host, never
uploaded, and deletes it only when the bench no longer needs it:

  preflight            refuse to start destructive bench work while any
                       earlier run left a backup or a unit lock behind
  path                 print (and create the private parent of) this run's
                       directory: $STATE/runs/<run id>-<attempt>
  done   --dir D       the job's final verification passed (durable marker)
  finish --dir D --port P
                       always() step: delete the backup if the job is done,
                       or if nothing was ever written to flash; if a
                       migration was interrupted (the unit's lock names this
                       backup) restore it, verify, then delete; otherwise
                       keep it and fail, naming the recovery commands

$STATE is $ARCTIC_MIGRATE_STATE or ~/.arctic-usb-migrate, the same state
directory usb_migrate.py keeps its per-unit locks in. A runner killed
mid-job leaves its run directory, so the next run's preflight refuses until
someone recovers the bench and removes it (docs/usb-migration.md).
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DONE = "verified-done"


def state_dir() -> Path:
    return Path(os.environ.get("ARCTIC_MIGRATE_STATE") or Path.home() / ".arctic-usb-migrate")


def runs_dir() -> Path:
    return state_dir() / "runs"


def _private_dir(path: Path) -> None:
    path.mkdir(parents=True, exist_ok=True, mode=0o700)
    if os.name == "posix":
        os.chmod(path, 0o700)


def _fsync_dir(path: Path) -> None:
    if os.name != "posix":
        return
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def locks() -> list[tuple[Path, dict]]:
    out = []
    sd = state_dir()
    if not sd.is_dir():
        return out
    for p in sorted(sd.glob("*.json")):
        try:
            out.append((p, json.loads(p.read_text())))
        except ValueError:
            out.append((p, {}))
    return out


def leftovers(own: Path | None = None) -> list[str]:
    """What an earlier run or manual migration left behind."""
    found = [f"unit lock {p} (backup {info.get('backup_dir', '?')})" for p, info in locks()]
    rd = runs_dir()
    if rd.is_dir():
        for d in sorted(rd.iterdir()):
            if own is not None and d.resolve() == own.resolve():
                continue
            found.append(f"backup {d}")
    return found


def recovery_hint(d: Path, port: str = "<port>") -> str:
    return (f"recover the bench, then remove the backup: "
            f"python3 tools/usb_migrate.py restore --port {port} --backup-dir {d / 'backup'} "
            f"(or prove the unit healthy by hand), then rm -rf {d}")


def cmd_preflight(_a) -> int:
    found = leftovers()
    if found:
        for f in found:
            print(f"::error title=Bench needs recovery::{f}", flush=True)
        print("::error::an earlier USB migration did not finish cleanly; its backup is kept on the runner. "
              "Recover the bench with tools/usb_migrate.py restore (docs/usb-migration.md), then delete the "
              "directory, before any destructive bench work.", flush=True)
        return 1
    return 0


def run_path() -> Path:
    run = os.environ.get("GITHUB_RUN_ID", "local")
    attempt = os.environ.get("GITHUB_RUN_ATTEMPT", "1")
    return runs_dir() / f"{run}-{attempt}"


def cmd_path(_a) -> int:
    d = run_path()
    for p in (state_dir(), runs_dir()):
        if not p.exists():
            _private_dir(p)
            _fsync_dir(p.parent)
        _private_dir(p)
    if d.exists():
        print(f"::error::{d} already exists; it may hold the only backup", flush=True)
        return 1
    _private_dir(d)
    _fsync_dir(runs_dir())
    print(d)
    return 0


def cmd_done(a) -> int:
    d = Path(a.dir)
    p = d / DONE
    fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as fh:
        fh.write("ok\n")
        fh.flush()
        os.fsync(fh.fileno())
    _fsync_dir(d)
    return 0


def _remove(d: Path) -> None:
    for root, dirs, files in os.walk(d):
        for name in dirs + files:
            try:
                os.chmod(os.path.join(root, name), 0o700)
            except OSError:
                pass
    shutil.rmtree(d)
    if d.parent.is_dir():
        _fsync_dir(d.parent)


def _lock_for(backup: Path) -> Path | None:
    want = str(backup.resolve())
    for p, info in locks():
        if info.get("backup_dir") == want:
            return p
    return None


def default_restore(port: str, backup: Path) -> int:
    return subprocess.call([sys.executable, str(ROOT / "tools" / "usb_migrate.py"), "restore",
                            "--port", port, "--backup-dir", str(backup)])


def finish(d: Path, port: str, restore=default_restore) -> int:
    if not d.exists():
        return 0
    backup = d / "backup"
    if (d / DONE).is_file():
        _remove(d)
        print(f"backup {d} deleted: the job verified the bench")
        return 0
    if not (backup / "backup.json").is_file():
        # usb_migrate writes backup.json before its first flash write, so
        # without it nothing was written and there is nothing to restore.
        if _lock_for(backup) is None:
            _remove(d)
            print(f"backup {d} deleted: no flash write happened")
            return 0
    lock = _lock_for(backup)
    if lock is not None:
        print(f"::warning::a migration from {backup} did not finish; restoring it", flush=True)
        rc = restore(port, backup)
        if rc == 0 and _lock_for(backup) is None:
            _remove(d)
            print(f"bench restored from {backup} and verified; backup deleted")
            return 0
        print(f"::error title=Bench restore failed::the backup is kept at {d}; {recovery_hint(d, port)}",
              flush=True)
        return 1
    print(f"::error title=Bench not verified::the job ended before its checks passed; the backup is kept "
          f"at {d}; {recovery_hint(d, port)}", flush=True)
    return 1


def cmd_finish(a) -> int:
    return finish(Path(a.dir), a.port)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("preflight")
    sub.add_parser("path")
    p = sub.add_parser("done")
    p.add_argument("--dir", required=True)
    p = sub.add_parser("finish")
    p.add_argument("--dir", required=True)
    p.add_argument("--port", required=True)
    a = ap.parse_args(argv)
    return {"preflight": cmd_preflight, "path": cmd_path, "done": cmd_done, "finish": cmd_finish}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
