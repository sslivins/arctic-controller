/*
 * Arctic Heat Pump Controller
 * Read-only parser for a raw NVS partition image (#461). See nvs_raw_scan.h.
 */
#include "nvs_raw_scan.h"

#include "esp_rom_crc.h"

#include <cstring>
#include <new>

namespace nvs_raw {

namespace {

constexpr size_t kHdrSeq = 4;
constexpr size_t kHdrVersion = 8;
constexpr size_t kHdrCrc = 28;

uint32_t rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void wr32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

bool header_valid(const uint8_t* page)
{
    const uint32_t state = rd32(page);
    if (state != kPageActive && state != kPageFull && state != kPageFreeing) return false;
    return rd32(page + kHdrCrc) == page_header_crc(page);
}

uint8_t entry_state(const uint8_t* page, size_t i)
{
    const uint32_t word = rd32(page + kEntryTableOffset + (i / 16) * 4);
    return (uint8_t)((word >> ((i % 16) * 2)) & 0x3);
}

bool name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '.' || c == '-';
}

}  // namespace

bool safe_name(const char* s, size_t max)
{
    if (s == nullptr) return false;
    size_t n = 0;
    while (n < max && s[n] != '\0') {
        if (!name_char(s[n])) return false;
        ++n;
    }
    return n > 0 && n < max;
}

uint32_t page_header_crc(const uint8_t* page)
{
    return esp_rom_crc32_le(0xffffffffu, page + kHdrSeq, (uint32_t)(kHdrCrc - kHdrSeq));
}

uint32_t entry_crc(const uint8_t* e)
{
    uint32_t c = 0xffffffffu;
    c = esp_rom_crc32_le(c, e + 0, 4);    // nsIndex, datatype, span, chunkIndex
    c = esp_rom_crc32_le(c, e + 8, 16);   // key
    c = esp_rom_crc32_le(c, e + 24, 8);   // data
    return c;
}

PageSummary summarize(const uint8_t* img, size_t size)
{
    PageSummary s;
    if (img == nullptr) return s;
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        const uint8_t* page = img + off;
        ++s.pages;
        const uint32_t state = rd32(page);
        if (state == kPageUninitialized) { ++s.uninitialized; continue; }
        if (!header_valid(page)) { ++s.bad_header; continue; }
        if (state == kPageActive) ++s.active;
        else if (state == kPageFull) ++s.full;
        else ++s.freeing;
        if (page[kHdrVersion] < kNvsVersion) ++s.newer_version;
        const uint32_t seq = rd32(page + kHdrSeq);
        if (!s.any_seq || seq > s.max_seq) s.max_seq = seq;
        s.any_seq = true;
    }
    return s;
}

size_t for_each_key(const uint8_t* img, size_t size,
                    bool (*fn)(const KeyEntry& e, void* ctx), void* ctx)
{
    if (img == nullptr || fn == nullptr) return 0;

    // Pass 1: namespace index -> name (entries in namespace 0, type U8).
    // Heap, not stack: 4 KB is too much for the boot task's stack.
    static constexpr size_t kMaxNs = 255;
    struct Names { char n[kMaxNs][16]; };
    Names* names = new (std::nothrow) Names();
    if (names == nullptr) return 0;
    auto& ns_names = names->n;
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        const uint8_t* page = img + off;
        if (!header_valid(page)) continue;
        for (size_t i = 0; i < kEntryCount; ++i) {
            if (entry_state(page, i) != kEntryWritten) continue;
            const uint8_t* e = page + kEntryDataOffset + i * kEntrySize;
            if (rd32(e + 4) != entry_crc(e)) continue;
            if (e[0] != 0 || e[1] != kTypeU8) continue;
            const uint8_t idx = e[24];
            if (idx == 0 || idx >= kMaxNs) continue;
            memcpy(ns_names[idx], e + 8, 15);
            ns_names[idx][15] = '\0';
        }
    }

    // Pass 2: keys.
    size_t reported = 0;
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        const uint8_t* page = img + off;
        if (!header_valid(page)) continue;
        size_t i = 0;
        while (i < kEntryCount) {
            const uint8_t st = entry_state(page, i);
            const uint8_t* e = page + kEntryDataOffset + i * kEntrySize;
            if (st != kEntryWritten || rd32(e + 4) != entry_crc(e)) { ++i; continue; }
            const uint8_t span = e[2];
            const size_t step = (span >= 1 && i + span <= kEntryCount) ? span : 1;
            const uint8_t ns = e[0], type = e[1];
            if (ns != 0 && ns != 0xff && type != kTypeBlobData) {
                KeyEntry k{};
                memcpy(k.ns, ns_names[ns], sizeof(k.ns));
                memcpy(k.key, e + 8, 15);
                k.key[15] = '\0';
                k.type = type;
                k.printable = safe_name(k.ns, sizeof(k.ns)) && safe_name(k.key, sizeof(k.key));
                ++reported;
                if (!fn(k, ctx)) { delete names; return reported; }
            }
            i += step;
        }
    }
    delete names;
    return reported;
}

uint32_t make_no_free_pages(uint8_t* img, size_t size)
{
    if (img == nullptr) return 0;
    PageSummary s = summarize(img, size);
    uint32_t seq = s.any_seq ? s.max_seq + 1 : 0;
    uint32_t converted = 0;
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        uint8_t* page = img + off;
        if (rd32(page) != kPageUninitialized) continue;
        memset(page, 0xff, kPageSize);
        wr32(page, kPageFull);
        wr32(page + kHdrSeq, seq++);
        page[kHdrVersion] = kNvsVersion;
        wr32(page + kHdrCrc, page_header_crc(page));
        ++converted;
    }
    return converted;
}

bool make_newer_version(uint8_t* img, size_t size)
{
    if (img == nullptr) return false;
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        uint8_t* page = img + off;
        if (!header_valid(page)) continue;
        page[kHdrVersion] = (uint8_t)(kNvsVersion - 1);
        wr32(page + kHdrCrc, page_header_crc(page));
        return true;
    }
    return false;
}

}  // namespace nvs_raw
