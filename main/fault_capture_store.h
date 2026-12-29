/*
 * Fault capture store: the capture region's index, allocator, writer state
 * machine, retention (onset + rolling latest per episode), eviction and
 * recovery. Pure C++ over two small interfaces (Flash, Env) so every rule
 * runs in the host tests, including power cuts at every flash operation.
 *
 * Threading: not thread-safe. fault_capture.cpp serialises service(), the
 * list and each download step under one mutex. The only lock-free entry
 * point is trip(), which the state task calls (single producer at a time,
 * serialised by the heat pump state lock).
 *
 * Flash budget: service() performs at most ONE flash write or erase per call
 * (an erase, one header/record write, or one chunk write of <= 4 KiB), so the
 * writer task never holds the flash for long. A pending verification also
 * reads at most one chunk per call.
 *
 * Retention (#449), per code and episode (trips of one code with gaps under
 * quiet_s): the files holding trips 1..onset_n of the episode ("onset") and
 * the newest verified-complete other file ("latest") are kept; an older
 * latest is deleted only after its replacement has been read back from flash
 * and verified. Each file records, per (code, episode) it holds, an episode
 * tag, every trip's ordinal and a ledger (trip count, last trip, trips not
 * recorded). Design: issue #449; API: docs/openapi.yaml (fault captures).
 */
#pragma once

#include "fault_capture_format.h"
#include "fault_capture_ring.h"

#include <atomic>
#include <stddef.h>
#include <stdint.h>

