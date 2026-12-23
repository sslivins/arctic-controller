# USB partition-table migration

An OTA replaces only the app. A unit keeps the partition table it was flashed
with until it is migrated over USB. 3.17.0 introduces a new table (#429):

| Partition | 3.16 and earlier | 3.17 |
|---|---|---|
| nvs, otadata, phy_init, ota_0, ota_1, coredump, dbglog | unchanged | unchanged |
| history | `0x910000`, 2 MiB | `0x910000`, `0x6F0000` (~7 MB) |
| reserved | `0xB10000`, `0x4F0000` | removed (folded into history) |

A unit that only takes the OTA keeps working on the old table: telemetry,
events and the energy ledger stay where they are, `/api/info` reports
`history.geometry: "legacy_2m"`, and fault capture is unavailable
(`fault_capture.available: false`, `reason: "partition_table"`). Migrating
gives it the 7 MB history: telemetry v3 for longer, plus the 4 MiB fault
capture region.

## What the migration keeps and loses

- **Kept:** NVS (`0x9000`-`0x49000`): Wi-Fi, web credentials, API key, HA
  pairing, settings, perf sensors, the energy ledger's persisted totals. The
  bootloader is **not written**; the script proves it unchanged.
- **Lost:** the history partition is erased: telemetry history, the flash
  event journal and fault captures. Copy anything wanted first
  (`tools/copy_history.py`, `/api/events`).
- After the migration the unit boots `ota_0` with blank otadata (the image is
  not "pending verify", so nothing can roll it back).

## Approval

The table may only move along a transition in
`tests/partition_table/manifest.json`:

```json
{"expected": "<sha256 of the 3.17 table>",
 "transitions": [{"id": "usb-history-0x6F0000", "from": "<3.16 table>", "to": "<expected>"}]}
```

CI builds only the `expected` table (`tools/partition_gate.py build`), proves
the OTA onto the old table and runs this migration on the bench in every
device-tests run while the latest release is still on the `from` table. The
entry stays after the release, so a unit still on 3.16 can be migrated later.

## Procedure (recommended: the script)

Requirements: Python 3.10+, **esptool 5.x** (the version bundled with ESP-IDF
v6.1, and the only one tested on hardware; `usb_migrate.py` refuses older
esptool), the `gh` CLI for `--source release`, a USB-C cable to the Tab5. The
unit's MAC is on the label and in `/api/info` (`mac`).

One-time setup (Linux/macOS; on Windows use `py -3 -m venv $HOME\arctic-usb`,
`& $HOME\arctic-usb\Scripts\Activate.ps1` and a `COMn` port):

```bash
python3 -m venv ~/arctic-usb
. ~/arctic-usb/bin/activate
pip install "esptool>=5,<6"
esptool version                      # must print 5.x
gh auth status
gh repo clone sslivins/arctic-controller -- --branch v3.17.0
cd arctic-controller
```

```bash
python tools/usb_migrate.py migrate --port /dev/ttyACM0 \
  --expect-mac aa:bb:cc:dd:ee:ff --source release --tag v3.17.0 \
  --backup-dir ~/arctic-backup-HP2
```

The script stops before the first write unless every check passes:

1. Release artifacts: `partition-table.bin` digest equals `expected`,
   `ota_data_initial.bin` is 8192 bytes of `0xFF`, the app matches the
   release's `arctic_controller.bin.sha256`, the new table has
   `ota_0` at `0x50000` and history at `0x910000` + `0x6F0000`.
2. Chip ESP32-P4, MAC equals `--expect-mac`, flash 16MB.
3. `espefuse summary --format json`: `SPI_BOOT_CRYPT_CNT == 0` and
   `SECURE_BOOT_EN == false` (two separate checks).
4. The table at `0x8000` is the transition's `from` (already `expected`:
   nothing is written).
5. A full 16 MiB `read-flash` backup, confirmed with `verify-flash` against
   the chip, plus sha256 of the NVS and bootloader slices in `backup.json`.

`espefuse` leaves the ESP32-P4 in download mode (it does not reset the chip),
and the script's reads use `--after no-reset`. So if any of checks 1-5 fails,
or the table is already the approved one, the script hard-resets the unit back
into its own, unchanged firmware before it exits. Nothing has been written at
that point.

Then it writes, verifies and resets:

6. `erase-region 0x910000 0x6F0000`.
7. `write-flash` with `keep` flash mode/frequency/size: table at `0x8000`,
   `ota_data_initial.bin` at `0x49000`, app at `0x50000`.
8. `verify-flash` of those three images, the NVS slice at `0x9000` and the
   bootloader slice at `0x2000`.
