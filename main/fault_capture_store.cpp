#include "fault_capture_store.h"

#include <algorithm>
#include <new>
#include <stdlib.h>
#include <string.h>

namespace fc {

namespace {

bool comparable(const Key& a, const Key& b) {
    if (a.is_unix && b.is_unix) return true;
    return !a.is_unix && !b.is_unix && a.boot == b.boot;
}

bool within_quiet(const Key& prev_last, const Key& next_first, uint32_t quiet_s) {
    return comparable(prev_last, next_first) && next_first.ms >= prev_last.ms &&
           next_first.ms - prev_last.ms < (uint64_t)quiet_s * 1000ull;
}

// Episode keys within one code: tagged groups by episode id, untagged
// groups each their own (by file), legacy groups by their quiet-gap episode.
constexpr uint64_t kKeyUntagged = 1ull << 32;
constexpr uint64_t kKeyLegacy = 2ull << 32;

uint64_t ekey_of(const FileInfo& f, const Group& g) {
    if (g.flags & kGrpLegacy) return kKeyLegacy | g.lep;
    if (g.flags & kGrpUntagged) return kKeyUntagged | f.file_id;
    return g.ep_id;
}

bool onset_group(const Group& g, uint32_t onset_n) {
    return !(g.flags & kGrpLegacy) && g.ord_min != kOrdinalUnknown && g.ord_min <= onset_n;
}

uint16_t sat16(uint32_t v) { return (uint16_t)(v > 0xFFFE ? 0xFFFE : v); }

}  // namespace

const char* role_name(uint8_t role) {
    switch (role) {
        case kRoleOnset: return "onset";
        case kRoleLatest: return "latest";
        case kRoleOther: return "other";
        case kRoleLegacy: return "legacy";
        default: return "none";
    }
}

void OrdinalSet::clear() { memset(bits, 0, sizeof(bits)); }

size_t OrdinalSet::count() const {
    size_t n = 0;
    for (uint32_t w : bits) n += (size_t)__builtin_popcount(w);
    return n;
}

EpisodeTotals episode_totals(const FileSummary* files, size_t n, uint8_t code, uint32_t ep_id, OrdinalSet* ords) {
    EpisodeTotals t{0, 0, 0};
    ords->clear();
    for (size_t i = 0; i < n; ++i) {
        const FileSummary& f = files[i];
        for (uint8_t j = 0; j < f.ngroups && j < kMaxGroups; ++j) {
            const GroupSummary& h = f.groups[j];
            if (h.code != code || h.ep_id != ep_id || (h.flags & (kGrpLegacy | kGrpUntagged))) continue;
            if (h.flags & kGrpLedger) {
                if (h.led_trips > t.trips) t.trips = h.led_trips;
                if (h.led_unix > t.last_unix) t.last_unix = h.led_unix;
                if (h.led_dropped > t.dropped) t.dropped = h.led_dropped;
            }
            for (uint32_t r = 0; r < kMaxTripRecords; ++r) {
                if (f.rec_grp[r] != j || f.rec_ord[r] == kOrdinalUnknown) continue;
                if (f.rec_ord[r] > t.trips) t.trips = f.rec_ord[r];
                ords->add(f.rec_ord[r]);
            }
        }
    }
    return t;
}

uint16_t base_sectors(const Config& cfg) {
    const uint64_t window_ms = ((uint64_t)cfg.pre_s + cfg.post_s) * 1000ull;
    const uint64_t spacing = cfg.min_frame_ms > kFrameJitterMs + 1 ? cfg.min_frame_ms - kFrameJitterMs : 1;
    const uint64_t frames = (window_ms + spacing - 1) / spacing + 1;
    // Worst append: a GAP and a KEY frame, each in its own chunk, plus a chunk
    // header for a flush in between; a sector can waste one such append.
    const uint64_t append = 3ull * kChunkHeaderSize + 2ull * kMaxFrameBytes;
    // Trip markers: one per trip record, each possibly in its own chunk.
    const uint64_t markers = (uint64_t)kMaxTripRecords * (kChunkHeaderSize + 9);
    const uint64_t bytes = frames * append + markers;
    const uint64_t head_room = kSectorSize - kHeadPayloadOff - append;
    const uint64_t data_room = kSectorSize - kDataPayloadOff - append;
    uint64_t n = 1;
    if (bytes > head_room) n += (bytes - head_room + data_room - 1) / data_room;
    return (uint16_t)(n > kMaxFileSectors ? kMaxFileSectors : n);
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------
bool Store::init(Flash* flash, Env* env, FrameRing* ring, const Config& cfg,
                 uint32_t region_sectors, uint32_t boot_id, AllocFn alloc) {
    flash_ = flash;
    env_ = env;
    ring_ = ring;
    cfg_ = cfg;
    nsectors_ = region_sectors;
    boot_id_ = boot_id;
    sec_ = static_cast<SecInfo*>(alloc(sizeof(SecInfo) * nsectors_));
    files_ = static_cast<FileInfo*>(alloc(sizeof(FileInfo) * kMaxFiles));
    ops_ = static_cast<Op*>(alloc(sizeof(Op) * kOpQueue));
    done_op_ = static_cast<Op*>(alloc(sizeof(Op)));
    kills_ = static_cast<Kill*>(alloc(sizeof(Kill) * (nsectors_ + 2 * kMaxFiles)));
    void* om = alloc(sizeof(OpenFile));
    frame_ = static_cast<RegFrame*>(alloc(sizeof(RegFrame)));
    frame_buf_ = static_cast<uint8_t*>(alloc(kMaxFrameBytes + 16));
    scratch_ = static_cast<uint8_t*>(alloc(kSectorSize));
    void* wm = alloc(sizeof(Walk));
    void* vm = alloc(sizeof(Walk));
    order_ = static_cast<FileInfo**>(alloc(sizeof(FileInfo*) * kMaxFiles));
    ents_ = static_cast<Ent*>(alloc(sizeof(Ent) * kMaxFiles * kMaxGroups));
    if (!sec_ || !files_ || !ops_ || !done_op_ || !kills_ || !om || !frame_ || !frame_buf_ || !scratch_ || !wm ||
        !vm || !order_ || !ents_) {
        return false;
    }
    kill_cap_ = nsectors_ + 2 * kMaxFiles;
    o_ = new (om) OpenFile();
    scan_walk_ = new (wm) Walk();
    verify_walk_ = new (vm) Walk();
    for (uint32_t i = 0; i < nsectors_; ++i) sec_[i] = SecInfo{};
    for (size_t i = 0; i < kMaxFiles; ++i) files_[i] = FileInfo{};
    return true;
}

void Store::open_gate(uint64_t now_mono) {
    if (gate_open_ || !scanned_ || !scan_ok_) return;
    gate_open_ = true;
    gate_open_mono_ = now_mono;
    // Recovery: a cut between a new latest's verification and the deletion
    // of the one it replaced leaves both; the sweep keeps the newer.
    stale_pending_ = true;
}

// ---------------------------------------------------------------------------
// Index helpers
// ---------------------------------------------------------------------------
FileInfo* Store::find_file(uint32_t id) {
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (files_[i].used && files_[i].file_id == id) return &files_[i];
    }
    return nullptr;
}

const FileInfo* Store::file_by_id(uint32_t id) const {
    return const_cast<Store*>(this)->find_file(id);
}

FileInfo* Store::alloc_file() {
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (!files_[i].used) {
            files_[i] = FileInfo{};
            files_[i].used = true;
            memset(files_[i].rec_ord, 0xFF, sizeof(files_[i].rec_ord));
            memset(files_[i].rec_grp, 0xFF, sizeof(files_[i].rec_grp));
            return &files_[i];
        }
    }
    return nullptr;
}

void Store::free_file(FileInfo* f) {
    *f = FileInfo{};
    roles_dirty_ = true;
}

size_t Store::files_used() const {
    size_t n = 0;
    for (size_t i = 0; i < kMaxFiles; ++i) n += files_[i].used ? 1 : 0;
    return n;
}

int Store::sector_of(uint32_t file_id, uint16_t index, bool* dup) const {
    int found = -1;
    *dup = false;
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecOwned && sec_[s].file_id == file_id && sec_[s].index == index) {
            if (found >= 0) {
                *dup = true;
                return -1;
            }
            found = (int)s;
        }
    }
    return found;
}

Key Store::record_key(const FileInfo& f, const TripRecord& r) const {
    Key k{};
    if (r.unix_s) {
        k.is_unix = 1;
        k.ms = (uint64_t)r.unix_s * 1000ull;
    } else {
        k.is_unix = 0;
        k.boot = f.boot_id;
        k.ms = f.base_mono + r.mono_offset_ms;
    }
    return k;
}

// The group (code, episode, kind) of a file, added if new. -1 when the file
// already holds kMaxGroups groups (it is then marked overflow: kept until it
// expires, never evicted or swept).
int Store::add_group(FileInfo* f, uint8_t code, uint32_t ep_id, uint8_t flags, uint32_t first_unix) {
    const uint8_t kind = flags & (kGrpLegacy | kGrpUntagged);
    for (uint8_t i = 0; i < f->ngroups; ++i) {
        Group& g = f->groups[i];
        if (g.code == code && (g.flags & (kGrpLegacy | kGrpUntagged)) == kind && g.ep_id == ep_id) return i;
    }
    f->codes |= 1ull << code;
    roles_dirty_ = true;
    if (f->ngroups >= kMaxGroups) {
        f->overflow = true;
        return -1;
    }
    Group& g = f->groups[f->ngroups];
    g = Group{};
    g.code = code;
    g.flags = kind;
    g.ep_id = ep_id;
    g.ep_first_unix = first_unix;
    g.ord_min = kOrdinalUnknown;
    g.ord_max = kOrdinalUnknown;
    g.lep = f->file_id;
    return f->ngroups++;
}

// A trip record (kinds 1-4) in `slot`, bound to group `grp` (-1: none).
void Store::note_slot(FileInfo* f, uint8_t slot, const TripRecord& r, int grp) {
    f->codes |= 1ull << clamp_code(r.code_idx);
    roles_dirty_ = true;
    if (slot < kMaxTripRecords) {
        f->rec_ord[slot] = r.ordinal;
        f->rec_grp[slot] = grp >= 0 ? (uint8_t)grp : 0xFF;
        f->rec_off[slot] = r.mono_offset_ms;
    }
    if (grp < 0) return;
    Group& g = f->groups[grp];
    const Key k = record_key(*f, r);
    if (!g.nrec) g.first = k;
    g.last = k;
    if (g.nrec < 0xFF) g.nrec++;
    if (r.ordinal != kOrdinalUnknown) {
        if (g.ord_min == kOrdinalUnknown || r.ordinal < g.ord_min) g.ord_min = r.ordinal;
        if (g.ord_max == kOrdinalUnknown || r.ordinal > g.ord_max) g.ord_max = r.ordinal;
    }
}