namespace fc {

class Flash {
public:
    virtual ~Flash() = default;
    // Offsets are relative to the capture region.
    virtual bool read(uint32_t off, void* dst, size_t n) = 0;
    virtual bool write(uint32_t off, const void* src, size_t n) = 0;
    virtual bool erase_sector(uint32_t sector) = 0;
};

// Why a file was deleted (Env::on_delete).
enum DeleteReason : uint8_t {
    kDelExpired = 1,     // older than expiry_s
    kDelEvicted = 2,     // made room for a new capture
    kDelStale = 3,       // superseded latest (or other) file of an episode
    kDelAbandoned = 4,   // never published (pre-window not durable)
};

class Env {
public:
    virtual ~Env() = default;
    virtual uint32_t unix_now() = 0;                 // 0 while the clock is not synced
    virtual uint32_t load_next_id() = 0;             // NVS fc/next_id, 0 if absent
    virtual bool store_next_id(uint32_t next) = 0;   // durable before returning
    // Bucket of a site: < kCodeBuckets. Called from the producer too (pure).
    virtual uint8_t code_idx(uint16_t site) = 0;
    virtual void on_suppressed(uint16_t site) { (void)site; }
    virtual void on_delete(uint32_t id, uint8_t why) { (void)id; (void)why; }
    virtual const char* fw_version() { return ""; }
    // Serialises trip() callers: the trip queue has a single-producer
    // design, and several tasks report trips (the bus poll task, the demo
    // task, the HTTP demo path). Held only for trip()'s few stores.
    virtual void producer_lock() {}
    virtual void producer_unlock() {}
};

// Buckets: one per MaconFaultId (0..31), Unknown, and three state-change
// pseudo-codes (provisional: their registers are unverified, #449). Freeze
// protection is no longer triggered (#454) but stays defined so 3.17.x
// captures on flash still list, decode and expire.
constexpr uint8_t kCodeUnknown = 32;
constexpr uint8_t kCodeLockoutSet = 33;
constexpr uint8_t kCodeLockoutCleared = 34;
constexpr uint8_t kCodeFreezeProtection = 35;
constexpr uint8_t kCodeBuckets = 36;
constexpr uint16_t kSiteLockoutSet = 0x8001;
constexpr uint16_t kSiteLockoutCleared = 0x8002;
constexpr uint16_t kSiteFreezeProtection = 0x8003;
// Pseudo-code bucket for a site, or 0xFF when the site is not one.
inline uint8_t pseudo_code_idx(uint16_t site) {
    switch (site) {
        case kSiteLockoutSet: return kCodeLockoutSet;
        case kSiteLockoutCleared: return kCodeLockoutCleared;
        case kSiteFreezeProtection: return kCodeFreezeProtection;
        default: return 0xFF;
    }
}
// Pseudo-codes are capture-store records only: their registers are
// unverified, so they never produce a user event (no suppressed or no-space
// event either). They show only in the capture API, its ledger and counters,
// and tools/fault_capture.py.
inline bool is_pseudo_code(uint8_t idx) {
    return idx >= kCodeLockoutSet && idx <= kCodeFreezeProtection;
}
// The one site -> name lookup for the pseudo-codes (API / tool `code`).
struct PseudoCode {
    uint16_t site;
    uint8_t idx;
    const char* code;
};
constexpr PseudoCode kPseudoCodes[] = {
    {kSiteLockoutSet, kCodeLockoutSet, "lockout_set"},
    {kSiteLockoutCleared, kCodeLockoutCleared, "lockout_cleared"},
    {kSiteFreezeProtection, kCodeFreezeProtection, "freeze_protection"},
};
inline const PseudoCode* pseudo_code_for_site(uint16_t site) {
    for (const PseudoCode& p : kPseudoCodes)
        if (p.site == site) return &p;
    return nullptr;
}
inline const PseudoCode* pseudo_code_for_idx(uint8_t idx) {
    for (const PseudoCode& p : kPseudoCodes)
        if (p.idx == idx) return &p;
    return nullptr;
}

constexpr size_t kMaxFiles = 256;
constexpr size_t kMaxGroups = 8;             // (code, episode) groups per file
constexpr size_t kOpQueue = 16;
// Trip queue: a code with a trip already pending is admitted only while the
// queue holds fewer than kTripQueueShared, so the rest stays for other codes:
// 28 + 35 other buckets = 63 < 64, every bucket always gets a slot.
constexpr size_t kTripQueue = 64;
constexpr size_t kTripQueueShared = 28;
static_assert(kTripQueueShared + (kCodeBuckets - 1) <= kTripQueue, "a slot for every code");
constexpr uint32_t kMinFrameIntervalMs = 1000;
constexpr uint32_t kFrameJitterMs = 50;
// Evictions that freed nothing (their kills failed) one reservation or one
// in-file sector allocation may make before giving up; failing kills would
// otherwise cascade through the store. Evictions that free space are not
// limited: each removes a file, so a reservation ends once the eligible
// files run out.
constexpr uint8_t kMaxReserveStalls = 4;
constexpr uint8_t kMaxReclaimStalls = 4;

struct Config {
    uint32_t pre_s = 300;
    uint32_t post_s = 300;
    uint32_t keyframe_s = 60;
    uint32_t min_frame_ms = kMinFrameIntervalMs;
    uint32_t extend_cap_s = 1800;        // post window ends <= first trip + this
    uint32_t quiet_s = 3600;             // an episode ends after this long with no trip
    uint32_t expiry_s = 14 * 86400;
    uint32_t gap_ms = 3000;              // longer frame spacing is written as a GAP
    uint32_t close_grace_ms = 3000;      // close this long after post_end with no frame
    uint32_t flush_bytes = 1024;
    uint32_t flush_age_ms = 10000;
    uint32_t onset_n = 3;                // trips 1..onset_n of an episode are kept
    // Safety valve: past valve_trips_per_h trips of one code in the hour
    // window, that code opens at most one capture per valve_gap_s.
    uint32_t valve_trips_per_h = 60;
    uint32_t valve_gap_s = 3600;
    uint32_t valve_window_s = 3600;
    uint32_t ledger_gap_s = 60;          // late ledger appends: at most one per code per this
};

// Sectors a capture of the base window (pre + post, no extension) can need
// at worst: every frame a KEY with a GAP, in its own chunks, and one
// append's worth wasted at the end of each sector. Opening a capture waits
// (evicting under the retention rules) until this many sectors are free.
uint16_t base_sectors(const Config& cfg);

struct Counters {
    uint32_t opened = 0;
    uint32_t early_evictions = 0;
    uint32_t expired = 0;
    uint32_t dropped = 0;                // starts that never published (errors)
    uint32_t suppressed = 0;             // trips the valve kept from opening a capture
    uint32_t gate_dropped = 0;
    uint32_t ring_overruns = 0;
    uint32_t trip_queue_drops = 0;
    uint32_t op_errors = 0;
    uint32_t read_errors = 0;            // flash reads that failed (scan, walk)
    uint32_t region_ops = 0;             // writes + erases issued to the region
    uint32_t reclaim_waits = 0;          // writer passes that waited for reclaimed space
    uint32_t unstored_no_space = 0;      // trips with no room without breaking protection
    uint32_t truncated_no_space = 0;     // extensions cut short (closed complete)
    uint32_t unattributed_drops = 0;     // queue drops in runs spanning >= quiet_s
    uint32_t episodes_uncaptured = 0;    // episodes that ended with no file
    uint32_t stale_deleted = 0;          // superseded latest/other files
    uint32_t ledger_appends = 0;         // late ledger records written
    uint32_t orphan_ledgers = 0;         // scan: ledgers with no matching tag
    uint32_t verified = 0;               // closes read back intact
    uint32_t verify_failures = 0;        // closes that did not read back intact
};

// Per code (bucket) counters.
struct CodeStats {
    uint32_t suppressed;
    uint32_t unstored_no_space;
    uint32_t unattributed_drops;
    uint32_t queue_drops;
    uint32_t episodes_uncaptured;
    uint32_t truncated_no_space;
};

// The newest episode of a code when no file holds it (RAM only, lost at a
// reboot): its trips are counted nowhere else.
struct Unstored {
    uint8_t code;
    uint32_t trips;
    uint32_t first_unix;
    uint32_t last_unix;
    uint32_t unstored_no_space;
};

// Per-group role (file-level: the strongest of its groups).
enum : uint8_t { kRoleNone = 0, kRoleOnset = 1, kRoleLatest = 2, kRoleOther = 3, kRoleLegacy = 4 };
const char* role_name(uint8_t role);
// Group flags.
enum : uint8_t { kGrpLegacy = 1, kGrpUntagged = 2, kGrpLedger = 4 };

struct GroupSummary {
    uint8_t code;
    uint8_t role;
    uint8_t flags;
    uint8_t nrec;              // records of this group in the file
    uint16_t ord_min;          // kOrdinalUnknown when none known (legacy)
    uint16_t ord_max;
    uint32_t ep_id;            // 0: legacy / untagged
    uint32_t ep_first_unix;
    uint32_t led_trips;        // valid with kGrpLedger
    uint32_t led_unix;
    uint16_t led_dropped;
};

struct FileSummary {
    uint32_t id;
    uint32_t boot_id;
    uint8_t code_idx;
    uint16_t site;
    uint8_t kind;              // kFileFull / kFileSummary (3.17.0 only)
    uint8_t fmt;               // kFmtEpisodes, else legacy
    uint32_t trip_unix;        // 0 = unsynced
    uint32_t first_synced;     // 0 = unknown
    bool expiry_unknown;       // first-synced stamp could not be stored
    uint32_t frames;
    uint32_t bytes;
    bool open;
    bool complete;
    bool damaged;
    bool verified;             // read back intact after its commit (or at the scan)
    bool hard;                 // protected: newest/open/first-of-newest-episode of a code
    uint16_t close_reason;
    uint32_t pre_s;
    uint32_t post_s;
    uint16_t sectors;
    uint8_t role;              // kRole*: strongest of its groups
    uint32_t episode;          // the episode's first file id (own code)
    bool newest;               // newest file of some code
    uint32_t nrecords;         // used trip-record slots
    uint64_t base_mono;        // descriptor time base (first frame's dt origin)
    uint64_t trip_mono;        // the trigger's mono time
    uint8_t ngroups;
    GroupSummary groups[kMaxGroups];
    uint16_t rec_ord[kMaxTripRecords];   // per slot: trip ordinal (kOrdinalUnknown: none)
    uint8_t rec_grp[kMaxTripRecords];    // per slot: group index (0xFF: not a trip record)
    uint32_t rec_off[kMaxTripRecords];   // per slot: trip time, ms from base_mono
};

// The exact set of trip ordinals (1..65534) the stored files hold for one
// (code, episode), whatever the number of records: one bit per ordinal
// (8 KiB; the download worker keeps it in PSRAM).
struct OrdinalSet {
    uint32_t bits[65536 / 32];
    void clear();
    void add(uint16_t ord) { bits[ord >> 5] |= 1u << (ord & 31); }
    bool has(uint16_t ord) const { return (bits[ord >> 5] >> (ord & 31)) & 1u; }
    size_t count() const;
};

// One tagged episode over the listed files: its trip count (ledger or
// highest ordinal), last trip, unrecorded trips and the captured ordinals.
struct EpisodeTotals {
    uint32_t trips;
    uint32_t last_unix;
    uint32_t dropped;
};
EpisodeTotals episode_totals(const FileSummary* files, size_t n, uint8_t code, uint32_t ep_id, OrdinalSet* ords);

struct Usage {
    uint32_t region_bytes;
    uint32_t used_bytes;
    uint32_t free_bytes;
    uint32_t files;
};

struct Key {                   // clock-free ordering key for legacy episode gaps
    uint8_t is_unix;           // 1: ms is unix*1000; 0: ms is mono of boot `boot`
    uint32_t boot;
    uint64_t ms;
};

struct Group : GroupSummary {
    Key first;
    Key last;
    // computed by compute_roles():
    bool mid_ok;               // legacy: deleting keeps the code's episode in one piece
    bool prot;                 // legacy: the episode holds a protected file
    bool edge;                 // legacy: the first or last file of its episode
    uint32_t lep;              // legacy: the episode's first file id
    uint32_t ep_latest;        // tagged: the episode's latest file id (0: none)
};

struct FileInfo {
    bool used;
    bool published;            // pre-window boundary durable (or committed)
    bool committed;
    bool complete;
    bool damaged;
    bool open;                 // the writer's open file (or its commit is pending)
    bool overflow;             // more groups than kMaxGroups
    bool sync_ram;             // first_synced held in RAM only (slots torn)
    bool verified;
    bool verify_pending;
    uint8_t verify_tries;
    uint8_t fmt;
    uint8_t kind;
    uint8_t code_idx;
    uint8_t ngroups;
    uint8_t nrecords;          // next free trip-record slot
    uint8_t sync_next_slot;    // first slot not known to be used; kSyncSlots = none left
    uint8_t role;              // computed: strongest group role
    bool newest;               // computed
    bool hard;                 // computed
    bool sync_pending;
    uint16_t site;
    uint16_t head;
    uint16_t max_sectors;      // walk limit (commit list length or damage point)
    uint16_t close_reason;
    uint32_t file_id;
    uint32_t boot_id;
    uint32_t trip_unix;
    uint32_t first_synced;
    uint32_t pre_s;
    uint32_t post_s;
    uint32_t payload_bytes;    // committed length
    uint32_t payload_crc;      // committed crc (for the read-back)
    uint32_t prefix_bytes;     // verified (or durable) prefix
    uint32_t prefix_frames;
    uint64_t base_mono;
    uint64_t trip_mono;
    uint64_t codes;            // bitmap of codes with any record
    Group groups[kMaxGroups];
    uint16_t rec_ord[kMaxTripRecords];
    uint8_t rec_grp[kMaxTripRecords];
    uint32_t rec_off[kMaxTripRecords];   // trip time, ms from base_mono
};

class Store {
public:
    using AllocFn = void* (*)(size_t);

