/*
 * Arctic (#461): RAM-backed NVS store.
 *
 * Not part of upstream ESP-IDF. Lets the firmware run NVS from a PSRAM copy of
 * the partition when the flash copy can't be mounted, without ever writing to
 * flash. See components/nvs_flash/README.md.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Program/erase counters for one RAM store (for tests and diagnostics). */
typedef struct {
    uint32_t writes;            ///< write/write_raw calls applied
    uint32_t erases;            ///< erase_range calls
    uint32_t rejected_writes;   ///< writes refused whole because they asked to set a cleared bit
} arctic_nvs_ram_stats_t;

/**
 * Register `size` bytes at `buf` as the NVS partition `label` and load it.
 *
 * - `size` must be a non-zero multiple of 4096. `buf` stays owned by the
 *   caller and must outlive the mount (until arctic_nvs_ram_unmount()).
 * - Writes behave like NOR flash: a program can only clear bits (dst &= src);
 *   a write that would set a cleared bit fails whole (ESP_ERR_FLASH_OP_FAIL,
 *   nothing changed),
 *   erase sets 4096-byte sectors to 0xFF.
 * - Takes the NVS lock for the registration. At most two RAM stores exist at
 *   once.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG (bad label/buffer/size),
 *         ESP_ERR_INVALID_STATE (a store with this label is already mounted),
 *         ESP_ERR_NO_MEM (no free slot or the NVS manager couldn't be created),
 *         or the error from loading the store (e.g. ESP_ERR_NVS_NO_FREE_PAGES).
 *         On any error nothing stays registered.
 */
esp_err_t arctic_nvs_ram_mount(const char* label, uint8_t* buf, size_t size);

/** Deinitialise a store mounted with arctic_nvs_ram_mount (closes its handles). */
esp_err_t arctic_nvs_ram_unmount(const char* label);

/** True if `label` is a mounted RAM store. */
bool arctic_nvs_ram_is_mounted(const char* label);

/** Counters for a mounted RAM store. */
esp_err_t arctic_nvs_ram_get_stats(const char* label, arctic_nvs_ram_stats_t* out);

#ifdef __cplusplus
}
#endif
