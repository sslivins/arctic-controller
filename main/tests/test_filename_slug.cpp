// Native tests for main/filename_slug.h, the settings-backup download name.
// UX #461: "Chalet Été" used to come out as "Chalet-t" because every non-ASCII
// byte was dropped. Accents must fold to ASCII; if nothing usable is left the
// caller falls back to the MAC.

#include "filename_slug.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void expect(const char* in, const char* want, size_t cap = 48)
{
    char out[64];
    const size_t len = filename_slug::make(in, out, cap);
    if (strcmp(out, want) != 0 || len != strlen(want)) {
        printf("FAIL: \"%s\" -> \"%s\" (len %zu), want \"%s\"\n", in, out, len, want);
        ++failures;
    }
}

int main()
{
    expect("Chalet \xC3\x89t\xC3\xA9", "Chalet-Ete");               // Chalet Été
    expect("Ma\xC3\xB1" "ana", "Manana");                            // Mañana
    expect("Gar\xC3\xA7on", "Garcon");                               // Garçon
    expect("Stra\xC3\x9F" "e", "Strasse");                           // Straße
    expect("C\xC5\x93ur", "Coeur");                                  // Cœur
    expect("\xC3\x80 la cave", "A-la-cave");                         // À la cave
    expect("HP 1", "HP-1");
    expect("  lead. ", "lead");
    expect("a  b..c", "a-b-c");
    expect("\xE6\x97\xA5\xE6\x9C\xAC", "");                          // CJK only: nothing left
    expect("x\xC3\x97y", "xy");                                      // × dropped
    expect("\xC3", "");                                              // truncated sequence
    expect("abcdef", "abc", 4);                                      // capacity respected
    expect("", "");
    if (failures == 0) printf("filename_slug: all passed\n");
    return failures == 0 ? 0 : 1;
}
