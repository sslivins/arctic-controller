/*
 * Arctic Heat Pump Controller
 * Read-only parser for a raw NVS partition image (#461). See nvs_raw_scan.h.
 */
#include "nvs_raw_scan.h"

#include "esp_rom_crc.h"

#include <algorithm>
#include <cstdio>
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

uint32_t value_crc(const void* data, size_t len)
{
    return esp_rom_crc32_le(0xffffffffu, static_cast<const uint8_t*>(data), (uint32_t)len);
}

namespace {

constexpr size_t kMaxNs = 255;
constexpr uint8_t kChunkAny = 0xff;

struct Names { char n[kMaxNs][16]; };

// One written entry of a key (namespace entries excluded).
struct Raw {
    uint32_t seq;
    uint16_t idx;        // entry index within the page
    uint8_t ns;
    uint8_t type;
    uint8_t chunk;       // chunkIndex (blob data), kChunkAny otherwise
    bool intact;
    char key[16];
    uint32_t data_off;   // image offset of the value bytes
    uint32_t size;       // value bytes (blob index: total blob size)
    uint32_t crc;        // value CRC (primitives computed, variable-length from the entry)
    uint8_t chunk_count; // blob index only
    uint8_t chunk_start; // blob index only
};

bool newer(const Raw& a, const Raw& b)
{
    return a.seq != b.seq ? a.seq > b.seq : a.idx > b.idx;
}

bool variable_length(uint8_t type)
{
    return type == kTypeStr || type == kTypeBlob || type == kTypeBlobData;
}

bool primitive(uint8_t type)
{
    switch (type) {
        case 0x01: case 0x11: case 0x02: case 0x12:
        case 0x04: case 0x14: case 0x08: case 0x18: return true;
    }
    return false;
}

// Namespace index -> name, from intact namespace entries (namespace 0, U8).
template <typename S>
void load_names(const uint8_t* img, size_t size, Names* names, S step)
{
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        step();
        const uint8_t* page = img + off;
        if (!header_valid(page)) continue;
        for (size_t i = 0; i < kEntryCount; ++i) {
            if (entry_state(page, i) != kEntryWritten) continue;
            const uint8_t* e = page + kEntryDataOffset + i * kEntrySize;
            if (rd32(e + 4) != entry_crc(e)) continue;
            if (e[0] != 0 || e[1] != kTypeU8) continue;
            const uint8_t idx = e[24];
            if (idx == 0 || idx >= kMaxNs) continue;
            memcpy(names->n[idx], e + 8, 15);
            names->n[idx][15] = '\0';
        }
    }
}