    // Allocates every table through `alloc` (PSRAM on the device). Returns
    // false on allocation failure; the store is then unusable.
    bool init(Flash* flash, Env* env, FrameRing* ring, const Config& cfg, uint32_t region_sectors,
              uint32_t boot_id, AllocFn alloc);
    void set_config(const Config& cfg) { cfg_ = cfg; roles_dirty_ = true; }
    const Config& config() const { return cfg_; }

    // Read-only boot scan: index, recovery, next id and (if the clock is
    // synced) the episode state. Must run before the gate can open.
    void scan(uint64_t now_mono);
    bool scanned() const { return scanned_; }

    // Opens the gate (latched for the boot). Until then nothing in the region
    // is written or erased and trips are counted as gate_dropped.
    // Refused (stays closed) after an incomplete scan: a sector whose
    // ownership could not be read is never written, erased or reused.
    void open_gate(uint64_t now_mono);
    bool gate_open() const { return gate_open_; }
    // False when a flash read failed during the scan: the store is then
    // read-only for the boot unless a later scan() completes.
    bool scan_complete() const { return scan_ok_; }

    // Lock-free; safe from the state task while service() runs.
    void trip(uint16_t site, uint64_t t_mono, uint32_t unix_s);

    // One pass: RAM logic, then at most one flash operation. Returns the
    // suggested delay before the next pass (ms).
    uint32_t service(uint64_t now_mono);

