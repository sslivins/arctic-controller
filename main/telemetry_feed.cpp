#include "telemetry_feed.h"

namespace arctic {

namespace {

bool elapsed_within(uint32_t now, uint32_t then, uint32_t limit) {
    return then != 0 && (uint32_t)(now - then) <= limit;
}

// Plausible range for refrigerant-side temperatures (suction, discharge, IPM).
bool refrigerant_temp_ok(int16_t c) { return c >= -60 && c <= 200; }

}  // namespace

TelemetryFeed::Readings TelemetryFeed::readings_from(const MaconState& ms) {
    Readings r;
    r.suction_c = ms.suction_c;           r.suction_valid = ms.suction_valid;
    r.discharge_c = ms.discharge_c;       r.discharge_valid = ms.discharge_valid;
    r.ipm_c = ms.ipm_c;                   r.ipm_valid = ms.ipm_valid;
    r.fan_rpm = ms.fan_level;
    r.eev_steps = ms.primary_eev;         r.eev_valid = ms.primary_eev_valid;
    r.eev_aux_steps = ms.aux_eev;         r.eev_aux_valid = ms.aux_eev_valid;
    r.dc_bus_v = ms.dc_voltage;           r.dc_bus_valid = ms.dc_voltage_valid;
    return r;
}

void TelemetryFeed::ingest(const MaconCoverage* cov, bool demo, const MaconState& ms,
                           bool perf_valid, uint32_t heat_w, uint32_t now) {
    now = accepted_ms(now);
    if (cov != nullptr) {
        for (uint8_t i = 0; i < MACON_FIELD_COUNT; ++i) {
            if (cov->covers(static_cast<MaconField>(i))) field_ms_[i] = now ? now : 1;
        }
    }
    // A reading is new only if this decode's data carried its field.
    auto arrived = [&](MaconField f) { return cov == nullptr ? demo : cov->covers(f); };
    if (arrived(MaconField::RealtimePower)) {
        power_.add(now, ms.realtime_power_valid, ms.realtime_power_w);
        perf_.add(now, perf_valid && ms.realtime_power_valid, heat_w, ms.realtime_power_w);
    }
    if (arrived(MaconField::CompressorFreq)) {
        hz_.add(now, ms.compressor_freq_valid, (uint32_t)ms.compressor_freq * 10u);
    }
    if (arrived(MaconField::AcCurrent)) {
        amps_.add(now, ms.ac_current_valid, (uint32_t)ms.ac_current * 10u);
    }
}

uint32_t TelemetryFeed::accepted_ms(uint32_t now) const {
    if (last_cut_ms_ != 0 && (int32_t)(now - last_cut_ms_) < 0) return last_cut_ms_;
    return now;
}

bool TelemetryFeed::fresh(MaconField f, uint32_t now) const {
    return elapsed_within(now, field_ms_[static_cast<uint8_t>(f)], kFreshnessMs);
}

void TelemetryFeed::fill_snapshot(const Readings& r, uint32_t now, TelemetrySnapshot* s) const {
    s->suction_valid = fresh(MaconField::SuctionTemp, now) && r.suction_valid &&
                       refrigerant_temp_ok(r.suction_c);
    s->suction_c = r.suction_c;
    s->discharge_valid = fresh(MaconField::DischargeTemp, now) && r.discharge_valid &&
                         refrigerant_temp_ok(r.discharge_c);
    s->discharge_c = r.discharge_c;
    s->ipm_valid = fresh(MaconField::IpmTemp, now) && r.ipm_valid && refrigerant_temp_ok(r.ipm_c);
    s->ipm_c = r.ipm_c;
    s->fan_valid = fresh(MaconField::FanLevel, now);
    s->fan_rpm = r.fan_rpm;
    s->eev_valid = fresh(MaconField::PrimaryEev, now) && r.eev_valid;
    s->eev_steps = r.eev_steps;
    s->eev_aux_valid = fresh(MaconField::AuxEev, now) && r.eev_aux_valid;
    s->eev_aux_steps = r.eev_aux_steps;
    s->dc_bus_valid = fresh(MaconField::DcVoltage, now) && r.dc_bus_valid;
    s->dc_bus_v = r.dc_bus_v;
}

void TelemetryFeed::take(uint32_t b, TelemetryCut* c) {
    // Deadlines only move forward; a late take() never rewinds.
    if (last_cut_ms_ == 0 || (int32_t)(b - last_cut_ms_) > 0) last_cut_ms_ = b;
    c->power_valid = power_.take(b, &c->power_w) && c->snap.connected;
    c->perf_valid = perf_.take(b, &c->heat_w, &c->cop_x100) && c->snap.connected;
    c->hz_valid = hz_.take(b, &c->compressor_deci_hz);
    c->amps_valid = amps_.take(b, &c->ac_deci_a);
}

}  // namespace arctic
