/*
 * Fault capture on-flash format (FCS1), pure and host-testable.
 *
 * A capture file is a head sector plus data sectors in the capture region of
 * the history partition. Everything here is layout, CRCs and the frame codec;
 * the allocator, state machine and recovery live in fault_capture_store.*.
 *
 * Registers are carried as opaque values exactly as getRawRegisters() returns
 * them: the firmware holds no register map (#121/#124).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fc {

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
constexpr uint32_t kSectorSize = 4096;
constexpr uint32_t kMagicSector = 0x31534346;   // "FCS1"
constexpr uint32_t kMagicDesc = 0x31444346;     // "FCD1"
constexpr uint32_t kMagicPrew = 0x57455250;     // "PREW"
constexpr uint32_t kMagicSync = 0x434E5953;     // "SYNC"
constexpr uint8_t kVersion = 1;
constexpr uint8_t kKindHead = 1;
constexpr uint8_t kKindData = 2;

// Head sector layout (bytes). Pinned by static_asserts in the .cpp.
constexpr uint32_t kHeadDescOff = 32;
constexpr uint32_t kHeadDescSize = 224;
constexpr uint32_t kHeadPrewOff = 256;
constexpr uint32_t kPrewSlots = 2;
constexpr uint32_t kHeadSyncOff = 288;
constexpr uint32_t kSyncSlots = 4;
constexpr uint32_t kHeadCommitOff = 352;
constexpr uint32_t kHeadCommitSize = 460;
constexpr uint32_t kHeadCommitWordOff = 1016;
constexpr uint32_t kHeadTripOff = 1024;
constexpr uint32_t kTripRecordSize = 16;
constexpr uint32_t kMaxTripRecords = 64;
constexpr uint32_t kHeadPayloadOff = 2048;
constexpr uint32_t kDataPayloadOff = 32;
constexpr uint32_t kChunkHeaderSize = 8;
constexpr uint32_t kMaxChunkLen = kSectorSize - kDataPayloadOff - kChunkHeaderSize;  // 4056
constexpr uint32_t kMaxFileSectors = 208;
constexpr uint32_t kExpectedFileSectors = 192;
constexpr uint32_t kTombOff = 24;
constexpr uint32_t kErasedWord = 0xFFFFFFFFu;

constexpr uint16_t kMaxRegs = 160;

// ---------------------------------------------------------------------------
// On-flash records (little-endian, packed by construction: every field is
// naturally aligned and the sizes are asserted).
// ---------------------------------------------------------------------------
struct SectorHeader {          // 32 B at the start of every sector
    uint32_t magic;            // 0
    uint8_t version;           // 4
    uint8_t kind;              // 5  head / data
    uint16_t index;            // 6  position in the file (head = 0)
    uint32_t file_id;          // 8
    uint32_t boot_id;          // 12
    uint32_t reserved;         // 16 0xFFFFFFFF
    uint32_t hdr_crc;          // 20 crc32 over bytes 0-19
    uint32_t tomb;             // 24 0xFFFFFFFF = live, anything else = dead
    uint32_t pad;              // 28
};

// kFileSummary: written by 3.17.0's rate limit only; 3.17.1 reads, never writes it.
enum : uint8_t { kFileFull = 1, kFileSummary = 2 };
// Descriptor::fmt. Anything but kFmtEpisodes reads as legacy (3.17.0: no tags,
// ledgers or ordinals; episodes from quiet gaps).
constexpr uint8_t kFmtEpisodes = 2;
constexpr uint8_t kFmtLegacy = 0xFF;

struct Descriptor {            // 224 B at head + 32, immutable
    uint32_t magic;            // FCD1
    uint32_t file_id;
    uint32_t boot_id;
    uint8_t kind;              // full / summary
    uint8_t code_idx;
    uint16_t site;
    uint32_t trip_unix;        // 0 = clock not synced at the trip
    uint32_t pre_s;
    uint32_t post_s;
    uint32_t keyframe_s;
    uint64_t trip_mono_ms;
    uint64_t base_mono_ms;     // time base of the first frame's dt
    uint32_t frame_ms;         // minimum frame interval
    char fw[32];               // firmware version that wrote the file (NUL-padded)
    uint8_t fmt;               // kFmtEpisodes (3.17.1+); 0xFF (erased) = 3.17.0 legacy
    uint8_t reserved[135];
    uint32_t desc_crc;         // crc32 over the preceding 220 bytes
};

struct PrewRecord {            // 16 B, 2 slots at head + 256
    uint32_t magic;            // PREW
    uint16_t sector_index;     // file sector index of the pre-window end
    uint16_t byte_offset;      // exact byte just past the last pre chunk
    uint32_t pre_frames;
    uint32_t crc;              // crc32 over the first 12 bytes
};

struct SyncRecord {            // 16 B, 4 slots at head + 288
    uint32_t magic;            // SYNC
    uint32_t unix_s;
    uint32_t boot_id;
    uint32_t crc;
};

enum CloseReason : uint16_t {
    kCloseNone = 0,
    kClosePostDone = 1,
    kCloseTripRecordsFull = 2,
    kCloseNoSpace = 3,
    kCloseSectorCap = 4,
    kCloseReboot = 5,
    kCloseError = 6,
    // 3.17.1: an extension past the base window found no space without breaking
    // protection: closed at its current length, complete. 3.17.0 lists it incomplete.
    kCloseTruncatedNoSpace = 7,
};
const char* close_reason_name(uint16_t r);

struct CommitRecord {          // 460 B at head + 352
    uint16_t sector_count;
    uint16_t pad0;
    uint16_t sectors[kMaxFileSectors];   // region sector numbers in file order
    uint32_t payload_bytes;    // chunk headers + data, all sectors
    uint32_t frames;
    uint16_t gaps;
    uint16_t markers;
    uint32_t end_unix;
    uint32_t end_mono_lo;      // u64 end_mono_ms split to keep 4-byte alignment
    uint32_t end_mono_hi;
    uint16_t close_reason;
    uint16_t pad1;
    uint32_t payload_crc;      // crc32 chained over every chunk's data
    uint32_t reserved;
    uint32_t commit_crc;       // crc32 over the preceding 456 bytes
};

enum TripKind : uint8_t {
    kTripTrigger = 1,
    kTripExtend = 2,
    kTripMarker = 3,
    kTripSuppressed = 4,
};
// Slot-table records 3.17.1 adds beside the trip records (same 16 B layout and
// crc16, so 3.17.0's trip_valid(), which accepts kinds 1-4, skips them):
//   EpisodeTag (kSlotTag): code_idx; site = first ordinal of the episode in
//     this file; unix_s = the episode's first trip (0 = unsynced);
//     mono_offset_ms = episode_id; ordinal = flags (0xFFFF). Written just
//     before the first record of a (code, episode) in a file.
//   Ledger (kSlotLedger): code_idx; site = trips in the episode (saturating);
//     unix_s = its last trip; mono_offset_ms = episode_id; ordinal = trips not
//     recorded in any file (saturating). Bound by (code, episode_id), never by
//     slot position; the newest valid one for a group wins.
// episode_id = first file id * 64 + slot of the episode's first tag: unique
// while file ids stay below 2^26 (67 M captures).
constexpr uint8_t kSlotTag = 0x10;
constexpr uint8_t kSlotLedger = 0x11;
constexpr uint16_t kOrdinalUnknown = 0xFFFF;
const char* trip_kind_name(uint8_t k);

struct TripRecord {            // 16 B, 64 slots at head + 1024
    uint8_t kind;
    uint8_t code_idx;
    uint16_t site;
    uint32_t unix_s;           // 0 = unsynced
    uint32_t mono_offset_ms;   // from Descriptor::base_mono_ms
    uint16_t ordinal;          // per-code episode ordinal 1..0xFFFE; 0xFFFF = unknown (3.17.0)
    uint16_t crc16;            // low 16 bits of crc32 over bytes 0-13
};

enum : uint8_t { kChunkKey = 0x01, kChunkPre = 0x02 };

struct ChunkHeader {           // 8 B, followed by len bytes of frames
    uint16_t len;              // 1..4056, 0xFFFF = erased (end of sector)
    uint8_t flags;
    uint8_t zero;
    uint32_t crc;              // crc32 over len/flags/zero + data
};

static_assert(sizeof(SectorHeader) == 32, "sector header");
static_assert(sizeof(Descriptor) == kHeadDescSize, "descriptor");
static_assert(sizeof(PrewRecord) == 16, "prew");
static_assert(sizeof(SyncRecord) == 16, "sync");
static_assert(sizeof(CommitRecord) == kHeadCommitSize, "commit");
static_assert(sizeof(TripRecord) == kTripRecordSize, "trip record");
static_assert(sizeof(ChunkHeader) == kChunkHeaderSize, "chunk header");
static_assert(kHeadCommitOff + kHeadCommitSize <= kHeadCommitWordOff, "commit overlaps word");
static_assert(kHeadTripOff + kMaxTripRecords * kTripRecordSize == kHeadPayloadOff, "trip area");
static_assert(kHeadSyncOff + kSyncSlots * 16 == kHeadCommitOff, "sync area");
static_assert(kHeadPrewOff + kPrewSlots * 16 == kHeadSyncOff, "prew area");
static_assert(kHeadDescOff + kHeadDescSize == kHeadPrewOff, "descriptor area");

uint32_t crc32(const void* data, size_t len, uint32_t seed = 0);

void seal_sector_header(SectorHeader* h);
bool sector_header_valid(const SectorHeader& h);   // magic, version, kind, crc
bool sector_header_live(const SectorHeader& h);    // valid and tomb erased
void seal_descriptor(Descriptor* d);
bool descriptor_valid(const Descriptor& d);
void seal_prew(PrewRecord* p);
bool prew_valid(const PrewRecord& p);
void seal_sync(SyncRecord* s);
bool sync_valid(const SyncRecord& s);
void seal_commit(CommitRecord* c);
bool commit_valid(const CommitRecord& c);
void seal_trip(TripRecord* t);
bool trip_valid(const TripRecord& t);              // trip kinds 1-4 (what 3.17.0 accepts)
bool slot_valid(const TripRecord& t);              // trip kinds, tag or ledger
void seal_slot(TripRecord* t);                     // crc only (tag, ledger)
bool record_erased(const void* p, size_t n);
uint32_t chunk_crc(const ChunkHeader& h, const uint8_t* data);

// ---------------------------------------------------------------------------
// Frame codec
// ---------------------------------------------------------------------------
// tag: bits 0-2 kind, bits 3-4 window mask, bit 5 connected, bit 6 u16 values.
// Every frame starts with tag + dt (LEB128, 10 ms units since the previous
// frame, or since base_mono_ms for the first).
//   KEY      base, count (varint), count values
//   SPARSE   n (varint), n x {index delta (varint), value}
//   BITMAP   ceil(count/8) bitmap bytes, then one value per set bit
//   GAP      span (varint, 10 ms units), reason (u8)
//   TRIP     trip kind (u8), site (u16)
enum FrameKind : uint8_t {
    kFrameKey = 0,
    kFrameSparse = 1,
    kFrameBitmap = 2,
    kFrameGap = 3,
    kFrameTrip = 4,
};
enum : uint8_t { kTagWide = 0x40, kTagConnected = 0x20 };

enum GapReason : uint8_t {
    kGapRingOverrun = 1,
    kGapProducerDrop = 2,
    kGapNoFrames = 3,
};
const char* gap_reason_name(uint8_t r);

constexpr size_t kMaxFrameBytes = 1 + 5 + 3 + 3 + kMaxRegs * 2;  // KEY worst case, 332

size_t varint_put(uint8_t* out, uint32_t v);
// Returns bytes consumed, 0 on malformed/overrun.
size_t varint_get(const uint8_t* in, size_t avail, uint32_t* v);

struct RegFrame {
    uint64_t t_ms;
    uint8_t mask;
    bool connected;
    uint16_t base;
    uint16_t count;
    bool after_drop;           // the producer dropped at least one frame just before this one
    uint16_t regs[kMaxRegs];
};

// Encoder state. Deterministic: decoding the output with Decoder reproduces
// every frame's registers exactly and its time to the nearest 10 ms (the
// encoder tracks the decoded clock so rounding never drifts).
class Encoder {
public:
    void reset(uint64_t base_mono_ms, uint32_t keyframe_ms);
    // Encodes into out (>= kMaxFrameBytes). Returns the length.
    size_t encode_regs(const RegFrame& f, uint8_t* out);
    size_t encode_gap(uint64_t t_ms, uint32_t span_ms, uint8_t reason, uint8_t* out);
    size_t encode_trip(uint64_t t_ms, uint8_t kind, uint16_t site, uint8_t* out);
    bool has_key() const { return have_prev_; }
    uint64_t clock() const { return clock_ms_; }
    // Forces the next register frame to be a KEY.
    void force_key() { force_key_ = true; }

private:
    uint32_t take_dt(uint64_t t_ms);
    uint64_t clock_ms_ = 0;
    uint64_t last_key_ms_ = 0;
    uint32_t keyframe_ms_ = 60000;
    bool have_prev_ = false;
    bool force_key_ = false;
    uint16_t base_ = 0;
    uint16_t count_ = 0;
    uint16_t prev_[kMaxRegs] = {};
};

struct DecodedFrame {
    uint8_t kind;              // FrameKind
    uint64_t t_ms;             // reconstructed mono time
    // Register frames: the full register set after applying this frame.
    uint8_t mask;
    bool connected;
    uint16_t base;
    uint16_t count;
    const uint16_t* regs;
    // GAP
    uint32_t gap_ms;
    uint8_t gap_reason;
    // TRIP
    uint8_t trip_kind;
    uint16_t trip_site;
};

class Decoder {
public:
    void reset(uint64_t base_mono_ms);
    // Decodes one frame from in[0..avail). Returns bytes consumed, 0 on error
    // (malformed, truncated, or a delta before any KEY).
    size_t decode(const uint8_t* in, size_t avail, DecodedFrame* out);
    bool has_key() const { return have_key_; }

private:
    uint64_t clock_ms_ = 0;
    bool have_key_ = false;
    uint16_t base_ = 0;
    uint16_t count_ = 0;
    uint16_t regs_[kMaxRegs] = {};
    // Scratch so a malformed frame never half-applies; members rather than
    // locals to keep the decode off small task stacks.
    uint16_t scratch_idx_[kMaxRegs] = {};
    uint16_t scratch_val_[kMaxRegs] = {};
};

}  // namespace fc
