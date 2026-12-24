#pragma once

// Per-field freshness and the 30 s averages behind telemetry format 3 (#429).
//
// The unit's two read windows are polled independently, so a window can keep
// answering while the other one fails. Each reading therefore ages on the
// window that really carried it: the arctic-macon library reports, per
// MaconField, whether an ingest covered it (MaconCoverage::covers), and this
// class keeps the time each field last arrived. No register knowledge here.
//
// Pure logic, no RTOS: the controller holds it under its state mutex, and the
// host tests drive it from a real MaconImage through to the API JSON.

#include <stdint.h>

#include "energy_ledger.h"   // energy::PowerAverager, energy::PerfAverager
#include "macon_image.h"     // MaconCoverage, MaconField
#include "macon_state.h"
#include "telemetry_types.h"

namespace arctic {

class TelemetryFeed {
public:
    // A reading is current until this long after the window that carried it.
    static constexpr uint32_t kFreshnessMs = 90000;

    // The instantaneous format-3 readings, as decoded now. `fresh()` decides
    // whether each may be reported.
    struct Readings {
        int16_t suction_c = 0;     bool suction_valid = false;
        int16_t discharge_c = 0;   bool discharge_valid = false;
        int16_t ipm_c = 0;         bool ipm_valid = false;
        uint16_t fan_rpm = 0;
        uint16_t eev_steps = 0;    bool eev_valid = false;
        uint16_t eev_aux_steps = 0; bool eev_aux_valid = false;
        uint16_t dc_bus_v = 0;     bool dc_bus_valid = false;
    };

    static Readings readings_from(const MaconState& ms);

    // One decode of the image. `cov` is what the bus just delivered; null
    // means no bus data (a demo tick when `demo`, otherwise a local write echo
    // that brings no new reading). `perf_valid`/`heat_w` are the performance
    // estimate for this decode.
    void ingest(const MaconCoverage* cov, bool demo, const MaconState& ms,
                bool perf_valid, uint32_t heat_w, uint32_t now_ms);

    // The time an ingest stamped `now_ms` is accepted at. The controller takes
    // its timestamp before decoding and before the state lock, so a cut at
    // deadline B can land while a mapping stamped just before B is in flight.
    // Such a late reading is accepted at B: integration never moves behind the
    // last emitted cut (no overlap is counted twice), and the closed sample
    // keeps what it had (#429 review, item 8).
    uint32_t accepted_ms(uint32_t now_ms) const;

    // True while the last window that carried `f` is younger than
    // kFreshnessMs.
    bool fresh(MaconField f, uint32_t now_ms) const;

    // Fill the format-3 instantaneous fields of `snap` (live bus).
    void fill_snapshot(const Readings& r, uint32_t now_ms, TelemetrySnapshot* snap) const;

    // Take the averages for the interval ending at `deadline_ms` into `cut`.
    // `cut->snap` must already hold the snapshot as of the deadline.
    // Power, heat and COP keep their pre-v3 contract (valid only while the
    // unit is connected at the deadline). Compressor Hz and AC current are
    // valid if any part of the interval was: they average the valid time only.
    void take(uint32_t deadline_ms, TelemetryCut* cut);

private:
    uint32_t field_ms_[MACON_FIELD_COUNT] = {};
    uint32_t last_cut_ms_ = 0;   // deadline of the last take(); 0 = none yet
    energy::PowerAverager power_{kFreshnessMs};
    energy::PerfAverager perf_{kFreshnessMs};
    energy::PowerAverager hz_{kFreshnessMs};    // compressor Hz x10
    energy::PowerAverager amps_{kFreshnessMs};  // AC current x10
};

}  // namespace arctic
