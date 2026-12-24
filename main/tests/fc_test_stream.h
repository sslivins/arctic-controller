// Register stream for the fault capture tests, shaped like HP2 during the
// P06 repro (#429, 2026-12-22): six fast registers changing every 2-7 s, four
// slow ones every 20-30 s, a few status words every 2 min, the rest constant.
// Shared by test_fault_capture.cpp and the 3.17.0 compat driver, so images
// written by one decode against the same generator in the other.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <vector>

namespace fcstream {

inline uint32_t mix(uint32_t a, uint32_t b) {
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u + (a << 6) + (a >> 2));
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return h;
}

constexpr uint16_t kRegs = 160;

inline uint16_t reg_value(uint16_t i, uint64_t t_ms) {
    const uint32_t s = (uint32_t)(t_ms / 1000);
    static const uint32_t fast_period[6] = {2, 3, 4, 5, 6, 7};
    if (i < 6) {
        // compressor Hz, DC bus (wide), AC current, suction, discharge, inlet
        const uint32_t h = mix(i, s / fast_period[i]);
        if (i == 1) return (uint16_t)(320 + h % 40);
        return (uint16_t)(20 + h % 80);
    }
    if (i < 10) {
        // EEVs, outdoor coil, IPM: every 20-30 s
        const uint32_t h = mix(i, s / (20 + (i - 6) * 3));
        return (uint16_t)(i < 8 ? 150 + h % 200 : 30 + h % 40);
    }
    if (i < 14) return (uint16_t)(mix(i, s / 120) & 0x0F0F);   // status words
    if (i % 7 == 0) return (uint16_t)(400 + i);                // constant, wide
    return (uint16_t)(i & 0x3F);                               // constant
}

inline void fill_frame(uint64_t t_ms, uint16_t* regs) {
    for (uint16_t i = 0; i < kRegs; ++i) regs[i] = reg_value(i, t_ms);
}

// FNV-1a over a file's downloaded chunk payloads: the same in both binaries.
inline uint64_t digest(uint64_t h, const uint8_t* p, size_t n) {
    if (!h) h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// Image files shared between the binaries: the raw region, then NVS next_id.
inline bool save_image(const char* path, const std::vector<uint8_t>& mem, uint32_t next_id) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(mem.data(), 1, mem.size(), f) == mem.size() && fwrite(&next_id, 4, 1, f) == 1;
    return fclose(f) == 0 && ok;
}

inline bool load_image(const char* path, std::vector<uint8_t>* mem, uint32_t* next_id) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 4) {
        fclose(f);
        return false;
    }
    mem->resize((size_t)n - 4);
    bool ok = fread(mem->data(), 1, mem->size(), f) == mem->size() && fread(next_id, 4, 1, f) == 1;
    fclose(f);
    return ok;
}

}  // namespace fcstream
