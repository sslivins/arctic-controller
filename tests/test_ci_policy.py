"""Policy tests for the CI gating workflows.

These exist because the CI gates encode *safety* policy, not convenience:

* An ``on:``-level ``paths:`` filter creates NO check run, so a required
  status check never reports and the PR is blocked forever.
* A job-level ``if:`` skip DOES create a check run, with conclusion
  ``skipped``, which branch protection ACCEPTS as passing.

That asymmetry previously allowed both a permanent deadlock (a docs-only or
web-only PR triggered no gating workflow at all) and a vacuous pass (a failed
firmware build turned ``device-tests`` into ``skipped``, which counted as
green -- the hardware gate passing having tested nothing).

The gate shell scripts are extracted from the workflow YAML and executed, so
these tests exercise the real shipped policy rather than a restatement of it.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
from pathlib import Path

import pytest
import yaml

WORKFLOWS = Path(__file__).parents[1] / ".github" / "workflows"

pytestmark = [
    pytest.mark.hostside,
    pytest.mark.skipif(
        shutil.which("bash") is None and shutil.which("wsl") is None,
        reason="needs bash to execute the gate policy",
    ),
]


def _bash(script_path: Path) -> list[str]:
    """Build the argv that runs ``script_path`` under a real POSIX bash.

    On Linux (CI) this is simply ``bash <path>``. On Windows the ``bash.exe``
    on PATH is the WSL launcher, which neither inherits the Windows
    environment nor understands Windows paths, so the interpreter is invoked
    through ``wsl`` with a translated path. Scripts are always executed from a
    file: passing them via ``-c`` would expose them to a second round of
    command-line parsing by that launcher.
    """
    if os.name != "nt":
        return ["bash", str(script_path)]
    drive, rest = os.path.splitdrive(script_path)
    posix = "/mnt/" + drive[0].lower() + rest.replace("\\", "/")
    return ["wsl", "-e", "bash", posix]


def _bash_run(body: str, env: dict[str, str], stdin: str = "") -> subprocess.CompletedProcess:
    prelude = "".join(f"export {k}={shlex.quote(v)}\n" for k, v in env.items())
    fd, name = tempfile.mkstemp(suffix=".sh", text=False)
    path = Path(name)
    try:
        with os.fdopen(fd, "wb") as fh:
            # Force LF: a CR would become part of the final token on each line.
            fh.write((prelude + body + "\n").replace("\r\n", "\n").encode())
        return subprocess.run(
            _bash(path), input=stdin, capture_output=True, text=True
        )
    finally:
        path.unlink(missing_ok=True)


def _workflow(name: str) -> dict:
    with open(WORKFLOWS / name, encoding="utf-8") as fh:
        return yaml.safe_load(fh)


def _triggers(doc: dict) -> dict:
    # PyYAML parses the bare `on:` key as the boolean True.
    return doc.get(True, doc.get("on"))


def _gate_script(workflow: str, job: str) -> str:
    """The job's policy script: its first step that runs a shell script (not a checkout)."""
    return next(s["run"] for s in _workflow(workflow)["jobs"][job]["steps"] if "run" in s)


def _run_gate(script: str, env: dict[str, str]) -> int:
    return _bash_run(script, env).returncode


# --------------------------------------------------------------------------
# Structural invariants
# --------------------------------------------------------------------------


def test_ci_orchestrator_has_no_paths_filter():
    """ci.yml must always report, or a required ci-gate deadlocks the PR."""
    triggers = _triggers(_workflow("ci.yml"))
    for event in ("pull_request", "merge_group"):
        assert event in triggers, f"ci.yml must trigger on {event}"
    pr = triggers["pull_request"] or {}
    assert "paths" not in pr and "paths-ignore" not in pr, (
        "ci.yml must NOT have a paths filter: an on:-level skip creates no "
        "check run, so the required ci-gate context would never report and "
        "the pull request would be blocked permanently."
    )