// Per code c, over the files holding c (published or open), in id order:
//  - hard set (never evicted or swept; expiry has its own rule): the open
//    file, the newest published file, the newest verified-complete file and
//    the first file of the newest episode;
//  - tagged groups: onset (holds an ordinal <= onset_n), latest (the newest
//    verified-complete non-onset file of the episode), other;
//  - untagged groups: onset or other (never latest);
//  - legacy (3.17.0) groups: episodes by quiet gaps between legacy files, and
//    whether deleting a file keeps its episode whole (mid_ok) or the episode
//    holds a hard file (prot).
// Files are ordered by id (the region's sequence), whatever their format.
void Store::compute_roles() {
    if (!roles_dirty_) return;
    roles_dirty_ = false;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        f.role = kRoleNone;
        f.newest = false;
        f.hard = false;
        for (uint8_t k = 0; k < f.ngroups; ++k) {
            Group& g = f.groups[k];
            g.role = kRoleNone;
            g.mid_ok = false;
            g.prot = false;
            g.edge = false;
            g.lep = f.file_id;
            g.ep_latest = 0;
        }
    }
    Ent* e = ents_;
    auto collect = [&](uint8_t c) {
        size_t n = 0;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            FileInfo& f = files_[i];
            if (!f.used || !(f.published || f.open) || !((f.codes >> c) & 1ull)) continue;
            for (uint8_t k = 0; k < f.ngroups; ++k) {
                if (f.groups[k].code == c) e[n++] = Ent{&f, k, 0};
            }
        }
        std::sort(e, e + n, [](const Ent& a, const Ent& b) {
            return a.f->file_id != b.f->file_id ? a.f->file_id < b.f->file_id : a.g < b.g;
        });
        // Legacy episodes: quiet gaps between consecutive legacy groups.
        const Ent* prev = nullptr;
        for (size_t i = 0; i < n; ++i) {
            Group& g = e[i].f->groups[e[i].g];
            if (g.flags & kGrpLegacy) {
                const Group* pg = prev ? &prev->f->groups[prev->g] : nullptr;
                g.lep = pg && within_quiet(pg->last, g.first, cfg_.quiet_s) ? pg->lep : e[i].f->file_id;
                prev = &e[i];
            }
            e[i].ekey = ekey_of(*e[i].f, g);
        }
        return n;
    };
    // Pass A: the hard set and the per-code expiry exception.
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        newest_vc_[c] = 0;
        newer_unsettled_[c] = false;
        const size_t n = collect(c);
        // Files holding c with no group (overflow) still count for "newest".
        FileInfo* newest_pub = nullptr;
        FileInfo* newest_vc = nullptr;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            FileInfo& f = files_[i];
            if (!f.used || !(f.published || f.open) || !((f.codes >> c) & 1ull)) continue;
            if (f.open) f.hard = true;
            if (f.published && (!newest_pub || f.file_id > newest_pub->file_id)) newest_pub = &f;
            if (f.verified && f.complete && !f.open && (!newest_vc || f.file_id > newest_vc->file_id)) {
                newest_vc = &f;
            }
        }
        if (newest_pub) {
            newest_pub->hard = true;
            newest_pub->newest = true;
        }
        if (newest_vc) {
            newest_vc->hard = true;
            newest_vc_[c] = newest_vc->file_id;
            for (size_t i = 0; i < kMaxFiles; ++i) {
                const FileInfo& f = files_[i];
                if (f.used && (f.published || f.open) && ((f.codes >> c) & 1ull) &&
                    f.file_id > newest_vc->file_id && (f.open || !f.verified)) {
                    newer_unsettled_[c] = true;
                }
            }
        }
        if (n) {
            const uint64_t newest_ep = e[n - 1].ekey;
            for (size_t i = 0; i < n; ++i) {
                if (e[i].ekey == newest_ep) {
                    e[i].f->hard = true;   // first (lowest id) file of the newest episode
                    break;
                }
            }
        }
    }
    // Pass B: roles.
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        const size_t n = collect(c);
        for (size_t i = 0; i < n; ++i) {
            FileInfo& f = *e[i].f;
            Group& g = f.groups[e[i].g];
            if (g.flags & kGrpLegacy) {
                g.role = kRoleLegacy;
                const Ent* pv = nullptr;
                const Ent* nx = nullptr;
                for (size_t k = i; k-- > 0;) {
                    if (e[k].ekey == e[i].ekey) { pv = &e[k]; break; }
                }
                for (size_t k = i + 1; k < n; ++k) {
                    if (e[k].ekey == e[i].ekey) { nx = &e[k]; break; }
                }
                g.mid_ok = pv && nx &&
                           within_quiet(pv->f->groups[pv->g].last, nx->f->groups[nx->g].first, cfg_.quiet_s);
                g.edge = !pv || !nx;
                for (size_t k = 0; k < n && !g.prot; ++k) g.prot = e[k].ekey == e[i].ekey && e[k].f->hard;
                continue;
            }
            g.role = onset_group(g, cfg_.onset_n) ? kRoleOnset : kRoleOther;
        }
        for (size_t i = 0; i < n; ++i) {
            Group& g = e[i].f->groups[e[i].g];
            if (g.flags & (kGrpLegacy | kGrpUntagged)) continue;
            // The newest verified-complete non-onset file of this episode.
            FileInfo* latest = nullptr;
            for (size_t k = 0; k < n; ++k) {
                if (e[k].ekey != e[i].ekey) continue;
                FileInfo& m = *e[k].f;
                const Group& mg = m.groups[e[k].g];
                if (mg.role == kRoleOnset || !m.verified || !m.complete || m.open) continue;
                if (!latest || m.file_id > latest->file_id) latest = &m;
            }
            g.ep_latest = latest ? latest->file_id : 0;
            if (latest == e[i].f) g.role = kRoleLatest;
        }
    }
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (!f.used) continue;
        for (uint8_t k = 0; k < f.ngroups; ++k) {
            const uint8_t r = f.groups[k].role;
            if (r && (!f.role || r < f.role)) f.role = r;
        }
        if (!f.role) f.role = kRoleOther;
    }
}

// ---------------------------------------------------------------------------
// Deletion, expiry, the stale sweep, eviction, allocation
// ---------------------------------------------------------------------------
void Store::push_kill(uint16_t sector, uint8_t what, uint32_t file_id) {
    if (kill_count_ >= kill_cap_) return;   // cannot happen: one entry per sector + 2 per file
    kills_[(kill_head_ + kill_count_) % kill_cap_] = Kill{sector, what, file_id};
    kill_count_++;
}

// A file going away may hold its episode's newest durable ledger (a late
// append lands on the newest file with a free slot, which need not be
// protected). If no surviving file of a live episode holds a ledger at
// least as new, the episode's counts are owed again.
void Store::reowe_ledgers(const FileInfo& f) {
    for (uint8_t k = 0; k < f.ngroups; ++k) {
        const Group& g = f.groups[k];
        if (!(g.flags & kGrpLedger) || (g.flags & (kGrpLegacy | kGrpUntagged))) continue;
        const uint8_t c = clamp_code(g.code);
        CodeState& cs = codes_[c];
        if (!cs.ep_valid || cs.ep_id != g.ep_id || cs.ledger_dirty) continue;
        bool held = false;
        for (size_t i = 0; i < kMaxFiles && !held; ++i) {
            const FileInfo& o = files_[i];
            if (!o.used || &o == &f) continue;
            for (uint8_t j = 0; j < o.ngroups && !held; ++j) {
                const Group& h = o.groups[j];
                held = h.code == g.code && h.ep_id == g.ep_id && (h.flags & kGrpLedger) &&
                       !(h.flags & (kGrpLegacy | kGrpUntagged)) && h.led_trips >= g.led_trips;
            }
        }
        if (!held) cs.ledger_dirty = true;
    }
}

void Store::delete_file(FileInfo* f, uint8_t why) {
    // Tomb first, then the head's identity, then every data sector's: an
    // interrupted delete can only leave orphans, never a live-looking file.
    // Its sectors stay Dying (not reusable) until run_kill() has made the
    // deletion durable.
    const uint32_t id = f->file_id;
    drop_ops_for(id);
    reowe_ledgers(*f);
    push_kill(f->head, kKillTomb, id);
    push_kill(f->head, kKillZeroHead, id);
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecOwned && sec_[s].file_id == id) {
            if (s != f->head) push_kill((uint16_t)s, kKillZero, id);
            sec_[s].state = kSecDying;
        }
    }
    if (verify_.active && verify_.file_id == id) verify_.active = false;
    free_file(f);
    env_->on_delete(id, why);
}

// Expiry deletes any file older than expiry_s, protected or not, except an
// open file and a code's newest verified-complete file while a newer file of
// that code is still open or unverified (never zero during a swap).
bool Store::expire(uint64_t now_mono) {
    (void)now_mono;
    const uint32_t now_unix = env_->unix_now();
    if (!now_unix) return false;
    bool any = false;
    for (bool again = true; again;) {
        again = false;
        compute_roles();
        for (size_t i = 0; i < kMaxFiles; ++i) {
            FileInfo& f = files_[i];
            if (!f.used || f.open || !f.published) continue;
            const uint32_t since = f.trip_unix ? f.trip_unix : f.first_synced;
            if (!since || now_unix < since || now_unix - since < cfg_.expiry_s) continue;
            bool keep = false;
            for (uint8_t c = 0; c < kCodeBuckets && !keep; ++c) {
                keep = ((f.codes >> c) & 1ull) && newest_vc_[c] == f.file_id && newer_unsettled_[c];
            }
            if (keep) continue;
            delete_file(&f, kDelExpired);
            counters_.expired++;
            any = true;
            again = true;   // the exception depends on what is left
            break;
        }
    }
    return any;
}

// Superseded: a 3.17.1 file, not hard, none of whose groups is an onset or a
// latest (or untagged), each group's episode having a newer verified latest.
bool Store::is_stale(const FileInfo& f) const {
    if (!f.used || !f.published || f.open || f.hard || f.overflow || f.fmt != kFmtEpisodes || !f.ngroups) {
        return false;
    }
    if (verify_.active && verify_.file_id == f.file_id) return false;
    for (uint8_t k = 0; k < f.ngroups; ++k) {
        const Group& g = f.groups[k];
        if (g.flags & (kGrpLegacy | kGrpUntagged)) return false;
        if (g.role == kRoleOnset || g.role == kRoleLatest) return false;
        if (g.ep_latest <= f.file_id) return false;
    }
    return true;
}

// One stale file per call, only while no deletion is in flight; the roles
// are recomputed before every deletion.
bool Store::stale_step() {
    if (!gate_open_ || !stale_pending_ || kill_count_) return false;
    compute_roles();
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (is_stale(files_[i])) {
            delete_file(&files_[i], kDelStale);
            counters_.stale_deleted++;
            return true;
        }
    }
    stale_pending_ = false;
    return false;
}

// Deleting f to make room for code `code`'s episode `ekey`: never a hard,
// open or overflow file, and never an onset or latest of any other group.
// A legacy group of another (code, episode) never splits: f must be a file
// its episode keeps whole without (mid_ok), or, for an unprotected episode,
// its first or last file (deleting an end only shortens the episode).
bool Store::evictable(const FileInfo& f, uint8_t code, uint64_t ekey) const {
    if (!f.used || !f.published || f.open || f.hard || f.overflow) return false;
    for (uint8_t k = 0; k < f.ngroups; ++k) {
        const Group& g = f.groups[k];
        if (g.code == code && ekey_of(f, g) == ekey) continue;
        if (g.flags & kGrpLegacy) {
            if (!g.mid_ok && (g.prot || !g.edge)) return false;
        } else if (g.role == kRoleOnset || g.role == kRoleLatest) {
            return false;
        }
    }
    return true;
}

// The next file to evict for code c: its oldest episode with an eligible
// file (age: the id of its oldest surviving file). Tagged episodes give up,
// in order: onsets without trip 1 (trips 2..onset_n), others (oldest first),
// the latest, then the onset holding trip 1. Legacy episodes: a file whose
// removal keeps the episode whole, else the oldest file if no file of the
// episode is protected or vetoed.
FileInfo* Store::pick_victim(uint8_t c) {
    Ent* e = ents_;
    size_t n = 0;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (!f.used || !(f.published || f.open) || !((f.codes >> c) & 1ull)) continue;
        for (uint8_t k = 0; k < f.ngroups; ++k) {
            if (f.groups[k].code == c) e[n++] = Ent{&f, k, ekey_of(f, f.groups[k])};
        }
    }
    std::sort(e, e + n, [](const Ent& a, const Ent& b) {
        return a.f->file_id != b.f->file_id ? a.f->file_id < b.f->file_id : a.g < b.g;
    });
    for (size_t i = 0; i < n; ++i) {
        bool seen = false;
        for (size_t k = 0; k < i && !seen; ++k) seen = e[k].ekey == e[i].ekey;
        if (seen) continue;   // episodes in order of their oldest file
        const uint64_t ek = e[i].ekey;
        if (ek & kKeyLegacy) {
            for (size_t k = i; k < n; ++k) {
                if (e[k].ekey == ek && e[k].f->groups[e[k].g].mid_ok && evictable(*e[k].f, c, ek)) return e[k].f;
            }
            bool whole = true;
            for (size_t k = i; k < n && whole; ++k) whole = e[k].ekey != ek || evictable(*e[k].f, c, ek);
            if (whole) return e[i].f;
            continue;
        }
        for (int cls = 0; cls < 4; ++cls) {
            for (size_t k = i; k < n; ++k) {
                if (e[k].ekey != ek) continue;
                const Group& g = e[k].f->groups[e[k].g];
                int gc;
                if (g.role == kRoleOnset) gc = g.ord_min >= 2 ? 0 : 3;
                else if (g.role == kRoleLatest) gc = 2;
                else gc = 1;
                if (gc == cls && evictable(*e[k].f, c, ek)) return e[k].f;
            }
        }
    }
    return nullptr;
}

// Expired files first; then, among the codes with an eligible file, the one
// using the most of the region (bytes of the files holding it) gives up one
// file. No fallback: false when nothing may go.
bool Store::evict_one(uint64_t now_mono) {
    if (expire(now_mono)) return true;
    compute_roles();
    uint32_t usage[kCodeBuckets] = {};
    for (size_t i = 0; i < kMaxFiles; ++i) {
        const FileInfo& f = files_[i];
        if (!f.used || !f.published) continue;
        for (uint8_t c = 0; c < kCodeBuckets; ++c) {
            if ((f.codes >> c) & 1ull) usage[c] += owned_sectors(f);
        }
    }
    uint64_t tried = 0;
    for (uint8_t round = 0; round < kCodeBuckets; ++round) {
        int best = -1;
        for (uint8_t c = 0; c < kCodeBuckets; ++c) {
            if (((tried >> c) & 1ull) || !usage[c]) continue;
            if (best < 0 || usage[c] > usage[best]) best = c;
        }
        if (best < 0) break;
        tried |= 1ull << best;
        FileInfo* v = pick_victim((uint8_t)best);
        if (v) {
            delete_file(v, kDelEvicted);
            counters_.early_evictions++;
            return true;
        }
    }
    return false;
}

