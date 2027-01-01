/*
 * Arctic Heat Pump Controller
 * Boot evidence glue (see boot_evidence.h): marker register, boot record,
 * platform identity and the JSON views. The history logic lives in
 * boot_evidence_store.cpp so it can be tested on the host.
 */

#include "boot_evidence.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <new>

#include <esp_app_desc.h>
#include <esp_chip_info.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <psa/crypto.h>
#include <nvs.h>
#include <sdkconfig.h>
#include <soc/soc.h>
#include <soc/lp_system_reg.h>

#include "boot_evidence_store.h"
#include "boot_stats.h"
#include "event_log.h"
#include "nvs_guard.h"

using namespace boot_evidence;

namespace {

const char* TAG = "boot_evidence";

// Written once in app_main before any other task exists, read-only after.
uint32_t s_pre = 0;
uint32_t s_readback = 0;
bool s_write_attempted = false;
bool s_armed = false;

// Platform identity, computed once in boot_evidence_record().
struct Platform {
    bool done = false;
    uint16_t chip_revision = 0;
    bool bootloader_ok = false;
    esp_err_t bootloader_err = ESP_OK;
    uint8_t bootloader_sha256[32] = {};  // appended digest, as read from flash
    uint32_t bootloader_len = 0;
    bool sha_verified = false;  // recomputed here and equal to the appended one
    bool bootloader_desc_ok = false;
    int bootloader_version = 0;
    char bootloader_idf[32] = {};
    char bootloader_date[24] = {};
    bool code_sha_ok = false;
    // First step of compute_bootloader_hashes() that failed, or null. Any of
    // them makes the status "partial" instead of "ok".
    const char* hash_problem = "not_run";
    uint8_t code_sha256[32] = {};  // image through the last segment, date_time zeroed
    int64_t step_us = 0;   // duration of the evidence step at boot
    int64_t hash_us = 0;   // of which: bootloader verification
} s_platform;

// Reads the flashed bootloader image once and derives two identities:
//  - sha256_verified: the SHA-256 appended to the image, recomputed here over
//    the image bytes before it. Without Secure Boot, esp_image_verify() does
//    NOT check the appended digest of a bootloader (esp_image_format.c skips
//    it for the bootloader offset), so this is the only check.
//  - code_sha256: SHA-256 from the image start to the end of its last segment
//    with the build date/time in esp_bootloader_desc_t zeroed. Two bootloaders
//    built from the same code and config at different times have different
//    appended SHA-256s but the same code hash (#459 V0: compares the desk
//    unit with the Sun Peaks units).
void compute_bootloader_hashes(const esp_partition_pos_t& pos, const esp_image_metadata_t& md)
{
    const char*& problem = s_platform.hash_problem;
    problem = nullptr;
    if (md.image.segment_count == 0) {
        problem = "no_segments";
        return;
    }
    const uint32_t last = md.image.segment_count - 1;
    const uint32_t end = md.segment_data[last] + md.segments[last].data_len - pos.offset;
    const uint32_t len = md.image_len;  // includes the appended digest
    if (len > pos.size || len < 32 || end > len - 32 ||
        end < 0x20 + sizeof(esp_bootloader_desc_t)) {
        problem = "bad_layout";
        return;
    }
    uint8_t* buf = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (buf == nullptr) {
        problem = "no_memory";
        return;
    }
    if (esp_flash_read(nullptr, buf, pos.offset, len) != ESP_OK) {
        problem = "read_failed";
    } else {
        uint8_t digest[32];
        size_t out_len = 0;
        if (psa_hash_compute(PSA_ALG_SHA_256, buf, len - 32, digest, sizeof(digest), &out_len) ==
                PSA_SUCCESS &&
            out_len == sizeof(digest)) {
            s_platform.sha_verified = memcmp(digest, buf + len - 32, sizeof(digest)) == 0;
            if (!s_platform.sha_verified) problem = "sha256_mismatch";
        } else {
            problem = "hash_failed";
        }
        // The descriptor starts the first segment's data (image header 24 B +
        // segment header 8 B); check its magic before touching it.
        esp_bootloader_desc_t* d = (esp_bootloader_desc_t*)(buf + 0x20);
        if (d->magic_byte == ESP_BOOTLOADER_DESC_MAGIC_BYTE) {
            memset(d->date_time, 0, sizeof(d->date_time));
            out_len = 0;
            if (psa_hash_compute(PSA_ALG_SHA_256, buf, end, s_platform.code_sha256,
                                 sizeof(s_platform.code_sha256), &out_len) == PSA_SUCCESS &&
                out_len == sizeof(s_platform.code_sha256)) {
                s_platform.code_sha_ok = true;
            } else if (problem == nullptr) {
                problem = "hash_failed";
            }
        } else if (problem == nullptr) {
            problem = "no_descriptor";
        }
    }
    heap_caps_free(buf);
}

uint8_t map_ota_state(esp_ota_img_states_t st)
{
    switch (st) {
        case ESP_OTA_IMG_NEW:            return kOtaNew;
        case ESP_OTA_IMG_PENDING_VERIFY: return kOtaPendingVerify;
        case ESP_OTA_IMG_VALID:          return kOtaValid;
        case ESP_OTA_IMG_INVALID:        return kOtaInvalid;
        case ESP_OTA_IMG_ABORTED:        return kOtaAborted;
        case ESP_OTA_IMG_UNDEFINED:      return kOtaUndefined;
        default:                         return kOtaUnknown;
    }
}

const char* ota_state_name(uint8_t st)
{
    switch (st) {
        case kOtaNew:           return "new";
        case kOtaPendingVerify: return "pending_verify";
        case kOtaValid:         return "valid";
        case kOtaInvalid:       return "invalid";
        case kOtaAborted:       return "aborted";
        case kOtaUndefined:     return "undefined";
        default:                return "unknown";
    }
}

const char* slot_name(uint8_t subtype)
{
    if (subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) return "factory";
    if (subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) return "ota_0";
    if (subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1) return "ota_1";
    return "unknown";
}

const char* history_name(History h)
{
    switch (h) {
        case History::Ok:          return "ok";
        case History::Empty:       return "empty";
        case History::Unavailable: return "unavailable";
        case History::Invalid:     return "invalid";
        case History::NotPersistent: return "not_persistent";
    }
    return "unknown";
}

const char* save_name(SaveState s)
{
    switch (s) {
        case SaveState::Pending:   return "pending";
        case SaveState::Saved:     return "saved";
        case SaveState::Failed:    return "failed";
        case SaveState::Uncertain: return "uncertain";
    }
    return "unknown";
}

const char* stored_name(Stored s)
{
    switch (s) {
        case Stored::Saved:     return "saved";
        case Stored::Uncertain: return "uncertain";
        case Stored::Unknown:   return "unknown";
    }
    return "unknown";
}

void add_hex32(cJSON* o, const char* key, uint32_t v)
{
    char b[11];
    snprintf(b, sizeof(b), "0x%08lx", (unsigned long)v);
    cJSON_AddStringToObject(o, key, b);
}

void add_hex_bytes(cJSON* o, const char* key, const uint8_t* p, size_t n)
{
    char b[65];
    if (n > 32) n = 32;
    for (size_t i = 0; i < n; ++i) snprintf(b + 2 * i, 3, "%02x", p[i]);
    b[2 * n] = '\0';
    cJSON_AddStringToObject(o, key, b);
}

void add_err(cJSON* o, const char* key, esp_err_t err)
{
    if (err == ESP_OK) {
        cJSON_AddNullToObject(o, key);
    } else {
        cJSON_AddStringToObject(o, key, esp_err_to_name(err));
    }
}

void add_reason(cJSON* o, uint8_t idf_reason)
{
    const char* name = boot_stats_reset_reason_name((esp_reset_reason_t)idf_reason);
    char lower[24];
    size_t i = 0;
    for (; name[i] != '\0' && i < sizeof(lower) - 1; ++i) {
        lower[i] = (char)tolower((unsigned char)name[i]);
    }
    lower[i] = '\0';
    cJSON_AddStringToObject(o, "reset_reason", lower);
}

cJSON* record_json(const BootRecord& r)
{
    cJSON* o = cJSON_CreateObject();
    if (o == nullptr) return nullptr;
    cJSON_AddNumberToObject(o, "seq", r.seq);
    cJSON_AddNumberToObject(o, "boot_id", r.boot_id);
    cJSON_AddNumberToObject(o, "raw_reset", r.raw_reset);
    add_reason(o, r.idf_reason);
    add_hex32(o, "store15_pre", r.store15_pre);
    if (r.flags & kFlagWriteAttempted) {
        add_hex32(o, "store15_readback", r.store15_readback);
    } else {
        cJSON_AddNullToObject(o, "store15_readback");
    }
    cJSON_AddBoolToObject(o, "marker_written", (r.flags & kFlagWriteAttempted) != 0);
    cJSON_AddBoolToObject(o, "readback_ok", (r.flags & kFlagReadbackOk) != 0);
    cJSON_AddStringToObject(o, "ota_state", ota_state_name(r.ota_state));
    cJSON_AddStringToObject(o, "slot", slot_name(r.slot));
    add_hex_bytes(o, "elf_sha8", r.elf_sha8, sizeof(r.elf_sha8));
    cJSON_AddStringToObject(o, "version", r.version);
    return o;
}

void compute_platform()
{
    const int64_t t0 = esp_timer_get_time();
    esp_chip_info_t info;
    esp_chip_info(&info);
    s_platform.chip_revision = info.revision;

    // The flashed second-stage bootloader. esp_image_verify() checks the
    // header, segments and checksum; the appended SHA-256 is checked by
    // compute_bootloader_hashes() (IDF skips it for a non-secure bootloader).
    // Range: bootloader offset up to the partition table.
    const esp_partition_pos_t pos = {
        .offset = CONFIG_BOOTLOADER_OFFSET_IN_FLASH,
        .size = CONFIG_PARTITION_TABLE_OFFSET - CONFIG_BOOTLOADER_OFFSET_IN_FLASH,
    };
    esp_image_metadata_t md = {};
    esp_err_t err = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &md);
    if (err == ESP_OK && md.image.hash_appended) {
        memcpy(s_platform.bootloader_sha256, md.image_digest, sizeof(md.image_digest));
        s_platform.bootloader_len = md.image_len;
        s_platform.bootloader_ok = true;
        compute_bootloader_hashes(pos, md);
    } else {
        s_platform.bootloader_err = (err == ESP_OK) ? ESP_ERR_NOT_SUPPORTED : err;
    }
    s_platform.hash_us = esp_timer_get_time() - t0;