@pytest.mark.parametrize("name", ["build.yml", "device-tests.yml", "host-tests.yml"])
def test_called_workflows_do_not_also_trigger_on_pull_request(name):
    """Double-triggering would run the ~40 min hardware suite twice.

    device-tests.yml has a global concurrency group and there is a single
    physical controller, so a duplicate run serialises rather than parallelises.
    """
    triggers = _triggers(_workflow(name))
    assert "pull_request" not in triggers, (
        f"{name} is invoked by ci.yml via workflow_call; a pull_request "
        "trigger would duplicate it."
    )
    assert "workflow_call" in triggers, f"{name} must be callable from ci.yml"


def test_device_tests_keeps_direct_push_trigger():
    """create-release.yml resolves attestations via a top-level push run.

    A workflow_call invocation produces no top-level run entry, so routing the
    push path through ci.yml would silently break releases.
    """
    assert "push" in _triggers(_workflow("device-tests.yml"))


def test_no_duplicate_check_run_names_across_workflows():
    """Two check runs sharing a name make a required context ambiguous."""
    seen: dict[str, str] = {}
    duplicates = []
    for wf in ("build.yml", "device-tests.yml", "host-tests.yml", "ci.yml"):
        for job in _workflow(wf)["jobs"]:
            if job in seen:
                duplicates.append(f"{job!r} in both {seen[job]} and {wf}")
            seen[job] = wf
    assert not duplicates, "duplicate job/check-run names: " + "; ".join(duplicates)


def test_caller_grants_at_least_the_permissions_the_callee_declares():
    """A caller can only grant downward.

    If a called workflow declares a permission the caller does not hold, the
    entire run is rejected with a `startup_failure` before any job is created
    -- and that produces no check run at all, which is precisely the
    never-reports condition this migration exists to eliminate.
    """
    ci = _workflow("ci.yml")
    rank = {"none": 0, "read": 1, "write": 2}
    calls = {
        job["uses"].rsplit("/", 1)[-1]: (name, job)
        for name, job in ci["jobs"].items()
        if "uses" in job
    }
    assert calls, "ci.yml must call the heavy suites as reusable workflows"

    problems = []
    for wf_name, (caller_job, job) in calls.items():
        granted = {**(ci.get("permissions") or {}), **(job.get("permissions") or {})}
        callee = _workflow(wf_name)
        # The callee's requirement is the highest level any of its jobs asks for.
        required: dict[str, str] = dict(callee.get("permissions") or {})
        for inner in (callee.get("jobs") or {}).values():
            for scope, level in (inner.get("permissions") or {}).items():
                if rank.get(level, 0) > rank.get(required.get(scope, "none"), 0):
                    required[scope] = level
        for scope, level in required.items():
            have = granted.get(scope, "none")
            if rank.get(have, 0) < rank.get(level, 0):
                problems.append(
                    f"{caller_job} -> {wf_name}: needs {scope}:{level}, caller grants {scope}:{have}"
                )
    assert not problems, "insufficient permissions: " + "; ".join(problems)


def test_ci_gate_depends_on_every_other_job():
    """A gate that does not observe a job cannot enforce anything about it."""
    jobs = _workflow("ci.yml")["jobs"]
    gate = jobs["ci-gate"]
    assert gate["if"] == "always()", "ci-gate must run even when a dependency fails"
    expected = {j for j in jobs if j != "ci-gate"}
    assert set(gate["needs"]) == expected


def test_every_suite_waits_for_the_pr_metadata_check():
    """A rejected PR title must stop CI before the ~45 minute hardware suite starts."""
    jobs = _workflow("ci.yml")["jobs"]

    def ancestors(name):
        needs = jobs[name].get("needs", [])
        needs = [needs] if isinstance(needs, str) else needs
        found = set(needs)
        for n in needs:
            found |= ancestors(n)
        return found

    for name in jobs:
        if name not in ("pr-metadata", "ci-gate"):
            assert "pr-metadata" in ancestors(name), f"{name} does not wait for pr-metadata"