// Walks every written entry of every valid page. For each one that belongs to
// a key, fills a Raw and calls add(raw). Unidentifiable damage is counted.
template <typename F, typename S>
void walk(const uint8_t* img, size_t size, const Names& names, ScanStats* st, F add, S step)
{
    for (size_t off = 0; off + kPageSize <= size; off += kPageSize) {
        step();
        const uint8_t* page = img + off;
        if (!header_valid(page)) continue;
        const uint32_t seq = rd32(page + kHdrSeq);
        size_t i = 0;
        bool in_bad_run = false;  // consecutive entries with a bad header CRC
        while (i < kEntryCount) {
            if (entry_state(page, i) != kEntryWritten) { ++i; in_bad_run = false; continue; }
            const uint8_t* e = page + kEntryDataOffset + i * kEntrySize;
            // The header CRC covers namespace, type, span, chunk and key. If it
            // fails none of them can be trusted, so the entry is never named
            // (IDF erases it too). A run of such entries (a damaged header
            // followed by its data entries, which IDF then sees as damaged
            // headers) counts once.
            if (rd32(e + 4) != entry_crc(e)) {
                if (!in_bad_run) ++st->unidentified;
                in_bad_run = true;
                ++i;
                continue;
            }
            in_bad_run = false;
            Raw r{};
            r.seq = seq;
            r.idx = (uint16_t)i;
            r.ns = e[0];
            r.type = e[1];
            r.chunk = kChunkAny;
            memcpy(r.key, e + 8, 16);
            size_t step = 1;
            bool ok = true;  // header intact; the payload checks follow
            const uint8_t span = e[2];
            if (variable_length(r.type)) {
                const uint16_t dsize = (uint16_t)(e[24] | (e[25] << 8));
                ok = span >= 1 && i + span <= kEntryCount && dsize <= (span - 1) * kEntrySize;
                if (ok) {
                    step = span;
                    r.data_off = (uint32_t)(off + kEntryDataOffset + (i + 1) * kEntrySize);
                    r.size = dsize;
                    r.crc = rd32(e + 28);
                    ok = value_crc(img + r.data_off, dsize) == r.crc;
                    if (r.type == kTypeBlobData) r.chunk = e[3];
                }
            } else if (ok && r.type == kTypeBlobIdx) {
                ok = span == 1;
                r.size = rd32(e + 24);
                r.chunk_count = e[28];
                r.chunk_start = e[29];
            } else if (ok && primitive(r.type)) {
                ok = span == 1;
                r.data_off = (uint32_t)((e + 24) - img);
                r.size = r.type & 0x0f;
                r.crc = value_crc(e + 24, r.size);
            } else if (ok) {
                ok = false;  // unknown type: IDF drops it
            }
            r.intact = ok;
            i += step;

            if (r.ns == 0 || r.ns == 0xff) continue;  // namespace entries and the 0xff marker
            const bool named = names.n[r.ns][0] != '\0' && memchr(r.key, '\0', 16) != nullptr &&
                               r.key[0] != '\0';
            // Header intact, payload damaged: the name is trustworthy, but only
            // plain names are passed on.
            if (!ok && (!named || !safe_name(r.key, sizeof(r.key)))) {
                ++st->unidentified;
                continue;
            }
            if (!named) continue;  // intact but its namespace is gone: IDF can't reach it either
            if (!ok) ++st->damaged_entries;
            add(r);
        }
    }
}

bool same_key(const Raw& a, const Raw& b)
{
    return a.ns == b.ns && strncmp(a.key, b.key, 16) == 0;
}

// Sort key: (ns, key) then newest first.
bool order(const Raw& a, const Raw& b)
{
    if (a.ns != b.ns) return a.ns < b.ns;
    const int c = strncmp(a.key, b.key, 16);
    if (c != 0) return c < 0;
    return newer(a, b);
}

// Blob-index copies of one key tried as the served version. Each try looks up
// every chunk among the key's copies, so this bounds the work per key. A key
// with more copies than this is reported as "no intact copy" (possibly
// replaced), never as intact.
constexpr int kMaxBlobCandidates = 8;

// Fills k from the copies [first, last) of one key, sorted newest first.
template <typename S>
void resolve(const uint8_t* img, const Raw* first, const Raw* last, KeyReport* k, S step)
{
    const Raw* best = nullptr;  // newest intact complete copy (scalar, string, or blob index)
    const bool is_blob = [&] {
        for (const Raw* r = first; r != last; ++r) {
            if (r->type == kTypeBlobIdx || r->type == kTypeBlobData) return true;
        }
        return false;
    }();
    uint32_t blob_crc = 0;
    if (!is_blob) {
        for (const Raw* r = first; r != last && best == nullptr; ++r) {
            if (r->intact) best = r;
        }
    } else {
        int tried = 0;
        for (const Raw* r = first; r != last && best == nullptr; ++r) {
            if (!r->intact || r->type != kTypeBlobIdx) continue;
            if (tried++ == kMaxBlobCandidates) break;
            step();
            // Every chunk start..start+count-1: the newest intact copy of each.
            uint32_t total = 0;
            uint32_t crc = 0xffffffffu;
            bool complete = true;
            for (uint32_t c = 0; c < r->chunk_count && complete; ++c) {
                const uint8_t want = (uint8_t)(r->chunk_start + c);
                const Raw* chunk = nullptr;
                for (const Raw* d = first; d != last; ++d) {
                    if (d->type == kTypeBlobData && d->intact && d->chunk == want) { chunk = d; break; }
                }
                if (chunk == nullptr) { complete = false; break; }
                total += chunk->size;
                crc = esp_rom_crc32_le(crc, img + chunk->data_off, chunk->size);
            }
            if (complete && total == r->size) {
                best = r;
                blob_crc = crc;
            }
        }
    }

    memset(k, 0, sizeof(*k));
    memcpy(k->key, first->key, 15);
    k->type = is_blob ? kTypeBlobIdx : (best ? best->type : first->type);
    k->has_intact = best != nullptr;
    if (best) {
        k->value_size = best->size;
        k->value_crc = is_blob ? blob_crc : best->crc;
    }
    // Anything newer than the chosen copy that isn't part of it means an
    // update the image doesn't fully hold: the intact copy may be the old value.
    for (const Raw* r = first; r != last; ++r) {
        if (best != nullptr && !newer(*r, *best)) continue;
        if (best != nullptr && is_blob && r->type == kTypeBlobData && r->intact &&
            (uint8_t)(r->chunk - best->chunk_start) < best->chunk_count) {
            continue;  // a chunk of the chosen blob (GC can move chunks after their index)
        }
        k->newer_damaged = true;
        break;
    }
}

}  // namespace

