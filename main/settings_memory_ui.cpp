/*
 * Arctic Heat Pump Controller
 * Settings memory warning UI (#461 stage 1). See settings_memory_ui.h.
 */
#include "settings_memory_ui.h"

#include "i18n/i18n.h"
#include "nvs_guard.h"
#include "ui_common.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>

namespace {

void (*s_open_wifi)(void) = nullptr;

bool defaults_mode()
{
    return nvs_guard_mode() == NVS_STORE_DEGRADED;
}

// "Settings → Security → Show One-Time Code", built from the menu labels so
// a rename can't leave stale text behind.
void menu_path(char* buf, size_t n, string_id_t a, string_id_t b, string_id_t c)
{
    if (c == STR_COUNT) {
        snprintf(buf, n, "%s → %s", i18n_get(a), i18n_get(b));
    } else {
        snprintf(buf, n, "%s → %s → %s", i18n_get(a), i18n_get(b), i18n_get(c));
    }
}

bool no_store()
{
    return nvs_guard_show_no_store();
}

string_id_t group_string(const char* g)
{
    if (strcmp(g, "sign_in") == 0) return STR_SETTINGS_MEMORY_GROUP_SIGN_IN;
    if (strcmp(g, "wifi") == 0) return STR_SETTINGS_MEMORY_GROUP_WIFI;
    if (strcmp(g, "https_certificate") == 0) return STR_SETTINGS_MEMORY_GROUP_HTTPS;
    if (strcmp(g, "integration_identity") == 0) return STR_SETTINGS_MEMORY_GROUP_HA;
    return STR_COUNT;
}

// A settings backup is the boot snapshot; there is none in most Defaults boots.
bool backup_available()
{
    size_t len = 0;
    return nvs_guard_snapshot(&len) != nullptr;
}

string_id_t reason_string()
{
    switch (nvs_guard_reason()) {
        case NVS_GUARD_REASON_NO_FREE_PAGES:         return STR_SETTINGS_MEMORY_REASON_FULL;
        case NVS_GUARD_REASON_NEW_VERSION:           return STR_SETTINGS_MEMORY_REASON_NEWER;
        case NVS_GUARD_REASON_CRITICAL_CHECK_FAILED: return STR_SETTINGS_MEMORY_REASON_INCONSISTENT;
        default:                                     return STR_SETTINGS_MEMORY_REASON_UNREADABLE;
    }
}

void left_align(lv_obj_t* label)
{
    if (label) lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
}

void banner_clicked(lv_event_t*)
{
    settings_memory_ui_show_dialog();
}

void wifi_clicked(lv_event_t* e)
{
    ui_dialog_dismiss_cb(e);
    if (s_open_wifi) s_open_wifi();
}

}  // namespace

extern "C" bool settings_memory_ui_active(void)
{
    return nvs_guard_mode() != NVS_STORE_FLASH;
}

extern "C" lv_color_t settings_memory_ui_color(void)
{
    return defaults_mode() ? UI_COLOR_ERROR : UI_COLOR_WARNING;
}

extern "C" const char* settings_memory_ui_title(void)
{
    if (no_store()) return i18n_get(STR_SETTINGS_MEMORY_BANNER_NO_STORE);
    return i18n_get(defaults_mode() ? STR_SETTINGS_MEMORY_BANNER_DEFAULTS
                                    : STR_SETTINGS_MEMORY_BANNER_RAM);
}

extern "C" void settings_memory_ui_set_wifi_handler(void (*open_wifi)(void))
{
    s_open_wifi = open_wifi;
}

