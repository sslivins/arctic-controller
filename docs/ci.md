# CI architecture

## The rule that shapes everything

GitHub offers two ways to not run a job, and branch protection treats them as
opposites:

| how the job is omitted | check run created? | branch protection sees |
| --- | --- | --- |
| an `on:`-level `paths:` filter excludes the change | **no** | the required context never reports, so the PR is **blocked forever** |
| a job-level `if:` evaluates false | **yes**, concluded `skipped` | **accepted as passing** |

Every design decision below follows from that asymmetry.

Both of its failure modes were live in this repository before September 2026:

* **Deadlock.** `build.yml` and `device-tests.yml` were both paths-filtered, and
  `web/**` appeared in neither filter. A PR touching only `web/**`, `docs/**`
  or a `*.md` file triggered no gating workflow, so the required `build` and
  `device-tests` contexts could never report. The PR showed every visible check
  green with nothing in flight, and could not be merged.
* **Vacuous pass.** The `device-tests` job depended on the firmware build, so a
  build *failure* turned it `skipped` -- which protection accepted. The
  hardware gate could report success having tested nothing.

## The shape of the solution

`ci.yml` is the single entry point for pull requests and the merge queue. It
has **no paths filter**, so it always reports, and it is the only workflow that
should ever be a required status check.

```
classify ──┬── call-build ────────────┐
           ├── call-host-tests ───────┼── ci-gate
           └── call-device-tests ─────┘   (if: always())
```

* **`classify`** lists the PR's changed files and decides whether the change is
  hardware-relevant. It uses an **exclusion** list, so anything not recognised
  as inert documentation counts as relevant: a new source directory is covered
  automatically rather than silently bypassing the device suite. It pages the
  file list, because a large PR would otherwise be truncated at 30 files and
  could be misclassified as documentation-only. An empty file list is an error.
* **`call-*`** invoke the heavy suites as reusable workflows.
* **`ci-gate`** runs with `if: always()` and *enumerates the acceptable outcome
  combinations*, failing on anything else. A skip has to be justified by the
  classification, not merely observed.

`device-tests.yml` has the same shape internally, ending in `device-gate`.

## Consequences worth knowing

**Nested check names.** A job called through `workflow_call` reports as
`call-device-tests / device-tests`, not `device-tests`. Contexts created
directly through the Checks API by `dorny/test-reporter` (`API Contract Test
Results` and friends) stay flat. None of these should be required: on a
documentation-only PR the device suite is skipped, so the flat test-reporter
contexts never report -- requiring them would reintroduce the deadlock.

**Caller permissions cap the callee.** A caller can only grant *downward*. If a
called workflow declares a permission the caller lacks, the run is rejected as
a `startup_failure` before any job exists -- which creates no check run, the
very condition this design removes. `call-device-tests` therefore grants
`contents: write`, which `device-firmware-build` needs solely to publish the
nightly OTA prerelease; the grant is scoped to that one caller job so the build
and host-test calls stay read-only.

**`device-tests.yml` keeps its direct `push` trigger.** `create-release.yml`
authorises a release by looking for a **push-event** run matching the exact
commit, and a `workflow_call` invocation produces no top-level run entry for
that query to find. Routing the push path through `ci.yml` would quietly break
releases.

**Fork pull requests fail rather than skip.** The device suite runs on a
self-hosted runner with physical access to the controller, so fork-authored
code must never execute there. A hardware-relevant fork PR is failed explicitly
by `ci-gate`, with instructions to re-push the commit to a branch in this
repository, rather than being allowed to pass unvalidated.

**The merge queue is covered.** `merge_group` is handled by `ci.yml`, so
enabling a merge queue later cannot deadlock on a context that only pull
requests produce.

**Feature PRs get a version-bump hint.** `version-hint.yml` comments on a
`feat:` (or `!` breaking) PR whose `PROJECT_VER` doesn't raise the minor version
past the latest release, and deletes the comment once it does. The release
ships the binary CI built for the merged commit, so the bump must be in the PR
before CI runs. It lives outside `ci.yml` because it is advisory and must never
gate a merge.

## HTTP, then HTTPS, on the bench

A controller with no administrator TLS certificate serves the web UI and API
over plain HTTP with port 443 closed; installing one restarts it into HTTPS
mode, where port 80 serves only `/api/health` and a "use HTTPS" 404. The bench
walks that path once per run instead of running every suite on both schemes:

1. The latest release, the OTA and everything up to the core dump check run in
   HTTP mode, as a field unit comes up after updating. `Require HTTP-mode
   readiness` also fails the run if port 443 answers.
2. `HTTP to HTTPS` (`.github/scripts/tls_mode.py to-https`) checks the dashboard
   and API over HTTP, uploads a throwaway self-signed certificate over HTTP,
   then checks that HTTP serves only `/api/health` (404, not a redirect, for
   everything else) and that HTTPS presents the uploaded certificate and
   serves the API.