    // Planned restart: close the open file (complete:false, reboot) if its
    // pre-window is durable, then run up to `max_ops` queued operations.
    void shutdown(uint64_t now_mono, int max_ops);

    size_t list(FileSummary* out, size_t max);
    bool summary(uint32_t id, FileSummary* out, Descriptor* desc);
    Usage usage() const;
    Counters counters() const;
    void code_stats(CodeStats* out) const;           // kCodeBuckets entries
    size_t unstored(Unstored* out, size_t max) const;
    uint32_t next_id() const { return next_id_; }
    bool busy() const {
        return op_count_ > 0 || kill_count_ > 0 || (o_ && o_->active) || verify_active() || stale_pending_;
    }
    size_t pending_ops() const { return op_count_; }

    // --- download / verification walk ------------------------------------
    struct Walk {
        uint32_t file_id;
        uint16_t max_sectors;
        uint16_t idx;
        uint16_t sector;
        uint32_t pos;
        uint32_t bytes;
        uint32_t frames;
        uint32_t gaps;
        uint32_t markers;
        uint32_t crc;
        uint32_t limit_bytes;      // stop once this much is covered (if bounded)
        bool bounded;              // limit_bytes applies
        bool started;
        bool first_key;            // the first chunk began with a KEY
        uint8_t last_flags;
        Decoder dec;
    };
    // Fail = the data does not verify (damage); ReadError = the flash read
    // failed (nothing is concluded about the file).
    enum class Step { Chunk, End, Fail, Gone, ReadError };