def test_device_gate_depends_on_every_other_job():
    jobs = _workflow("device-tests.yml")["jobs"]
    gate = jobs["device-gate"]
    assert gate["if"] == "always()"
    expected = {j for j in jobs if j != "device-gate"}
    assert set(gate["needs"]) == expected


# --------------------------------------------------------------------------
# ci-gate policy
# --------------------------------------------------------------------------

CI_OK = {
    "META": "success",
    "CLASSIFY": "success",
    "HW": "true",
    "FORK": "false",
    "BUILD": "success",
    "HOST": "success",
    "DEVICE": "success",
}


@pytest.mark.parametrize(
    "override,reason",
    [
        ({}, "hardware-relevant change with everything green"),
        (
            {"HW": "false", "DEVICE": "skipped"},
            "documentation-only change correctly skips the device suite",
        ),
    ],
)
def test_ci_gate_accepts_valid_outcomes(override, reason):
    assert _run_gate(_gate_script("ci.yml", "ci-gate"), {**CI_OK, **override}) == 0, reason


@pytest.mark.parametrize(
    "override,reason",
    [
        ({"DEVICE": "skipped"}, "VACUOUS PASS: hardware relevant but suite skipped"),
        ({"DEVICE": "failure"}, "device suite failed"),
        ({"DEVICE": "cancelled"}, "device suite cancelled"),
        ({"BUILD": "failure"}, "build failed"),
        ({"BUILD": "skipped"}, "build skipped"),
        ({"HOST": "failure"}, "host tests failed"),
        ({"HOST": "skipped"}, "host tests skipped"),
        ({"META": "failure"}, "PR title/description rejected"),
        ({"META": "skipped"}, "PR metadata check skipped"),
        ({"META": "cancelled"}, "PR metadata check cancelled"),
        ({"CLASSIFY": "failure"}, "classifier failed"),
        ({"CLASSIFY": "skipped"}, "classifier skipped"),
        ({"CLASSIFY": "cancelled"}, "classifier cancelled"),
        ({"HW": ""}, "empty hw_relevant must not be treated as false"),
        ({"HW": "yes"}, "non-literal hw_relevant"),
        ({"FORK": ""}, "empty is_fork"),
        (
            {"FORK": "true", "DEVICE": "skipped"},
            "fork PR touching hardware cannot be validated and must not pass",
        ),
        (
            {"HW": "false", "DEVICE": "success"},
            "device ran although classified irrelevant: policy disagreement",
        ),
    ],
)
def test_ci_gate_rejects_invalid_outcomes(override, reason):
    assert _run_gate(_gate_script("ci.yml", "ci-gate"), {**CI_OK, **override}) != 0, reason


# --------------------------------------------------------------------------
# device-gate policy (also guards the direct push-to-main release path)
# --------------------------------------------------------------------------

DEV_OK = {
    "PREFLIGHT": "success",
    "BUILD": "success",
    "DEVICE": "success",
    "REUSE": "skipped",
    "DECODE": "skipped",
    "DEDUP": "false",
}

DEV_REUSE = {
    "PREFLIGHT": "success",
    "BUILD": "skipped",
    "DEVICE": "skipped",
    "REUSE": "success",
    "DECODE": "skipped",
    "DEDUP": "true",
}


@pytest.mark.parametrize(
    "env,reason",
    [
        (DEV_OK, "physical suite ran and passed"),
        ({**DEV_OK, "DECODE": "success"}, "a core dump from before the tests was decoded"),
        (DEV_REUSE, "validated tree reused, attestation re-emitted"),
    ],
)
def test_device_gate_accepts_valid_outcomes(env, reason):
    assert _run_gate(_gate_script("device-tests.yml", "device-gate"), env) == 0, reason