// Takes a free sector (erased, or dirty with its erase queued) or fails; it
// never evicts. Callers make room first with reserve() / room_for_frame().
int Store::alloc_sector(uint64_t now_mono) {
    (void)now_mono;
    for (uint32_t i = 0; i < nsectors_; ++i) {
        const uint32_t s = (alloc_cursor_ + i) % nsectors_;
        if (sec_[s].state == kSecErased) {
            alloc_cursor_ = (s + 1) % nsectors_;
            return (int)s;
        }
    }
    for (uint32_t i = 0; i < nsectors_; ++i) {
        const uint32_t s = (alloc_cursor_ + i) % nsectors_;
        if (sec_[s].state == kSecDirty) {
            alloc_cursor_ = (s + 1) % nsectors_;
            op_push(kOpErase, (uint16_t)s, 0, nullptr, 0);
            return (int)s;
        }
    }
    return -1;
}

// Sectors a file holds now: the open file's allocated sectors, else its
// commit list (or walk) length. Never the open file's walk limit.
uint32_t Store::owned_sectors(const FileInfo& f) const {
    if (o_ && o_->active && o_->file_id == f.file_id) return o_->nsec;
    return f.max_sectors;   // a closing file's is its sector count already
}

bool Store::sector_available() const {
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecErased || sec_[s].state == kSecDirty) return true;
    }
    return false;
}

uint32_t Store::free_sectors() const {
    uint32_t n = 0;
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecErased || sec_[s].state == kSecDirty) n++;
    }
    return n;
}

// Reclaim for one sector of the open file is spread over writer passes:
// alloc_sector() never evicts or runs kills itself. False means "wait": the
// kill queue is draining (one small write per service() pass) and the caller
// retries on a later pass. At most one file is evicted per call. Evictions
// are not counted, only those that freed nothing once their kills drained
// (kMaxReclaimStalls). When nothing can be reclaimed it answers true and the
// allocation fails as "no space".
bool Store::reclaim_ready(uint64_t now_mono) {
    if (sector_available()) {
        reclaim_pending_ = false;
        reclaim_stalls_ = 0;
        return true;
    }
    if (kill_count_) {
        counters_.reclaim_waits++;
        return false;
    }
    if (reclaim_pending_) {
        reclaim_pending_ = false;
        if (free_sectors() <= reclaim_mark_) reclaim_stalls_++;
    }
    if (reclaim_stalls_ < kMaxReclaimStalls) {
        reclaim_mark_ = free_sectors();
        if (evict_one(now_mono)) {
            reclaim_pending_ = true;
            if (sector_available()) return true;
            counters_.reclaim_waits++;
            return false;
        }
    }
    reclaim_stalls_ = 0;
    return true;
}

// Before a capture opens: a free file slot and base_sectors() free sectors,
// evicting under the retention rules (one file per pass while kills drain).
// Successful evictions are not limited: a rare code's capture is stored
// whenever deleting eligible files can make the room. NoSpace when no
// eligible file is left, or after kMaxReserveStalls evictions that freed
// nothing: the trip is then counted, not captured.
Store::Reserve Store::reserve(uint64_t now_mono) {
    uint32_t need = base_sectors(cfg_);
    if (need > nsectors_) need = nsectors_;
    for (;;) {
        const uint32_t free_now = free_sectors();
        if (files_used() < kMaxFiles && free_now >= need) {
            reserve_pending_ = false;
            reserve_stalls_ = 0;
            return Reserve::Ready;
        }
        if (kill_count_) {
            counters_.reclaim_waits++;
            return Reserve::Wait;
        }
        if (reserve_pending_) {
            reserve_pending_ = false;
            if (free_now <= reserve_mark_) reserve_stalls_++;
        }
        reserve_mark_ = free_now;
        if (reserve_stalls_ >= kMaxReserveStalls || !evict_one(now_mono)) {
            reserve_pending_ = false;
            reserve_stalls_ = 0;
            return Reserve::NoSpace;
        }
        reserve_pending_ = true;
    }
}

// Whether the next append (a GAP plus a frame, each at most kMaxFrameBytes, in
// up to three chunks) fits without a new sector, or the sector it needs can be
// allocated now. Checked before encoding, so a wait never leaves the encoder
// or the stream half-written.
bool Store::room_for_frame(uint64_t now_mono) {
    OpenFile& o = *o_;
    const uint32_t worst = 3 * kChunkHeaderSize + 2 * (uint32_t)kMaxFrameBytes;
    if (o.pos + o.staged + worst <= kSectorSize) return true;
    if (o.nsec >= kMaxFileSectors) return true;   // closes on the sector cap; no allocation
    return reclaim_ready(now_mono);
}

// ---------------------------------------------------------------------------
// Verified-prefix walk (scan, download, read-back)
// ---------------------------------------------------------------------------
void Store::walk_init(Walk* w, const FileInfo& f) const {
    w->file_id = f.file_id;
    w->max_sectors = f.max_sectors;
    w->idx = 0;
    w->sector = f.head;
    w->pos = kHeadPayloadOff;
    w->bytes = 0;
    w->frames = 0;
    w->gaps = 0;
    w->markers = 0;
    w->crc = 0;
    w->limit_bytes = 0;
    w->bounded = false;
    w->started = false;
    w->first_key = false;
    w->last_flags = 0;
    w->dec.reset(f.base_mono);
}

Store::Step Store::walk_step(Walk* w, uint8_t* buf, uint16_t* len, uint8_t* flags) {
    for (;;) {
        if (w->bounded && w->bytes >= w->limit_bytes) return Step::End;
        if (w->pos + kChunkHeaderSize < kSectorSize) {
            ChunkHeader h;
            if (!flash_->read(w->sector * kSectorSize + w->pos, &h, sizeof(h))) {
                counters_.read_errors++;
                return Step::ReadError;
            }
            if (h.len != 0xFFFF) {
                if (h.len == 0 || h.zero != 0 || w->pos + kChunkHeaderSize + h.len > kSectorSize) {
                    return Step::Fail;
                }
                // A chunk that would cross the committed (or durable) length
                // is not part of the file: never hand out bytes past it.
                if (w->bounded && w->bytes + kChunkHeaderSize + h.len > w->limit_bytes) return Step::Fail;
                if (!flash_->read(w->sector * kSectorSize + w->pos + kChunkHeaderSize, buf, h.len)) {
                    counters_.read_errors++;
                    return Step::ReadError;
                }
                if (chunk_crc(h, buf) != h.crc) return Step::Fail;
                size_t p = 0;
                uint32_t fr = 0, g = 0, m = 0;
                bool first_key = false;
                while (p < h.len) {
                    DecodedFrame df;
                    const size_t k = w->dec.decode(buf + p, h.len - p, &df);
                    if (!k) return Step::Fail;
                    if (p == 0) first_key = df.kind == kFrameKey;
                    if (df.kind <= kFrameBitmap) fr++;
                    else if (df.kind == kFrameGap) g++;
                    else m++;
                    p += k;
                }
                if (!w->started) {
                    w->started = true;
                    w->first_key = first_key;
                }
                w->crc = crc32(buf, h.len, w->crc);
                w->bytes += kChunkHeaderSize + h.len;
                w->frames += fr;
                w->gaps += g;
                w->markers += m;
                w->pos += kChunkHeaderSize + h.len;
                w->last_flags = h.flags;
                *len = h.len;
                *flags = h.flags;
                return Step::Chunk;
            }
        }
        // End of this sector's chunks: move to the file's next sector.
        if ((uint32_t)w->idx + 1 >= w->max_sectors) return Step::End;
        bool dup = false;
        const int s = sector_of(w->file_id, (uint16_t)(w->idx + 1), &dup);
        if (s < 0 || dup) return Step::End;
        w->idx++;
        w->sector = (uint16_t)s;
        w->pos = kDataPayloadOff;
    }
}

// The committed sector list against flash, shared by the boot scan and the
// live read-back so both accept exactly the same files: every listed sector
// carries a live header of this file at its index (read from flash, not the
// RAM index) and is the only such sector the index knows. Returns the number
// of leading sectors that check out (== sector_count when the list is whole)
// or -1 on a read error.
int Store::check_commit_list(uint32_t file_id, uint16_t head, const CommitRecord& c) {
    if (c.sector_count == 0 || c.sector_count > kMaxFileSectors || c.sectors[0] != head) return 0;
    for (uint16_t i = 0; i < c.sector_count; ++i) {
        const uint16_t at = c.sectors[i];
        if (at >= nsectors_) return i;
        SectorHeader h;
        if (!flash_->read((uint32_t)at * kSectorSize, &h, sizeof(h))) {
            counters_.read_errors++;
            return -1;
        }
        if (!sector_header_live(h) || h.file_id != file_id || h.index != i ||
            h.kind != (i == 0 ? kKindHead : kKindData)) {
            return i;
        }
        if (i == 0) continue;
        bool dup = false;
        const int idx = sector_of(file_id, i, &dup);
        if (dup || idx != (int)at) return i;
    }
    return c.sector_count;
}

// Read-back of a committed 3.17.1 file before it may replace anything: the
// head (descriptor, commit record and word) and then every chunk against the
// committed length and crc, one chunk per pass. Verified files may become
// an episode's latest; a failure marks the file damaged.
void Store::verify_step() {
    if (!verify_.active) {
        FileInfo* pick = nullptr;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            FileInfo& f = files_[i];
            if (f.used && f.verify_pending && f.committed && (!pick || f.file_id < pick->file_id)) pick = &f;
        }
        if (!pick) return;
        verify_ = Verify{true, false, pick->file_id};
    }
    FileInfo* f = find_file(verify_.file_id);
    if (!f) {
        verify_.active = false;
        return;
    }
    auto finish = [&](bool ok) {
        verify_.active = false;
        f->verify_pending = false;
        roles_dirty_ = true;
        if (ok) {
            // Complete only now: the read-back is the same check the next
            // boot's scan makes, so a file is never reported complete (or
            // allowed to replace a latest) before it would survive a reboot.
            f->verified = true;
            f->complete = f->close_reason == kClosePostDone || f->close_reason == kCloseTruncatedNoSpace;
            counters_.verified++;
            stale_pending_ = true;
        } else {
            counters_.verify_failures++;
            f->damaged = true;
            f->complete = false;
        }
    };
    auto read_error = [&]() {
        verify_.active = false;
        if (++f->verify_tries >= 3) {
            f->verify_pending = false;   // stays unverified: never a latest, never swept
            roles_dirty_ = true;
        }
    };
    if (!verify_.head_done) {
        uint8_t* head = scratch_;
        if (!flash_->read(f->head * kSectorSize, head, kHeadPayloadOff)) {
            counters_.read_errors++;
            read_error();
            return;
        }
        Descriptor d;
        CommitRecord c;
        uint32_t word;
        memcpy(&d, head + kHeadDescOff, sizeof(d));
        memcpy(&c, head + kHeadCommitOff, sizeof(c));
        memcpy(&word, head + kHeadCommitWordOff, 4);
        if (!descriptor_valid(d) || d.file_id != f->file_id || word != 0 || !commit_valid(c) ||
            c.payload_bytes != f->payload_bytes || c.payload_crc != f->payload_crc ||
            c.sector_count != f->max_sectors || c.sectors[0] != f->head) {
            finish(false);
            return;
        }
        const int good = check_commit_list(f->file_id, f->head, c);
        if (good < 0) {
            read_error();
            return;
        }
        if (good != c.sector_count) {
            finish(false);
            return;
        }
        walk_init(verify_walk_, *f);
        verify_walk_->bounded = true;
        verify_walk_->limit_bytes = f->payload_bytes;
        verify_.head_done = true;
        return;
    }
    uint16_t len = 0;
    uint8_t flags = 0;
    const Step st = walk_step(verify_walk_, scratch_, &len, &flags);
    if (st == Step::Chunk) return;
    if (st == Step::ReadError) {
        read_error();
        return;
    }
    finish(st == Step::End && verify_walk_->bytes == f->payload_bytes && verify_walk_->crc == f->payload_crc);
}

