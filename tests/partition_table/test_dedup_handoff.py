"""Workflow-level handoff test for device-tests.yml dedup (#429 review, item 5).

Runs the real shell of the preflight "Look for a prior validation" step and the
reuse-attestation "Re-emit" step, with stub `gh` and `git` on PATH, so the test
covers what the workflow does, not a re-implementation of it:

- preflight only says dedup=true for an artifact that reuse will accept against
  the field baseline as it is now;
- a stale candidate (made for the old baseline) makes preflight run hardware;
- an older valid candidate behind a stale newer one is still found;
- whatever preflight accepts, the reuse step accepts too (the handoff).
"""
from __future__ import annotations

import json
import os
import shutil
import stat
import subprocess
import sys
from pathlib import Path

import pytest

from test_gate import ROOT, _att, _current_table, _legacy_table, _manifest, _same_att  # noqa: E402

yaml = pytest.importorskip("yaml")
pytestmark = [
    pytest.mark.hostside,
    pytest.mark.skipif(os.name != "posix" or not shutil.which("bash") or not shutil.which("jq"),
                       reason="needs bash and jq"),
]

WORKFLOW = ROOT / ".github" / "workflows" / "device-tests.yml"
TREE = "ab" * 20
REPO = "sslivins/arctic-controller"
REPO_ID = 4242
NAME = f"arctic-tree-attestation-{TREE}"

GH = r'''#!PYTHON
import json, os, shutil, sys
a = sys.argv[1:]
fx = os.environ["FIXTURES"]
def arg(flag):
    return a[a.index(flag) + 1]
if a[:1] == ["api"]:
    print(open(os.path.join(fx, "arts.json")).read()); sys.exit(0)
if a[:2] == ["release", "view"]:
    print(open(os.path.join(fx, "tag")).read().strip()); sys.exit(0)
if a[:2] == ["release", "download"]:
    d = arg("--dir"); os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(fx, "field.bin"), os.path.join(d, "partition-table.bin")); sys.exit(0)
if a[:2] == ["run", "download"]:
    src = os.path.join(fx, "runs", a[2], "release-attestation.json")
    if not os.path.isfile(src):
        print("no artifact", file=sys.stderr); sys.exit(1)
    d = arg("-D"); os.makedirs(d, exist_ok=True)
    shutil.copy(src, os.path.join(d, "release-attestation.json")); sys.exit(0)
print("unexpected gh call: %r" % a, file=sys.stderr); sys.exit(2)
'''

GIT = f'''#!/bin/sh
[ "$1" = rev-parse ] && {{ echo {TREE}; exit 0; }}
echo "unexpected git call: $*" >&2; exit 2
'''


def _steps() -> tuple[str, str]:
    wf = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))
    check = next(s for s in wf["jobs"]["preflight"]["steps"] if s.get("id") == "check")
    reuse = next(s for s in wf["jobs"]["reuse-attestation"]["steps"]
                 if s.get("name") == "Re-emit attestation for this commit")
    return check["run"], reuse["run"]


def _attestation(block: dict, tree: str = TREE, suites: str = "success") -> dict:
    att = dict(block)
    att.update(tree_sha=tree, suites={"ui": suites, "api": suites, "web": suites},
               commit_sha="c" * 40, event="pull_request")
    return att