extern "C" lv_obj_t* settings_memory_ui_create_banner(lv_obj_t* parent)
{
    lv_obj_t* banner = lv_obj_create(parent);
    lv_obj_set_size(banner, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(banner, 76, LV_PART_MAIN);
    lv_obj_set_style_bg_color(banner, UI_COLOR_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(banner, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(banner, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(banner, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(banner, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_column(banner, 12, LV_PART_MAIN);
    lv_obj_set_flex_flow(banner, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(banner, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(banner, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(banner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(banner, UI_COLOR_BTN_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_user_data(banner, (void*)"settings_memory_banner");
    lv_obj_add_event_cb(banner, banner_clicked, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* label = lv_label_create(banner);
    lv_obj_set_flex_grow(label, 1);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(label, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
    lv_obj_set_user_data(label, (void*)"settings_memory_banner_label");

    lv_obj_t* chevron = lv_label_create(banner);
    lv_label_set_text(chevron, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(chevron, UI_FONT_BODY, LV_PART_MAIN);

    if (!settings_memory_ui_active()) {
        lv_obj_add_flag(banner, LV_OBJ_FLAG_HIDDEN);
        return banner;
    }
    const lv_color_t c = settings_memory_ui_color();
    char text[128];
    snprintf(text, sizeof(text), LV_SYMBOL_WARNING "  %s", settings_memory_ui_title());
    lv_label_set_text(label, text);
    lv_obj_set_style_border_color(banner, c, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, c, LV_PART_MAIN);
    lv_obj_set_style_text_color(chevron, c, LV_PART_MAIN);
    return banner;
}

extern "C" void settings_memory_ui_show_dialog(void)
{
    if (!settings_memory_ui_active()) return;
    const bool defaults = defaults_mode();
    const bool none = defaults && no_store();
    // RAM mode claims "read correctly" only when nothing was lost or set aside.
    const bool complete = nvs_guard_lost_count() == 0 &&
                          nvs_guard_dropped_group_count() == 0 && nvs_guard_scan_complete();

    string_id_t body = STR_SETTINGS_MEMORY_BODY_RAM;
    if (none) {
        body = STR_SETTINGS_MEMORY_BODY_NO_STORE;
    } else if (defaults) {
        body = STR_SETTINGS_MEMORY_BODY_DEFAULTS;
    } else if (!complete) {
        body = STR_SETTINGS_MEMORY_BODY_RAM_PARTIAL;
    }
    lv_obj_t* dlg = ui_dialog_create_ex(
        settings_memory_ui_title(), i18n_get(body),
        UI_DIALOG_LAYOUT_CENTER, "settings_memory_dialog", "settings_memory_dialog_panel");
    ui_dialog_set_title_color(dlg, settings_memory_ui_color());

    char line[320];
    char path[160];
    if (defaults && nvs_guard_new_version()) {
        ui_dialog_add_text(dlg, i18n_get(STR_SETTINGS_MEMORY_BODY_NEWER));
        // A restart can roll back to the older image, which may wipe them.
        lv_obj_t* warn = ui_dialog_add_text(dlg, i18n_get(STR_SETTINGS_MEMORY_NEWER_WARNING));
        if (warn) {
            lv_obj_set_style_text_color(warn, UI_COLOR_ERROR, LV_PART_MAIN);
            lv_obj_set_user_data(warn, (void*)"settings_memory_newer_warning");
        }
    }
    if (!defaults) {
        ui_dialog_add_text(dlg, i18n_get(backup_available() ? STR_SETTINGS_MEMORY_REPAIR_BACKUP
                                                            : STR_SETTINGS_MEMORY_REPAIR));
    }
    if (defaults && !none) {
        // "Until it's repaired:" and the three steps as one block.
        char steps[900];
        size_t used = 0;
        auto add = [&](const char* s) {
            int n = snprintf(steps + used, sizeof(steps) - used, "%s%s", used ? "\n" : "", s);
            if (n > 0) used = used + static_cast<size_t>(n) < sizeof(steps)
                                  ? used + static_cast<size_t>(n) : sizeof(steps) - 1;
        };
        add(i18n_get(STR_SETTINGS_MEMORY_UNTIL_REPAIRED));
        menu_path(path, sizeof(path), STR_SETTINGS, STR_SETTINGS_WIFI, STR_COUNT);
        snprintf(line, sizeof(line), i18n_get(STR_SETTINGS_MEMORY_STEP_WIFI_FMT), path);
        add(line);
        menu_path(path, sizeof(path), STR_SETTINGS, STR_SETTINGS_SECURITY, STR_SECURITY_SHOW_CODE);
        snprintf(line, sizeof(line), i18n_get(STR_SETTINGS_MEMORY_STEP_WEB_FMT), path);
        add(line);
        add(i18n_get(STR_SETTINGS_MEMORY_STEP_HA));
        ui_dialog_add_text(dlg, steps);
        ui_dialog_add_text(dlg, i18n_get(STR_SETTINGS_MEMORY_BODY_DEFAULTS_END));
        // As in RAM mode: save the boot copy before anyone repairs it.
        if (backup_available()) ui_dialog_add_text(dlg, i18n_get(STR_SETTINGS_MEMORY_BACKUP_FIRST));
    }

    // Installer line: the reason in words, how many settings didn't load and
    // which groups were set aside.
    char reason[300];
    snprintf(reason, sizeof(reason), "%s", i18n_get(reason_string()));
    if (!defaults && nvs_guard_lost_count() > 0) {
        char lost[96];
        if (nvs_guard_lost_count() == 1) {
            snprintf(lost, sizeof(lost), "%s", i18n_get(STR_SETTINGS_MEMORY_LOST_ONE));
        } else {
            snprintf(lost, sizeof(lost), i18n_get(STR_SETTINGS_MEMORY_LOST_FMT),
                     static_cast<unsigned>(nvs_guard_lost_count()));
        }
        const size_t r = strlen(reason);
        snprintf(reason + r, sizeof(reason) - r, ". %s", lost);
    }
    if (!defaults && !nvs_guard_scan_complete()) {
        const size_t r = strlen(reason);
        snprintf(reason + r, sizeof(reason) - r, ". %s",
                 i18n_get(STR_SETTINGS_MEMORY_SCAN_INCOMPLETE));
    }
    if (!defaults && nvs_guard_dropped_group_count() > 0) {
        char groups[160] = "";
        for (uint32_t i = 0; i < nvs_guard_dropped_group_count(); ++i) {
            const string_id_t id = group_string(nvs_guard_dropped_group(i));
            if (id == STR_COUNT) continue;
            const size_t g = strlen(groups);
            snprintf(groups + g, sizeof(groups) - g, "%s%s", g ? ", " : "", i18n_get(id));
        }
        char dropped[200];
        snprintf(dropped, sizeof(dropped), i18n_get(STR_SETTINGS_MEMORY_DROPPED_FMT), groups);
        const size_t r = strlen(reason);
        snprintf(reason + r, sizeof(reason) - r, ". %s", dropped);
    }
    snprintf(line, sizeof(line), i18n_get(STR_SETTINGS_MEMORY_DETAILS_FMT), reason);
    lv_obj_t* details = ui_dialog_add_text(dlg, line);
    if (details) lv_obj_set_user_data(details, (void*)"settings_memory_details");

    // Left-align the whole body (message, steps, details), as the web does;
    // only the title stays centred. Panel children: title, body..., actions.
    if (lv_obj_t* panel = lv_obj_get_child(dlg, 0)) {
        const uint32_t n = lv_obj_get_child_count(panel);
        for (uint32_t i = 1; i + 1 < n; ++i) left_align(lv_obj_get_child(panel, i));
    }

    const bool wifi_down = wifi_mgr_get_state() != WIFI_MGR_STATE_CONNECTED;
    const bool offer_wifi = defaults && !none && wifi_down && s_open_wifi;
    // Close is the filled action unless "Set Up WiFi" is offered beside it.
    ui_dialog_add_action(dlg, i18n_get(STR_CLOSE), "settings_memory_close",
                         offer_wifi ? UI_DIALOG_ACTION_SECONDARY : UI_DIALOG_ACTION_PRIMARY,
                         ui_dialog_dismiss_cb);
    if (offer_wifi) {
        ui_dialog_add_action(dlg, i18n_get(STR_SETTINGS_MEMORY_SET_UP_WIFI),
                             "settings_memory_wifi", UI_DIALOG_ACTION_PRIMARY, wifi_clicked);
    }
}

extern "C" void settings_memory_ui_add_factory_reset_notice(lv_obj_t* dialog)
{
    if (!dialog || !settings_memory_ui_active()) return;
    char text[520];
    snprintf(text, sizeof(text), LV_SYMBOL_WARNING "  %s%s%s",
             i18n_get(STR_FACTORY_RESET_SETTINGS_MEMORY_NOTICE),
             backup_available() ? " " : "",
             backup_available() ? i18n_get(STR_FACTORY_RESET_SETTINGS_MEMORY_BACKUP) : "");
    lv_obj_t* label = ui_dialog_add_text(dialog, text);
    if (!label) return;
    lv_obj_set_style_text_color(label, UI_COLOR_WARNING, LV_PART_MAIN);
    lv_obj_set_user_data(label, (void*)"factory_reset_settings_memory_notice");
    // Above the description: panel children are title, message, extras, actions.
    lv_obj_move_to_index(label, 1);
}