9. Hard reset. Check `/api/info`: `history.geometry: "current"`,
   `fault_capture.available: true`, `fault_capture.gate: "valid"` (the bootloader writes
`ota_seq` into the blank otadata on the first boot; `"usb_initial"` would mean it is still blank).

The backup directory must not exist yet: an existing one is refused, so a
retry can never overwrite the only good image. It is created mode 0700 and its
files 0400 (each written to a temporary name, synced, then renamed);
`backup.json` is written last, and a directory without it is not a backup.
On Windows there are no mode bits: keep the directory under your profile. It
holds a full flash image, including credentials. Keep it until the unit has
run for a day, then delete it. Never upload it.

Just before the first write to flash the script records the unit's backup in
`~/.arctic-usb-migrate/<mac>.json` (or `$ARCTIC_MIGRATE_STATE`). If the
migration is interrupted (USB unplugged, power lost) that lock stays, and
`migrate` refuses to run on that unit: the history region may already be
erased, and a fresh backup would capture the damage. Restore from the backup
the lock names (below); a verified restore or a verified migration removes it.
The lock is published exclusively (a second run, or a retry racing the first,
is refused and the unit is reset untouched), written completely and fsynced
before any flash write. Before the lock is written the backup is made durable:
every file in it is fsynced, then the backup directory, then each parent
directory up to `/` (so a host power loss cannot leave a lock that names a
backup whose directory entries were lost). If any of those syncs fails, nothing
is written, the unit is reset untouched and the backup is kept. `restore`
refuses a backup that the lock does not name.

## Recovery

Any failure after the first write leaves the unit in download mode; the
script prints the restore command:

```bash
python tools/usb_migrate.py restore --port /dev/ttyACM0 --backup-dir ~/arctic-backup-HP2
```

This works after any interruption too, including one that killed the script
itself. It checks the backup against `backup.json`, the MAC and flash ID, writes the
whole image back with `keep` header flags, verifies it and resets.

To go back to 3.16 after a successful migration, restore the backup (that
brings back the old table, otadata and both app slots exactly). Writing a
3.16 app onto the new table is not supported.

`usb_migrate.py` is the only field procedure. The raw esptool commands are in
the appendix for recovery reference only.

## CI

- `device-tests.yml` "Partition-table OTA proof" and "USB partition-table
  migration" run this script with `--source artifact` against the bench, in
  `migrate` mode only. The attestation's `partition_table` block records the
  mode, digests and outcomes; `create-release.yml` re-checks it.
- `usb-migration-rehearsal.yml` (manual) rehearses migrate -> restore on the
  bench from `ota_1`, uploading hashes only. It shares the device job's
  concurrency group, and checks the artifact it flashes against the build job's
  app sha256 and commit.
- The bench backup lives in `runs/<run id>-<attempt>` under the state dir
  (`.github/scripts/migration_backup.py`), not in `RUNNER_TEMP`. It is deleted
  only when the job marked it verified, when no flash write happened, or after
  an automatic restore from it succeeded. Otherwise (failed restore, cancelled
  run, killed runner) it is kept, and every later destructive job stops at the
  "No unrecovered USB migration" preflight until someone restores the unit
  with `usb_migrate.py restore --backup-dir <dir>/backup` and deletes the
  directory. The bench lease is a flock on ghr-mi only; it does not lock across
  hosts.

## Appendix: raw esptool sequence (recovery reference only, not a field procedure)

**Recovery reference only, not a field procedure.** Use `usb_migrate.py`
(above) on a real unit. These blocks document what the script does, for
recovering a unit when the script itself cannot run. Each block is one script:
save it to a file and run it with `bash`, never line by line. It stops at the
first failure (`set -euo pipefail`). Before the erase, a failure resets the
unit back into its unchanged firmware. After the erase, a failure leaves the
unit in download mode; run the restore block. esptool 5.x only. Every esptool
step uses `--after no-reset`, so the P4 stays in download mode until all
readback has finished. Only the final step resets it.

Migration (fill in the five variables; the two table digests come from
`tests/partition_table/manifest.json`, the app digest from the release's
`arctic_controller.bin.sha256`; run it in the directory holding the three
release files):