@pytest.mark.parametrize(
    "override,reason",
    [
        (
            {"BUILD": "failure", "DEVICE": "skipped"},
            "VACUOUS PASS: build failed so the suite never ran",
        ),
        (
            {"BUILD": "skipped", "DEVICE": "skipped"},
            "VACUOUS PASS: nothing ran but dedup was not claimed",
        ),
        ({"DEVICE": "failure"}, "device suite failed"),
        ({"DEVICE": "cancelled"}, "device suite cancelled"),
        ({"PREFLIGHT": "failure"}, "preflight failed"),
        ({"DEDUP": ""}, "empty dedup must not be treated as false"),
        ({"DEDUP": "maybe"}, "non-literal dedup"),
        ({"REUSE": "success"}, "reuse ran although dedup=false"),
        ({"DECODE": "failure"}, "a saved core dump could not be decoded"),
        ({"DECODE": "cancelled"}, "core dump decoding cancelled"),
        ({"DECODE": ""}, "empty decode result"),
    ],
)
def test_device_gate_rejects_invalid_outcomes(override, reason):
    env = {**DEV_OK, **override}
    assert _run_gate(_gate_script("device-tests.yml", "device-gate"), env) != 0, reason


@pytest.mark.parametrize(
    "override,reason",
    [
        ({"REUSE": "failure"}, "dedup claimed but the attestation was not re-emitted"),
        ({"BUILD": "success", "DEVICE": "success"}, "dedup claimed but the suite ran"),
        ({"DECODE": "success"}, "dedup claimed but a core dump was decoded"),
    ],
)
def test_device_gate_rejects_invalid_reuse_outcomes(override, reason):
    env = {**DEV_REUSE, **override}
    assert _run_gate(_gate_script("device-tests.yml", "device-gate"), env) != 0, reason


# --------------------------------------------------------------------------
# Classifier relevance policy
# --------------------------------------------------------------------------


def _non_hw_regex() -> str:
    import re

    script = _workflow("ci.yml")["jobs"]["classify"]["steps"][0]["run"]
    match = re.search(r"NON_HW='([^']*)'", script)
    assert match, "could not find NON_HW in ci.yml"
    return match.group(1)


def _is_relevant(files: list[str]) -> bool:
    # The list is emitted by printf rather than piped on stdin: stdin is not
    # reliably forwarded to the interpreter on every platform, and a silently
    # empty list would read as "nothing relevant" -- the exact false-negative
    # this test exists to catch.
    listing = " ".join(shlex.quote(f) for f in files) or "''"
    script = (
        "REL=false\n"
        f"for f in {listing}; do\n"
        '  [ -z "$f" ] && continue\n'
        '  if echo "$f" | grep -Eq "$NON_HW"; then :; else REL=true; fi\n'
        "done\n"
        'echo "$REL"\n'
    )
    proc = _bash_run(script, {"NON_HW": _non_hw_regex()})
    assert proc.returncode == 0, proc.stderr
    return proc.stdout.strip() == "true"


@pytest.mark.parametrize(
    "files",
    [
        ["README.md"],
        ["docs/architecture.md"],
        ["LICENSE"],
        [".gitignore"],
        [".github/ISSUE_TEMPLATE/bug.yml"],
        ["tests/api/README.md"],
    ],
)
def test_inert_documentation_does_not_require_hardware(files):
    assert not _is_relevant(files)


@pytest.mark.parametrize(
    "files,reason",
    [
        (["main/heatpump_controller.cpp"], "firmware source"),
        (["tests/api/test_api_schema.py"], "tests-only PR, cf. PR #214"),
        (["web/index.html"], "web dashboard: absent from BOTH old paths filters"),
        ([".github/workflows/ci.yml"], "a workflow change must revalidate"),
        (["CMakeLists.txt"], "build configuration"),
        (["sdkconfig.defaults"], "sdkconfig"),
        (["partitions.csv"], "partition table"),
        (["components/arctic-macon"], "submodule bump"),
        (["docs/a.md", "main/b.cpp"], "one relevant file in a mixed PR wins"),
        (["scripts/flash.sh"], "unknown directory must default to relevant"),
        (["Makefile"], "unrecognised root file must default to relevant"),
    ],
)
def test_source_changes_require_hardware(files, reason):
    assert _is_relevant(files), reason


