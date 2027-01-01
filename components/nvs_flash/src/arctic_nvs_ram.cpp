/*
 * Arctic (#461): RAM-backed NVS store. See include/arctic_nvs_ram.h.
 *
 * Not part of upstream ESP-IDF. It only adds a Partition implementation and a
 * locked registration call; no upstream file depends on it.
 */
#include "arctic_nvs_ram.h"

#include <string.h>

#include "nvs_flash.h"
#include "nvs_internal.h"
#include "nvs_partition_manager.hpp"
#include "nvs_platform.hpp"
#include "partition.hpp"

// spi_flash_mmap.h's value; that header isn't available on the Linux target.
#ifndef ESP_ERR_FLASH_OP_FAIL
#define ESP_ERR_FLASH_OP_FAIL (ESP_ERR_FLASH_BASE + 1)
#endif

#ifdef CONFIG_NVS_BDL_STACK
#error "arctic_nvs_ram: the RAM store is written for the non-BDL NVS stack"
#endif
#ifdef CONFIG_NVS_ENCRYPTION
#error "arctic_nvs_ram: NVS encryption is not supported (the RAM copy is plaintext)"
#endif

static_assert(NVS_CONST_PAGE_SIZE == 4096, "NVS page size changed; recheck the RAM store");

namespace {

constexpr size_t kSector = NVS_CONST_PAGE_SIZE;
constexpr int kSlots = 2;

class RamPartition final : public nvs::Partition {
public:
    char label[NVS_PART_NAME_MAX_SIZE + 1] = {};
    uint8_t* buf = nullptr;
    size_t size = 0;
    arctic_nvs_ram_stats_t stats = {};

    const char* get_partition_name() override { return label; }

    esp_err_t read_raw(size_t src_offset, void* dst, size_t len) override
    {
        if (!in_bounds(src_offset, len) || (len && dst == nullptr)) return ESP_ERR_INVALID_ARG;
        memcpy(dst, buf + src_offset, len);
        return ESP_OK;
    }

    esp_err_t read(size_t src_offset, void* dst, size_t len) override
    {
        return read_raw(src_offset, dst, len);
    }

    // NOR program: bits can only go from 1 to 0. A request that would set a
    // cleared bit is refused as a whole (plan v3 R3): nothing in the range
    // changes and the call returns ESP_ERR_FLASH_OP_FAIL, which IDF's NVS
    // handles like a failed flash write (the page is retired, no assert).
    // IDF's own write sequence (header, state words, bitmap, entries) only
    // ever clears bits; test/nvs_host pins that sequence.
    esp_err_t write_raw(size_t dst_offset, const void* src, size_t len) override
    {
        if (!in_bounds(dst_offset, len) || (len && src == nullptr)) return ESP_ERR_INVALID_ARG;
        const uint8_t* s = static_cast<const uint8_t*>(src);
        uint8_t* d = buf + dst_offset;
        for (size_t i = 0; i < len; ++i) {
            if (s[i] & static_cast<uint8_t>(~d[i])) {
                ++stats.rejected_writes;
                return ESP_ERR_FLASH_OP_FAIL;
            }
        }
        for (size_t i = 0; i < len; ++i) d[i] &= s[i];
        ++stats.writes;
        return ESP_OK;
    }

    esp_err_t write(size_t dst_offset, const void* src, size_t len) override
    {
        return write_raw(dst_offset, src, len);
    }

    esp_err_t erase_range(size_t dst_offset, size_t len) override
    {
        if (!in_bounds(dst_offset, len) || dst_offset % kSector || len % kSector) {
            return ESP_ERR_INVALID_ARG;
        }
        memset(buf + dst_offset, 0xFF, len);
        ++stats.erases;
        return ESP_OK;
    }

    uint32_t get_address() override { return 0; }
    uint32_t get_size() override { return static_cast<uint32_t>(size); }
    bool get_readonly() override { return false; }

private:
    bool in_bounds(size_t off, size_t len) const
    {
        return buf != nullptr && off <= size && len <= size - off;
    }
};

struct Slot {
    bool used = false;
    RamPartition part;
};

Slot s_slots[kSlots];

Slot* find_slot(const char* label)
{
    for (auto& s : s_slots) {
        if (s.used && strncmp(s.part.label, label, NVS_PART_NAME_MAX_SIZE) == 0) return &s;
    }
    return nullptr;
}

}  // namespace

extern "C" esp_err_t arctic_nvs_ram_mount(const char* label, uint8_t* buf, size_t size)
{
    if (label == nullptr || label[0] == '\0' || strlen(label) > NVS_PART_NAME_MAX_SIZE ||
        buf == nullptr || size == 0 || size % kSector != 0 || size / kSector > UINT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = nvs::Lock::init();
    if (err != ESP_OK) return err;
    nvs::Lock lock;

    nvs::NVSPartitionManager* mgr = nvs::NVSPartitionManager::get_instance();
    if (mgr == nullptr) return ESP_ERR_NO_MEM;
    if (mgr->lookup_storage_from_name(label) != nullptr || find_slot(label) != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    Slot* slot = nullptr;
    for (auto& s : s_slots) {
        if (!s.used) { slot = &s; break; }
    }
    if (slot == nullptr) return ESP_ERR_NO_MEM;

    RamPartition& p = slot->part;
    memset(p.label, 0, sizeof(p.label));
    strncpy(p.label, label, NVS_PART_NAME_MAX_SIZE);
    p.buf = buf;
    p.size = size;
    p.stats = {};
    slot->used = true;

    // The partition object is ours (static), so it is never added to the
    // manager's partition list: deinit_partition() and a failed init_custom()
    // delete only the Storage, never this object.
    err = mgr->init_custom(&p, 0, static_cast<uint32_t>(size / kSector));
    if (err != ESP_OK) {
        slot->used = false;
        p.buf = nullptr;
        p.size = 0;
    }
    return err;
}

extern "C" esp_err_t arctic_nvs_ram_unmount(const char* label)
{
    if (label == nullptr) return ESP_ERR_INVALID_ARG;
    {
        esp_err_t err = nvs::Lock::init();
        if (err != ESP_OK) return err;
        nvs::Lock lock;
        if (find_slot(label) == nullptr) return ESP_ERR_NVS_NOT_INITIALIZED;
    }
    // Takes the (non-recursive) NVS lock itself, so it's called unlocked.
    esp_err_t err = nvs_flash_deinit_partition(label);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_INITIALIZED) return err;

    nvs::Lock lock;
    Slot* slot = find_slot(label);
    if (slot) {
        slot->used = false;
        slot->part.buf = nullptr;
        slot->part.size = 0;
    }
    return ESP_OK;
}

extern "C" bool arctic_nvs_ram_is_mounted(const char* label)
{
    if (label == nullptr) return false;
    nvs::Lock lock;
    return find_slot(label) != nullptr;
}

extern "C" esp_err_t arctic_nvs_ram_get_stats(const char* label, arctic_nvs_ram_stats_t* out)
{
    if (label == nullptr || out == nullptr) return ESP_ERR_INVALID_ARG;
    nvs::Lock lock;
    Slot* slot = find_slot(label);
    if (slot == nullptr) return ESP_ERR_NVS_NOT_INITIALIZED;
    *out = slot->part.stats;
    return ESP_OK;
}