// ---------------------------------------------------------------------------
// Boot scan
// ---------------------------------------------------------------------------
void Store::scan_head(uint16_t s, const SectorHeader& h) {
    uint8_t* head = scratch_;
    if (!flash_->read(s * kSectorSize, head, kHeadPayloadOff)) {
        counters_.read_errors++;
        scan_ok_ = false;
        return;
    }
    Descriptor d;
    memcpy(&d, head + kHeadDescOff, sizeof(d));
    if (!descriptor_valid(d) || d.file_id != h.file_id) return;
    if (find_file(h.file_id)) return;   // duplicate head: garbage
    FileInfo* f = alloc_file();
    if (!f) return;
    f->file_id = d.file_id;
    f->boot_id = d.boot_id;
    f->kind = d.kind;
    f->fmt = d.fmt;
    f->code_idx = clamp_code(d.code_idx);
    f->site = d.site;
    f->head = s;
    f->trip_unix = d.trip_unix;
    f->pre_s = d.pre_s;
    f->post_s = d.post_s;
    f->base_mono = d.base_mono_ms;
    f->trip_mono = d.trip_mono_ms;
    f->max_sectors = kMaxFileSectors;

    PrewRecord prew{};
    bool have_prew = false;
    for (uint32_t i = 0; i < kPrewSlots && !have_prew; ++i) {
        memcpy(&prew, head + kHeadPrewOff + i * 16, 16);
        have_prew = prew_valid(prew);
    }
    f->sync_next_slot = kSyncSlots;
    for (uint32_t i = 0; i < kSyncSlots; ++i) {
        SyncRecord sr;
        memcpy(&sr, head + kHeadSyncOff + i * 16, 16);
        if (sync_valid(sr)) {
            if (!f->first_synced) f->first_synced = sr.unix_s;
        } else if (record_erased(&sr, 16) && f->sync_next_slot == kSyncSlots) {
            f->sync_next_slot = (uint8_t)i;
        }
    }
    if (f->first_synced) f->sync_next_slot = kSyncSlots;

    CommitRecord c;
    memcpy(&c, head + kHeadCommitOff, sizeof(c));
    uint32_t word;
    memcpy(&word, head + kHeadCommitWordOff, 4);
    const bool committed = word == 0 && commit_valid(c);

    // Trip-record slots. Erased slots are skipped, not an end: a failed
    // append can leave a hole. 3.17.1 files: a record binds to the latest
    // valid tag of its code unless an invalid (torn) slot lies between them;
    // then it is untagged. Ledgers bind by (code, episode id).
    const bool v2 = f->fmt == kFmtEpisodes;
    int16_t tag_slot[kCodeBuckets];   // int16_t: this frame sits near the 1 KiB cap
    int8_t tag_grp[kCodeBuckets];
    for (uint8_t k = 0; k < kCodeBuckets; ++k) tag_slot[k] = tag_grp[k] = -1;
    int last_invalid = -1;
    // Ledgers can precede nothing they bind to: bind them after the slot pass.
    for (uint32_t i = 0; i < kMaxTripRecords; ++i) {
        TripRecord r;
        memcpy(&r, head + kHeadTripOff + i * kTripRecordSize, sizeof(r));
        if (record_erased(&r, sizeof(r))) continue;
        f->nrecords = (uint8_t)(i + 1);
        if (!v2) {
            if (!trip_valid(r)) continue;
            r.ordinal = kOrdinalUnknown;
            const uint8_t c2 = clamp_code(r.code_idx);
            note_slot(f, (uint8_t)i, r, add_group(f, c2, 0, kGrpLegacy, 0));
            continue;
        }
        if (!slot_valid(r)) {
            last_invalid = (int)i;
            continue;
        }
        const uint8_t code = clamp_code(r.code_idx);
        if (r.kind == kSlotTag) {
            tag_slot[code] = (int16_t)i;
            tag_grp[code] = (int8_t)add_group(f, code, r.mono_offset_ms, 0, r.unix_s);
            continue;
        }
        if (r.kind == kSlotLedger) continue;
        int g;
        if (tag_slot[code] >= 0 && last_invalid < tag_slot[code]) g = tag_grp[code];
        else g = add_group(f, code, 0, kGrpUntagged, 0);
        note_slot(f, (uint8_t)i, r, g);
    }
    if (v2) {
        for (uint32_t i = 0; i < kMaxTripRecords; ++i) {
            TripRecord r;
            memcpy(&r, head + kHeadTripOff + i * kTripRecordSize, sizeof(r));
            if (record_erased(&r, sizeof(r)) || !slot_valid(r) || r.kind != kSlotLedger) continue;
            const uint8_t code = clamp_code(r.code_idx);
            Group* g = nullptr;
            for (uint8_t k = 0; k < f->ngroups && !g; ++k) {
                Group& cand = f->groups[k];
                if (cand.code == code && !(cand.flags & (kGrpLegacy | kGrpUntagged)) &&
                    cand.ep_id == r.mono_offset_ms) {
                    g = &cand;
                }
            }
            if (!g) {
                counters_.orphan_ledgers++;
                continue;
            }
            g->flags |= kGrpLedger;
            g->led_trips = r.site;
            g->led_unix = r.unix_s;
            g->led_dropped = r.ordinal;
        }
    }

    Walk* w = scan_walk_;
    bool list_ok = true;
    if (committed) {
        const int good = check_commit_list(f->file_id, s, c);
        if (good < 0) scan_ok_ = false;
        list_ok = good == c.sector_count;
        f->max_sectors = good < 0 ? 0 : (uint16_t)good;
    }
    walk_init(w, *f);
    if (committed) {
        w->bounded = true;
        w->limit_bytes = c.payload_bytes;
    }
    // Pre-window boundary: it must fall exactly on a chunk boundary reached
    // by the walk, with every earlier chunk flagged pre-window.
    bool boundary = have_prew && prew.sector_index == 0 && prew.byte_offset == kHeadPayloadOff;
    bool boundary_bad = false;
    bool all_pre = true;
    Step st = Step::End;
    if (f->max_sectors > 0) {
        for (;;) {
            uint16_t len = 0;
            uint8_t flags = 0;
            st = walk_step(w, scratch_ + 0, &len, &flags);
            // scratch_ held the head; it is no longer needed past this point.
            if (st == Step::ReadError) scan_ok_ = false;
            if (st != Step::Chunk) break;
            if (!boundary && have_prew) {
                if (!(flags & kChunkPre)) all_pre = false;
                if (w->idx == prew.sector_index && w->pos == prew.byte_offset) boundary = true;
                else if (w->idx > prew.sector_index ||
                         (w->idx == prew.sector_index && w->pos > prew.byte_offset)) {
                    boundary_bad = true;
                }
            }
        }
    }
    f->prefix_bytes = w->bytes;
    f->prefix_frames = w->frames;
    const uint16_t walked = (uint16_t)(w->idx + 1);

    if (committed) {
        const bool intact = list_ok && w->bytes == c.payload_bytes && w->crc == c.payload_crc;
        f->published = true;
        f->committed = true;
        f->payload_bytes = c.payload_bytes;
        f->payload_crc = c.payload_crc;
        f->close_reason = c.close_reason;
        f->damaged = !intact;
        f->verified = intact;
        f->complete = intact && (c.close_reason == kClosePostDone || c.close_reason == kCloseTruncatedNoSpace);
        if (f->max_sectors > walked) f->max_sectors = walked;
    } else {
        const bool key_ok = !w->started || w->first_key;
        if (!have_prew || !boundary || boundary_bad || !all_pre || !key_ok) {
            free_file(f);
            return;
        }
        f->published = true;
        f->complete = false;
        f->damaged = false;
        f->max_sectors = walked;
    }
}

// Read-only. A failed read leaves the sector Bad and the scan incomplete:
// open_gate() then refuses, so nothing whose ownership is unknown is ever
// written, erased or reused. The glue may call scan() again (it starts over).
void Store::scan(uint64_t now_mono) {
    if (gate_open_) return;   // the index is live once writing has started
    uint32_t seen_max = 0;
    scan_ok_ = true;
    for (size_t i = 0; i < kMaxFiles; ++i) files_[i] = FileInfo{};
    for (uint32_t s = 0; s < nsectors_; ++s) {
        SectorHeader h;
        sec_[s] = SecInfo{};
        if (!flash_->read(s * kSectorSize, &h, sizeof(h))) {
            sec_[s].state = kSecBad;
            counters_.read_errors++;
            scan_ok_ = false;
            continue;
        }
        if (sector_header_valid(h)) {
            if (h.file_id > seen_max) seen_max = h.file_id;
            if (h.tomb == kErasedWord) {
                sec_[s] = SecInfo{kSecOwned, h.kind, h.index, h.file_id};
                continue;
            }
        } else {
            // A deleted head keeps its descriptor: its id still counts, so
            // ids are never reused even after the newest file is evicted.
            Descriptor d;
            if (flash_->read(s * kSectorSize + kHeadDescOff, &d, sizeof(d)) && descriptor_valid(d) &&
                d.file_id > seen_max) {
                seen_max = d.file_id;
            }
        }
        bool erased = true;
        bool readable = true;
        for (uint32_t off = 0; off < kSectorSize && erased; off += 1024) {
            if (!flash_->read(s * kSectorSize + off, scratch_, 1024)) {
                readable = false;
                erased = false;
            } else if (!record_erased(scratch_, 1024)) {
                erased = false;
            }
        }
        if (!readable) {
            counters_.read_errors++;
            scan_ok_ = false;
            sec_[s].state = kSecBad;
            continue;
        }
        sec_[s].state = erased ? kSecErased : kSecDirty;
    }
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecOwned && sec_[s].kind == kKindHead) {
            SectorHeader h;
            if (flash_->read(s * kSectorSize, &h, sizeof(h))) {
                scan_head((uint16_t)s, h);
            } else {
                counters_.read_errors++;
                scan_ok_ = false;
            }
        }
    }
    // Everything not reached by a published file's prefix is garbage.
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state != kSecOwned) continue;
        FileInfo* f = find_file(sec_[s].file_id);
        bool keep = f != nullptr && sec_[s].index < f->max_sectors;
        if (keep && sec_[s].index == 0 && f->head != s) keep = false;
        if (!keep) sec_[s] = SecInfo{kSecDirty, 0, 0, 0};
    }
    const uint32_t nvs_next = env_->load_next_id();
    next_id_ = std::max<uint32_t>(std::max<uint32_t>(nvs_next, seen_max + 1), 1);
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        const CodeStats keep = codes_[c].stats;
        codes_[c] = CodeState{};
        codes_[c].stats = keep;
    }
    const uint32_t now_unix = env_->unix_now();
    if (now_unix) rebuild_episodes(now_mono, now_unix);
    roles_dirty_ = true;
    compute_roles();
    scanned_ = true;
}

// Each code's newest episode from its tags, ordinals and ledgers: trip count
// = max(ledger, highest ordinal), last trip, dropped. Active (later trips
// continue it) only with a synced clock and its last trip within quiet_s.
// The valve starts fresh at every boot.
void Store::rebuild_episodes(uint64_t now_mono, uint32_t now_unix) {
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        uint32_t ep = 0;
        uint32_t ep_file = 0;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            const FileInfo& f = files_[i];
            if (!f.used || !f.published) continue;
            for (uint8_t k = 0; k < f.ngroups; ++k) {
                const Group& g = f.groups[k];
                if (g.code != c || (g.flags & (kGrpLegacy | kGrpUntagged)) || !g.ep_id) continue;
                if (f.file_id > ep_file || (f.file_id == ep_file && g.ep_id > ep)) {
                    ep_file = f.file_id;
                    ep = g.ep_id;
                }
            }
        }
        if (!ep) continue;
        uint32_t count = 0, dropped = 0, last_unix = 0, first_unix = 0;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            const FileInfo& f = files_[i];
            if (!f.used || !f.published) continue;
            for (uint8_t k = 0; k < f.ngroups; ++k) {
                const Group& g = f.groups[k];
                if (g.code != c || (g.flags & (kGrpLegacy | kGrpUntagged)) || g.ep_id != ep) continue;
                if (g.flags & kGrpLedger) {
                    count = std::max<uint32_t>(count, g.led_trips);
                    dropped = std::max<uint32_t>(dropped, g.led_dropped);
                    last_unix = std::max<uint32_t>(last_unix, g.led_unix);
                }
                if (g.ord_max != kOrdinalUnknown) count = std::max<uint32_t>(count, g.ord_max);
                if (g.nrec && g.last.is_unix) last_unix = std::max<uint32_t>(last_unix, (uint32_t)(g.last.ms / 1000));
                if (g.ep_first_unix && (!first_unix || g.ep_first_unix < first_unix)) first_unix = g.ep_first_unix;
            }
        }
        if (!last_unix || last_unix > now_unix || now_unix - last_unix >= cfg_.quiet_s) continue;
        CodeState& cs = codes_[c];
        cs.ep_valid = true;
        cs.has_file = true;
        cs.ep_id = ep;
        cs.count = count;
        cs.dropped = dropped;
        cs.first_unix = first_unix;
        cs.last_unix = last_unix;
        cs.last_mono = (int64_t)now_mono - (int64_t)(now_unix - last_unix) * 1000;
    }
}

// ---------------------------------------------------------------------------
// Operation queue
// ---------------------------------------------------------------------------
Store::Op* Store::op_push(uint8_t type, uint16_t sector, uint32_t off, const void* data, uint16_t len) {
    if (op_count_ >= kOpQueue) return nullptr;
    Op& op = ops_[(op_head_ + op_count_) % kOpQueue];
    op_count_++;
    op.type = type;
    op.done = kDoneNone;
    op.verify = 0;
    op.slot = 0;
    op.sector = sector;
    op.off = off;
    op.len = len;
    op.file_id = o_->active ? o_->file_id : 0;
    op.dur_bytes = 0;
    op.dur_frames = 0;
    op.dur_crc = 0;
    op.dur_nsec = 0;
    if (data && len) memcpy(op.data, data, len);
    return &op;
}

// Cancels a file's queued writes (it is being deleted or abandoned). A
// cancelled ledger write is a failed one: its counts are owed again, so the
// episode's next append goes to a surviving file.
void Store::drop_ops_for(uint32_t file_id) {
    for (size_t i = 0; i < op_count_; ++i) {
        Op& op = ops_[(op_head_ + i) % kOpQueue];
        if (op.file_id != file_id || op.type == kOpErase || !op.type) continue;
        if (op.done == kDoneLedger) ledger_done(op, nullptr, false);
        op.type = 0;
    }
}