def _bench_jobs():
    for path in sorted(WORKFLOWS.glob("*.yml")):
        doc = yaml.safe_load(path.read_text(encoding="utf-8"))
        for job_id, job in (doc.get("jobs") or {}).items():
            runs_on = job.get("runs-on")
            labels = runs_on if isinstance(runs_on, list) else [runs_on]
            if "vm-mi" in labels:
                yield path.name, job_id, job


def test_every_bench_job_takes_the_lease_and_checks_recovery_first():
    """#429 review: every job on the bench runner (it reflashes or drives
    .154) holds the host lease and refuses to start over an unfinished USB
    migration, before any step touches the device, and releases the lease
    whatever happens."""
    jobs = list(_bench_jobs())
    assert {(w, j) for w, j, _ in jobs} >= {("device-tests.yml", "device-tests"),
                                           ("ota-rollback.yml", "rollback-test"),
                                           ("ota-resilience.yml", "resilience-test"),
                                           ("usb-migration-rehearsal.yml", "rehearse")}, jobs
    for wf, job_id, job in jobs:
        runs = [str(s.get("run", "")) for s in job["steps"]]
        take = next(i for i, r in enumerate(runs) if "bench_lease.sh take" in r)
        pre = next(i for i, r in enumerate(runs) if "migration_backup.py preflight" in r)
        device = [i for i, r in enumerate(runs)
                  if any(k in r for k in ("esptool", "usb_migrate.py", "ota/upload", "pytest"))]
        assert take < pre, (wf, job_id)
        assert not device or pre < min(device), (wf, job_id)
        rel = [s for s in job["steps"] if "bench_lease.sh release" in str(s.get("run", ""))]
        assert len(rel) == 1, (wf, job_id)
        # Released whatever happens, but only the acquisition this job made.
        assert rel[0].get("if") == "always() && steps.lease.outputs.token != ''", (wf, job_id)
        assert 'release "${{ steps.lease.outputs.token }}"' in rel[0]["run"], (wf, job_id)


# Steps that run after a failed lease or recovery preflight must not touch the
# bench. Only these host-only reporting steps may run on always() ungated; the
# test also checks they do not reach the device.
_HOST_ONLY_ALWAYS = {
    "Enforce executed-test floor",
    "Extract test results for badges",
    "Update all test badges",
    "Fail job if any tests failed",
}
_DEVICE_WORDS = ("curl", "esptool", "usb_migrate", "migration_backup", "serial",
                 "CONTROLLER_PORT", "ARCTIC_URL", "DEVICE_IP", "192.168.", "ota/",
                 "python -m pytest", "python3 -m pytest", "ssh ", "idf.py")
_BENCH_GATE = "always() && steps.lease.outcome == 'success' && steps.bench_ok.outcome == 'success'"


def _if_runs(cond: str, outcomes: dict[str, str]) -> bool:
    """Evaluate the leading `always() && a == 'x' && b == 'y'` conjunction of
    a step condition for the given lease/preflight outcomes. Anything after
    the gate only narrows it further, so a False here means never runs."""
    terms = [t.strip() for t in cond.split("&&")]
    if terms[0] != "always()":
        # No always(): GitHub's implicit success() skips it after any failure.
        return all(v == "success" for v in outcomes.values())
    for t in terms[1:]:
        for step, outcome in outcomes.items():
            if t == f"steps.{step}.outcome == 'success'" and outcome != "success":
                return False
    return True