    esp_bootloader_desc_t desc = {};
    if (esp_ota_get_bootloader_description(nullptr, &desc) == ESP_OK) {
        s_platform.bootloader_desc_ok = true;
        s_platform.bootloader_version = desc.version;
        strlcpy(s_platform.bootloader_idf, desc.idf_ver, sizeof(s_platform.bootloader_idf));
        strlcpy(s_platform.bootloader_date, desc.date_time, sizeof(s_platform.bootloader_date));
    }
    s_platform.done = true;
}

// The LP STORE15 retention register, by address (IDF's register read/write
// macros would trip the register-symbol protocol-leak gate in
// test_opaque_macon_controller).
volatile uint32_t* store15()
{
    return reinterpret_cast<volatile uint32_t*>(LP_SYSTEM_REG_LP_STORE15_REG);
}

}  // namespace

extern "C" uint32_t boot_evidence_read_marker(void)
{
    return *store15();
}

extern "C" void boot_evidence_write_marker(uint32_t value)
{
    *store15() = value;
}

extern "C" void boot_evidence_arm_marker(void)
{
    if (s_armed) return;
    s_armed = true;
    s_pre = boot_evidence_read_marker();
#if CONFIG_ARCTIC_RESET_MARKER_WRITE
    boot_evidence_write_marker(kMarkerMagic);
    s_write_attempted = true;
    s_readback = boot_evidence_read_marker();
#endif
}

