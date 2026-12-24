#pragma once

// Telemetry sample conversions (#429), host-testable: a 30 s cut to the
// stored record, and a stored record to its /api/heatpump/temperature-history
// JSON object.

#include <stddef.h>

#include "history_storage.h"
#include "telemetry_types.h"

// Fill `out` from `cut`. Values that don't fit their field drop their valid
// bit rather than wrap. The timestamp is the cut's wall time (0 if unsynced).
void telemetry_cut_to_sample(const arctic::TelemetryCut& cut, history_telemetry_sample_t* out);

// Write one sample's JSON object into `line`, preceded by a comma unless
// `first`. Returns the length written (at most cap - 1).
int telemetry_sample_json(const history_telemetry_sample_t& s, bool first, char* line, size_t cap);
