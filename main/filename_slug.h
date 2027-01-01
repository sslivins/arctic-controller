/*
 * Arctic Heat Pump Controller
 * ASCII file-name slug for download names (e.g. the settings backup).
 *
 * Header-only so native tests can cover it. Folds Latin-1 accents to ASCII
 * (é->e, ñ->n, ç->c, ß->ss, œ->oe) rather than dropping them: a French
 * "Chalet Été" becomes "Chalet-Ete", not "Chalet-t".
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace filename_slug {

// ASCII for U+00C0..U+00FF (UTF-8 lead byte 0xC3, second byte 0x80..0xBF).
// "" means no letter (×, ÷).
inline const char* fold_latin1(uint8_t cont)
{
    static const char* const kTable[64] = {
        "A", "A", "A", "A", "A", "A", "AE", "C",   // C0-C7
        "E", "E", "E", "E", "I", "I", "I", "I",    // C8-CF
        "D", "N", "O", "O", "O", "O", "O", "",     // D0-D7 (D7 = ×)
        "O", "U", "U", "U", "U", "Y", "TH", "ss",  // D8-DF
        "a", "a", "a", "a", "a", "a", "ae", "c",   // E0-E7
        "e", "e", "e", "e", "i", "i", "i", "i",    // E8-EF
        "d", "n", "o", "o", "o", "o", "o", "",     // F0-F7 (F7 = ÷)
        "o", "u", "u", "u", "u", "y", "th", "y",   // F8-FF
    };
    return kTable[cont & 0x3F];
}

/**
 * Write a slug of `in` (UTF-8) into `out` (capacity `n`, n >= 1): ASCII
 * letters, digits, '-' and '_' are kept, accents folded, spaces and dots
 * become a single '-', anything else is dropped. No leading or trailing '-'.
 * Returns the length written (0 if nothing usable was left).
 */
inline size_t make(const char* in, char* out, size_t n)
{
    size_t w = 0;
    auto put = [&](char c) {
        if (w + 1 < n) out[w++] = c;
    };
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(in); p && *p; ++p) {
        const unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_') {
            put(static_cast<char>(c));
        } else if (c == ' ' || c == '.') {
            if (w > 0 && out[w - 1] != '-') put('-');
        } else if (c == 0xC3 && (p[1] & 0xC0) == 0x80) {
            for (const char* f = fold_latin1(p[1]); *f; ++f) put(*f);
            ++p;
        } else if (c == 0xC5 && (p[1] == 0x92 || p[1] == 0x93)) {  // Œ œ
            put(p[1] == 0x92 ? 'O' : 'o');
            put(p[1] == 0x92 ? 'E' : 'e');
            ++p;
        }
        // Any other byte (other scripts, symbols, stray continuation) is dropped.
    }
    while (w > 0 && out[w - 1] == '-') --w;
    if (n > 0) out[w] = '\0';
    return w;
}

}  // namespace filename_slug
