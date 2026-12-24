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

CodeKeys* key_for(FileInfo* f, uint8_t c) {
    for (uint8_t k = 0; k < f->nkeys; ++k) {
        if (f->keys[k].code == c) return &f->keys[k];
    }
    return nullptr;
}

const CodeKeys* key_for(const FileInfo* f, uint8_t c) { return key_for(const_cast<FileInfo*>(f), c); }

// A file with no key for a code (more than kMaxCodeKeys codes) is a
// one-file episode of that code.
uint8_t code_role(const FileInfo* f, uint8_t c) {
    const CodeKeys* ck = key_for(f, c);
    return ck ? ck->role : (uint8_t)(kEpisodeFirst | kEpisodeLatest);
}

bool within_quiet(const Key& prev_last, const Key& next_first, uint32_t quiet_s) {
    return comparable(prev_last, next_first) && next_first.ms >= prev_last.ms &&
           next_first.ms - prev_last.ms < (uint64_t)quiet_s * 1000ull;
}

bool by_id(const FileInfo* a, const FileInfo* b) { return a->file_id < b->file_id; }

}  // namespace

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
    order_ = static_cast<FileInfo**>(alloc(sizeof(FileInfo*) * kMaxFiles));
    ids_ = static_cast<uint32_t*>(alloc(sizeof(uint32_t) * kMaxFiles));
    lim_ = static_cast<LimRec*>(alloc(sizeof(LimRec) * kLimRecs));
    if (!sec_ || !files_ || !ops_ || !done_op_ || !kills_ || !om || !frame_ || !frame_buf_ || !scratch_ || !wm ||
        !order_ || !ids_ || !lim_) {
        return false;
    }
    kill_cap_ = nsectors_ + 2 * kMaxFiles;
    o_ = new (om) OpenFile();
    scan_walk_ = new (wm) Walk();
    for (uint32_t i = 0; i < nsectors_; ++i) sec_[i] = SecInfo{};
    for (size_t i = 0; i < kMaxFiles; ++i) files_[i] = FileInfo{};
    return true;
}

void Store::open_gate(uint64_t now_mono) {
    if (gate_open_ || !scanned_ || !scan_ok_) return;
    gate_open_ = true;
    gate_open_mono_ = now_mono;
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
            return &files_[i];
        }
    }
    return nullptr;
}

void Store::free_file(FileInfo* f) {
    *f = FileInfo{};
    roles_dirty_ = true;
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

void Store::note_record(FileInfo* f, const TripRecord& r) {
    const uint8_t c = r.code_idx < kCodeBuckets ? r.code_idx : (uint8_t)(kCodeBuckets - 1);
    f->codes |= 1ull << c;
    const Key k = record_key(*f, r);
    for (uint8_t i = 0; i < f->nkeys; ++i) {
        if (f->keys[i].code == c) {
            f->keys[i].last = k;
            roles_dirty_ = true;
            return;
        }
    }
    if (f->nkeys < kMaxCodeKeys) {
        f->keys[f->nkeys].code = c;
        f->keys[f->nkeys].first = k;
        f->keys[f->nkeys].last = k;
        f->nkeys++;
    } else {
        f->overflow = true;
    }
    roles_dirty_ = true;
}

// Episodes are per code: the files holding a record of code c, in id order,
// split wherever the gap from one file's last c record to the next file's
// first c record is quiet_s or more (or the keys are not comparable). From
// stored files only (no clock). For each file and code this sets the role
// (first/latest), the episode id (its first file's id), whether the episode
// is protected (holds c's newest published file or an open file) and whether
// deleting the file would keep the episode in one piece.
void Store::compute_roles() {
    if (!roles_dirty_) return;
    roles_dirty_ = false;
    FileInfo** order = order_;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        f.role = 0;
        f.newest = false;
        for (uint8_t k = 0; k < f.nkeys; ++k) {
            f.keys[k].role = 0;
            f.keys[k].prot = false;
            f.keys[k].mid_ok = false;
            f.keys[k].episode = f.file_id;
        }
        if (f.used && f.overflow) f.role = kEpisodeFirst | kEpisodeLatest;
    }
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        size_t n = 0;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            FileInfo& f = files_[i];
            if (f.used && (f.published || f.open) && (f.codes >> c) & 1ull) order[n++] = &f;
        }
        if (!n) continue;
        std::sort(order, order + n, by_id);
        size_t newest = n;
        for (size_t i = n; i-- > 0;) {
            if (order[i]->published) {
                newest = i;
                order[i]->newest = true;
                break;
            }
        }
        size_t start = 0;
        for (size_t i = 1; i <= n; ++i) {
            if (i < n) {
                const CodeKeys* a = key_for(order[i - 1], c);
                const CodeKeys* b = key_for(order[i], c);
                if (a && b && within_quiet(a->last, b->first, cfg_.quiet_s)) continue;
            }
            // Episode [start, i).
            bool prot = false;
            for (size_t k = start; k < i; ++k) prot |= k == newest || order[k]->open;
            for (size_t k = start; k < i; ++k) {
                const uint8_t r = (uint8_t)((k == start ? kEpisodeFirst : 0) | (k + 1 == i ? kEpisodeLatest : 0));
                order[k]->role |= r;
                CodeKeys* ck = key_for(order[k], c);
                if (!ck) continue;
                ck->role = r;
                ck->prot = prot;
                ck->episode = order[start]->file_id;
                if (!r) {
                    const CodeKeys* a = key_for(order[k - 1], c);
                    const CodeKeys* b = key_for(order[k + 1], c);
                    ck->mid_ok = a && b && within_quiet(a->last, b->first, cfg_.quiet_s);
                }
            }
            start = i;
        }
    }
}

