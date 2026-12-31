# components/nvs_flash (vendored ESP-IDF v6.1 + Arctic changes)

This is a copy of `$IDF_PATH/components/nvs_flash` from ESP-IDF v6.1. It
overrides IDF's own component (a project component with the same name wins).
`idf_nvs_flash_guard.cmake` fails the build if IDF's copy changes (an IDF bump
or a floating `espressif/idf:v6.1` image), so this override can't silently
build against stale sources.

Background: sslivins/arctic-controller #460 (flash power-loss audit) and #461
("never destroy, run from RAM").

## Changes from upstream

1. **`src/nvs_partition.cpp`, `NVSPartition::erase_range()`** (used when
   `CONFIG_NVS_FLASH_VERIFY_ERASE=y`):
   - The erase result was assigned to a shadowing inner `err`, so a failed
     erase was never reported as itself.
   - The read-back loop broke out of the byte loop on a non-0xFF byte but kept
     reading the next chunk, which reset `err` to `ESP_OK`. Only the final
     32-byte chunk was effectively verified. The loop now stops at the first
     bad read or byte, so a mismatch anywhere in the sector triggers a retry.
   Upstream issue: to be filed (the fix is two lines and self-contained).
2. **`src/arctic_nvs_ram.cpp`, `include/arctic_nvs_ram.h`** (new): a
   RAM-backed NVS store. It registers a PSRAM buffer as the NVS partition
   through IDF's private `nvs::Partition` interface, with NOR semantics:
   a program clears bits (`dst &= src`), and a program that asks to set a
   cleared bit is refused whole with `ESP_ERR_FLASH_OP_FAIL` and nothing
   changed (plan v3 R3; counted in `rejected_writes`). Erase sets 4 KiB to
   0xFF. The `nor_sequence` host case pins IDF's write sequence (no refused
   write through mounts, 1,000 writes and RAM garbage collection). `main/nvs_guard.cpp` uses
   it when the flash mount returns `ESP_ERR_NVS_NO_FREE_PAGES` or
   `ESP_ERR_NVS_NEW_VERSION_FOUND`: the firmware then never erases or writes
   the flash NVS partition, and changes last until the next restart. The one
   explicit exception is factory reset, which calls `nvs_flash_erase()`
   because the user asked for it (see `docs/nvs-recovery.md`).
3. **`CMakeLists.txt`**: includes the guard and builds `arctic_nvs_ram.cpp`.

`main/nvs_guard.cpp` refuses to build with NVS encryption, legacy duplicate-key
mode or flash encryption, which the RAM store and the raw scan don't support.

## Updating to a new IDF

1. Copy the new IDF's `components/nvs_flash` over this directory, keeping
   `README.md`, `idf_nvs_flash_guard.cmake`, `include/arctic_nvs_ram.h` and
   `src/arctic_nvs_ram.cpp`.
2. Re-apply changes 1 and 3 (search for `Arctic` in the old copy). Drop
   change 1 if upstream has fixed `erase_range()`.
3. Check that `nvs::Partition`, `NVSPartitionManager::init_custom()` and
   `deinit_partition()` still have the signatures `arctic_nvs_ram.cpp` uses.
4. Print the new hash and paste it into `ARCTIC_NVS_FLASH_BASE_SHA256`:
   `cmake -DIDF_PATH=<idf> -DARCTIC_PRINT_HASH=1 -P idf_nvs_flash_guard.cmake`
5. Run `idf.py reconfigure` in existing build directories, then the native
   and host NVS tests (`test/nvs_host`).

## Accepted limits (stage 1)

- A rollback to firmware 3.18 or older still has the old blind
  `nvs_flash_erase()` on `NO_FREE_PAGES` / `NEW_VERSION_FOUND`. That can't be
  fixed from newer firmware.
- In RAM mode IDF interprets the copy as-is. A stale value that the torn
  operation would have replaced can come back, in RAM only. It is never
  written to flash, and the original image can be downloaded
  (`GET /api/diagnostics/nvs-image`).
- Repairing flash (rewriting the partition) is stage 2.