void Store::run_one_op() {
    if (kill_count_) {
        const Kill k = kills_[kill_head_];
        kill_head_ = (kill_head_ + 1) % kill_cap_;
        kill_count_--;
        run_kill(k);
        return;
    }
    while (op_count_) {
        Op& op = ops_[op_head_];
        if (op.type == 0) {
            op_head_ = (op_head_ + 1) % kOpQueue;
            op_count_--;
            continue;
        }
        bool ok;
        counters_.region_ops++;
        if (op.type == kOpErase) {
            ok = flash_->erase_sector(op.sector);
        } else {
            const uint32_t at = op.sector * kSectorSize + op.off;
            ok = flash_->write(at, op.data, op.len);
            if (ok && op.verify) {
                ok = flash_->read(at, scratch_, op.len) && memcmp(scratch_, op.data, op.len) == 0;
            }
        }
        // Copy out before the slot can be reused. An Op carries a whole sector
        // of data (~4 KiB), so the copy goes to the arena (PSRAM), never the
        // caller's stack: the writer task's whole stack is 4 KiB.
        *done_op_ = op;
        op_head_ = (op_head_ + 1) % kOpQueue;
        op_count_--;
        op_complete(*done_op_, ok);
        return;
    }
}

void Store::run_kill(const Kill& k) {
    if (k.file_id != kill_file_) {
        kill_file_ = k.file_id;
        kill_head_dead_ = false;
    }
    SecInfo& si = sec_[k.sector];
    if (k.what == kKillZero && !kill_head_dead_) {
        // The head is still live on flash: leave the data untouched (Dying
        // for this boot) so the file comes back whole at the next scan.
        return;
    }
    static const uint8_t zeros[24] = {};
    counters_.region_ops++;
    const bool ok = k.what == kKillTomb ? flash_->write(k.sector * kSectorSize + kTombOff, zeros, 4)
                                        : flash_->write(k.sector * kSectorSize, zeros, 24);
    if (!ok) counters_.op_errors++;
    if (k.what != kKillZero) kill_head_dead_ |= ok;
    if (k.what == kKillTomb) return;
    const bool dead = k.what == kKillZeroHead ? kill_head_dead_ : ok;
    if (dead && si.state == kSecDying) si = SecInfo{kSecDirty, 0, 0, 0};
}

// A ledger write (late, or the close's batch) finished. Durable: the file's
// listed ledger takes the values. Failed: the episode's counts stay pending
// and are owed again (a later append, to a fresh slot).
void Store::ledger_done(const Op& op, FileInfo* f, bool ok) {
    for (uint16_t off = 0; off + kTripRecordSize <= op.len; off += kTripRecordSize) {
        TripRecord r;
        memcpy(&r, op.data + off, sizeof(r));
        const uint8_t code = clamp_code(r.code_idx);
        if (!ok) {
            CodeState& cs = codes_[code];
            if (cs.ep_valid && cs.ep_id == r.mono_offset_ms) cs.ledger_dirty = true;
            continue;
        }
        if (op.slot == 1) counters_.ledger_appends++;
        if (!f) continue;
        for (uint8_t i = 0; i < f->ngroups; ++i) {
            Group& g = f->groups[i];
            if (g.code != code || g.ep_id != r.mono_offset_ms || (g.flags & (kGrpLegacy | kGrpUntagged))) continue;
            // A late record never moves the ledger back (an older in-flight
            // write completing after a newer one).
            if ((g.flags & kGrpLedger) && g.led_trips > r.site) continue;
            g.flags |= kGrpLedger;
            g.led_trips = r.site;
            g.led_unix = r.unix_s;
            g.led_dropped = r.ordinal;
        }
    }
}