@pytest.mark.parametrize("lease,preflight", [
    ("failure", "skipped"), ("cancelled", "skipped"),
    ("success", "failure"), ("success", "skipped"), ("success", "cancelled"),
])
def test_bench_cleanup_needs_the_lease_and_a_passed_preflight(lease, preflight):
    """#429 diff review item 4: an always() cleanup (TLS/auth reset, core dump
    collection, recovery reflash, migration restore) must not reach the bench
    when this job never got the lease or the recovery preflight failed, while
    still running after later failures (gate on those two steps only)."""
    outcomes = {"lease": lease, "bench_ok": preflight}
    for wf, job_id, job in _bench_jobs():
        steps = job["steps"]
        ids = [s.get("id") for s in steps]
        assert "lease" in ids and "bench_ok" in ids, (wf, job_id)
        assert "bench_lease.sh take" in steps[ids.index("lease")]["run"], (wf, job_id)
        assert "migration_backup.py preflight" in steps[ids.index("bench_ok")]["run"], (wf, job_id)
        for s in steps[ids.index("bench_ok") + 1:]:
            run = str(s.get("run", ""))
            if not run or "bench_lease.sh release" in run:
                continue
            cond = str(s.get("if", ""))
            name = s.get("name", "")
            if name in _HOST_ONLY_ALWAYS:
                assert not any(w in run for w in _DEVICE_WORDS), (wf, job_id, name)
                continue
            assert not _if_runs(cond, outcomes), (wf, job_id, name, cond)
            if cond.startswith("always()"):
                assert cond.startswith(_BENCH_GATE), (wf, job_id, name, cond)


def test_bench_cleanup_still_runs_after_a_later_failure():
    """The gate must not swallow cleanup after a failure past the preflight."""
    for wf, job_id, job in _bench_jobs():
        gated = [s for s in job["steps"] if str(s.get("if", "")).startswith(_BENCH_GATE)]
        assert gated, (wf, job_id)
        for s in gated:
            assert _if_runs(s["if"], {"lease": "success", "bench_ok": "success"}), (wf, job_id, s.get("name"))


_LEASE = Path(__file__).parents[1] / ".github" / "scripts" / "bench_lease.sh"


@pytest.mark.skipif(not (shutil.which("bash") and shutil.which("flock")),
                    reason="needs bash and flock (Linux runner/builder)")
def test_bench_lease_release_only_frees_its_own_acquisition(tmp_path):
    """A release with another acquisition's token (or none) leaves the lock
    held; the owner's token frees it."""
    env = dict(os.environ, ARCTIC_BENCH_LOCK=str(tmp_path / "lock"),
               RUNNER_TEMP=str(tmp_path), GITHUB_OUTPUT=str(tmp_path / "out"))

    def lease(*args, timeout=30):
        return subprocess.run(["bash", str(_LEASE), *args], env=env, capture_output=True,
                              text=True, timeout=timeout)

    def held() -> bool:
        r = subprocess.run(["flock", "-n", str(tmp_path / "lock"), "true"], timeout=10)
        return r.returncode != 0

    a = lease("take", "5")
    assert a.returncode == 0, a.stdout + a.stderr
    tok_a = a.stdout.split("token=")[1].split()[0]
    assert (tmp_path / "out").read_text().strip() == f"token={tok_a}"
    try:
        b = lease("take", "1")                      # times out: A holds it
        assert b.returncode == 1, b.stdout + b.stderr
        tok_b = b.stdout.split("token=")[1].split()[0]
        assert lease("release", tok_b).returncode == 0
        assert held(), "a failed take's release freed someone else's lease"
        assert lease("release").returncode == 0     # no token: no-op
        assert held()
        assert lease("release", "123-456").returncode == 0
        assert held()
        r = lease("release", tok_a)
        assert r.returncode == 0 and "Bench lease released" in r.stdout, r.stdout
        # The killed holder's fd closes asynchronously: take it to prove it is free.
        assert subprocess.run(["flock", "-w", "5", str(tmp_path / "lock"), "true"],
                              timeout=10).returncode == 0
    finally:
        lease("release", tok_a)