size_t scan_keys(const uint8_t* img, size_t size,
                 bool (*fn)(const KeyReport& k, void* ctx), void* ctx, ScanStats* stats,
                 void (*step_fn)(void* ctx))
{
    auto step = [&] { if (step_fn) step_fn(ctx); };
    ScanStats local;
    ScanStats* st = stats ? stats : &local;
    *st = ScanStats{};
    if (img == nullptr || fn == nullptr) return 0;

    // Heap, not stack: 4 KB of names is too much for the boot task's stack.
    Names* names = new (std::nothrow) Names();
    if (names == nullptr) return 0;
    load_names(img, size, names, step);

    size_t n = 0;
    ScanStats count_pass;
    walk(img, size, *names, &count_pass, [&](const Raw&) { ++n; }, step);
    Raw* raws = n ? new (std::nothrow) Raw[n] : nullptr;
    if (n && raws == nullptr) { delete names; return 0; }
    size_t filled = 0;
    walk(img, size, *names, st, [&](const Raw& r) { if (filled < n) raws[filled++] = r; }, step);
    // One sort of at most 126 entries per page (8064 for the 256 KiB
    // partition): a few ms, measured as one step.
    step();
    std::sort(raws, raws + filled, order);
    step();

    size_t reported = 0;
    for (size_t i = 0; i < filled;) {
        size_t j = i + 1;
        while (j < filled && same_key(raws[i], raws[j])) ++j;
        if (reported % 32 == 0) step();
        KeyReport k;
        resolve(img, raws + i, raws + j, &k, step);
        memcpy(k.ns, names->n[raws[i].ns], sizeof(k.ns));
        k.printable = safe_name(k.ns, sizeof(k.ns)) && safe_name(k.key, sizeof(k.key));
        ++reported;
        ++st->keys;
        if (!fn(k, ctx)) break;
        i = j;
    }
    st->complete = true;
    delete[] raws;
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

bool corrupt_one_string(uint8_t* img, size_t size, const char* const* keep, size_t n,
                        char* name, size_t n_name)
{
    if (img == nullptr) return false;
    Names* names = new (std::nothrow) Names();
    if (names == nullptr) return false;
    load_names(img, size, names, [] {});
    bool done = false;
    for (size_t off = 0; !done && off + kPageSize <= size; off += kPageSize) {
        uint8_t* page = img + off;
        if (!header_valid(page)) continue;
        for (size_t i = 0; !done && i + 1 < kEntryCount; ++i) {
            if (entry_state(page, i) != kEntryWritten) continue;
            const uint8_t* e = page + kEntryDataOffset + i * kEntrySize;
            if (rd32(e + 4) != entry_crc(e) || e[0] == 0 || e[1] != kTypeStr) continue;
            const char* ns = names->n[e[0]];
            const uint32_t len = static_cast<uint32_t>(e[24]) | (static_cast<uint32_t>(e[25]) << 8);
            if (ns[0] == '\0' || e[2] < 2 || len < 2) continue;
            bool kept = false;
            for (size_t k = 0; k < n; ++k) kept = kept || strcmp(ns, keep[k]) == 0;
            if (kept) continue;
            page[kEntryDataOffset + (i + 1) * kEntrySize] ^= 0x01;
            char key[16];
            memcpy(key, e + 8, 15);
            key[15] = '\0';
            if (name && n_name) snprintf(name, n_name, "%s/%s", ns, key);
            done = true;
        }
    }
    delete names;
    return done;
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