    // Download: begin at the file's verified prefix; each next() returns one
    // verified chunk in `buf` (>= kSectorSize bytes). A new verification
    // failure shortens the file's prefix and marks it damaged so the list
    // agrees. Gone = the file was deleted mid-download.
    bool dl_begin(uint32_t id, Walk* w);
    Step dl_next(Walk* w, uint8_t* buf, uint16_t* len, uint8_t* flags);

    // --- test hooks ---------------------------------------------------------
    // Device tests only (POST /api/test/fault-capture-config "settle"): ends
    // the current episode so the next test starts clean. request_settle()
    // (under the caller's store lock) marks a boundary at the current trip
    // queue head and returns its generation. The writer (service()) first
    // handles every trip queued before the boundary as usual, then cuts an
    // open file's post window to now (it closes through the normal
    // post-window path), ends every code's episode and resets its valve, and
    // acknowledges the generation once no file is open, no flash operation
    // is pending and the read-back and stale sweep are done. Trips queued
    // after the boundary are not covered.
    uint32_t request_settle();
    bool settle_acked(uint32_t gen) const { return (int32_t)(settle_done_ - gen) >= 0; }
    uint32_t settle_done() const { return settle_done_; }
    const FileInfo* file_by_id(uint32_t id) const;
    uint64_t open_post_end() const { return o_ && o_->active ? o_->post_end : 0; }
    bool open_active() const { return o_ && o_->active; }
    uint32_t trips_queued() const {
        return trip_head_.load(std::memory_order_acquire) - trip_tail_.load(std::memory_order_acquire);
    }
    uint32_t open_file_id() const { return o_ && o_->active ? o_->file_id : 0; }
    uint32_t code_trips(uint8_t code) const { return codes_[code].ep_valid ? codes_[code].count : 0; }
    uint32_t code_episode(uint8_t code) const { return codes_[code].ep_valid ? codes_[code].ep_id : 0; }
    bool code_episode_active(uint8_t code) const { return codes_[code].ep_valid; }
    uint32_t code_dropped(uint8_t code) const { return codes_[code].dropped; }
    bool code_valve_over(uint8_t code) const { return codes_[code].over; }
    uint32_t code_pending(uint8_t code) const { return pending_[code].load(std::memory_order_relaxed); }
    bool sector_dying(uint16_t s) const { return s < nsectors_ && sec_[s].state == kSecDying; }
    bool sector_bad(uint16_t s) const { return s < nsectors_ && sec_[s].state == kSecBad; }
    bool sector_owned_by(uint16_t s, uint32_t id) const {
        return s < nsectors_ && sec_[s].state == kSecOwned && sec_[s].file_id == id;
    }
    uint32_t free_sectors() const;
    uint32_t region_sectors() const { return nsectors_; }
    // Recomputes and returns the roles (tests / oracle).
    void refresh_roles() { roles_dirty_ = true; compute_roles(); }

private:
    // Dying: deleted in RAM, its identity not yet durably cleared (never
    // reused this boot). Bad: unreadable at scan (never written or erased).
    enum SecState : uint8_t { kSecUnknown = 0, kSecErased, kSecDirty, kSecOwned, kSecDying, kSecBad };
    struct SecInfo {
        uint8_t state;
        uint8_t kind;
        uint16_t index;
        uint32_t file_id;
    };
    enum OpType : uint8_t { kOpErase = 1, kOpWrite };
    // Deletion steps run ahead of every queued op: tomb the head, zero the
    // head identity, zero each data sector's identity. A later erase of the
    // same sector is always queued after (sectors turn dirty only here).
    // A data sector turns dirty only once its identity is zeroed, and only
    // after the head is durably dead (tomb or zeroed identity); if neither
    // head write lands, the file's sectors stay Dying and it reappears
    // intact at the next boot.
    enum KillWhat : uint8_t { kKillTomb = 1, kKillZeroHead, kKillZero };
    struct Kill {
        uint16_t sector;
        uint8_t what;
        uint32_t file_id;
    };
    enum AppendWhat : uint8_t { kWhatFrame = 0, kWhatGap, kWhatMark };
    enum OpDone : uint8_t {
        kDoneNone = 0,
        kDoneChunk,
        kDonePrew,
        kDoneCommit,
        kDoneSync,
        kDoneHead,
        kDoneLedger,               // a ledger slot: a failure costs only that record
    };
    struct Op {
        uint8_t type;
        uint8_t done;
        uint8_t verify;
        uint8_t slot;
        uint16_t sector;
        uint16_t len;
        uint32_t off;              // within the sector
        uint32_t file_id;
        // completion: durable prefix of the open file
        uint32_t dur_bytes;
        uint32_t dur_frames;
        uint32_t dur_crc;
        uint16_t dur_nsec;
        uint8_t data[kSectorSize + kChunkHeaderSize];
    };
    // A queue drop summary: trips of one code the queue refused since the
    // last admitted one (producer-owned until carried by the next trip).
    struct DropRun {
        uint32_t n;
        uint32_t first_unix;
        uint32_t last_unix;
        uint64_t first_mono;
        uint64_t last_mono;
    };
    struct TripEvent {
        uint16_t site;
        uint8_t code;
        uint32_t unix_s;
        uint64_t t_mono;
        DropRun drops;             // refused trips of this code before this one
    };
    struct CodeState {             // times are mono ms; may be negative after a rebuild
        // episode
        bool ep_valid;
        bool has_file;             // a file holds (held) this episode: ep_id is set
        bool ledger_dirty;         // trips not in any file's ledger yet
        bool has_ledger_t;
        bool uncaptured_counted;
        uint32_t ep_id;
        uint32_t count;
        uint32_t dropped;
        uint32_t first_unix;
        uint32_t last_unix;
        uint32_t unstored_ns;      // this episode's no-space trips
        int64_t last_mono;
        int64_t last_ledger;
        // valve
        bool over;
        bool has_win;
        bool has_open;
        bool logged_window;
        uint32_t win_trips;
        int64_t win_start;
        int64_t last_open;
        CodeStats stats;
    };
    // The result of counting one trip (with its drop run) into a CodeState.
    struct Decision {
        uint8_t code;
        bool new_ep;
        bool blocked;              // the valve refuses an open
        uint16_t ordinal;
    };
    struct OGroup {
        uint8_t code;
        uint32_t ep_id;
        uint32_t count;
        uint32_t dropped;
        uint32_t last_unix;
        uint32_t in_file;          // trips of this group recorded in this file
    };
    struct OpenFile {
        bool active;
        bool pre_phase;
        bool prew_queued;
        bool triggered;            // the trigger record is written
        uint8_t kind;
        uint8_t code;
        uint8_t nrecords;
        uint8_t ngroups;
        uint8_t staged_flags;
        uint8_t gap_reason;        // forced GAP before the next frame (ring overrun)
        uint16_t site;
        uint16_t nsec;
        uint16_t sectors[kMaxFileSectors];
        OGroup groups[kMaxGroups];
        uint32_t file_id;
        uint32_t pos;              // next chunk offset in the current sector
        uint32_t staged;
        uint32_t frames;
        uint32_t gaps;
        uint32_t markers;
        uint32_t payload_bytes;
        uint32_t payload_crc;
        // Last chunk known to be on flash (what a write error commits).
        uint32_t dur_bytes;
        uint32_t dur_frames;
        uint32_t dur_crc;
        uint16_t dur_nsec;
        uint32_t pre_frames;
        uint32_t cursor;           // next ring sequence to read
        uint32_t trip_unix;
        uint64_t trip_mono;
        uint64_t first_trip;
        uint64_t base_mono;
        uint64_t base_end;         // end of the base window (trip + post_s)
        uint64_t post_end;
        uint64_t staged_since;
        uint64_t last_frame_t;
        uint64_t serving_t;        // time of the frame, gap or marker being appended
        Encoder enc;
        uint8_t staging[kMaxChunkLen];
    };
    enum class Reserve { Ready, Wait, NoSpace };
    // The read-back of a just-committed file, one flash read per pass.
    struct Verify {
        bool active;
        bool head_done;
        uint32_t file_id;
    };

