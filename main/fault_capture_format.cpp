#include "fault_capture_format.h"

#include "esp_rom_crc.h"

#include <string.h>

namespace fc {

static_assert(offsetof(Descriptor, trip_mono_ms) % 8 == 0, "descriptor u64 alignment");
static_assert(offsetof(Descriptor, desc_crc) == kHeadDescSize - 4, "desc_crc last");
static_assert(offsetof(CommitRecord, commit_crc) == kHeadCommitSize - 4, "commit_crc last");
static_assert(offsetof(TripRecord, crc16) == 14, "trip crc position");
static_assert(offsetof(SectorHeader, tomb) == kTombOff, "tomb position");
static_assert(offsetof(SectorHeader, hdr_crc) == 20, "hdr_crc position");

uint32_t crc32(const void* data, size_t len, uint32_t seed) {
    return esp_rom_crc32_le(seed, static_cast<const uint8_t*>(data), (uint32_t)len);
}

const char* close_reason_name(uint16_t r) {
    switch (r) {
        case kClosePostDone: return "post_done";
        case kCloseTripRecordsFull: return "trip_records_full";
        case kCloseNoSpace: return "no_space";
        case kCloseSectorCap: return "sector_cap";
        case kCloseReboot: return "reboot";
        case kCloseError: return "error";
        case kCloseTruncatedNoSpace: return "truncated_no_space";
        default: return "none";
    }
}

const char* trip_kind_name(uint8_t k) {
    switch (k) {
        case kTripTrigger: return "trigger";
        case kTripExtend: return "extend";
        case kTripMarker: return "marker";
        case kTripSuppressed: return "suppressed";
        case kSlotTag: return "episode_tag";
        case kSlotLedger: return "ledger";
        default: return "unknown";
    }
}

const char* gap_reason_name(uint8_t r) {
    switch (r) {
        case kGapRingOverrun: return "ring_overrun";
        case kGapProducerDrop: return "producer_drop";
        case kGapNoFrames: return "no_frames";
        default: return "unknown";
    }
}

void seal_sector_header(SectorHeader* h) {
    h->magic = kMagicSector;
    h->version = kVersion;
    h->reserved = 0xFFFFFFFFu;
    h->hdr_crc = crc32(h, 20);
    h->tomb = kErasedWord;
    h->pad = 0xFFFFFFFFu;
}

bool sector_header_valid(const SectorHeader& h) {
    return h.magic == kMagicSector && h.version == kVersion &&
           (h.kind == kKindHead || h.kind == kKindData) && h.hdr_crc == crc32(&h, 20) &&
           (h.kind == kKindHead) == (h.index == 0) && h.index < kMaxFileSectors;
}

bool sector_header_live(const SectorHeader& h) {
    return sector_header_valid(h) && h.tomb == kErasedWord;
}

void seal_descriptor(Descriptor* d) {
    d->magic = kMagicDesc;
    memset(d->reserved, 0xFF, sizeof(d->reserved));   // fmt is the caller's
    d->desc_crc = crc32(d, offsetof(Descriptor, desc_crc));
}

bool descriptor_valid(const Descriptor& d) {
    return d.magic == kMagicDesc && d.desc_crc == crc32(&d, offsetof(Descriptor, desc_crc)) &&
           (d.kind == kFileFull || d.kind == kFileSummary);
}

void seal_prew(PrewRecord* p) {
    p->magic = kMagicPrew;
    p->crc = crc32(p, 12);
}

bool prew_valid(const PrewRecord& p) {
    return p.magic == kMagicPrew && p.crc == crc32(&p, 12);
}

void seal_sync(SyncRecord* s) {
    s->magic = kMagicSync;
    s->crc = crc32(s, 12);
}

bool sync_valid(const SyncRecord& s) {
    return s.magic == kMagicSync && s.crc == crc32(&s, 12) && s.unix_s != 0;
}

void seal_commit(CommitRecord* c) {
    c->pad0 = 0;
    c->pad1 = 0;
    c->reserved = 0xFFFFFFFFu;
    for (uint32_t i = c->sector_count; i < kMaxFileSectors; ++i) c->sectors[i] = 0xFFFF;
    c->commit_crc = crc32(c, offsetof(CommitRecord, commit_crc));
}

bool commit_valid(const CommitRecord& c) {
    return c.sector_count >= 1 && c.sector_count <= kMaxFileSectors &&
           c.commit_crc == crc32(&c, offsetof(CommitRecord, commit_crc));
}

void seal_trip(TripRecord* t) {
    t->crc16 = (uint16_t)(crc32(t, 14) & 0xFFFF);
}

bool trip_valid(const TripRecord& t) {
    return t.kind >= kTripTrigger && t.kind <= kTripSuppressed &&
           t.crc16 == (uint16_t)(crc32(&t, 14) & 0xFFFF);
}

bool slot_valid(const TripRecord& t) {
    const bool kind_ok = (t.kind >= kTripTrigger && t.kind <= kTripSuppressed) || t.kind == kSlotTag ||
                         t.kind == kSlotLedger;
    return kind_ok && t.crc16 == (uint16_t)(crc32(&t, 14) & 0xFFFF);
}

void seal_slot(TripRecord* t) { t->crc16 = (uint16_t)(crc32(t, 14) & 0xFFFF); }

bool record_erased(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        if (b[i] != 0xFF) return false;
    }
    return true;
}