void Store::op_complete(const Op& op, bool ok) {
    FileInfo* f = op.file_id ? find_file(op.file_id) : nullptr;
    if (op.done == kDoneLedger) {
        ledger_done(op, f, ok);
        if (!ok) counters_.op_errors++;
        return;   // a failure costs those records only; the slots stay used
    }
    if (!ok) {
        counters_.op_errors++;
        if (op.done == kDoneSync && f) {
            f->sync_pending = false;
            f->sync_next_slot++;
            return;
        }
        if (!op.file_id) return;
        if (op.done == kDonePrew && op.slot == 0 && f) {
            // Torn or failed slot 0: write slot 1. Nothing else of this file
            // is queued behind it that depends on the boundary.
            Op* r = op_push(kOpWrite, op.sector, kHeadPrewOff + 16, op.data, 16);
            if (r) {
                r->file_id = op.file_id;
                r->done = kDonePrew;
                r->verify = 1;
                r->slot = 1;
                return;
            }
        }
        drop_ops_for(op.file_id);
        if (o_->active && o_->file_id == op.file_id) {
            if (f && f->published) {
                // Commit only what is known to be on flash: the failed write
                // and everything queued after it are gone, so the file ends at
                // the last durable chunk (complete:false, reason error).
                OpenFile& o = *o_;
                o.staged = 0;
                o.payload_bytes = o.dur_bytes;
                o.frames = o.dur_frames;
                o.payload_crc = o.dur_crc;
                if (o.dur_nsec && o.dur_nsec < o.nsec) o.nsec = o.dur_nsec;
                close_file(kCloseError, 0);
            } else {
                counters_.dropped++;
                abandon_file();
            }
        } else if (f) {
            // A closing file whose commit failed stays a torn file: no
            // commit record, so report it the way the next boot's scan will.
            f->open = false;
            f->close_reason = kCloseNone;
            f->complete = false;
            roles_dirty_ = true;
        }
        return;
    }
    if (!f) return;
    switch (op.done) {
        case kDoneChunk:
            f->prefix_bytes = op.dur_bytes;
            f->prefix_frames = op.dur_frames;
            if (o_->active && o_->file_id == op.file_id) {
                o_->dur_bytes = op.dur_bytes;
                o_->dur_frames = op.dur_frames;
                o_->dur_crc = op.dur_crc;
                o_->dur_nsec = op.dur_nsec;
            }
            break;
        case kDonePrew:
            f->published = true;
            roles_dirty_ = true;
            break;
        case kDoneCommit:
            f->committed = true;
            f->open = false;
            f->payload_bytes = op.dur_bytes;
            f->payload_crc = op.dur_crc;
            f->prefix_bytes = op.dur_bytes;
            f->prefix_frames = op.dur_frames;
            // Not complete until the read-back passes (verify_step).
            f->complete = f->fmt != kFmtEpisodes &&
                          (f->close_reason == kClosePostDone || f->close_reason == kCloseTruncatedNoSpace);
            f->verify_pending = f->fmt == kFmtEpisodes;
            roles_dirty_ = true;
            break;
        case kDoneSync:
            f->first_synced = op.dur_bytes;
            f->sync_pending = false;
            f->sync_next_slot = kSyncSlots;
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Trips (single producer at a time: Env::producer_lock; lock-free consumer)
// ---------------------------------------------------------------------------
// Admission is per code: a code that already has a trip queued is admitted
// only while fewer than kTripQueueShared trips are queued, so one code's
// flood can never take the slots another code needs. A refused trip is
// summarised (count, first and last time) and carried by that code's next
// admitted trip.
void Store::trip(uint16_t site, uint64_t t_mono, uint32_t unix_s) {
    env_->producer_lock();
    trip_locked(site, t_mono, unix_s);
    env_->producer_unlock();
}

void Store::trip_locked(uint16_t site, uint64_t t_mono, uint32_t unix_s) {
    const uint8_t c = clamp_code(env_->code_idx(site));
    const uint32_t h = trip_head_.load(std::memory_order_relaxed);
    const uint32_t t = trip_tail_.load(std::memory_order_acquire);
    const uint32_t total = h - t;
    const bool admit =
        total < kTripQueue && (pending_[c].load(std::memory_order_relaxed) == 0 || total < kTripQueueShared);
    DropRun& d = prod_drops_[c];
    if (!admit) {
        trip_drops_.fetch_add(1, std::memory_order_relaxed);
        queue_drops_[c].fetch_add(1, std::memory_order_relaxed);
        if (!d.n) {
            d.first_mono = t_mono;
            d.first_unix = unix_s;
        }
        d.n++;
        d.last_mono = t_mono;
        d.last_unix = unix_s;
        return;
    }
    TripEvent& e = trips_[h % kTripQueue];
    e.site = site;
    e.code = c;
    e.unix_s = unix_s;
    e.t_mono = t_mono;
    e.drops = d;
    d = DropRun{};
    pending_[c].fetch_add(1, std::memory_order_relaxed);
    trip_head_.store(h + 1, std::memory_order_release);
}

bool Store::peek_trip(TripEvent* out) {
    const uint32_t t = trip_tail_.load(std::memory_order_relaxed);
    if (t == trip_head_.load(std::memory_order_acquire)) return false;
    *out = trips_[t % kTripQueue];
    return true;
}

bool Store::pop_trip(TripEvent* out) {
    if (!peek_trip(out)) return false;
    pending_[out->code].fetch_sub(1, std::memory_order_relaxed);
    trip_tail_.store(trip_tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------------------
// Episodes and the valve
// ---------------------------------------------------------------------------
// Counts n trips at `mono` into the code's episode, starting a new one when
// there is none or the last trip is quiet_s or more ago. `commit`: the real
// state (counters, ledger flush) rather than a decision copy.
void Store::episode_step(CodeState& cs, int64_t mono, uint32_t unix_s, uint32_t n, bool commit) {
    const int64_t quiet = (int64_t)cfg_.quiet_s * 1000;
    if (!cs.ep_valid || mono - cs.last_mono >= quiet) {
        if (commit && cs.ep_valid) {
            const uint8_t code = (uint8_t)(&cs - codes_);
            if (cs.ledger_dirty) ledger_append(code, true);
            if (!cs.has_file && !cs.uncaptured_counted) {
                counters_.episodes_uncaptured++;
                cs.stats.episodes_uncaptured++;
            }
        }
        const CodeState keep = cs;
        cs.ep_valid = true;
        cs.has_file = false;
        cs.ledger_dirty = false;
        cs.has_ledger_t = false;
        cs.uncaptured_counted = false;
        cs.ep_id = 0;
        cs.count = 0;
        cs.dropped = 0;
        cs.first_unix = unix_s;
        cs.last_unix = 0;
        cs.unstored_ns = 0;
        (void)keep;
    }
    cs.count = cs.count > UINT32_MAX - n ? UINT32_MAX : cs.count + n;
    cs.last_mono = mono;
    if (unix_s) cs.last_unix = unix_s;
    if (!cs.first_unix) cs.first_unix = unix_s;
}

// Tumbling window from the first trip after the last roll. A window ending
// with valve_trips_per_h or fewer trips clears `over`; more than that sets it.
void Store::valve_count(CodeState& cs, int64_t mono, uint32_t n) const {
    const int64_t win = (int64_t)cfg_.valve_window_s * 1000;
    if (!cs.has_win) {
        cs.has_win = true;
        cs.win_start = mono;
        cs.win_trips = 0;
    } else if (mono - cs.win_start >= win) {
        if (cs.over && cs.win_trips <= cfg_.valve_trips_per_h) cs.over = false;
        cs.win_start = mono;
        cs.win_trips = 0;
        cs.logged_window = false;
    }
    cs.win_trips = cs.win_trips > UINT32_MAX - n ? UINT32_MAX : cs.win_trips + n;
    if (cs.win_trips > cfg_.valve_trips_per_h) cs.over = true;
}

// Counts the trip (and the drop run it carries) into `cs`. A drop run whose
// first and last refused trips are quiet_s or more apart cannot be placed in
// an episode: it is counted as unattributed. Either way the valve counts the
// run once, at its last trip (it is not spread over the windows it spans).
Store::Decision Store::account(CodeState& cs, const TripEvent& t, bool commit) {
    Decision d{};
    d.code = t.code;
    const DropRun& dr = t.drops;
    if (dr.n) {
        if (dr.last_mono - dr.first_mono >= (uint64_t)cfg_.quiet_s * 1000) {
            cs.stats.unattributed_drops += dr.n;
            if (commit) counters_.unattributed_drops += dr.n;
        } else {
            episode_step(cs, (int64_t)dr.first_mono, dr.first_unix, dr.n, commit);
            cs.last_mono = (int64_t)dr.last_mono;
            if (dr.last_unix) cs.last_unix = dr.last_unix;
            cs.dropped = cs.dropped > UINT32_MAX - dr.n ? UINT32_MAX : cs.dropped + dr.n;
            if (commit) note_unrecorded(t.code);
        }
        valve_count(cs, (int64_t)dr.last_mono, dr.n);
    }
    d.new_ep = !cs.ep_valid || (int64_t)t.t_mono - cs.last_mono >= (int64_t)cfg_.quiet_s * 1000;
    episode_step(cs, (int64_t)t.t_mono, t.unix_s, 1, commit);
    d.ordinal = sat16(cs.count);
    valve_count(cs, (int64_t)t.t_mono, 1);
    d.blocked = cs.over && cs.has_open && (int64_t)t.t_mono - cs.last_open < (int64_t)cfg_.valve_gap_s * 1000;
    return d;
}

// A trip of `code` that no file recorded: it is owed to the episode's ledger.
void Store::note_unrecorded(uint8_t code) {
    CodeState& cs = codes_[code];
    if (cs.has_file) cs.ledger_dirty = true;
    sync_open_group(code);
}

// The open file's ledger values for the code's current episode.
void Store::sync_open_group(uint8_t code) {
    OpenFile& o = *o_;
    const CodeState& cs = codes_[code];
    if (!o.active || !cs.ep_id) return;
    for (uint8_t k = 0; k < o.ngroups; ++k) {
        OGroup& g = o.groups[k];
        if (g.code == code && g.ep_id == cs.ep_id) {
            g.count = cs.count;
            g.dropped = cs.dropped;
            g.last_unix = cs.last_unix;
        }
    }
}

// Late ledger: unrecorded trips (valve, no space, queue drops) of an episode
// go into a ledger record appended to the newest verified file of the
// episode with a free slot. At most one per code per ledger_gap_s (and only
// with no deletion in flight), except `force` when the episode ends. When an
// open file holds the episode, its close writes the ledger instead.
bool Store::ledger_append(uint8_t code, bool force) {
    CodeState& cs = codes_[code];
    if (!cs.ledger_dirty || !cs.ep_id) return false;
    OpenFile& o = *o_;
    if (o.active) {
        for (uint8_t k = 0; k < o.ngroups; ++k) {
            if (o.groups[k].code == code && o.groups[k].ep_id == cs.ep_id) {
                sync_open_group(code);
                return false;
            }
        }
    }
    if (!force && kill_count_) return false;
    if (kOpQueue - op_count_ < 8) return false;
    FileInfo* target = nullptr;
    int tg = -1;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (!f.used || !f.committed || !f.verified || f.open || f.nrecords >= kMaxTripRecords) continue;
        if (target && f.file_id < target->file_id) continue;
        for (uint8_t k = 0; k < f.ngroups; ++k) {
            const Group& g = f.groups[k];
            if (g.code == code && !(g.flags & (kGrpLegacy | kGrpUntagged)) && g.ep_id == cs.ep_id) {
                target = &f;
                tg = k;
                break;
            }
        }
    }
    if (!target) return false;
    TripRecord r{};
    r.kind = kSlotLedger;
    r.code_idx = code;
    r.site = sat16(cs.count);
    r.unix_s = cs.last_unix;
    r.mono_offset_ms = cs.ep_id;
    r.ordinal = sat16(cs.dropped);
    seal_slot(&r);
    Op* op = op_push(kOpWrite, target->head, kHeadTripOff + target->nrecords * kTripRecordSize, &r, sizeof(r));
    if (!op) return false;
    op->file_id = target->file_id;
    op->done = kDoneLedger;
    op->slot = 1;   // a late append (counted in ledger_appends once durable)
    // The slot is used from now on, even if the write fails (it may be
    // torn): a retry takes the next one. The file's ledger, as listed,
    // changes only when the write is durable (op_complete); until then the
    // episode's counts stay pending in RAM and a failure re-marks them.
    target->nrecords++;
    (void)tg;
    cs.ledger_dirty = false;
    cs.has_ledger_t = true;
    cs.last_ledger = (int64_t)now_mono_;
    return true;
}

void Store::ledger_service(uint64_t now_mono) {
    const int64_t quiet = (int64_t)cfg_.quiet_s * 1000;
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        CodeState& cs = codes_[c];
        if (!cs.ep_valid) continue;
        if (!cs.has_file && !cs.uncaptured_counted && (int64_t)now_mono - cs.last_mono >= quiet) {
            cs.uncaptured_counted = true;
            counters_.episodes_uncaptured++;
            cs.stats.episodes_uncaptured++;
        }
        if (!cs.ledger_dirty) continue;
        const bool ended = (int64_t)now_mono - cs.last_mono >= quiet;
        if (!ended && cs.has_ledger_t && (int64_t)now_mono - cs.last_ledger < (int64_t)cfg_.ledger_gap_s * 1000) {
            continue;
        }
        ledger_append(c, false);
    }
}

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------
// Whether the open file takes the trip as a record: inside its post window,
// and with slots left for the record, a tag if the (code, episode) is new to
// the file, and one ledger per group at close (at most kMaxGroups groups).
bool Store::fits_as_record(const TripEvent& t, const Decision& d) const {
    (void)d;
    const OpenFile& o = *o_;
    if (!o.active || t.t_mono >= o.post_end) return false;
    const CodeState& cs_peek = peek_state_;
    bool have = false;
    if (cs_peek.ep_id) {
        for (uint8_t k = 0; k < o.ngroups && !have; ++k) {
            have = o.groups[k].code == t.code && o.groups[k].ep_id == cs_peek.ep_id;
        }
    }
    if (have) return (uint32_t)o.nrecords + 1 + o.ngroups <= kMaxTripRecords;
    return (uint32_t)o.ngroups + 1 <= kMaxGroups && (uint32_t)o.nrecords + 2 + o.ngroups + 1 <= kMaxTripRecords;
}

void Store::write_slot(const TripRecord& r) {
    OpenFile& o = *o_;
    op_push(kOpWrite, o.sectors[0], kHeadTripOff + o.nrecords * kTripRecordSize, &r, sizeof(r));
    o.nrecords++;
    FileInfo* f = find_file(o.file_id);
    if (f) f->nrecords = o.nrecords;
}

// The trip's record in the open file, after an episode tag when the file
// does not hold its (code, episode) yet. The first record is the trigger.
void Store::add_trip_record(const TripEvent& t, const Decision& d) {
    OpenFile& o = *o_;
    if (!o.active) return;
    CodeState& cs = codes_[t.code];
    FileInfo* f = find_file(o.file_id);
    int og = -1;
    if (cs.ep_id) {
        for (uint8_t k = 0; k < o.ngroups && og < 0; ++k) {
            if (o.groups[k].code == t.code && o.groups[k].ep_id == cs.ep_id) og = k;
        }
    }
    if (og < 0) {
        if (o.ngroups >= kMaxGroups || (uint32_t)o.nrecords + 2 + o.ngroups + 1 > kMaxTripRecords) return;
        const uint8_t slot = o.nrecords;
        if (!cs.ep_id) cs.ep_id = o.file_id * kMaxTripRecords + slot;
        cs.has_file = true;
        TripRecord tag{};
        tag.kind = kSlotTag;
        tag.code_idx = t.code;
        tag.site = d.ordinal;
        tag.unix_s = cs.first_unix;
        tag.mono_offset_ms = cs.ep_id;
        tag.ordinal = kOrdinalUnknown;
        seal_slot(&tag);
        write_slot(tag);
        og = o.ngroups++;
        o.groups[og] = OGroup{t.code, cs.ep_id, cs.count, cs.dropped, cs.last_unix, 0};
        if (f) add_group(f, t.code, cs.ep_id, 0, cs.first_unix);
    }
    TripRecord r{};
    r.kind = !o.triggered ? kTripTrigger : (t.code == o.code ? kTripExtend : kTripMarker);
    r.code_idx = t.code;
    r.site = t.site;
    r.unix_s = t.unix_s;
    r.mono_offset_ms = (uint32_t)(t.t_mono > o.base_mono ? t.t_mono - o.base_mono : 0);
    r.ordinal = d.ordinal;
    seal_trip(&r);
    const uint8_t slot = o.nrecords;
    write_slot(r);
    o.triggered = true;
    o.groups[og].in_file++;
    if (f) {
        int fg = -1;
        for (uint8_t k = 0; k < f->ngroups && fg < 0; ++k) {
            const Group& g = f->groups[k];
            if (g.code == t.code && g.ep_id == cs.ep_id && !(g.flags & (kGrpLegacy | kGrpUntagged))) fg = k;
        }
        note_slot(f, slot, r, fg);
    }
    sync_open_group(t.code);
    if (r.kind != kTripTrigger && o.enc.has_key()) {
        const size_t n = o.enc.encode_trip(t.t_mono, r.kind, t.site, frame_buf_);
        o.serving_t = t.t_mono;
        append_bytes(frame_buf_, n, false, false, kWhatMark, 0);
    }
}

bool Store::open_file(const TripEvent& t, const Decision& d, uint64_t now_mono) {
    OpenFile& o = *o_;
    FileInfo* f = alloc_file();
    if (!f && evict_one(now_mono)) f = alloc_file();
    if (!f) {
        counters_.dropped++;
        return false;
    }
    const uint32_t id = next_id_;
    if (!env_->store_next_id(id + 1)) {
        counters_.op_errors++;
        counters_.dropped++;
        free_file(f);
        return false;
    }
    next_id_ = id + 1;
    f->used = true;
    f->file_id = id;   // reserve before alloc so eviction never picks it
    f->open = true;
    f->fmt = kFmtEpisodes;
    o.file_id = id;    // the erase alloc_sector may queue belongs to this file
    o.active = true;
    const int s = alloc_sector(now_mono);
    if (s < 0) {
        o.active = false;
        drop_ops_for(id);
        counters_.dropped++;
        free_file(f);
        return false;
    }
    const uint64_t pre_ms = (uint64_t)cfg_.pre_s * 1000;
    const uint64_t post_ms = (uint64_t)cfg_.post_s * 1000;
    uint64_t pre_start = t.t_mono > pre_ms ? t.t_mono - pre_ms : 0;
    if (pre_start < gate_open_mono_) pre_start = gate_open_mono_;
    if (pre_start > t.t_mono) pre_start = t.t_mono;
    uint32_t seq = ring_->oldest();
    const uint32_t head = ring_->head();
    for (; seq != head; ++seq) {
        uint64_t ft = 0;
        if (ring_->time_of(seq, &ft) && ft >= pre_start) break;
    }
    const uint8_t code = t.code;

    struct {
        SectorHeader h;
        Descriptor d;
    } hd;
    memset(&hd, 0, sizeof(hd));
    hd.h.kind = kKindHead;
    hd.h.index = 0;
    hd.h.file_id = id;
    hd.h.boot_id = boot_id_;
    seal_sector_header(&hd.h);
    hd.d.file_id = id;
    hd.d.boot_id = boot_id_;
    hd.d.kind = kFileFull;
    hd.d.code_idx = code;
    hd.d.site = t.site;
    hd.d.trip_unix = t.unix_s;
    hd.d.pre_s = (uint32_t)((t.t_mono - pre_start) / 1000);
    hd.d.post_s = (uint32_t)(post_ms / 1000);
    hd.d.keyframe_s = cfg_.keyframe_s;
    hd.d.trip_mono_ms = t.t_mono;
    hd.d.base_mono_ms = pre_start;
    hd.d.frame_ms = cfg_.min_frame_ms;
    {
        const char* fw = env_->fw_version();
        strncpy(hd.d.fw, fw ? fw : "", sizeof(hd.d.fw) - 1);
    }
    hd.d.fmt = kFmtEpisodes;
    seal_descriptor(&hd.d);

    o.active = true;
    o.pre_phase = true;
    o.prew_queued = false;
    o.triggered = false;
    o.kind = kFileFull;
    o.code = code;
    o.site = t.site;
    o.nrecords = 0;
    o.ngroups = 0;
    o.staged = 0;
    o.staged_flags = 0;
    o.file_id = id;
    o.nsec = 1;
    o.sectors[0] = (uint16_t)s;
    o.pos = kHeadPayloadOff;
    o.frames = o.gaps = o.markers = 0;
    o.payload_bytes = 0;
    o.payload_crc = 0;
    o.dur_bytes = 0;
    o.dur_frames = 0;
    o.dur_crc = 0;
    o.dur_nsec = 1;
    o.pre_frames = 0;
    o.cursor = seq;
    o.trip_unix = t.unix_s;
    o.trip_mono = t.t_mono;
    o.first_trip = t.t_mono;
    o.base_mono = pre_start;
    o.base_end = t.t_mono + post_ms;
    o.post_end = t.t_mono + post_ms;
    if (o.post_end > o.first_trip + (uint64_t)cfg_.extend_cap_s * 1000) {
        o.post_end = o.first_trip + (uint64_t)cfg_.extend_cap_s * 1000;
    }
    o.staged_since = now_mono;
    o.last_frame_t = 0;
    o.serving_t = 0;
    o.gap_reason = 0;
    o.enc.reset(pre_start, cfg_.keyframe_s * 1000);
    ring_->take_pending_gap();

    Op* op = op_push(kOpWrite, (uint16_t)s, 0, &hd, sizeof(hd));
    if (op) op->done = kDoneHead;
    sec_[s] = SecInfo{kSecOwned, kKindHead, 0, id};

    f->boot_id = boot_id_;
    f->kind = kFileFull;
    f->code_idx = code;
    f->site = t.site;
    f->head = (uint16_t)s;
    f->trip_unix = t.unix_s;
    f->pre_s = hd.d.pre_s;
    f->post_s = hd.d.post_s;
    f->base_mono = pre_start;
    f->trip_mono = t.t_mono;
    f->max_sectors = kMaxFileSectors;
    f->sync_next_slot = 0;
    counters_.opened++;
    add_trip_record(t, d);
    roles_dirty_ = true;
    return true;
}

void Store::flush_chunk() {
    OpenFile& o = *o_;
    if (!o.active || !o.staged) return;
    ChunkHeader h;
    h.len = (uint16_t)o.staged;
    h.flags = o.staged_flags;
    h.zero = 0;
    h.crc = 0;
    h.crc = chunk_crc(h, o.staging);
    Op* op = op_push(kOpWrite, o.sectors[o.nsec - 1], o.pos, nullptr, 0);
    if (!op) {
        // Cannot happen: pump keeps room for every op a step can queue.
        counters_.op_errors++;
        return;
    }
    memcpy(op->data, &h, sizeof(h));
    memcpy(op->data + sizeof(h), o.staging, o.staged);
    op->len = (uint16_t)(sizeof(h) + o.staged);
    op->done = kDoneChunk;
    o.payload_crc = crc32(o.staging, o.staged, o.payload_crc);
    o.payload_bytes += kChunkHeaderSize + o.staged;
    o.pos += kChunkHeaderSize + o.staged;
    op->dur_bytes = o.payload_bytes;
    op->dur_frames = o.frames;
    op->dur_crc = o.payload_crc;
    op->dur_nsec = o.nsec;
    o.staged = 0;
}

bool Store::new_sector(uint64_t now_mono) {
    OpenFile& o = *o_;
    if (o.nsec >= kMaxFileSectors) {
        close_file(kCloseSectorCap, now_mono);
        return false;
    }
    const int s = alloc_sector(now_mono);
    if (s < 0) {
        if (o.prew_queued) {
            if (o.serving_t >= o.base_end || o.last_frame_t >= o.base_end) {
                // An extension found no room without breaking protection:
                // the capture ends here, complete for what it holds. Judged
                // by the append being served (a frame, its GAP or a trip
                // marker), not the last one stored: the first extension
                // append can be the one that runs out.
                counters_.truncated_no_space++;
                codes_[o.code].stats.truncated_no_space++;
                close_file(kCloseTruncatedNoSpace, now_mono);
            } else {
                close_file(kCloseNoSpace, now_mono);
            }
        } else {
            counters_.dropped++;
            abandon_file();
        }
        return false;
    }
    SectorHeader h{};
    h.kind = kKindData;
    h.index = o.nsec;
    h.file_id = o.file_id;
    h.boot_id = boot_id_;
    seal_sector_header(&h);
    op_push(kOpWrite, (uint16_t)s, 0, &h, sizeof(h));
    sec_[s] = SecInfo{kSecOwned, kKindData, o.nsec, o.file_id};
    o.sectors[o.nsec++] = (uint16_t)s;
    o.pos = kDataPayloadOff;
    return true;
}

bool Store::append_bytes(const uint8_t* data, size_t n, bool pre, bool key, uint8_t what,
                         uint64_t now_mono) {
    OpenFile& o = *o_;
    if (!o.active) return false;
    if (o.staged && (((o.staged_flags & kChunkPre) != 0) != pre)) flush_chunk();
    const uint32_t room = o.pos + kChunkHeaderSize < kSectorSize ? kSectorSize - o.pos - kChunkHeaderSize : 0;
    if (o.staged + n > room) {
        flush_chunk();
        if (o.pos + kChunkHeaderSize + n > kSectorSize) {
            if (!new_sector(now_mono)) return false;
        }
    }
    if (!o.staged) {
        o.staged_flags = (uint8_t)((pre ? kChunkPre : 0) | (key ? kChunkKey : 0));
        o.staged_since = now_mono;
    }
    memcpy(o.staging + o.staged, data, n);
    o.staged += (uint32_t)n;
    if (what == kWhatFrame) {
        o.frames++;
        if (pre) o.pre_frames++;
    } else if (what == kWhatGap) {
        o.gaps++;
    } else {
        o.markers++;
    }
    if (o.staged >= cfg_.flush_bytes) flush_chunk();
    return true;
}

void Store::append_frame(const RegFrame& f, bool pre, uint64_t now_mono) {
    OpenFile& o = *o_;
    o.serving_t = f.t_ms;   // its GAP and the frame both serve this time
    if (o.enc.has_key() && o.last_frame_t && f.t_ms > o.last_frame_t) {
        const uint64_t dt = f.t_ms - o.last_frame_t;
        // A known loss (ring overrun, producer drop) is recorded whatever the
        // spacing; otherwise a spacing over gap_ms means the bus gave no
        // refresh (the unit or the link was out).
        uint8_t reason = o.gap_reason;
        if (!reason && f.after_drop) reason = kGapProducerDrop;
        if (!reason && dt > cfg_.gap_ms) reason = kGapNoFrames;
        if (reason) {
            const size_t n = o.enc.encode_gap(o.last_frame_t, (uint32_t)dt, reason, frame_buf_);
            if (!append_bytes(frame_buf_, n, pre, false, kWhatGap, now_mono)) return;
        }
    }
    o.gap_reason = 0;
    const size_t n = o.enc.encode_regs(f, frame_buf_);
    const bool key = (frame_buf_[0] & 0x7) == kFrameKey;
    if (!append_bytes(frame_buf_, n, pre, key, kWhatFrame, now_mono)) return;
    o.last_frame_t = f.t_ms;
}

void Store::end_pre(uint64_t now_mono) {
    (void)now_mono;
    OpenFile& o = *o_;
    if (!o.active || !o.pre_phase) return;
    flush_chunk();
    PrewRecord p{};
    p.sector_index = (uint16_t)(o.nsec - 1);
    p.byte_offset = (uint16_t)o.pos;
    p.pre_frames = o.pre_frames;
    seal_prew(&p);
    Op* op = op_push(kOpWrite, o.sectors[0], kHeadPrewOff, &p, sizeof(p));
    if (op) {
        op->done = kDonePrew;
        op->verify = 1;
        op->slot = 0;
    }
    o.prew_queued = true;
    o.pre_phase = false;
}

bool Store::episode_has_file(uint8_t code, uint32_t ep_id) const {
    for (size_t i = 0; i < kMaxFiles; ++i) {
        const FileInfo& f = files_[i];
        if (!f.used || !(f.published || f.open)) continue;
        for (uint8_t k = 0; k < f.ngroups; ++k) {
            const Group& g = f.groups[k];
            if (g.code == code && g.ep_id == ep_id && !(g.flags & (kGrpLegacy | kGrpUntagged))) return true;
        }
    }
    return false;
}

void Store::abandon_file() {
    OpenFile& o = *o_;
    if (!o.active) return;
    drop_ops_for(o.file_id);
    FileInfo* f = find_file(o.file_id);
    o.active = false;
    if (f) delete_file(f, kDelAbandoned);
    // Its trips are recorded nowhere now: they are the episode's unrecorded
    // trips, and an episode this file alone held has no file any more (it is
    // listed as unstored and, once over, counted as uncaptured).
    for (uint8_t k = 0; k < o.ngroups; ++k) {
        const OGroup& g = o.groups[k];
        CodeState& cs = codes_[g.code];
        if (!cs.ep_valid || cs.ep_id != g.ep_id) continue;
        cs.dropped = cs.dropped > UINT32_MAX - g.in_file ? UINT32_MAX : cs.dropped + g.in_file;
        if (!episode_has_file(g.code, g.ep_id)) cs.has_file = false;
        note_unrecorded(g.code);
    }
}

void Store::close_file(uint16_t reason, uint64_t now_mono) {
    OpenFile& o = *o_;
    if (!o.active) return;
    if (!o.prew_queued) {
        // The pre-window never became durable: the file is not publishable.
        if (reason != kCloseReboot) counters_.dropped++;
        abandon_file();
        return;
    }
    if (reason == kClosePostDone && o.enc.has_key() && o.last_frame_t &&
        o.post_end > o.last_frame_t + cfg_.gap_ms) {
        // No frame reached the end of the post window (bus out): say so,
        // rather than let the file look complete up to its end.
        const size_t n = o.enc.encode_gap(o.last_frame_t, (uint32_t)(o.post_end - o.last_frame_t),
                                          kGapNoFrames, frame_buf_);
        // The GAP stands for time up to post_end: past base_end when the
        // window was extended, so running out here truncates the extension
        // (the base window, frames up to the bus loss, is stored).
        o.serving_t = o.post_end > o.base_end ? o.post_end : o.last_frame_t;
        append_bytes(frame_buf_, n, false, false, kWhatGap, now_mono);
        if (!o.active) return;   // the gap could not be stored: the file was closed on error
    }
    flush_chunk();
    FileInfo* f = find_file(o.file_id);
    // One ledger per group, in one write, before the commit.
    if (o.ngroups && (uint32_t)o.nrecords + o.ngroups <= kMaxTripRecords) {
        TripRecord led[kMaxGroups];
        for (uint8_t k = 0; k < o.ngroups; ++k) {
            const OGroup& g = o.groups[k];
            TripRecord& r = led[k];
            r = TripRecord{};
            r.kind = kSlotLedger;
            r.code_idx = g.code;
            r.site = sat16(g.count);
            r.unix_s = g.last_unix;
            r.mono_offset_ms = g.ep_id;
            r.ordinal = sat16(g.dropped);
            seal_slot(&r);
            CodeState& cs = codes_[g.code];
            if (cs.ep_id == g.ep_id && cs.count == g.count && cs.dropped == g.dropped) cs.ledger_dirty = false;
        }
        Op* lo = op_push(kOpWrite, o.sectors[0], kHeadTripOff + o.nrecords * kTripRecordSize, led,
                         (uint16_t)(o.ngroups * kTripRecordSize));
        if (lo) lo->done = kDoneLedger;
        o.nrecords = (uint8_t)(o.nrecords + o.ngroups);
        if (f) f->nrecords = o.nrecords;
    }
    CommitRecord c;
    memset(&c, 0, sizeof(c));
    c.sector_count = o.nsec;
    memcpy(c.sectors, o.sectors, o.nsec * sizeof(uint16_t));
    c.payload_bytes = o.payload_bytes;
    c.frames = o.frames;
    c.gaps = (uint16_t)(o.gaps > 0xFFFF ? 0xFFFF : o.gaps);
    c.markers = (uint16_t)(o.markers > 0xFFFF ? 0xFFFF : o.markers);
    c.end_unix = env_->unix_now();
    c.end_mono_lo = (uint32_t)(now_mono & 0xFFFFFFFFu);
    c.end_mono_hi = (uint32_t)(now_mono >> 32);
    c.close_reason = reason;
    c.payload_crc = o.payload_crc;
    seal_commit(&c);
    op_push(kOpWrite, o.sectors[0], kHeadCommitOff, &c, sizeof(c));
    const uint32_t zero = 0;
    Op* w = op_push(kOpWrite, o.sectors[0], kHeadCommitWordOff, &zero, sizeof(zero));
    if (w) {
        w->done = kDoneCommit;
        w->dur_bytes = o.payload_bytes;
        w->dur_frames = o.frames;
        w->dur_crc = o.payload_crc;
    }
    if (f) {
        f->close_reason = reason;
        f->max_sectors = o.nsec;
    }
    o.active = false;
    roles_dirty_ = true;
}

// Returns true when it made progress.
bool Store::feed_frames(uint64_t now_mono, const TripEvent* next_trip) {
    OpenFile& o = *o_;
    RegFrame& f = *frame_;
    const FrameRing::Read r = ring_->read(o.cursor, &f);
    if (r == FrameRing::Read::Overwritten) {
        // Resume at the oldest frame still held: nothing readable is skipped.
        // If the producer laps it again first, the next read lands here again.
        counters_.ring_overruns++;
        uint32_t c = ring_->oldest();
        if ((int32_t)(c - o.cursor) <= 0) c = o.cursor + 1;
        o.cursor = c;
        o.gap_reason = kGapRingOverrun;
        return true;
    }
    if (r == FrameRing::Read::Busy) return false;   // being rewritten: retry on the next pass
    if (r != FrameRing::Read::Ok) {
        if (o.pre_phase) {
            end_pre(now_mono);
            return true;
        }
        if (next_trip && next_trip->t_mono >= o.post_end) {
            if (!room_for_frame(now_mono)) return false;   // the trailing GAP may need a sector
            close_file(kClosePostDone, now_mono);
            return true;
        }
        if (!next_trip && now_mono >= o.post_end + cfg_.close_grace_ms) {
            if (!room_for_frame(now_mono)) return false;
            close_file(kClosePostDone, now_mono);
            return true;
        }
        return false;
    }
    if (f.t_ms < o.base_mono) {
        o.cursor++;
        return true;
    }
    if (o.pre_phase && f.t_ms >= o.trip_mono) {
        end_pre(now_mono);
        return true;
    }
    if (!o.pre_phase && f.t_ms >= o.post_end) {
        if (!room_for_frame(now_mono)) return false;
        close_file(kClosePostDone, now_mono);
        return true;
    }
    if (!o.pre_phase && next_trip && f.t_ms >= next_trip->t_mono) return false;
    if (!room_for_frame(now_mono)) return false;   // reclaim in progress: retry next pass
    // One frame per min_frame_ms. The bus refresh that produces frames has a
    // few tens of ms of jitter, so a frame up to kFrameJitterMs early still
    // counts: the effective minimum spacing is min_frame_ms - 50 ms (950 ms
    // by default), never two frames from one refresh.
    if (o.last_frame_t && f.t_ms + kFrameJitterMs < o.last_frame_t + cfg_.min_frame_ms) {
        o.cursor++;
        return true;
    }
    append_frame(f, o.pre_phase, now_mono);
    o.cursor++;
    return true;
}

// A peeked trip: frames up to it are fed first. Then, if the open file can
// take it, it is a record there (extending the post window). Otherwise the
// open file closes; with none open, the valve may refuse an open (the trip
// is counted and owed to the ledger); else the capture's space is reserved
// (evicting under the retention rules) and the trip opens a file, or, with
// no eligible space, is counted as unstored_no_space. The decision is made
// on a copy of the code's state at peek and applied for real at pop.
void Store::pump(uint64_t now_mono) {
    for (int iter = 0; iter < 256; ++iter) {
        if (kOpQueue - op_count_ < 8) return;
        TripEvent t;
        const bool have_t = peek_trip(&t);
        if (o_->active && feed_frames(now_mono, have_t ? &t : nullptr)) continue;
        if (!have_t) break;
        peek_state_ = codes_[t.code];
        const Decision d = account(peek_state_, t, false);
        if (o_->active) {
            if (!room_for_frame(now_mono)) break;
            if (fits_as_record(t, d)) {
                pop_trip(&t);
                const Decision real = account(codes_[t.code], t, true);
                OpenFile& o = *o_;
                if (o.pre_phase) end_pre(now_mono);
                const uint64_t cap = o.first_trip + (uint64_t)cfg_.extend_cap_s * 1000;
                uint64_t pe = t.t_mono + (uint64_t)cfg_.post_s * 1000;
                if (pe > cap) pe = cap;
                if (pe > o.post_end) o.post_end = pe;
                add_trip_record(t, real);
                continue;
            }
            close_file(t.t_mono >= o_->post_end ? kClosePostDone : kCloseTripRecordsFull, now_mono);
            continue;
        }
        if (!d.blocked) {
            const Reserve r = reserve(now_mono);
            if (r == Reserve::Wait) break;
            pop_trip(&t);
            const Decision real = account(codes_[t.code], t, true);
            CodeState& cs = codes_[t.code];
            if (r == Reserve::NoSpace) {
                counters_.unstored_no_space++;
                cs.stats.unstored_no_space++;
                cs.unstored_ns++;
                cs.dropped = cs.dropped == UINT32_MAX ? UINT32_MAX : cs.dropped + 1;
                note_unrecorded(t.code);
                if (!cs.logged_window) {
                    cs.logged_window = true;
                    if (!is_pseudo_code(t.code)) env_->on_suppressed(t.site);
                }
                continue;
            }
            cs.last_open = (int64_t)t.t_mono;
            cs.has_open = true;
            if (!open_file(t, real, now_mono)) {
                cs.dropped = cs.dropped == UINT32_MAX ? UINT32_MAX : cs.dropped + 1;
                note_unrecorded(t.code);
            }
            continue;
        }
        pop_trip(&t);
        account(codes_[t.code], t, true);
        CodeState& cs = codes_[t.code];
        counters_.suppressed++;
        cs.stats.suppressed++;
        cs.dropped = cs.dropped == UINT32_MAX ? UINT32_MAX : cs.dropped + 1;
        note_unrecorded(t.code);
        if (!cs.logged_window) {
            cs.logged_window = true;
            if (!is_pseudo_code(t.code)) env_->on_suppressed(t.site);
        }
    }
    OpenFile& o = *o_;
    if (o.active && o.staged && now_mono - o.staged_since >= cfg_.flush_age_ms &&
        kOpQueue - op_count_ >= 8) {
        flush_chunk();
    }
}

uint32_t Store::request_settle() {
    settle_head_ = trip_head_.load(std::memory_order_acquire);
    settle_applied_ = false;
    return ++settle_req_;
}

void Store::settle_step(uint64_t now_mono) {
    if (settle_done_ == settle_req_) return;
    if (!settle_applied_) {
        // Every trip queued before the boundary is handled first, so none of
        // them can reopen or re-extend a capture after the cut.
        if ((int32_t)(trip_tail_.load(std::memory_order_acquire) - settle_head_) < 0) return;
        for (uint8_t c = 0; c < kCodeBuckets; ++c) {
            const CodeStats keep = codes_[c].stats;
            codes_[c] = CodeState{};
            codes_[c].stats = keep;
        }
        if (o_ && o_->active) {
            OpenFile& o = *o_;
            const uint64_t end = now_mono > o.trip_mono ? now_mono : o.trip_mono;
            if (end < o.post_end) o.post_end = end;
        }
        settle_applied_ = true;
    }
    if ((o_ && o_->active) || op_count_ || kill_count_ || verify_.active || stale_pending_) return;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (files_[i].used && files_[i].verify_pending) return;
    }
    settle_done_ = settle_req_;
}

void Store::housekeeping(uint64_t now_mono) {
    if (now_mono - last_expiry_ >= 60000 || !last_expiry_) {
        last_expiry_ = now_mono ? now_mono : 1;
        expire(now_mono);
    }
    ledger_service(now_mono);
    const uint32_t now_unix = env_->unix_now();
    if (!now_unix) return;
    if (!sync_unix_ram_) sync_unix_ram_ = now_unix;
    if (kOpQueue - op_count_ < 8) return;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (!f.used || !f.published || f.open || f.trip_unix || f.first_synced || f.sync_pending) continue;
        if (f.sync_next_slot >= kSyncSlots) {
            f.first_synced = sync_unix_ram_;
            f.sync_ram = true;
            continue;
        }
        SyncRecord sr{};
        sr.unix_s = now_unix;
        sr.boot_id = boot_id_;
        seal_sync(&sr);
        Op* op = op_push(kOpWrite, f.head, kHeadSyncOff + f.sync_next_slot * 16, &sr, sizeof(sr));
        if (op) {
            op->file_id = f.file_id;
            op->done = kDoneSync;
            op->verify = 1;
            op->dur_bytes = now_unix;
            f.sync_pending = true;
        }
        break;   // one stamp per pass
    }
}