    // index
    FileInfo* find_file(uint32_t id);
    FileInfo* alloc_file();
    void free_file(FileInfo* f);
    size_t files_used() const;
    int sector_of(uint32_t file_id, uint16_t index, bool* dup) const;
    Key record_key(const FileInfo& f, const TripRecord& r) const;
    int add_group(FileInfo* f, uint8_t code, uint32_t ep_id, uint8_t flags, uint32_t first_unix);
    void note_slot(FileInfo* f, uint8_t slot, const TripRecord& r, int grp);
    void compute_roles();
    bool evictable(const FileInfo& f, uint8_t code, uint64_t ekey) const;
    FileInfo* pick_victim(uint8_t code);
    bool evict_one(uint64_t now_mono);
    void delete_file(FileInfo* f, uint8_t why);
    void reowe_ledgers(const FileInfo& f);
    bool expire(uint64_t now_mono);
    bool stale_step();
    bool is_stale(const FileInfo& f) const;
    void push_kill(uint16_t sector, uint8_t what, uint32_t file_id);
    void run_kill(const Kill& k);
    int alloc_sector(uint64_t now_mono);
    bool sector_available() const;
    uint32_t owned_sectors(const FileInfo& f) const;
    bool episode_has_file(uint8_t code, uint32_t ep_id) const;
    bool reclaim_ready(uint64_t now_mono);
    Reserve reserve(uint64_t now_mono);
    bool room_for_frame(uint64_t now_mono);
    uint8_t clamp_code(uint8_t c) const { return c < kCodeBuckets ? c : kCodeUnknown; }