class Bench:
    def __init__(self, tmp: Path):
        self.tmp = tmp
        self.fx = tmp / "fx"
        (self.fx / "runs").mkdir(parents=True)
        self.bin = tmp / "bin"
        self.bin.mkdir()
        for name, text in (("gh", GH.replace("#!PYTHON", "#!" + sys.executable)), ("git", GIT)):
            p = self.bin / name
            p.write_text(text)
            p.chmod(p.stat().st_mode | stat.S_IEXEC)
        self.work = tmp / "work"
        self.work.mkdir()
        self.field = tmp / "field"

    def baseline(self, table: bytes, tag: str) -> None:
        (self.fx / "field.bin").write_bytes(table)
        (self.fx / "tag").write_text(tag)

    def candidates(self, runs: list[tuple[int, dict | None]]) -> None:
        arts = []
        for i, (run_id, att) in enumerate(runs):   # oldest first
            arts.append({"expired": False, "created_at": f"2026-12-22T0{i}:00:00Z",
                         "workflow_run": {"id": run_id, "head_repository_id": REPO_ID}})
            if att is not None:
                d = self.fx / "runs" / str(run_id)
                d.mkdir()
                (d / "release-attestation.json").write_text(json.dumps(att))
        (self.fx / "arts.json").write_text(json.dumps({"artifacts": arts}))

    def _script(self, text: str) -> str:
        text = text.replace("${{ github.repository }}", REPO)
        text = text.replace("python3 tools/partition_gate.py",
                            f"{sys.executable} {ROOT / 'tools' / 'partition_gate.py'}")
        return text.replace("/tmp/field", str(self.field))

    def _run(self, script: str, env: dict) -> tuple[subprocess.CompletedProcess, dict]:
        out = self.tmp / "github_output"
        out.write_text("")
        e = dict(os.environ, PATH=f"{self.bin}:{os.environ['PATH']}", FIXTURES=str(self.fx),
                 GITHUB_OUTPUT=str(out), GITHUB_REPOSITORY=REPO, **env)
        p = subprocess.run(["bash", "-e", "-c", self._script(script)], cwd=self.work, env=e,
                           capture_output=True, text=True, timeout=60)
        kv = dict(line.split("=", 1) for line in out.read_text().splitlines() if "=" in line)
        return p, kv

    def preflight(self) -> dict:
        p, kv = self._run(_steps()[0], {"GH_TOKEN": "x", "ARTIFACT_NAME": NAME, "REPO_ID": str(REPO_ID)})
        assert p.returncode == 0, p.stdout + p.stderr
        assert kv.get("dedup") in ("true", "false"), p.stdout
        return kv

    def reuse(self, run_id: str) -> subprocess.CompletedProcess:
        prior = self.work / "prior"
        shutil.rmtree(prior, ignore_errors=True)
        prior.mkdir()
        shutil.copy(self.fx / "runs" / run_id / "release-attestation.json", prior)
        p, _ = self._run(_steps()[1], {"COMMIT_SHA": "d" * 40, "TREE_SHA": TREE, "SOURCE_RUN_ID": run_id,
                                       "RUN_ID": "999", "GH_TOKEN": "x"})
        return p


@pytest.fixture()
def bench(tmp_path):
    return Bench(tmp_path)


def _migrate_att() -> dict:
    return _attestation(_att())


def _same() -> dict:
    return _attestation(_same_att())


def test_valid_candidate_dedups_and_reuse_accepts(bench):
    bench.baseline(_legacy_table(), "v3.16.0")
    bench.candidates([(101, _migrate_att())])
    kv = bench.preflight()
    assert kv == {"dedup": "true", "source_run_id": "101"}
    p = bench.reuse("101")
    assert p.returncode == 0, p.stdout + p.stderr


def test_stale_candidate_runs_hardware(bench):
    # The evidence was made while v3.16.0 (the transition's `from`) was the
    # release; a release on the new table has happened since.
    bench.baseline(_current_table(), "v3.17.0")
    bench.candidates([(101, _migrate_att())])
    assert bench.preflight() == {"dedup": "false"}
    # And reuse, had it been reached, would have rejected it: same verdict.
    assert bench.reuse("101").returncode != 0


def test_older_valid_candidate_behind_a_stale_one(bench):
    bench.baseline(_current_table(), "v3.17.0")
    bench.candidates([(100, _same()), (101, _migrate_att())])
    assert bench.preflight() == {"dedup": "true", "source_run_id": "100"}
    assert bench.reuse("100").returncode == 0


@pytest.mark.parametrize("att", [
    _attestation(_att(), suites="failure"),
    _attestation(_att(), tree="ef" * 20),
    _attestation(_att(ota_ok=False)),
    None,                                   # artifact listed but not downloadable
])
def test_unusable_candidates_never_dedup(bench, att):
    bench.baseline(_legacy_table(), "v3.16.0")
    bench.candidates([(101, att)])
    assert bench.preflight() == {"dedup": "false"}


def test_no_candidates(bench):
    bench.baseline(_legacy_table(), "v3.16.0")
    bench.candidates([])
    assert bench.preflight() == {"dedup": "false"}


def test_the_legacy_table_is_the_transition_source():
    import hashlib
    assert hashlib.sha256(_legacy_table()).hexdigest() == _manifest()["transitions"][0]["from"]