uint32_t Store::service(uint64_t now_mono) {
    if (!scanned_) return 1000;
    now_mono_ = now_mono;
    if (!gate_open_) {
        TripEvent t;
        while (pop_trip(&t)) counters_.gate_dropped += 1 + t.drops.n;
        settle_step(now_mono);
        return 1000;
    }
    if (now_mono - last_housekeeping_ >= 1000 || !last_housekeeping_) {
        last_housekeeping_ = now_mono ? now_mono : 1;
        housekeeping(now_mono);
    }
    pump(now_mono);
    stale_step();
    run_one_op();
    verify_step();
    settle_step(now_mono);
    if (op_count_ || kill_count_ || verify_.active || stale_pending_) return 20;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (files_[i].used && files_[i].verify_pending) return 20;
    }
    if (settle_done_ != settle_req_) return 20;
    return 1000;
}

void Store::shutdown(uint64_t now_mono, int max_ops) {
    if (!gate_open_) return;
    if (o_->active) close_file(kCloseReboot, now_mono);
    for (int i = 0; i < max_ops && (op_count_ || kill_count_); ++i) run_one_op();
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------
static void fill_summary(const FileInfo& f, FileSummary* s) {
    s->id = f.file_id;
    s->boot_id = f.boot_id;
    s->code_idx = f.code_idx;
    s->site = f.site;
    s->kind = f.kind;
    s->fmt = f.fmt;
    s->trip_unix = f.trip_unix;
    s->first_synced = f.first_synced;
    s->expiry_unknown = f.sync_ram;
    s->frames = f.prefix_frames;
    s->bytes = f.prefix_bytes;
    s->open = f.open;
    s->complete = f.complete;
    s->damaged = f.damaged;
    s->verified = f.verified;
    s->hard = f.hard;
    s->close_reason = f.close_reason;
    s->pre_s = f.pre_s;
    s->post_s = f.post_s;
    s->sectors = f.max_sectors;
    s->role = f.role;
    s->episode = f.file_id;
    for (uint8_t k = 0; k < f.ngroups; ++k) {
        const Group& g = f.groups[k];
        if (g.code != f.code_idx) continue;
        if (g.flags & kGrpLegacy) s->episode = g.lep;
        else if (!(g.flags & kGrpUntagged) && g.ep_id) s->episode = g.ep_id / kMaxTripRecords;
        break;
    }
    s->newest = f.newest;
    s->nrecords = f.nrecords;
    s->base_mono = f.base_mono;
    s->trip_mono = f.trip_mono;
    s->ngroups = f.ngroups;
    for (uint8_t k = 0; k < kMaxGroups; ++k) {
        s->groups[k] = k < f.ngroups ? static_cast<const GroupSummary&>(f.groups[k]) : GroupSummary{};
    }
    memcpy(s->rec_ord, f.rec_ord, sizeof(s->rec_ord));
    memcpy(s->rec_grp, f.rec_grp, sizeof(s->rec_grp));
    memcpy(s->rec_off, f.rec_off, sizeof(s->rec_off));
}

size_t Store::list(FileSummary* out, size_t max) {
    compute_roles();
    FileInfo** order = order_;
    size_t n = 0;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (files_[i].used && (files_[i].published || files_[i].open)) order[n++] = &files_[i];
    }
    std::sort(order, order + n,
              [](const FileInfo* a, const FileInfo* b) { return a->file_id < b->file_id; });
    size_t k = 0;
    for (size_t i = 0; i < n && k < max; ++i) {
        fill_summary(*order[i], &out[k]);
        if (order[i]->open && o_->active && o_->file_id == order[i]->file_id) {
            out[k].sectors = o_->nsec;
        }
        k++;
    }
    return k;
}

