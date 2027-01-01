# Settings storage (NVS) recovery

Issue #461, stage 1 (3.19.0): **the firmware never erases the NVS
partition, and never writes to it in RAM or defaults mode.** IDF's normal
mount repairs still run, as they do on every boot. Those repairs are a
half-finished garbage collection, the last duplicate item, and a page with
a bad header.

## Modes (`/api/status` → `nvs_recovery`)

| Mode | When | Behaviour |
|---|---|---|
| `flash` | The mount succeeds (the normal case) | Unchanged from earlier releases. No snapshot is taken, and `GET /api/diagnostics/nvs-image` returns 404. |
| `ram` | The flash mount returns `ESP_ERR_NVS_NO_FREE_PAGES` | The partition is copied to PSRAM with one spare page and mounted from there. Wi-Fi, sign-in, the HA pairing, TLS and settings work as before. Changes last until restart. Critical groups that fail a sanity check are cleared as a whole (all or nothing) and fall back to defaults in RAM. |
| `degraded` | `NEW_VERSION_FOUND`, or the RAM mount fails | Runs on built-in defaults from a blank RAM store. Heat-pump control keeps running. The RS-485 role is the build's compiled default (master on production builds). See "Defaults mode" below. |
| `degraded`, `has_store: false` | Even the blank RAM store can't be mounted | Same, but with no store at all: network features stay off (below). |

## Defaults mode

With a blank RAM store (`has_store: true`), the factory sign-in is never
accepted. Every credential change needs the one-time code from the
controller's screen (Settings → Security → Show One-Time Code), whether or
not the caller has a session: first-time setup on the sign-in page, a later
change from the web Security page (which shows a code field in this mode),
and password recovery. Wi-Fi and the Home Assistant pairing are set up again
on the touchscreen and last until restart.

With no store at all (`has_store: false`), `wifi_mgr_init()` refuses and
`app_main` starts neither Wi-Fi nor its supervisor, so there is no web/API,
Home Assistant or OTA for that boot. The touchscreen hides the Wi-Fi,
Update, Security, Home Assistant and Web rows, the status-bar Wi-Fi icon opens the
explanation, and the banner reads "Settings storage unavailable". Local
control keeps working. The next restart tries the flash mount again.

In `ram` and `degraded` modes:
- the device and the web show a persistent warning;
- the DAMAGED event is logged;
- OTA uploads still work. A pending image is never committed while the
  settings come from a newer firmware (`held_nvs_new_version`), so a
  restart rolls back to the image that can read them;
- the #459 boot-evidence ring is neither read nor written. `GET /api/boot-evidence`
  reports `history: not_persistent`, and `POST /api/brownout/clear` answers 409
  without clearing anything. Other NVS writers write to the RAM store only.

An admin can download the boot-time snapshot as a backup from
`GET /api/diagnostics/nvs-image`. It needs a completed admin session: a
valid web session cookie, and `auth_mgr_setup_complete()` (a password is set
and it isn't the factory one). The API key and HA tokens are refused, and
with no boot snapshot (normal `flash` mode) the answer is 404. The
"Settings backup downloaded" event is recorded only after the last chunk is
sent, from a short-lived internal-stack task (`nvs_bk_evt`), never from the
PSRAM-stack `slow_req` worker; an aborted transfer records nothing. The
snapshot is taken at boot after IDF's allowed mount attempts, so the web
calls it "the copy taken when the controller last started".

## What "settings couldn't be loaded" means

`lost` = `absent` + `possibly_replaced` + `unidentified`, from a scan of the
snapshot (`nvs_raw_scan`) compared with real reads from the RAM store, so
IDF's own data-CRC checks run:
- `absent`: a key in the snapshot that the RAM store doesn't serve;
- `possibly_replaced`: the store serves a different value, or the newest
  copy in the snapshot was damaged (an older copy may be served);
- `unidentified`: damaged entries with no trustworthy name (counted, never
  named). Any entry whose header CRC fails is unidentified, even if its
  namespace and key bytes look plausible: the header CRC covers them. A run
  of such entries (a header and its data entries) counts once.

`scan_ran` is true only in RAM mode, the one mode that scans. Defaults and
no-store boots never scan, even when they keep a boot snapshot, so they
report `scan_ran: false` and omit `scan_complete` (the counts are then 0 and
mean nothing). `scan_complete` is false if the scan was cut short (out of memory); the count
is then not inflated, but neither side says "read correctly". The scan runs in
bounded steps (one page, the sort, one blob-index candidate, or 32 settings),
yields every 4 steps, and tries at most 8 index copies of one blob; its time
and longest step are in `metrics.scan_us` / `scan_max_step_us`.

Keys of a dropped critical group are reported under `dropped_groups`, not
`lost`. The device and web say "read correctly" only when both are empty and
the scan completed.

## RAM store write semantics

`arctic_nvs_ram.cpp` behaves like NOR flash, but fail-atomic: a program
that would turn any 0 bit back to 1 is refused as a whole with
`ESP_ERR_FLASH_OP_FAIL`, the bytes are left unchanged, and the refusal is
counted (`rejected_writes`). IDF never asks for one in normal operation;
the harness pins this (`nor_sequence`) and checks that a long churn has
zero refusals.

## Sanity checks on critical groups

- sign-in: the five required keys are all present and well-formed, or all
  absent; the optional HA hash, clients and sessions pass the loader's own
  checks (`auth_blobs.h`). Secrets are zeroized on every path.
- Wi-Fi: SSID and password both present or both absent; SSID 1–32 bytes;
  password open, an 8–63 character passphrase or 64 hex digits.
- TLS: each PEM is given its own NUL (trailing NULs trimmed, as
  `tls_manager` does) before the certificate and key are parsed and
  checked as a pair. Uploaded PEMs may be stored without a trailing NUL.

## Accepted risks

- **Stale values in RAM.** In RAM mode, IDF's own interpretation of the
  damaged image is used. A torn write can bring back an older value of a
  key. It lives in RAM only and is never saved, and the original image can
  still be downloaded. Only cheap sanity checks run, on the format and length
  of the credentials, Wi-Fi and TLS groups.
- **Rolling back to 3.18 or earlier** brings back the old behaviour: a blind
  `nvs_flash_erase()` on `NO_FREE_PAGES` / `NEW_VERSION_FOUND`. This is
  unavoidable.
- **Plain HTTP export.** With no administrator certificate, the image
  download, like every other admin endpoint, goes over plain HTTP on the LAN.
  The image holds secrets.
- **Demo desk unit.** In `degraded` mode, a unit whose saved preference was
  LISTEN comes up with the compiled default (master). That's harmless on a
  desk unit with no bus.
- **No backup in `flash` mode.** The export serves only the snapshot taken
  at a rescue boot. In the normal `flash` mode there is no snapshot, so
  `GET /api/diagnostics/nvs-image` returns 404 and the backup section is
  hidden. Taking a backup in flash mode is planned for #461 stage 2.
- **Newer-format settings.** The dialog warns not to restart or install an
  older version: the older image still in the other slot may be 3.18 or
  earlier, which would erase them.
- **No repair yet.** Getting back to `flash` mode means rewriting flash.
  That's #461 stage 2: the repair, the dbglog journal and the destructive
  device test.
- **lwIP start-up in no-store mode.** `main.cpp` handles an error returned
  by `esp_netif_init()`, but IDF's `tcpip_init()` asserts (a panic, then a
  restart) if it can't allocate its mailbox, so a heap allocation failure
  that early in a no-store boot still restarts the unit. It needs both
  conditions at once; avoiding it would mean patching IDF's tcpip.

