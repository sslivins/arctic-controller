/*
 * Fault capture store: the capture region's index, allocator, writer state
 * machine, eviction, rate limit and recovery. Pure C++ over two small
 * interfaces (Flash, Env) so every rule runs in the host tests, including
 * power cuts at every flash operation.
 *
 * Threading: not thread-safe. fault_capture.cpp serialises service(), the
 * list and each download step under one mutex. The only lock-free entry
 * point is trip(), which the state task calls (single producer at a time,
 * serialised by the heat pump state lock).
 *
 * Flash budget: service() performs at most ONE flash operation per call (an
 * erase, one header/record write, or one chunk write of <= 4 KiB), so the
 * writer task never holds the flash for long.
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

class Env {
public:
    virtual ~Env() = default;
    virtual uint32_t unix_now() = 0;                 // 0 while the clock is not synced
    virtual uint32_t load_next_id() = 0;             // NVS fc/next_id, 0 if absent
    virtual bool store_next_id(uint32_t next) = 0;   // durable before returning
    virtual uint8_t code_idx(uint16_t site) = 0;     // MaconFaultId bucket, < kCodeBuckets
    virtual void on_suppressed(uint16_t site) { (void)site; }
    virtual const char* fw_version() { return ""; }
};

constexpr uint8_t kCodeBuckets = 33;   // MaconFaultId::Count (32) + Unknown
constexpr size_t kMaxFiles = 256;
constexpr size_t kMaxCodeKeys = 8;
constexpr size_t kOpQueue = 16;
constexpr size_t kTripQueue = 32;
constexpr uint32_t kMinFrameIntervalMs = 1000;
constexpr uint32_t kFrameJitterMs = 50;

struct Config {
    uint32_t pre_s = 300;
    uint32_t post_s = 300;
    uint32_t keyframe_s = 60;
    uint32_t min_frame_ms = kMinFrameIntervalMs;
    uint32_t extend_cap_s = 1800;        // post window ends <= first trip + this
    uint32_t rate_window_s = 3600;       // full starts counted over this window
    uint32_t max_full_starts = 3;        // the next start in the window is a summary
    uint32_t quiet_s = 3600;             // latch clears after this long with no trip
    uint32_t expiry_s = 14 * 86400;
    uint32_t summary_pre_s = 10;
    uint32_t summary_post_s = 20;
    uint32_t gap_ms = 3000;              // longer frame spacing is written as a GAP
    uint32_t close_grace_ms = 3000;      // close this long after post_end with no frame
    uint32_t flush_bytes = 1024;
    uint32_t flush_age_ms = 10000;
};

struct Counters {
    uint32_t opened = 0;
    uint32_t early_evictions = 0;
    uint32_t expired = 0;
    uint32_t dropped = 0;                // starts that never published (no space, errors)
    uint32_t suppressed = 0;
    uint32_t gate_dropped = 0;
    uint32_t ring_overruns = 0;
    uint32_t trip_queue_drops = 0;
    uint32_t op_errors = 0;
    uint32_t read_errors = 0;            // flash reads that failed (scan, walk)
    uint32_t region_ops = 0;             // writes + erases issued to the region
    uint32_t reclaim_waits = 0;          // writer passes that waited for reclaimed space
};

struct FileSummary {
    uint32_t id;
    uint32_t boot_id;
    uint8_t code_idx;
    uint16_t site;
    uint8_t kind;              // kFileFull / kFileSummary
    uint32_t trip_unix;        // 0 = unsynced
    uint32_t first_synced;     // 0 = unknown
    bool expiry_unknown;       // first-synced stamp could not be stored
    uint32_t frames;
    uint32_t bytes;
    bool open;
    bool complete;
    bool damaged;
    uint16_t close_reason;
    uint32_t pre_s;
    uint32_t post_s;
    uint16_t sectors;
    uint8_t role;              // kEpisodeFirst / kEpisodeLatest in any of its codes' episodes
    uint32_t episode;          // episode id for the file's own code: the id of its first file
    bool newest;               // newest file of some code
    uint32_t nrecords;         // trip records (trigger + extend/marker/suppressed)
    uint64_t base_mono;        // descriptor time base (first frame's dt origin)
    uint64_t trip_mono;        // the trigger's mono time
};
enum : uint8_t { kEpisodeFirst = 1, kEpisodeLatest = 2 };

struct Usage {
    uint32_t region_bytes;
    uint32_t used_bytes;
    uint32_t free_bytes;
    uint32_t files;
};

struct Key {                   // clock-free ordering key for episode gaps
    uint8_t is_unix;           // 1: ms is unix*1000; 0: ms is mono of boot `boot`
    uint32_t boot;
    uint64_t ms;
};

struct CodeKeys {
    uint8_t code;
    Key first;
    Key last;
    // computed per code by compute_roles():
    uint8_t role;              // kEpisodeFirst / kEpisodeLatest within this code's episode
    bool prot;                 // this code's episode holds its newest file or an open file
    bool mid_ok;               // deleting the file keeps this code's episode in one piece
    uint32_t episode;          // id of the first file of this code's episode
};

struct FileInfo {
    bool used;
    bool published;            // pre-window boundary durable (or committed)
    bool committed;
    bool complete;
    bool damaged;
    bool open;                 // the writer's open file (or its commit is pending)
    bool overflow;             // more than kMaxCodeKeys codes
    bool sync_ram;             // first_synced held in RAM only (slots torn)
    uint8_t kind;
    uint8_t code_idx;
    uint8_t nkeys;
    uint8_t nrecords;
    uint8_t sync_next_slot;    // first slot not known to be used; kSyncSlots = none left
    uint8_t role;              // computed: OR of the per-code roles
    bool newest;               // computed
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
    uint32_t prefix_bytes;     // verified (or durable) prefix
    uint32_t prefix_frames;
    uint64_t base_mono;
    uint64_t trip_mono;
    uint64_t codes;            // bitmap of codes with any record
    CodeKeys keys[kMaxCodeKeys];
};

class Store {
public:
    using AllocFn = void* (*)(size_t);

    // Allocates every table through `alloc` (PSRAM on the device). Returns
    // false on allocation failure; the store is then unusable.
    bool init(Flash* flash, Env* env, FrameRing* ring, const Config& cfg, uint32_t region_sectors,
              uint32_t boot_id, AllocFn alloc);
    void set_config(const Config& cfg) { cfg_ = cfg; }
    const Config& config() const { return cfg_; }

    // Read-only boot scan: index, recovery, next id and (if the clock is
    // synced) the rate limiter. Must run before the gate can open.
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
    uint32_t next_id() const { return next_id_; }
    bool busy() const { return op_count_ > 0 || kill_count_ > 0 || (o_ && o_->active); }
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
    // post-window path) and clears every code's rate-limit starts and latch,
    // and acknowledges the generation once no file is open and no flash
    // operation is pending. Trips queued after the boundary are not covered.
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
    bool code_latched(uint8_t code) const { return codes_[code].latched; }
    uint8_t code_starts(uint8_t code) const { return codes_[code].nstarts; }
    bool sector_dying(uint16_t s) const { return s < nsectors_ && sec_[s].state == kSecDying; }
    bool sector_bad(uint16_t s) const { return s < nsectors_ && sec_[s].state == kSecBad; }
    bool sector_owned_by(uint16_t s, uint32_t id) const {
        return s < nsectors_ && sec_[s].state == kSecOwned && sec_[s].file_id == id;
    }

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
    struct TripEvent {
        uint16_t site;
        uint32_t unix_s;
        uint64_t t_mono;
    };
    struct CodeState {             // times are mono ms; may be negative after a rebuild
        int64_t starts[4];
        int64_t last_trip;
        uint8_t nstarts;
        bool has_last;
        bool latched;
    };
    struct OpenFile {
        bool active;
        bool pre_phase;
        bool prew_queued;
        uint8_t kind;
        uint8_t code;
        uint8_t nrecords;
        uint8_t staged_flags;
        uint8_t gap_reason;        // forced GAP before the next frame (ring overrun)
        uint16_t site;
        uint16_t nsec;
        uint16_t sectors[kMaxFileSectors];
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
        uint64_t post_end;
        uint64_t staged_since;
        uint64_t last_frame_t;
        Encoder enc;
        uint8_t staging[kMaxChunkLen];
    };

    // index
    FileInfo* find_file(uint32_t id);
    FileInfo* alloc_file();
    void free_file(FileInfo* f);
    int sector_of(uint32_t file_id, uint16_t index, bool* dup) const;
    void note_record(FileInfo* f, const TripRecord& r);
    Key record_key(const FileInfo& f, const TripRecord& r) const;
    void compute_roles();
    bool evict_one(uint64_t now_mono);
    void delete_file(FileInfo* f);
    bool expire(uint64_t now_mono);
    void push_kill(uint16_t sector, uint8_t what, uint32_t file_id);
    void run_kill(const Kill& k);
    int alloc_sector(uint64_t now_mono);
    bool sector_available() const;
    bool reclaim_ready(uint64_t now_mono);
    bool room_for_frame(uint64_t now_mono);

    // scan helpers
    void scan_head(uint16_t s, const SectorHeader& h);
    void rebuild_limiter(uint64_t now_mono, uint32_t now_unix);

    // walk
    void walk_init(Walk* w, const FileInfo& f) const;
    Step walk_step(Walk* w, uint8_t* buf, uint16_t* len, uint8_t* flags);

    // ops
    Op* op_push(uint8_t type, uint16_t sector, uint32_t off, const void* data, uint16_t len);
    void run_one_op();
    void op_complete(const Op& op, bool ok);
    void drop_ops_for(uint32_t file_id);

    // writer
    void pump(uint64_t now_mono);
    bool feed_frames(uint64_t now_mono, const TripEvent* next_trip);
    void handle_trip(const TripEvent& t, uint64_t now_mono);
    void touch_latch(uint8_t code, uint64_t t);
    bool open_file(uint8_t kind, const TripEvent& t, uint64_t now_mono);
    void append_frame(const RegFrame& f, bool pre, uint64_t now_mono);
    bool append_bytes(const uint8_t* data, size_t n, bool pre, bool key, uint8_t what, uint64_t now_mono);
    void flush_chunk();
    bool new_sector(uint64_t now_mono);
    void end_pre(uint64_t now_mono);
    bool add_record(uint8_t kind, const TripEvent& t);
    void close_file(uint16_t reason, uint64_t now_mono);
    void abandon_file();
    void housekeeping(uint64_t now_mono);
    bool pop_trip(TripEvent* out);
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
    // Deletion in progress (kills of one file are contiguous).
    uint32_t kill_file_ = 0;
    bool kill_head_dead_ = false;
    uint64_t gate_open_mono_ = 0;
    uint64_t last_housekeeping_ = 0;
    uint64_t last_expiry_ = 0;
    uint32_t sync_unix_ram_ = 0;
    bool roles_dirty_ = true;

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
    Kill* kills_ = nullptr;
    size_t kill_cap_ = 0;
    size_t kill_head_ = 0;
    size_t kill_count_ = 0;
    uint8_t reclaim_evictions_ = 0;      // evictions for the allocation being waited on
    static constexpr uint8_t kMaxReclaimEvictions = 4;
    // PSRAM scratch for sorting, so nothing large lands on the task stack.
    FileInfo** order_ = nullptr;
    uint32_t* ids_ = nullptr;
    struct LimRec {
        uint32_t unix_s;
        uint8_t code;
        uint8_t kind;
        uint8_t file_kind;
        uint8_t pad;
    };
    // Every trip record the region can hold (256 files x 64), so the
    // rebuild never depends on scan order. 128 KiB of PSRAM.
    static constexpr size_t kLimRecs = kMaxFiles * kMaxTripRecords;
    LimRec* lim_ = nullptr;
    CodeState codes_[kCodeBuckets] = {};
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
};

}  // namespace fc