```bash
set -euo pipefail
P=/dev/ttyACM0                 # port
MAC=aa:bb:cc:dd:ee:ff          # from the unit's label or /api/info
BK="$HOME/arctic-backup-HP2"   # must not exist yet
FROM_TABLE=...                 # manifest transitions[].from
EXPECTED_TABLE=...             # manifest expected
APP_SHA=...                    # release arctic_controller.bin.sha256
E=(esptool --chip esp32p4 -p "$P" -b 460800 --after no-reset)
die() { echo "STOP: $*" >&2; exit 1; }
sha() { sha256sum "$1" | cut -d' ' -f1; }

# Phase 1: checks and backup. Nothing is written to the unit; any failure
# resets it back into its own firmware.
trap 'esptool --chip esp32p4 -p "$P" --after hard-reset read-mac >/dev/null 2>&1 || true' EXIT
[ "$(sha partition-table.bin)" = "$EXPECTED_TABLE" ] || die "partition-table.bin is not the approved table"
[ "$(sha arctic_controller.bin)" = "$APP_SHA" ] || die "arctic_controller.bin digest mismatch"
[ "$(sha ota_data_initial.bin)" = "$(head -c 8192 /dev/zero | tr '\0' '\377' | sha256sum | cut -d' ' -f1)" ] \
  || die "ota_data_initial.bin is not 8192 bytes of 0xFF"
out=$("${E[@]}" read-mac); grep -qi "MAC: *$MAC" <<<"$out" || die "wrong unit (expected $MAC)"
out=$("${E[@]}" flash-id); grep -q "16MB" <<<"$out" || die "flash is not 16MB"
out=$(espefuse --chip esp32p4 -p "$P" summary --format json)
python3 -c 'import json,sys; t=sys.stdin.read(); d=json.loads(t[t.find("{"):t.rfind("}")+1]);
c=d["SPI_BOOT_CRYPT_CNT"]["value"]; s=d["SECURE_BOOT_EN"]["value"];
sys.exit(0 if c in ("Disable",0,"0") and s in (False,0,"False") else 1)' <<<"$out" \
  || die "flash encryption or secure boot is enabled"
mkdir -m 700 "$BK" || die "$BK exists; a backup is never overwritten"
"${E[@]}" read-flash 0x8000 0xC00 "$BK/cur_table.bin"
[ "$(sha "$BK/cur_table.bin")" = "$FROM_TABLE" ] || die "the unit is not on the approved 'from' table"
"${E[@]}" read-flash 0 0x1000000 "$BK/full.bin"
"${E[@]}" verify-flash 0x0 "$BK/full.bin" || die "the backup does not verify; nothing was written"
(cd "$BK" && sha256sum full.bin > full.bin.sha256 && chmod 400 full.bin full.bin.sha256 && sync)

# Phase 2: write. From here a failure leaves the unit in download mode:
# run the restore block below with the same P, MAC and BK.
trap - EXIT
trap 'echo "FAILED after the first write: run the restore block with BK=$BK" >&2' ERR
"${E[@]}" erase-region 0x910000 0x6F0000
"${E[@]}" write-flash --flash-mode keep --flash-freq keep --flash-size keep \
  0x8000 partition-table.bin 0x49000 ota_data_initial.bin 0x50000 arctic_controller.bin
"${E[@]}" verify-flash \
  0x8000 partition-table.bin 0x49000 ota_data_initial.bin 0x50000 arctic_controller.bin
dd if="$BK/full.bin" of="$BK/nvs.bin" bs=4096 skip=9 count=64 status=none
dd if="$BK/full.bin" of="$BK/boot.bin" bs=4096 skip=2 count=6 status=none
"${E[@]}" verify-flash 0x9000 "$BK/nvs.bin" 0x2000 "$BK/boot.bin"
trap - ERR
esptool --chip esp32p4 -p "$P" --after hard-reset read-mac
echo "migrated; check /api/info (history.geometry current, fault_capture.gate valid)"
```

No bootloader is written. The NVS and bootloader slices are verified
unchanged against the backup before the unit is reset.

Restore from the backup made by the block above (for a backup made by
`usb_migrate.py`, use `usb_migrate.py restore`):

```bash
set -euo pipefail
P=/dev/ttyACM0
MAC=aa:bb:cc:dd:ee:ff
BK="$HOME/arctic-backup-HP2"
E=(esptool --chip esp32p4 -p "$P" -b 460800 --after no-reset)
die() { echo "STOP: $*" >&2; exit 1; }

(cd "$BK" && sha256sum -c --quiet full.bin.sha256) || die "the backup does not match its digest"
[ "$(stat -c %s "$BK/full.bin")" = 16777216 ] || die "the backup is not a 16 MiB image"
out=$("${E[@]}" read-mac); grep -qi "MAC: *$MAC" <<<"$out" || die "wrong unit (expected $MAC)"
out=$("${E[@]}" flash-id); grep -q "16MB" <<<"$out" || die "flash is not 16MB"
"${E[@]}" write-flash --flash-mode keep --flash-freq keep --flash-size keep 0x0 "$BK/full.bin"
"${E[@]}" verify-flash 0x0 "$BK/full.bin" \
  || die "the restore does not verify; the unit stays in download mode, run this block again"
esptool --chip esp32p4 -p "$P" --after hard-reset read-mac
echo "restored"
```