    // scan helpers
    void scan_head(uint16_t s, const SectorHeader& h);
    void rebuild_episodes(uint64_t now_mono, uint32_t now_unix);

    // walk
    void walk_init(Walk* w, const FileInfo& f) const;
    Step walk_step(Walk* w, uint8_t* buf, uint16_t* len, uint8_t* flags);
    bool verify_active() const { return verify_.active; }
    void verify_step();
    int check_commit_list(uint32_t file_id, uint16_t head, const CommitRecord& c);

    // ops
    Op* op_push(uint8_t type, uint16_t sector, uint32_t off, const void* data, uint16_t len);
    void run_one_op();
    void op_complete(const Op& op, bool ok);
    void ledger_done(const Op& op, FileInfo* f, bool ok);
    void drop_ops_for(uint32_t file_id);

    // episodes, valve
    Decision account(CodeState& cs, const TripEvent& t, bool commit);
    void episode_step(CodeState& cs, int64_t mono, uint32_t unix_s, uint32_t n, bool commit);
    void valve_count(CodeState& cs, int64_t mono, uint32_t n) const;
    void note_unrecorded(uint8_t code);
    void sync_open_group(uint8_t code);
    bool ledger_append(uint8_t code, bool force);
    void ledger_service(uint64_t now_mono);