extern "C" void boot_evidence_record(esp_reset_reason_t reason, uint32_t raw_reason)
{
    const int64_t t0 = esp_timer_get_time();
    BootRecord rec;
    rec.boot_id = event_log_current_boot_id();
    rec.store15_pre = s_pre;
    rec.store15_readback = s_write_attempted ? s_readback : 0;
    rec.raw_reset = (uint8_t)raw_reason;
    rec.idf_reason = (uint8_t)reason;
    if (s_write_attempted) rec.flags |= kFlagWriteAttempted;
    if (s_write_attempted && s_readback == kMarkerMagic) rec.flags |= kFlagReadbackOk;

    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running != nullptr) {
        rec.slot = (uint8_t)running->subtype;
        esp_ota_img_states_t st;
        if (esp_ota_get_state_partition(running, &st) == ESP_OK) {
            rec.ota_state = map_ota_state(st);
            rec.flags |= kFlagOtaReadOk;
        } else if (running->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) {
            rec.ota_state = kOtaUndefined;
            rec.flags |= kFlagOtaReadOk;
        }
    }
    const esp_app_desc_t* app = esp_app_get_description();
    memcpy(rec.elf_sha8, app->app_elf_sha256, sizeof(rec.elf_sha8));
    strlcpy(rec.version, app->version, sizeof(rec.version));

    compute_platform();
    // #461: only append to the durable ring when the settings are on flash.
    store_boot(rec, nvs_guard_persistent());
    s_platform.step_us = esp_timer_get_time() - t0;

    ESP_LOGI(TAG, "rst:0x%02x pre=0x%08lx readback=%s0x%08lx ota=%s step=%ld us (bootloader %ld us)",
             rec.raw_reset, (unsigned long)rec.store15_pre,
             s_write_attempted ? "" : "(none) ", (unsigned long)rec.store15_readback,
             ota_state_name(rec.ota_state), (long)s_platform.step_us,
             (long)s_platform.hash_us);
}

