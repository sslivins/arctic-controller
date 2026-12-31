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
| `ram` | The flash mount returns `ESP_ERR_NVS_NO_FREE_PAGES` | The partition is copied to PSRAM with one spare page and mounted from there. Wi-Fi, sign-in, the HA pairing, TLS and settings work as before. Changes last until restart. Critical groups that fail a sanity check fall back to defaults in RAM. |
| `degraded` | `NEW_VERSION_FOUND`, or the RAM mount fails | Runs on built-in defaults from a blank RAM store. Heat-pump control keeps running. The API and web stay locked except for the touchscreen pairing and recovery flow. The RS-485 role is the build's compiled default (master on production builds). |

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
`GET /api/diagnostics/nvs-image`. It needs a completed admin session, and the
download is logged as an event.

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
- **No repair yet.** Getting back to `flash` mode means rewriting flash.
  That's #461 stage 2: the repair, the dbglog journal and the destructive
  device test.

## Root cause covered

`NO_FREE_PAGES` after a power cut needs a torn GC erase whose victim page
still held live items. IDF's `copyItems` initialises the new page only when
there is something to copy. If the victim had no live items, the new page
stays erased, a free page is left, and the mount succeeds. The host harness
(`test/nvs_host`) builds this exact state from a real GC on the IDF Linux
target, at the victim-erase boundary.

## Tests

- `test/nvs_host/` (CI job `nvs-host-tests`) uses the real `nvs_guard.cpp`
  and the vendored `nvs_flash` on the IDF Linux target. Its cases:
  - `flash_ok`;
  - `stock_no_free_pages`: stock IDF fails to mount the torn image;
  - `freeing_is_repaired`;
  - `torn_state`, `torn_bitmap`, `torn_data`: RAM mode, checked against an
    independent pre-cut oracle, with zero flash programs or erases by the
    firmware;
  - `bad_wifi_group`;
  - `new_version`;
  - `bad_header_crc`;
  - `erase_verify`: the vendored erase-verify fix.
- Testfw fixtures (`POST /api/test/nvs-rescue-boot`) load a damaged image
  from the testfw build into RAM, without touching live NVS. They're used to
  check the RAM and defaults modes, the UI, the export and timings on a real
  device.