## Root cause covered

`NO_FREE_PAGES` after a power cut needs a torn GC erase whose victim page
still held live items. IDF's `copyItems` initialises the new page only when
there is something to copy. If the victim had no live items, the new page
stays erased, a free page is left, and the mount succeeds. The host harness
(`test/nvs_host`) builds this exact state from a real GC on the IDF Linux
target, at the victim-erase boundary.

## Tests

- `test/nvs_host/` (CI job `nvs-host-tests`, at least 29 cases) uses the
  real `nvs_guard.cpp` and the vendored `nvs_flash` on the IDF Linux target.
  `nvs_flash_init` is wrapped so each case compares flash at the mount
  boundary (after IDF's own repairs) with flash after the rescue. It covers:
  - the torn-GC states (`torn_state`, `torn_bitmap`, `torn_data`) against an
    independent pre-cut oracle, with zero firmware programs or erases and a
    real GC inside the RAM store;
  - `new_version`, `bad_header_crc`, a corrupt non-critical value, a
    duplicated blob, every critical group failing its check (all-or-nothing
    clearing);
  - fault paths: generic mount error, snapshot read and alloc, RAM mount,
    critical clear, blank mount (no store), and a second boot;
  - bounded work: the longest unyielded step and the yield count;
  - `bad_entry_header`: an entry whose header CRC fails but whose name
    looks plausible is counted as unidentified and never named;
  - `nor_sequence` and the vendored erase-verify fix (early mismatch,
    retry, distinct read and erase errors).
- Testfw fixtures (`POST /api/test/nvs-rescue-boot`) are armed in RTC
  memory, never NVS. The live partition is only read:
  - `ram`, `new_version`: a damaged image built from a copy of the live
    settings, through the real rescue path. `new_version` boots with a blank
    store, so it has no WiFi and restarts after 90 s;
  - `ram_lost`: as `ram`, with one non-critical string damaged, so one
    setting is reported lost;
  - `no_store`: the blank mount fails; no network, restarts after 90 s;
  - `no_store_nonet`: as `no_store`, and `esp_netif_init()` is made to fail
    too, so network diagnostics must stay off without the TCP/IP stack;
  - the 90 s restart is the fixture's own (`restart_task`), so the unit
    comes back reachable. A real unit in no-store mode never restarts on
    its own: it doesn't start the Wi-Fi supervisor;
  - `"fault"` (testfw only): `reject` makes the fixture fall back to a
    normal boot after mounting its RAM store, `unmount` also fails that
    store's unmount (the fixture then restarts without freeing anything and
    reports `rejected: "unmount"`), and `restart_task` fails to create the
    restart task, so the request answers 503 and nothing is armed.
    `reject` and `unmount` apply only to the `*_ui` variants; with any other
    variant the request answers 400;
  - `defaults_ui`, `no_store_ui`, `new_version_ui`: the Defaults, no-store
    or newer-format Defaults screens over a RAM copy of the live settings, so the unit stays reachable for
    screenshots;
  - `"auth_setup"` (testfw only): `factory` or `incomplete` fakes, for that
    boot only and in RTC memory, a factory sign-in or no password, as seen by
    `auth_mgr_setup_complete()`. Sign-in and the API key still work, so the
    export's setup denial can be tested with a real session without touching
    NVS. `nvs-rescue-report` shows `auth_setup_now` and `setup_complete_now`.
  `GET /api/test/nvs-rescue-report` gives the live partition's SHA-256 at
  boot, the served snapshot's SHA-256 and the rescue measurements.