uint32_t chunk_crc(const ChunkHeader& h, const uint8_t* data) {
    const uint32_t c = crc32(&h, 4);
    return crc32(data, h.len, c);
}

// ---------------------------------------------------------------------------
// Varints
// ---------------------------------------------------------------------------
size_t varint_put(uint8_t* out, uint32_t v) {
    size_t n = 0;
    do {
        uint8_t b = v & 0x7F;
        v >>= 7;
        if (v) b |= 0x80;
        out[n++] = b;
    } while (v);
    return n;
}

size_t varint_get(const uint8_t* in, size_t avail, uint32_t* v) {
    uint32_t r = 0;
    for (size_t i = 0; i < 5 && i < avail; ++i) {
        const uint8_t b = in[i];
        if (i == 4 && (b & 0xF0)) return 0;   // > 32 bits
        r |= (uint32_t)(b & 0x7F) << (7 * i);
        if (!(b & 0x80)) {
            *v = r;
            return i + 1;
        }
    }
    return 0;
}

static size_t varint_len(uint32_t v) {
    size_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------
void Encoder::reset(uint64_t base_mono_ms, uint32_t keyframe_ms) {
    clock_ms_ = base_mono_ms;
    last_key_ms_ = base_mono_ms;
    keyframe_ms_ = keyframe_ms ? keyframe_ms : 60000;
    have_prev_ = false;
    force_key_ = false;
    base_ = 0;
    count_ = 0;
}

uint32_t Encoder::take_dt(uint64_t t_ms) {
    uint64_t dt = t_ms > clock_ms_ ? (t_ms - clock_ms_ + 5) / 10 : 0;
    if (dt > 0x0FFFFFFF) dt = 0x0FFFFFFF;
    clock_ms_ += dt * 10;
    return (uint32_t)dt;
}

static size_t put_value(uint8_t* out, uint16_t v, bool wide) {
    out[0] = (uint8_t)(v & 0xFF);
    if (!wide) return 1;
    out[1] = (uint8_t)(v >> 8);
    return 2;
}

size_t Encoder::encode_regs(const RegFrame& f, uint8_t* out) {
    const uint16_t count = f.count > kMaxRegs ? kMaxRegs : f.count;
    const bool key = !have_prev_ || force_key_ || f.base != base_ || count != count_ ||
                     f.t_ms >= last_key_ms_ + keyframe_ms_;
    uint8_t flags = (uint8_t)((f.mask & 0x3) << 3) | (f.connected ? kTagConnected : 0);

    size_t n_changed = 0;
    bool wide_changed = false;
    size_t sparse_size = 0;
    if (!key) {
        int prev_idx = -1;
        for (uint16_t i = 0; i < count; ++i) {
            if (f.regs[i] != prev_[i]) {
                ++n_changed;
                if (f.regs[i] > 0xFF) wide_changed = true;
                sparse_size += varint_len((uint32_t)(i - prev_idx - 1));
                prev_idx = i;
            }
        }
    }
    bool wide_all = false;
    for (uint16_t i = 0; i < count; ++i) {
        if (f.regs[i] > 0xFF) {
            wide_all = true;
            break;
        }
    }
    const size_t w = wide_changed ? 2 : 1;
    const size_t key_size = varint_len(f.base) + varint_len(count) + count * (wide_all ? 2 : 1);
    sparse_size += varint_len((uint32_t)n_changed) + n_changed * w;
    const size_t bitmap_size = (count + 7u) / 8u + n_changed * w;

    uint8_t kind = kFrameKey;
    if (!key) {
        if (sparse_size <= bitmap_size && sparse_size < key_size) kind = kFrameSparse;
        else if (bitmap_size < key_size) kind = kFrameBitmap;
    }

    size_t n = 0;
    const bool wide = kind == kFrameKey ? wide_all : wide_changed;
    out[n++] = kind | flags | (wide ? kTagWide : 0);
    n += varint_put(out + n, take_dt(f.t_ms));
    if (kind == kFrameKey) {
        n += varint_put(out + n, f.base);
        n += varint_put(out + n, count);
        for (uint16_t i = 0; i < count; ++i) n += put_value(out + n, f.regs[i], wide);
        last_key_ms_ = f.t_ms;
        force_key_ = false;
    } else if (kind == kFrameSparse) {
        n += varint_put(out + n, (uint32_t)n_changed);
        int prev_idx = -1;
        for (uint16_t i = 0; i < count; ++i) {
            if (f.regs[i] != prev_[i]) {
                n += varint_put(out + n, (uint32_t)(i - prev_idx - 1));
                n += put_value(out + n, f.regs[i], wide);
                prev_idx = i;
            }
        }
    } else {
        const size_t bm = (count + 7u) / 8u;
        memset(out + n, 0, bm);
        for (uint16_t i = 0; i < count; ++i) {
            if (f.regs[i] != prev_[i]) out[n + i / 8] |= (uint8_t)(1u << (i % 8));
        }
        n += bm;
        for (uint16_t i = 0; i < count; ++i) {
            if (f.regs[i] != prev_[i]) n += put_value(out + n, f.regs[i], wide);
        }
    }
    memcpy(prev_, f.regs, count * sizeof(uint16_t));
    base_ = f.base;
    count_ = count;
    have_prev_ = true;
    return n;
}

size_t Encoder::encode_gap(uint64_t t_ms, uint32_t span_ms, uint8_t reason, uint8_t* out) {
    size_t n = 0;
    out[n++] = kFrameGap;
    n += varint_put(out + n, take_dt(t_ms));
    n += varint_put(out + n, span_ms / 10);
    out[n++] = reason;
    return n;
}

size_t Encoder::encode_trip(uint64_t t_ms, uint8_t kind, uint16_t site, uint8_t* out) {
    size_t n = 0;
    out[n++] = kFrameTrip;
    n += varint_put(out + n, take_dt(t_ms));
    out[n++] = kind;
    out[n++] = (uint8_t)(site & 0xFF);
    out[n++] = (uint8_t)(site >> 8);
    return n;
}

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------
void Decoder::reset(uint64_t base_mono_ms) {
    clock_ms_ = base_mono_ms;
    have_key_ = false;
    base_ = 0;
    count_ = 0;
}

static bool get_value(const uint8_t* in, size_t avail, size_t* pos, bool wide, uint16_t* v) {
    const size_t need = wide ? 2 : 1;
    if (*pos + need > avail) return false;
    *v = in[*pos];
    if (wide) *v |= (uint16_t)(in[*pos + 1] << 8);
    *pos += need;
    return true;
}

size_t Decoder::decode(const uint8_t* in, size_t avail, DecodedFrame* out) {
    if (avail < 2) return 0;
    const uint8_t tag = in[0];
    const uint8_t kind = tag & 0x7;
    size_t pos = 1;
    uint32_t dt = 0;
    size_t k = varint_get(in + pos, avail - pos, &dt);
    if (!k) return 0;
    pos += k;
    memset(out, 0, sizeof(*out));
    out->kind = kind;
    const bool wide = (tag & kTagWide) != 0;

    switch (kind) {
        case kFrameKey: {
            uint32_t base = 0, count = 0;
            if (!(k = varint_get(in + pos, avail - pos, &base))) return 0;
            pos += k;
            if (!(k = varint_get(in + pos, avail - pos, &count))) return 0;
            pos += k;
            if (count > kMaxRegs || base > 0xFFFF) return 0;
            uint16_t* tmp = scratch_val_;
            for (uint32_t i = 0; i < count; ++i) {
                if (!get_value(in, avail, &pos, wide, &tmp[i])) return 0;
            }
            memcpy(regs_, tmp, count * sizeof(uint16_t));
            base_ = (uint16_t)base;
            count_ = (uint16_t)count;
            have_key_ = true;
            break;
        }
        case kFrameSparse: {
            if (!have_key_) return 0;
            uint32_t n = 0;
            if (!(k = varint_get(in + pos, avail - pos, &n))) return 0;
            pos += k;
            if (n > count_) return 0;
            // Validate fully before applying so a malformed frame leaves the
            // decoder state untouched.
            uint16_t* idx = scratch_idx_;
            uint16_t* val = scratch_val_;
            int prev = -1;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t d = 0;
                if (!(k = varint_get(in + pos, avail - pos, &d))) return 0;
                pos += k;
                const uint32_t at = (uint32_t)(prev + 1) + d;
                if (at >= count_) return 0;
                if (!get_value(in, avail, &pos, wide, &val[i])) return 0;
                idx[i] = (uint16_t)at;
                prev = (int)at;
            }
            for (uint32_t i = 0; i < n; ++i) regs_[idx[i]] = val[i];
            break;
        }
        case kFrameBitmap: {
            if (!have_key_) return 0;
            const size_t bm = (count_ + 7u) / 8u;
            if (pos + bm > avail) return 0;
            const uint8_t* bits = in + pos;
            pos += bm;
            for (size_t i = count_; i < bm * 8; ++i) {
                if (bits[i / 8] & (1u << (i % 8))) return 0;
            }
            uint16_t* tmp = scratch_val_;
            memcpy(tmp, regs_, sizeof(regs_));
            for (uint16_t i = 0; i < count_; ++i) {
                if (bits[i / 8] & (1u << (i % 8))) {
                    if (!get_value(in, avail, &pos, wide, &tmp[i])) return 0;
                }
            }
            memcpy(regs_, tmp, sizeof(regs_));
            break;
        }
        case kFrameGap: {
            uint32_t span = 0;
            if (!(k = varint_get(in + pos, avail - pos, &span))) return 0;
            pos += k;
            if (pos + 1 > avail) return 0;
            out->gap_ms = span * 10;
            out->gap_reason = in[pos++];
            break;
        }
        case kFrameTrip: {
            if (pos + 3 > avail) return 0;
            out->trip_kind = in[pos];
            out->trip_site = (uint16_t)(in[pos + 1] | (in[pos + 2] << 8));
            pos += 3;
            break;
        }
        default:
            return 0;
    }
    clock_ms_ += (uint64_t)dt * 10;
    out->t_ms = clock_ms_;
    if (kind <= kFrameBitmap) {
        out->mask = (tag >> 3) & 0x3;
        out->connected = (tag & kTagConnected) != 0;
        out->base = base_;
        out->count = count_;
        out->regs = regs_;
    }
    return pos;
}

}  // namespace fc
