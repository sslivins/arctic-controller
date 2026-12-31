/*
 * Arctic Heat Pump Controller
 * Read-only parser for a raw NVS partition image (#461).
 *
 * Diagnostics and test fixtures only. It never decides what the firmware
 * loads: IDF's own NVS code mounts the RAM copy, and this parser just
 * reports what the image held, so the rescue can say which settings did not
 * survive. Layout follows IDF v6.1 components/nvs_flash (nvs_constants.h,
 * nvs_page.hpp, nvs_types.hpp).
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace nvs_raw {

constexpr size_t kPageSize = 4096;
constexpr size_t kEntrySize = 32;
constexpr size_t kEntryCount = 126;
constexpr size_t kEntryTableOffset = 32;
constexpr size_t kEntryDataOffset = 64;
constexpr uint8_t kNvsVersion = 0xfe;

constexpr uint32_t kPageUninitialized = 0xffffffffu;
constexpr uint32_t kPageActive = 0xfffffffeu;
constexpr uint32_t kPageFull = 0xfffffffcu;
constexpr uint32_t kPageFreeing = 0xfffffff8u;

constexpr uint8_t kEntryEmpty = 0x3;
constexpr uint8_t kEntryWritten = 0x2;
constexpr uint8_t kEntryErased = 0x0;

constexpr uint8_t kTypeU8 = 0x01;
constexpr uint8_t kTypeStr = 0x21;
constexpr uint8_t kTypeBlob = 0x41;      // legacy single-chunk blob
constexpr uint8_t kTypeBlobData = 0x42;
constexpr uint8_t kTypeBlobIdx = 0x48;

struct PageSummary {
    uint32_t pages = 0;
    uint32_t uninitialized = 0;  // header all 0xFF (may still hold stray bytes)
    uint32_t active = 0;
    uint32_t full = 0;
    uint32_t freeing = 0;
    uint32_t bad_header = 0;     // header CRC mismatch or unknown state
    uint32_t newer_version = 0;  // version byte below kNvsVersion (a newer format)
    uint32_t max_seq = 0;
    bool any_seq = false;
};

/** One CRC-valid, written key entry (not namespace or blob-data entries). */
struct KeyEntry {
    char ns[16];    // namespace name, "" if its index has no valid entry
    char key[16];   // NUL-terminated, at most 15 chars
    uint8_t type;
    bool printable;  // ns and key are both [A-Za-z0-9_.-], so safe to show
};

uint32_t page_header_crc(const uint8_t* page);
uint32_t entry_crc(const uint8_t* entry);

PageSummary summarize(const uint8_t* img, size_t size);

/**
 * Calls fn for each CRC-valid written key entry. Duplicates (an older copy of
 * a key) are reported as often as they appear. Returns the number reported.
 * fn may return false to stop early.
 */
size_t for_each_key(const uint8_t* img, size_t size,
                    bool (*fn)(const KeyEntry& e, void* ctx), void* ctx);

/**
 * Test fixture: turns every uninitialised (free) page into an empty FULL page
 * with a fresh sequence number and a valid header, so IDF's mount finds no
 * free page (ESP_ERR_NVS_NO_FREE_PAGES), as after a GC whose erase was torn.
 * The stored keys are untouched. Returns the pages converted (0 = no change).
 */
uint32_t make_no_free_pages(uint8_t* img, size_t size);

/**
 * Test fixture: marks the first page with a valid header as written by a
 * newer NVS format (version 0xfd), header CRC recomputed, so IDF's mount
 * returns ESP_ERR_NVS_NEW_VERSION_FOUND. Returns false if no page qualified.
 */
bool make_newer_version(uint8_t* img, size_t size);

/** True if `s` (NUL-terminated within `max`) is 1..max-1 chars of [A-Za-z0-9_.-]. */
bool safe_name(const char* s, size_t max);

}  // namespace nvs_raw