3. The suites run over HTTPS. `tests/device/test_https.py` deletes the
   certificate, checks HTTP mode and a fresh upload, and reinstalls the
   step 2 certificate from `ARCTIC_ADMIN_CERT_FILE`/`ARCTIC_ADMIN_KEY_FILE`.
4. `HTTPS to HTTP` (`tls_mode.py to-http`) deletes the certificate over
   HTTPS and checks that the controller restarts into HTTP-only mode: 443
   closed, and the dashboard, API and test API served over HTTP. It fails the
   job if the controller is not in HTTPS mode by then.
5. `Reset device to baseline TLS/auth state` is the safety net: it deletes any
   certificate still installed, so the bench rests in HTTP mode.

The scheme the bench serves therefore depends on the firmware and on where a
run stopped. Workflows that reach it outside that sequence (the OTA rollback
and resilience workflows, the release baseline, core dump collection) resolve
it with `.github/scripts/device_url.sh`, which prefers HTTPS when 443 answers.

## PR-impacted tests run first

The bench suites take about an hour and publish their results only at the end,
so a PR that breaks one test used to look green until then. On pull requests,
`Run PR-impacted tests first` runs right after the switch to HTTPS:

* `.github/scripts/impacted_tests.py` picks up to 8 test files from
  `tests/device`, `tests/api` and `tests/web`: those the PR changes, then
  those that mention strings from its source changes (literals on and around
  the changed lines, and widget tags, JSON keys, API paths and element ids
  from small source files). Strings that appear in more than a few test files
  are ignored, and each changed source file takes turns adding tests.
* They run with `-x`, and `PR-Impacted Test Results` is published straight
  away, so that check goes red within minutes of the bench starting.
* The stage never fails the job. The full suites still run every test,
  including these, and the device gate judges them as before.

## The RS-485 simulator self-heals once

The RS-485 E2E suite drives the bench arctic-simulator (ESP32-S3,
`http://192.168.1.177`) over Wi-Fi. If it is unreachable, the suite would run
0 tests and fail the executed-test floor. `tests/rs485/conftest.py` calls
`ensure_reachable()` in `tests/rs485/sim_usb_reset.py` once per session, at
collection, so the catalog-driven fault tests are generated as usual:

1. One bare `GET /api/status`, which is the only check on the bench (the
   simulator client's own reachability check is not used there): HTTP 200
   with JSON `firmware` = `arctic-simulator` passes. Only a transport failure
   before the response headers arrive (connect error or timeout) goes
   further. Anything else (a redirect, which is neither followed nor read,
   another status, a body that is broken, not JSON or stalls after the
   headers, another `firmware`, an unexpected error) fails as before, with no
   reset. The probe uses urllib3 directly, not requests: requests reads a
   redirect's body even when told not to follow it, so a redirect with a
   stalled body looked like a connection failure.
2. **Grace:** poll for up to 60 s. The simulator reconnects on its own with
   backoff capped at 30 s (0.12.1+), so a sim that comes back here is not
   reset; the run still gets a warning saying it recovered by itself.
3. **Reset:** pulse the chip's USB reset (DTR low, RTS high for 0.2 s, so it
   boots normally rather than into download mode), then poll for up to 60 s
   for a valid simulator `/api/status`.

Guards:

* **Bench opt-in only.** Nothing is reset unless `ARCTIC_SIM_USB_RESET_URL`
  equals `ARCTIC_SIM_URL`. Only the RS-485 step of `device-tests.yml` sets it
  (to `http://192.168.1.177`); local runs and other URLs keep the old
  behaviour (fail in CI, skip locally).
* The port is the one `/dev/serial/by-id` entry whose USB serial number is
  exactly `ARCTIC_SIM_SERIAL_ID` (set in the same step; default
  `48:CA:43:B6:50:18`), never a `ttyACM` index: the bench controller is on the
  same runner. No match, or more than one, means no reset.
* If another process has the port open (a serial monitor or flasher), it is
  reported and left alone. This is advisory: it scans `/proc` for open
  descriptors, then opens the port with pyserial's `exclusive=True`, which is
  an advisory `flock(LOCK_EX)`, not `TIOCEXCL`. The lock only stops openers
  that also take it (e.g. pyserial with `exclusive=True`). A plain `open()`
  (a serial monitor without locking, esptool, `cat`) between the scan and our
  open is neither detected nor blocked. So don't attach a serial monitor or
  flasher to the simulator while device tests may run.
* Missing pyserial, permission denied and other open errors are reported, and
  the run fails as before. pyserial comes from `tests/requirements.txt` in the
  runner's `~/test-venv`; the runner user is in `dialout`.
* Anything beyond step 1 succeeding is reported in pytest's terminal summary
  as a `::warning` annotation ("RS-485 simulator"); collection output itself
  is captured by pytest and never reaches the log. Treat repeats as a bench
  problem and check the simulator's `/api/status` `wifi` block (disconnects,
  last reason, RSSI).