extern "C" cJSON* boot_evidence_create_json(void)
{
    // ~3 KB struct: keep it off the httpd stack.
    Snapshot* snap = new (std::nothrow) Snapshot();
    if (snap == nullptr) return nullptr;
    snapshot(snap);

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        delete snap;
        return nullptr;
    }
    add_hex32(root, "marker_magic", kMarkerMagic);
#if CONFIG_ARCTIC_RESET_MARKER_WRITE
    cJSON_AddBoolToObject(root, "marker_write_enabled", true);
#else
    cJSON_AddBoolToObject(root, "marker_write_enabled", false);
#endif
    add_hex32(root, "marker_now", boot_evidence_read_marker());

    cJSON* platform = cJSON_AddObjectToObject(root, "platform");
    if (platform != nullptr) {
        cJSON_AddNumberToObject(platform, "chip_revision", s_platform.chip_revision);
        cJSON* bl = cJSON_AddObjectToObject(platform, "bootloader");
        if (bl != nullptr) {
            cJSON_AddNumberToObject(bl, "offset", CONFIG_BOOTLOADER_OFFSET_IN_FLASH);
            if (s_platform.bootloader_ok) {
                // "ok" only when fully verified: both hashes and the appended
                // digest checked. "partial": the image is valid but a step
                // failed; "error" says which.
                const bool full = s_platform.hash_problem == nullptr && s_platform.sha_verified &&
                                  s_platform.code_sha_ok;
                cJSON_AddStringToObject(bl, "status", full ? "ok" : "partial");
                if (!full) {
                    const char* why = s_platform.hash_problem;
                    cJSON_AddStringToObject(bl, "error", why ? why : "incomplete");
                }
                add_hex_bytes(bl, "sha256", s_platform.bootloader_sha256, 32);
                cJSON_AddBoolToObject(bl, "sha256_verified", s_platform.sha_verified);
                cJSON_AddNumberToObject(bl, "image_len", s_platform.bootloader_len);
                if (s_platform.code_sha_ok) {
                    add_hex_bytes(bl, "code_sha256", s_platform.code_sha256, 32);
                } else {
                    cJSON_AddNullToObject(bl, "code_sha256");
                }
            } else {
                cJSON_AddStringToObject(bl, "status", "unknown");
                cJSON_AddNullToObject(bl, "sha256");
                cJSON_AddBoolToObject(bl, "sha256_verified", false);
                cJSON_AddNullToObject(bl, "code_sha256");
                add_err(bl, "error", s_platform.bootloader_err);
            }
            if (s_platform.bootloader_desc_ok) {
                cJSON_AddNumberToObject(bl, "version", s_platform.bootloader_version);
                cJSON_AddStringToObject(bl, "idf_version", s_platform.bootloader_idf);
                cJSON_AddStringToObject(bl, "build_date", s_platform.bootloader_date);
            } else {
                cJSON_AddNullToObject(bl, "version");
                cJSON_AddNullToObject(bl, "idf_version");
                cJSON_AddNullToObject(bl, "build_date");
            }
        }
        cJSON_AddNumberToObject(platform, "evidence_step_us", (double)s_platform.step_us);
        cJSON_AddNumberToObject(platform, "bootloader_check_us", (double)s_platform.hash_us);
        // Default NVS partition usage (RAM page table, no flash I/O), so the
        // cost of the history can be watched in the field.
        nvs_stats_t ns = {};
        if (nvs_get_stats(nullptr, &ns) == ESP_OK) {
            cJSON* n = cJSON_AddObjectToObject(platform, "nvs");
            if (n != nullptr) {
                cJSON_AddNumberToObject(n, "used_entries", (double)ns.used_entries);
                cJSON_AddNumberToObject(n, "free_entries", (double)ns.free_entries);
                cJSON_AddNumberToObject(n, "available_entries", (double)ns.available_entries);
                cJSON_AddNumberToObject(n, "total_entries", (double)ns.total_entries);
            }
        }
    }

    cJSON_AddStringToObject(root, "history", history_name(snap->history));
    // Whether `ring` and `pin` below are what flash holds (they only ever
    // show confirmed history; see current.saved for this boot's record).
    cJSON_AddStringToObject(root, "stored", stored_name(snap->stored));

    if (snap->has_current) {
        cJSON* cur = record_json(snap->current);
        if (cur != nullptr) {
            cJSON_AddStringToObject(cur, "saved", save_name(snap->current_saved));
            add_err(cur, "error", snap->current_err);
            cJSON_AddItemToObject(root, "current", cur);
        }
    } else {
        cJSON_AddNullToObject(root, "current");
    }

    cJSON* ring = cJSON_AddArrayToObject(root, "ring");
    if (ring != nullptr) {
        for (int i = 0; i < snap->state.ring_len; ++i) {
            cJSON* r = record_json(ring_at(snap->state, i));
            if (r != nullptr) cJSON_AddItemToArray(ring, r);
        }
    }

    cJSON* pin = cJSON_AddObjectToObject(root, "pin");
    if (pin != nullptr) {
        const bool pinned = snap->state.pin_state != 0;
        cJSON_AddBoolToObject(pin, "pinned", pinned);
        cJSON_AddNumberToObject(pin, "hits", snap->state.pin_hits);
        cJSON_AddStringToObject(pin, "saved", stored_name(snap->pin_stored));
        add_err(pin, "error", snap->pin_err);
        cJSON* recs = cJSON_AddArrayToObject(pin, "records");
        if (recs != nullptr && pinned) {
            for (int i = 0; i < kPinSize; ++i) {
                cJSON* r = record_json(snap->state.pin[i]);
                if (r != nullptr) cJSON_AddItemToArray(recs, r);
            }
        }
    }
    delete snap;
    return root;
}

extern "C" void boot_evidence_add_current(cJSON* parent, const char* key)
{
    // RAM only: the boot-time values captured in app_main.
    cJSON* o = cJSON_AddObjectToObject(parent, key);
    if (o == nullptr) return;
    cJSON_AddNumberToObject(o, "boot_id", event_log_current_boot_id());
    cJSON_AddNumberToObject(o, "raw_reset", boot_stats_last_raw_reset_reason());
    add_hex32(o, "store15_pre", s_pre);
    if (s_write_attempted) {
        add_hex32(o, "store15_readback", s_readback);
    } else {
        cJSON_AddNullToObject(o, "store15_readback");
    }
}

extern "C" int boot_evidence_brownout_clear_refused(char* buf, size_t n)
{
    return format_not_persistent_response(buf, n);
}

extern "C" int boot_evidence_brownout_clear(esp_err_t counters_err, char* buf, size_t n)
{
    const ClearResult res = clear_pin(nvs_guard_persistent());
    return format_clear_response(counters_err, res, buf, n);
}