// ---------------------------------------------------------------------------
// Deletion, expiry, eviction, allocation
// ---------------------------------------------------------------------------
void Store::push_kill(uint16_t sector, uint8_t what, uint32_t file_id) {
    if (kill_count_ >= kill_cap_) return;   // cannot happen: one entry per sector + 2 per file
    kills_[(kill_head_ + kill_count_) % kill_cap_] = Kill{sector, what, file_id};
    kill_count_++;
}

void Store::delete_file(FileInfo* f) {
    // Tomb first, then the head's identity, then every data sector's: an
    // interrupted delete can only leave orphans, never a live-looking file.
    // Its sectors stay Dying (not reusable) until run_kill() has made the
    // deletion durable.
    const uint32_t id = f->file_id;
    drop_ops_for(id);
    push_kill(f->head, kKillTomb, id);
    push_kill(f->head, kKillZeroHead, id);
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecOwned && sec_[s].file_id == id) {
            if (s != f->head) push_kill((uint16_t)s, kKillZero, id);
            sec_[s].state = kSecDying;
        }
    }
    free_file(f);
}

bool Store::expire(uint64_t now_mono) {
    (void)now_mono;
    const uint32_t now_unix = env_->unix_now();
    if (!now_unix) return false;
    bool any = false;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (!f.used || f.open || !f.published) continue;
        const uint32_t since = f.trip_unix ? f.trip_unix : f.first_synced;
        if (!since || now_unix < since) continue;
        if (now_unix - since >= cfg_.expiry_s) {
            delete_file(&f);
            counters_.expired++;
            any = true;
        }
    }
    return any;
}

bool Store::evict_one(uint64_t now_mono) {
    if (expire(now_mono)) return true;
    compute_roles();
    // Mid-episode files: inside an episode of every code they hold (never
    // first or latest), not the newest of any code, not open, and removable
    // without splitting any of those episodes.
    FileInfo* best = nullptr;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (!f.used || f.open || !f.published || f.newest || f.role) continue;
        bool ok = true;
        for (uint8_t c = 0; c < kCodeBuckets && ok; ++c) {
            if (!((f.codes >> c) & 1ull)) continue;
            const CodeKeys* ck = key_for(&f, c);
            ok = ck && ck->mid_ok;
        }
        if (ok && (!best || f.file_id < best->file_id)) best = &f;
    }
    if (best) {
        delete_file(best);
        counters_.early_evictions++;
        return true;
    }
    // The oldest whole episode of some code, if it is unprotected and none of
    // its files belongs to another code's protected episode (deleting it
    // must not cut into an episode that holds a newest or open file).
    FileInfo** order = order_;
    uint32_t best_first = 0;
    uint8_t best_code = 0xFF;
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        size_t n = 0;
        for (size_t i = 0; i < kMaxFiles; ++i) {
            FileInfo& f = files_[i];
            if (f.used && (f.published || f.open) && (f.codes >> c) & 1ull) order[n++] = &f;
        }
        if (!n) continue;
        std::sort(order, order + n, by_id);
        size_t start = 0;
        for (size_t i = 1; i <= n; ++i) {
            if (i < n && !(code_role(order[i], c) & kEpisodeFirst)) continue;
            bool ok = true;
            for (size_t k = start; k < i && ok; ++k) {
                const FileInfo* m = order[k];
                if (m->open || !m->published) ok = false;
                for (uint8_t d = 0; d < kCodeBuckets && ok; ++d) {
                    if (!((m->codes >> d) & 1ull)) continue;
                    const CodeKeys* dk = key_for(m, d);
                    if (dk ? dk->prot : (m->newest || m->open)) ok = false;
                }
            }
            if (ok && (best_code == 0xFF || order[start]->file_id < best_first)) {
                best_code = c;
                best_first = order[start]->file_id;
            }
            start = i;
        }
    }
    if (best_code == 0xFF) return false;
    // Collect the chosen episode's ids, then delete them.
    uint32_t* ids = ids_;
    size_t n = 0, len = 0;
    for (size_t i = 0; i < kMaxFiles; ++i) {
        FileInfo& f = files_[i];
        if (f.used && (f.published || f.open) && (f.codes >> best_code) & 1ull) order[n++] = &f;
    }
    std::sort(order, order + n, by_id);
    bool in = false;
    for (size_t i = 0; i < n; ++i) {
        if (order[i]->file_id == best_first) in = true;
        else if (in && (code_role(order[i], best_code) & kEpisodeFirst)) break;
        if (in) ids[len++] = order[i]->file_id;
    }
    for (size_t k = 0; k < len; ++k) {
        FileInfo* f = find_file(ids[k]);
        if (f) {
            delete_file(f);
            counters_.early_evictions++;
        }
    }
    return true;
}