* By hand on ghr-mi: `~/test-venv/bin/python tests/rs485/sim_usb_reset.py`
  (same port and busy checks, no opt-in needed).

## The partition table gate

An OTA replaces only the app, so a unit keeps its partition table until it is
migrated over USB (docs/usb-migration.md). `tests/partition_table/manifest.json`
pins it: `expected` is the sha256 of the table this tree builds, and each
`transitions` entry `{id, from, to}` approves one USB migration (`to` is always
`expected`; entries stay after the release so late units can still migrate).
`tools/partition_gate.py` enforces it:

- **Build** (device-tests and create-release): the built `partition-table.bin`
  must be `expected`, at `0x8000`, on 16MB flash. A `partitions.csv` or
  sdkconfig change fails here until the manifest is updated with an approved
  transition. `tests/partition_table/test_gate.py` (hostside) pins the CSV
  digest and every negative case.
- **Mode**: the latest release's table decides it. `same` = it is `expected`;
  `migrate` = it is a transition's `from`; anything else fails the run.
- **OTA proof** (both modes, OTA path only): after the OTA, `/api/info` must
  show `ota.image_state: valid`, running `ota_1` (the baseline install booted
  `ota_0`, so this proves the slot flipped), partitions equal to the release's
  table, and `/api/ota/status` must report this build's `build_sha` and
  `commit_status: committed`. The release's seeded events and telemetry must
  still be there, so the erase below is observable.
  In `migrate` mode also `history.geometry: legacy_2m` and fault capture
  unavailable with reason `partition_table` (the degraded field state).
- **USB migration** (`migrate` mode only): `tools/usb_migrate.py --source
  artifact` moves the bench to the new table (full verified backup in a 0700
  runner temp dir, deleted afterwards; only hashes are uploaded). The app it
  writes must match the checksum the hosted build job recorded. Readiness is
  positive evidence only, polled for up to 240 s: this build running from
  `ota_0` with nothing to commit and no hold, the new partitions, `geometry:
  current`, and capture available, `ready` and `recording` with gate `valid`
  (or `usb_initial`). `tests/upgrade/nvs_fixture.py` then proves NVS survived
  through the API (a fixture HA client whose token still works, the 8443
  identity certificate fingerprint, TLS status, settings), the history was
  erased (no pre-USB event) and telemetry records again. The suites then run
  on the new table.
- **Attestation**: a `partition_table` block (mode, baseline tag and digest,
  target digest, migration id, `ota_ok`, `migration_ok`, `fallback_used`)
  is validated on write, on reuse and by create-release; the release also
  requires the production table to equal the attested target.

- **Field baseline at consumption**: reuse and create-release re-read the
  latest release's table and require the attestation's mode, migration id and
  baseline digest to match it, so evidence made against the old table does
  not cover a release once the field baseline is the new table (and the other
  way round).

`usb-migration-rehearsal.yml` (workflow_dispatch only, `ota-device-hardware`
group) rehearses migrate -> restore on the bench from `ota_1` with the same
checks, and `--expect restored` (the pre-USB events are back).

**Bench lease.** Every job that drives the bench (device-tests, the rehearsal,
the OTA rollback and resilience workflows) first takes a host-side lease,
`.github/scripts/bench_lease.sh take`, then runs the "No unrecovered USB
migration" preflight (step ids `lease` and `bench_ok`) before any flash, OTA
or test step. Every `always()` step that can touch the bench after that
(TLS/auth reset, core dump collection, recovery reflash, migration restore)
also requires `steps.lease.outcome == 'success' && steps.bench_ok.outcome ==
'success'`, so a job that never got the lease, or found an unrecovered
migration, leaves the bench alone; after any later failure the cleanup still
runs. `take` prints a token (step output `token`) and the last step,
`if: always() && steps.lease.outputs.token != ''`, runs `release TOKEN`,
which frees the lock only if that token is the current owner's; otherwise it
just stops this job's own waiting process. `tests/test_ci_policy.py` checks the
order, the gates (for failed, skipped and cancelled lease/preflight outcomes)
and the token release for every job on the bench runner. The lease is a
`flock` on `/var/tmp/arctic-bench.lock` held by a background process (the
owner is in `arctic-bench.lock.owner`); the runner kills a job's leftover
processes, which also frees it. People working on the bench by hand from
ghr-mi take the same lease (`bench_lease.sh take`, then `bench_lease.sh
release <token it printed>`). It is not a shared
`concurrency` group because GitHub keeps one pending run per group and
cancels the older pending one, which would drop queued merge-queue and push
runs.

## Changing the policy

`tests/test_ci_policy.py` extracts the gate scripts from the workflow YAML and
executes them, so the tests exercise the shipped policy rather than a
restatement of it. It also asserts the structural invariants: no paths filter
on `ci.yml`, no duplicate check-run names, each gate depending on every one of
its siblings, and every caller granting at least the permissions its callee
declares.

Run it with:

```sh
pytest tests/test_ci_policy.py
```