    // writer
    void pump(uint64_t now_mono);
    bool feed_frames(uint64_t now_mono, const TripEvent* next_trip);
    bool fits_as_record(const TripEvent& t, const Decision& d) const;
    void add_trip_record(const TripEvent& t, const Decision& d);
    bool open_file(const TripEvent& t, const Decision& d, uint64_t now_mono);
    void append_frame(const RegFrame& f, bool pre, uint64_t now_mono);
    bool append_bytes(const uint8_t* data, size_t n, bool pre, bool key, uint8_t what, uint64_t now_mono);
    void flush_chunk();
    bool new_sector(uint64_t now_mono);
    void end_pre(uint64_t now_mono);
    void write_slot(const TripRecord& r);
    void close_file(uint16_t reason, uint64_t now_mono);
    void abandon_file();
    void housekeeping(uint64_t now_mono);
    bool pop_trip(TripEvent* out);
    void trip_locked(uint16_t site, uint64_t t_mono, uint32_t unix_s);
    bool peek_trip(TripEvent* out);

    Flash* flash_ = nullptr;
    Env* env_ = nullptr;
    FrameRing* ring_ = nullptr;
    Config cfg_;
    uint32_t nsectors_ = 0;
    uint32_t boot_id_ = 0;
    uint32_t next_id_ = 1;
    uint32_t alloc_cursor_ = 0;
    bool scanned_ = false;
    bool scan_ok_ = true;
    bool gate_open_ = false;
    bool stale_pending_ = false;
    // Deletion in progress (kills of one file are contiguous).
    uint32_t kill_file_ = 0;
    bool kill_head_dead_ = false;
    uint64_t gate_open_mono_ = 0;
    uint64_t now_mono_ = 0;        // the current service() pass
    uint64_t last_housekeeping_ = 0;
    uint64_t last_expiry_ = 0;
    uint32_t sync_unix_ram_ = 0;
    bool roles_dirty_ = true;
    Verify verify_ = {};

    SecInfo* sec_ = nullptr;
    FileInfo* files_ = nullptr;
    Op* ops_ = nullptr;
    Op* done_op_ = nullptr;        // run_one_op's completed op: an Op is too big for a task stack
    size_t op_head_ = 0;
    size_t op_count_ = 0;
    OpenFile* o_ = nullptr;
    RegFrame* frame_ = nullptr;
    uint8_t* frame_buf_ = nullptr;
    uint8_t* scratch_ = nullptr;
    Walk* scan_walk_ = nullptr;
    Walk* verify_walk_ = nullptr;
    Kill* kills_ = nullptr;
    size_t kill_cap_ = 0;
    size_t kill_head_ = 0;
    size_t kill_count_ = 0;
    // Reclaim progress: free sectors when the last eviction was made, and
    // the evictions that freed nothing (see kMaxReserveStalls).
    bool reclaim_pending_ = false;
    uint8_t reclaim_stalls_ = 0;
    uint32_t reclaim_mark_ = 0;
    bool reserve_pending_ = false;
    uint8_t reserve_stalls_ = 0;
    uint32_t reserve_mark_ = 0;
    // PSRAM scratch for sorting, so nothing large lands on the task stack.
    struct Ent {
        FileInfo* f;
        uint8_t g;
        uint64_t ekey;             // episode key within the code
    };
    Ent* ents_ = nullptr;          // kMaxFiles * kMaxGroups
    FileInfo** order_ = nullptr;
    // Per code, from compute_roles():
    uint32_t newest_vc_[kCodeBuckets] = {};      // newest verified-complete file id
    bool newer_unsettled_[kCodeBuckets] = {};    // a newer file is open or unverified
    CodeState codes_[kCodeBuckets] = {};
    CodeState peek_state_ = {};    // pump(): the decision copy of the peeked trip's code
    // Test settle boundary (request_settle); writer-owned except the request.
    uint32_t settle_req_ = 0;
    uint32_t settle_done_ = 0;
    uint32_t settle_head_ = 0;
    bool settle_applied_ = false;
    void settle_step(uint64_t now_mono);
    Counters counters_;

    TripEvent trips_[kTripQueue] = {};
    std::atomic<uint32_t> trip_head_{0};
    std::atomic<uint32_t> trip_tail_{0};
    std::atomic<uint32_t> trip_drops_{0};
    std::atomic<uint8_t> pending_[kCodeBuckets] = {};
    std::atomic<uint32_t> queue_drops_[kCodeBuckets] = {};
    DropRun prod_drops_[kCodeBuckets] = {};      // producer-owned
};

}  // namespace fc