// Takes a free sector (erased, or dirty with its erase queued) or fails; it
// never evicts. Callers make room first with reclaim_ready() / room_for_frame().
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

bool Store::sector_available() const {
    for (uint32_t s = 0; s < nsectors_; ++s) {
        if (sec_[s].state == kSecErased || sec_[s].state == kSecDirty) return true;
    }
    return false;
}

// Reclaim is spread over writer passes: alloc_sector() never evicts or runs
// kills itself. A caller that will need a sector asks here first; false means
// "wait": the kill queue is draining (one small write per service() pass, the
// same budget as any other op) and the caller retries on a later pass. At
// most one file is evicted per call and kMaxReclaimEvictions per allocation,
// so failing invalidations cannot cascade through the store in one pass or
// one episode. When nothing can be reclaimed it answers true and the
// allocation fails as "no space", as before.
bool Store::reclaim_ready(uint64_t now_mono) {
    if (sector_available()) {
        reclaim_evictions_ = 0;
        return true;
    }
    if (kill_count_) {
        counters_.reclaim_waits++;
        return false;
    }
    if (reclaim_evictions_ < kMaxReclaimEvictions && evict_one(now_mono)) {
        reclaim_evictions_++;
        if (sector_available()) return true;
        counters_.reclaim_waits++;
        return false;
    }
    return true;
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
// Verified-prefix walk (scan, download)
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
    f->code_idx = d.code_idx < kCodeBuckets ? d.code_idx : (uint8_t)(kCodeBuckets - 1);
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

    for (uint32_t i = 0; i < kMaxTripRecords; ++i) {
        TripRecord r;
        memcpy(&r, head + kHeadTripOff + i * kTripRecordSize, sizeof(r));
        if (record_erased(&r, sizeof(r))) break;
        if (trip_valid(r)) note_record(f, r);
        f->nrecords = (uint8_t)(i + 1);
    }

    Walk* w = scan_walk_;
    bool list_ok = true;
    if (committed) {
        f->max_sectors = c.sector_count;
        if (c.sector_count == 0 || c.sector_count > kMaxFileSectors || c.sectors[0] != s) {
            list_ok = false;
            f->max_sectors = 0;
        }
        for (uint16_t i = 1; i < c.sector_count && list_ok; ++i) {
            bool dup = false;
            const int at = sector_of(f->file_id, i, &dup);
            if (dup || at < 0 || (uint32_t)at >= nsectors_ || (uint16_t)at != c.sectors[i]) {
                f->max_sectors = i;
                list_ok = false;
            }
        }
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
        f->close_reason = c.close_reason;
        f->damaged = !intact;
        f->complete = intact && c.close_reason == kClosePostDone;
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
    const uint32_t now_unix = env_->unix_now();
    if (now_unix) rebuild_limiter(now_mono, now_unix);
    roles_dirty_ = true;
    compute_roles();
    scanned_ = true;
}

// The limiter from synced trip records (stated limits: unsynced boots start
// empty; starts that never wrote a head are not restored).
void Store::rebuild_limiter(uint64_t now_mono, uint32_t now_unix) {
    using Rec = LimRec;
    const size_t cap = kLimRecs;
    Rec* recs = lim_;
    size_t n = 0;
    // Every record of every published file (the array holds the region's
    // maximum), so the result does not depend on the order of the index.
    for (size_t i = 0; i < kMaxFiles && n < cap; ++i) {
        const FileInfo& f = files_[i];
        if (!f.used || !f.published) continue;
        if (!flash_->read(f.head * kSectorSize + kHeadTripOff, scratch_, kMaxTripRecords * kTripRecordSize)) {
            counters_.read_errors++;
            scan_ok_ = false;
            continue;
        }
        for (uint32_t k = 0; k < kMaxTripRecords && n < cap; ++k) {
            TripRecord r;
            memcpy(&r, scratch_ + k * kTripRecordSize, sizeof(r));
            if (record_erased(&r, sizeof(r))) break;
            if (!trip_valid(r) || !r.unix_s || r.unix_s > now_unix) continue;
            recs[n++] = Rec{r.unix_s, (uint8_t)(r.code_idx < kCodeBuckets ? r.code_idx : kCodeBuckets - 1),
                            r.kind, f.kind, 0};
        }
    }
    std::sort(recs, recs + n, [](const Rec& a, const Rec& b) { return a.unix_s < b.unix_s; });
    auto to_mono = [&](uint32_t u) { return (int64_t)now_mono - (int64_t)(now_unix - u) * 1000; };
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        CodeState& cs = codes_[c];
        cs = CodeState{};
        bool latched = false;
        bool have_prev = false;
        uint32_t prev = 0;
        for (size_t i = 0; i < n; ++i) {
            const Rec& r = recs[i];
            if (r.code != c) continue;
            if (have_prev && r.unix_s - prev >= cfg_.quiet_s) latched = false;
            if (r.kind == kTripTrigger && r.file_kind == kFileSummary) latched = true;
            if (r.kind == kTripTrigger && r.file_kind == kFileFull &&
                now_unix - r.unix_s < cfg_.rate_window_s) {
                if (cs.nstarts == 4) {
                    memmove(&cs.starts[0], &cs.starts[1], sizeof(cs.starts[0]) * 3);
                    cs.nstarts = 3;
                }
                cs.starts[cs.nstarts++] = to_mono(r.unix_s);
            }
            prev = r.unix_s;
            have_prev = true;
        }
        if (have_prev) {
            cs.has_last = true;
            cs.last_trip = to_mono(prev);
            cs.latched = latched && now_unix - prev < cfg_.quiet_s;
        }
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

void Store::drop_ops_for(uint32_t file_id) {
    for (size_t i = 0; i < op_count_; ++i) {
        Op& op = ops_[(op_head_ + i) % kOpQueue];
        if (op.file_id == file_id && op.type != kOpErase) op.type = 0;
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

void Store::op_complete(const Op& op, bool ok) {
    FileInfo* f = op.file_id ? find_file(op.file_id) : nullptr;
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
            f->prefix_bytes = op.dur_bytes;
            f->prefix_frames = op.dur_frames;
            f->complete = f->close_reason == kClosePostDone;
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
// Trips (lock-free single producer)
// ---------------------------------------------------------------------------
void Store::trip(uint16_t site, uint64_t t_mono, uint32_t unix_s) {
    const uint32_t h = trip_head_.load(std::memory_order_relaxed);
    const uint32_t t = trip_tail_.load(std::memory_order_acquire);
    if (h - t >= kTripQueue) {
        trip_drops_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    trips_[h % kTripQueue] = TripEvent{site, unix_s, t_mono};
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
    trip_tail_.store(trip_tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------
void Store::touch_latch(uint8_t code, uint64_t t) {
    CodeState& cs = codes_[code];
    if (cs.latched && cs.has_last && (int64_t)t - cs.last_trip >= (int64_t)cfg_.quiet_s * 1000) {
        cs.latched = false;
    }
    cs.last_trip = (int64_t)t;
    cs.has_last = true;
}

bool Store::open_file(uint8_t kind, const TripEvent& t, uint64_t now_mono) {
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
    const uint64_t pre_ms = (uint64_t)(kind == kFileFull ? cfg_.pre_s : cfg_.summary_pre_s) * 1000;
    const uint64_t post_ms = (uint64_t)(kind == kFileFull ? cfg_.post_s : cfg_.summary_post_s) * 1000;
    uint64_t pre_start = t.t_mono > pre_ms ? t.t_mono - pre_ms : 0;
    if (pre_start < gate_open_mono_) pre_start = gate_open_mono_;
    if (pre_start > t.t_mono) pre_start = t.t_mono;
    uint32_t seq = ring_->oldest();
    const uint32_t head = ring_->head();
    for (; seq != head; ++seq) {
        uint64_t ft = 0;
        if (ring_->time_of(seq, &ft) && ft >= pre_start) break;
    }
    const uint8_t code = env_->code_idx(t.site) < kCodeBuckets ? env_->code_idx(t.site)
                                                                 : (uint8_t)(kCodeBuckets - 1);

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
    hd.d.kind = kind;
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
    seal_descriptor(&hd.d);

    o.active = true;
    o.pre_phase = true;
    o.prew_queued = false;
    o.kind = kind;
    o.code = code;
    o.site = t.site;
    o.nrecords = 0;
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
    o.post_end = t.t_mono + post_ms;
    if (kind == kFileFull && o.post_end > o.first_trip + (uint64_t)cfg_.extend_cap_s * 1000) {
        o.post_end = o.first_trip + (uint64_t)cfg_.extend_cap_s * 1000;
    }
    o.staged_since = now_mono;
    o.last_frame_t = 0;
    o.gap_reason = 0;
    o.enc.reset(pre_start, cfg_.keyframe_s * 1000);
    ring_->take_pending_gap();

    Op* op = op_push(kOpWrite, (uint16_t)s, 0, &hd, sizeof(hd));
    if (op) op->done = kDoneHead;
    sec_[s] = SecInfo{kSecOwned, kKindHead, 0, id};

    f->boot_id = boot_id_;
    f->kind = kind;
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
    add_record(kTripTrigger, t);
    roles_dirty_ = true;
    return true;
}

bool Store::add_record(uint8_t kind, const TripEvent& t) {
    OpenFile& o = *o_;
    if (!o.active || o.nrecords >= kMaxTripRecords) return false;
    FileInfo* f = find_file(o.file_id);
    TripRecord r{};
    r.kind = kind;
    r.code_idx = env_->code_idx(t.site) < kCodeBuckets ? env_->code_idx(t.site) : (uint8_t)(kCodeBuckets - 1);
    r.site = t.site;
    r.unix_s = t.unix_s;
    r.mono_offset_ms = (uint32_t)(t.t_mono > o.base_mono ? t.t_mono - o.base_mono : 0);
    seal_trip(&r);
    op_push(kOpWrite, o.sectors[0], kHeadTripOff + o.nrecords * kTripRecordSize, &r, sizeof(r));
    o.nrecords++;
    if (f) {
        f->nrecords = o.nrecords;
        note_record(f, r);
    }
    if (kind != kTripTrigger && o.enc.has_key()) {
        const size_t n = o.enc.encode_trip(t.t_mono, kind, t.site, frame_buf_);
        append_bytes(frame_buf_, n, false, false, kWhatMark, 0);
    }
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
            close_file(kCloseNoSpace, now_mono);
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

void Store::abandon_file() {
    OpenFile& o = *o_;
    if (!o.active) return;
    drop_ops_for(o.file_id);
    FileInfo* f = find_file(o.file_id);
    o.active = false;
    if (f) delete_file(f);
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
        append_bytes(frame_buf_, n, false, false, kWhatGap, now_mono);
        if (!o.active) return;   // the gap could not be stored: the file was closed on error
    }
    flush_chunk();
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
    }
    FileInfo* f = find_file(o.file_id);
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

void Store::handle_trip(const TripEvent& t, uint64_t now_mono) {
    OpenFile& o = *o_;
    const uint8_t c = env_->code_idx(t.site) < kCodeBuckets ? env_->code_idx(t.site)
                                                              : (uint8_t)(kCodeBuckets - 1);
    if (o.active && t.t_mono >= o.post_end) close_file(kClosePostDone, now_mono);
    if (o.active && o.nrecords >= kMaxTripRecords) close_file(kCloseTripRecordsFull, now_mono);
    if (o.active) {
        if (o.pre_phase) end_pre(now_mono);
        if (o.kind == kFileFull) {
            const uint64_t cap = o.first_trip + (uint64_t)cfg_.extend_cap_s * 1000;
            uint64_t pe = t.t_mono + (uint64_t)cfg_.post_s * 1000;
            if (pe > cap) pe = cap;
            if (pe > o.post_end) o.post_end = pe;
            add_record(c == o.code ? kTripExtend : kTripMarker, t);
        } else {
            add_record(codes_[c].latched ? kTripSuppressed : kTripMarker, t);
        }
        touch_latch(c, t.t_mono);
        return;
    }
    touch_latch(c, t.t_mono);
    CodeState& cs = codes_[c];
    if (cs.latched) {
        counters_.suppressed++;
        return;
    }
    const int64_t window = (int64_t)cfg_.rate_window_s * 1000;
    uint8_t keep = 0;
    for (uint8_t i = 0; i < cs.nstarts; ++i) {
        if ((int64_t)t.t_mono - cs.starts[i] < window) cs.starts[keep++] = cs.starts[i];
    }
    cs.nstarts = keep;
    if (cs.nstarts >= cfg_.max_full_starts) {
        cs.latched = true;
        counters_.suppressed++;
        env_->on_suppressed(t.site);
        open_file(kFileSummary, t, now_mono);
        return;
    }
    if (cs.nstarts == 4) {
        memmove(&cs.starts[0], &cs.starts[1], sizeof(cs.starts[0]) * 3);
        cs.nstarts = 3;
    }
    cs.starts[cs.nstarts++] = (int64_t)t.t_mono;   // counted before the open
    open_file(kFileFull, t, now_mono);
}

void Store::pump(uint64_t now_mono) {
    for (int iter = 0; iter < 256; ++iter) {
        if (kOpQueue - op_count_ < 8) return;
        TripEvent t;
        const bool have_t = peek_trip(&t);
        if (o_->active && feed_frames(now_mono, have_t ? &t : nullptr)) continue;
        if (have_t) {
            // A trip opens a file (needs a sector) or adds a record, and maybe
            // a trailing GAP, to the open one: wait while space is reclaimed.
            const bool opens = !o_->active || t.t_mono >= o_->post_end || o_->nrecords >= kMaxTripRecords;
            if (o_->active && !room_for_frame(now_mono)) break;
            if (opens && !reclaim_ready(now_mono)) break;
            pop_trip(&t);
            handle_trip(t, now_mono);
            continue;
        }
        break;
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
        for (uint8_t c = 0; c < kCodeBuckets; ++c) codes_[c] = CodeState{};
        if (o_ && o_->active) {
            OpenFile& o = *o_;
            const uint64_t end = now_mono > o.trip_mono ? now_mono : o.trip_mono;
            if (end < o.post_end) o.post_end = end;
        }
        settle_applied_ = true;
    }
    if ((o_ && o_->active) || op_count_ || kill_count_) return;
    settle_done_ = settle_req_;
}

void Store::housekeeping(uint64_t now_mono) {
    for (uint8_t c = 0; c < kCodeBuckets; ++c) {
        CodeState& cs = codes_[c];
        if (cs.latched && cs.has_last && (int64_t)now_mono - cs.last_trip >= (int64_t)cfg_.quiet_s * 1000) {
            cs.latched = false;
        }
    }
    if (now_mono - last_expiry_ >= 60000 || !last_expiry_) {
        last_expiry_ = now_mono ? now_mono : 1;
        expire(now_mono);
    }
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
    if (!gate_open_) {
        TripEvent t;
        while (pop_trip(&t)) counters_.gate_dropped++;
        settle_step(now_mono);
        return 1000;
    }
    if (now_mono - last_housekeeping_ >= 1000 || !last_housekeeping_) {
        last_housekeeping_ = now_mono ? now_mono : 1;
        housekeeping(now_mono);
    }
    pump(now_mono);
    run_one_op();
    settle_step(now_mono);
    if (op_count_ || kill_count_) return 20;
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
    s->trip_unix = f.trip_unix;
    s->first_synced = f.first_synced;
    s->expiry_unknown = f.sync_ram;
    s->frames = f.prefix_frames;
    s->bytes = f.prefix_bytes;
    s->open = f.open;
    s->complete = f.complete;
    s->damaged = f.damaged;
    s->close_reason = f.close_reason;
    s->pre_s = f.pre_s;
    s->post_s = f.post_s;
    s->sectors = f.max_sectors;
    s->role = f.role;
    const CodeKeys* ck = key_for(&f, f.code_idx);
    s->episode = ck ? ck->episode : f.file_id;
    s->newest = f.newest;
    s->nrecords = f.nrecords;
    s->base_mono = f.base_mono;
    s->trip_mono = f.trip_mono;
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
        return Step::Fail;
    }
    return s;
}

}  // namespace fc