bool Store::summary(uint32_t id, FileSummary* out, Descriptor* desc) {
    compute_roles();
    FileInfo* f = find_file(id);
    if (!f || !(f->published || f->open)) return false;
    fill_summary(*f, out);
    out->sectors = (uint16_t)owned_sectors(*f);
    if (desc) {
        if (!flash_->read(f->head * kSectorSize + kHeadDescOff, desc, sizeof(*desc)) ||
            !descriptor_valid(*desc)) {
            return false;
        }
    }
    return true;
}

Usage Store::usage() const {
    Usage u{};
    u.region_bytes = nsectors_ * kSectorSize;
    for (uint32_t s = 0; s < nsectors_; ++s) {
        const uint8_t st = sec_[s].state;
        if (st == kSecOwned || st == kSecDying || st == kSecBad) u.used_bytes += kSectorSize;
    }
    u.free_bytes = u.region_bytes - u.used_bytes;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        if (files_[i].used && (files_[i].published || files_[i].open)) u.files++;
    }
    return u;
}

Counters Store::counters() const {
    Counters c = counters_;
    c.trip_queue_drops = trip_drops_.load(std::memory_order_relaxed);
    return c;
}

void Store::code_stats(CodeStats* out) const {
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        out[c] = codes_[c].stats;
        out[c].queue_drops = queue_drops_[c].load(std::memory_order_relaxed);
    }
}

size_t Store::unstored(Unstored* out, size_t max) const {
    size_t n = 0;
    for (uint8_t c = 0; c < kCodeBuckets && n < max; ++c) {
        const CodeState& cs = codes_[c];
        if (!cs.ep_valid || cs.has_file || !cs.count) continue;
        out[n++] = Unstored{c, cs.count, cs.first_unix, cs.last_unix, cs.unstored_ns};
    }
    return n;
}

bool Store::dl_begin(uint32_t id, Walk* w) {
    FileInfo* f = find_file(id);
    if (!f || !(f->published || f->open)) return false;
    walk_init(w, *f);
    w->bounded = true;
    w->limit_bytes = f->prefix_bytes;
    return true;
}

Store::Step Store::dl_next(Walk* w, uint8_t* buf, uint16_t* len, uint8_t* flags) {
    FileInfo* f = find_file(w->file_id);
    if (!f) return Step::Gone;
    w->limit_bytes = f->prefix_bytes;
    w->max_sectors = f->open && o_->active && o_->file_id == f->file_id ? o_->nsec : f->max_sectors;
    if (w->bytes >= w->limit_bytes) return Step::End;
    const Step s = walk_step(w, buf, len, flags);
    if (s == Step::ReadError) return s;   // nothing learned about the file
    if (s == Step::Fail || (s == Step::End && w->bytes < w->limit_bytes)) {
        // Bit rot since the scan: shorten the prefix so the list agrees.
        f->prefix_bytes = w->bytes;
        f->prefix_frames = w->frames;
        f->damaged = true;
        f->complete = false;
        f->verified = false;
        roles_dirty_ = true;
        return Step::Fail;
    }
    return s;
}

}  // namespace fc
