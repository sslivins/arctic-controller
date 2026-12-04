/*
 * Arctic Heat Pump Controller
 * Settings - Home Assistant pairing screen
 */
#include "settings_home_assistant_screen.h"

#include "settings_common.h"
#include "settings_menu.h"
#include "auth_manager.h"
#include "setup_pairing.h"
#include "ha_integration.h"
#include "i18n/i18n.h"
#include "fonts/fonts.h"
#include "../ui_common.h"
#include "../ui_overlay.h"

#include <mbedtls/platform_util.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// The pairing screen shows the exact name Home Assistant will display for the
// device so a user with more than one controller can tell them apart. This
// must stay in sync with the title produced by the hass-macon integration
// (custom_components/macon/config_flow.py): "Macon Heat Pump Controller <LAST4>"
// where <LAST4> is the upper-cased last 4 characters of the device_id.
static const char* HA_DEVICE_NAME_PREFIX = "Macon Heat Pump Controller";

// The pairing window can be opened here, from the web dashboard or by a
// client's request landing on an open window; the screen shows whichever is
// active. The web handlers never touch these widgets: the 1 s timer reads the
// window's state and re-reads the code when its generation changes. Clients
// removed here or from the web disappear from both on the next tick.
typedef struct {
    lv_obj_t* row;
    lv_obj_t* name_label;
    lv_obj_t* detail_label;
    uint32_t id;
} client_row_t;

typedef struct {
    bool visible;
    // This screen opened the window, so leaving it closes the window.
    bool pairing_started;
    // A window was open while the screen was up, so a timeout can be shown as
    // "Code expired" (and not just whatever happened before it was opened).
    bool saw_window;
    // Generation of the code in pairing_code (see setup_pairing_status_t).
    uint32_t code_generation;
    bool have_code;
    home_assistant_screen_config_t config;
    lv_obj_t* screen;
    lv_obj_t* status_label;
    lv_obj_t* device_name_label;
    lv_obj_t* expired_label;
    lv_obj_t* description_label;
    lv_obj_t* code_title;
    lv_obj_t* code_label;
    lv_obj_t* countdown_row;
    lv_obj_t* countdown_label;
    lv_obj_t* new_code_btn;
    lv_obj_t* grant_label;
    lv_obj_t* requester_label;
    lv_obj_t* replaces_label;
    lv_obj_t* clients_header;
    lv_obj_t* clients_card;
    client_row_t rows[AUTH_INTEGRATION_MAX_CLIENTS];
    lv_obj_t* pairing_btn;
    lv_obj_t* pairing_btn_label;
    lv_obj_t* read_only_btn;
    // Remove confirmation (top layer) and the client it would remove.
    lv_obj_t* remove_overlay;
    uint32_t remove_id;
    lv_timer_t* timer;
    char pairing_code[SETUP_PAIRING_CODE_LEN + 1];
} home_assistant_screen_state_t;

static home_assistant_screen_state_t state = {};

// Test tags, one per row.
static const char* const ROW_NAME_TAGS[AUTH_INTEGRATION_MAX_CLIENTS] = {
    "home_assistant_client_name_0", "home_assistant_client_name_1",
    "home_assistant_client_name_2", "home_assistant_client_name_3",
};
static const char* const ROW_DETAIL_TAGS[AUTH_INTEGRATION_MAX_CLIENTS] = {
    "home_assistant_client_detail_0", "home_assistant_client_detail_1",
    "home_assistant_client_detail_2", "home_assistant_client_detail_3",
};
static const char* const ROW_REMOVE_TAGS[AUTH_INTEGRATION_MAX_CLIENTS] = {
    "home_assistant_client_remove_0", "home_assistant_client_remove_1",
    "home_assistant_client_remove_2", "home_assistant_client_remove_3",
};

#define COLOR_ICON_BTN lv_color_hex(0x2c3d63)
#define COLOR_ROW_RULE lv_color_hex(0x2c3a5e)
#define COLOR_TRASH_BG lv_color_hex(0x3a2330)
#define COLOR_TRASH lv_color_hex(0xff6b6b)
// time() below this means the clock has not been set yet.
#define MIN_VALID_EPOCH 1600000000LL

static void refresh_ui(void);
static void back_btn_cb(lv_event_t* event);
static void pairing_btn_cb(lv_event_t* event);
static void read_only_btn_cb(lv_event_t* event);
static void new_code_btn_cb(lv_event_t* event);
static void remove_btn_cb(lv_event_t* event);

static void set_hidden(lv_obj_t* obj, bool hidden)
{
    if (hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static void set_text_if_changed(lv_obj_t* label, const char* text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

static const char* scope_text(auth_integration_scope_t scope)
{
    return scope == AUTH_INTEGRATION_SCOPE_CONTROL
        ? i18n_get(STR_HA_SCOPE_CONTROL)
        : i18n_get(STR_HA_SCOPE_READ);
}

static void forget_code(void)
{
    mbedtls_platform_zeroize(state.pairing_code, sizeof(state.pairing_code));
    state.have_code = false;
}

static lv_obj_t* create_button(
    lv_obj_t* parent,
    const char* text,
    lv_color_t color,
    lv_event_cb_t callback,
    const char* tag)
{
    lv_obj_t* button = lv_btn_create(parent);
    lv_obj_set_size(button, LV_PCT(100), 70);
    lv_obj_set_style_bg_color(button, color, LV_PART_MAIN);
    lv_obj_set_style_radius(button, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(button, 0, LV_PART_MAIN);
    lv_obj_set_user_data(button, (void*)tag);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, NULL);

    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(0x0d1117), LV_PART_MAIN);
    lv_obj_center(label);
    return button;
}

static lv_obj_t* create_card(lv_obj_t* parent)
{
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, COLOR_CARD, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 22, LV_PART_MAIN);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 12, LV_PART_MAIN);
    disable_scrolling(card);
    return card;
}

// "Control · used 3 min ago", or "never used".
static void format_client_detail(
    const auth_integration_client_t& client,
    int64_t now,
    char* out,
    size_t out_size)
{
    char used[48];
    used[0] = '\0';
    if (client.last_used_at <= 0) {
        snprintf(used, sizeof(used), "%s", i18n_get(STR_HA_NEVER_USED));
    } else if (now >= MIN_VALID_EPOCH) {
        const int64_t age = now > client.last_used_at ? now - client.last_used_at : 0;
        if (age < 60) {
            snprintf(used, sizeof(used), i18n_get(STR_HA_USED_SECONDS), (unsigned)age);
        } else if (age < 3600) {
            snprintf(used, sizeof(used), i18n_get(STR_HA_USED_MINUTES), (unsigned)(age / 60));
        } else if (age < 86400) {
            snprintf(used, sizeof(used), i18n_get(STR_HA_USED_HOURS), (unsigned)(age / 3600));
        } else {
            snprintf(used, sizeof(used), i18n_get(STR_HA_USED_DAYS), (unsigned)(age / 86400));
        }
    }
    if (used[0] != '\0') {
        snprintf(out, out_size, "%s \xC2\xB7 %s", scope_text(client.scope), used);
    } else {
        snprintf(out, out_size, "%s", scope_text(client.scope));
    }
}

static void dismiss_remove_overlay(void)
{
    if (state.remove_overlay) {
        lv_obj_delete(state.remove_overlay);
        state.remove_overlay = NULL;
    }
}

// One row per paired client. The rows are made once and refilled in place,
// since this runs every second.
static void refresh_clients(bool hidden)
{
    auth_integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    const int count =
        auth_mgr_list_integration_clients(clients, AUTH_INTEGRATION_MAX_CLIENTS);
    const int64_t now = (int64_t)time(NULL);
    bool remove_target_present = false;
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        client_row_t& row = state.rows[i];
        if (i >= count) {
            row.id = 0;
            set_hidden(row.row, true);
            continue;
        }
        char detail[96];
        format_client_detail(clients[i], now, detail, sizeof(detail));
        set_text_if_changed(row.name_label, clients[i].name);
        set_text_if_changed(row.detail_label, detail);
        row.id = clients[i].id;
        if (clients[i].id == state.remove_id) {
            remove_target_present = true;
        }
        set_hidden(row.row, false);
    }
    // Removed elsewhere (the web) while the confirmation was up.
    if (state.remove_overlay && !remove_target_present) {
        dismiss_remove_overlay();
    }
    set_hidden(state.clients_header, hidden || count == 0);
    set_hidden(state.clients_card, hidden || count == 0);
}

// What the open window grants, so the person reading out the code knows.
static void refresh_grant(const setup_pairing_status_t& pairing)
{
    char text[160];
    if (pairing.state == SETUP_PAIRING_STATE_REQUESTED) {
        const bool downgraded = pairing.scope != pairing.requested_scope;
        snprintf(text, sizeof(text),
                 i18n_get(downgraded ? STR_HA_REQUEST_DOWNGRADED
                          : pairing.scope == AUTH_INTEGRATION_SCOPE_CONTROL
                              ? STR_HA_REQUEST_CONTROL
                              : STR_HA_REQUEST_READ),
                 pairing.name);
    } else {
        snprintf(text, sizeof(text), i18n_get(STR_HA_GRANTS), pairing.name,
                 scope_text(pairing.scope));
    }
    set_text_if_changed(state.grant_label, text);

    if (pairing.requester_ip[0] != '\0') {
        snprintf(text, sizeof(text), i18n_get(STR_HA_REQUEST_FROM),
                 pairing.requester_ip);
        set_text_if_changed(state.requester_label, text);
    }
    set_hidden(state.requester_label, pairing.requester_ip[0] == '\0');

    // Names the client a claim would replace, as stored (names match
    // case-insensitively).
    auth_integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    const int count =
        auth_mgr_list_integration_clients(clients, AUTH_INTEGRATION_MAX_CLIENTS);
    const auth_integration_client_t* existing = nullptr;
    for (int i = 0; i < count; ++i) {
        if (auth_mgr_integration_name_equal(clients[i].name, pairing.name)) {
            existing = &clients[i];
            break;
        }
    }
    if (existing != nullptr) {
        snprintf(text, sizeof(text), i18n_get(STR_HA_REPLACES_EXISTING),
                 existing->name, scope_text(existing->scope));
        set_text_if_changed(state.replaces_label, text);
    }
    set_hidden(state.replaces_label, existing == nullptr);
}

static void refresh_ui(void)
{
    if (!state.visible) {
        return;
    }

    const setup_pairing_status_t pairing = setup_pairing_get_status();
    const bool paired = auth_mgr_has_integration_token();
    const bool open = pairing.state != SETUP_PAIRING_STATE_CLOSED;
    // A pending request reads like the web panel: who is asking, from where,
    // what it replaces, the hint, then the code. The paired status, client
    // list and device name step aside for it.
    const bool requesting = pairing.state == SETUP_PAIRING_STATE_REQUESTED;
    refresh_clients(requesting);

    lv_label_set_text(
        state.status_label,
        paired ? i18n_get(STR_HA_PAIRED) : i18n_get(STR_HA_NOT_PAIRED));
    lv_obj_set_style_text_color(
        state.status_label,
        paired ? COLOR_SUCCESS : COLOR_WARNING,
        LV_PART_MAIN);

    if (open && (!state.have_code ||
                 state.code_generation != pairing.generation)) {
        state.have_code = setup_pairing_copy_code(
            state.pairing_code, &state.code_generation);
    }

    if (open && state.have_code) {
        state.saw_window = true;
        char hint[256];
        snprintf(hint, sizeof(hint), i18n_get(STR_HA_PAIRING_ACTIVE),
                 pairing.name);
        set_text_if_changed(state.description_label, hint);
        refresh_grant(pairing);
        set_hidden(state.status_label, requesting);
        set_hidden(state.device_name_label, requesting);
        set_hidden(state.expired_label, true);
        set_hidden(state.description_label, false);
        set_hidden(state.grant_label, false);
        set_hidden(state.code_title, requesting);
        set_hidden(state.code_label, false);
        set_hidden(state.countdown_row, false);
        // A new code only replaces a request's code (an open window's code
        // was read out by whoever opened it).
        set_hidden(state.new_code_btn, !requesting);
        set_text_if_changed(state.code_label, state.pairing_code);

        char countdown[64];
        snprintf(
            countdown,
            sizeof(countdown),
            i18n_get(STR_HA_EXPIRES_IN),
            pairing.remaining_seconds / 60,
            pairing.remaining_seconds % 60);
        set_text_if_changed(state.countdown_label, countdown);
        set_text_if_changed(
            state.pairing_btn_label,
            i18n_get(requesting ? STR_HA_DENY : STR_HA_CANCEL_PAIRING));
        lv_obj_set_style_bg_color(
            state.pairing_btn, requesting ? COLOR_ERROR : COLOR_WARNING,
            LV_PART_MAIN);
        set_hidden(state.read_only_btn,
                   !requesting ||
                       pairing.scope != AUTH_INTEGRATION_SCOPE_CONTROL);
    } else {
        if (state.have_code) {
            forget_code();
        }
        // The window this screen watched ran out: say so, and offer a new
        // one. A client that had asked has to ask again.
        const bool expired = state.saw_window && pairing.expired;
        state.pairing_started = false;
        set_hidden(state.status_label, false);
        set_hidden(state.device_name_label, false);
        set_hidden(state.expired_label, !expired);
        lv_label_set_text(state.code_label, "");
        // Once paired the client list says it all.
        set_text_if_changed(
            state.description_label, i18n_get(STR_HA_PAIRING_DESCRIPTION));
        set_hidden(state.description_label, expired || paired);
        set_hidden(state.grant_label, true);
        set_hidden(state.requester_label, true);
        set_hidden(state.replaces_label, true);
        set_hidden(state.code_title, true);
        set_hidden(state.code_label, true);
        set_hidden(state.countdown_row, true);
        set_hidden(state.read_only_btn, true);
        set_text_if_changed(
            state.pairing_btn_label,
            i18n_get(expired ? STR_HA_GET_NEW_CODE
                     : paired ? STR_HA_PAIR_NEW
                              : STR_HA_START_PAIRING));
        lv_obj_set_style_bg_color(
            state.pairing_btn, COLOR_ACCENT, LV_PART_MAIN);
    }
}

static void timer_cb(lv_timer_t* timer)
{
    (void)timer;
    refresh_ui();
}

static void back_btn_cb(lv_event_t* event)
{
    (void)event;
    home_assistant_screen_close();
    if (state.config.on_back) {
        state.config.on_back();
    }
}

// Start pairing (also "Get a new code" after one expired), or cancel it. With
// a request pending this is Deny, which also just closes the window.
static void pairing_btn_cb(lv_event_t* event)
{
    (void)event;
    const setup_pairing_status_t pairing = setup_pairing_get_status();
    if (pairing.state != SETUP_PAIRING_STATE_CLOSED) {
        setup_pairing_cancel();
        state.pairing_started = false;
        forget_code();
    } else if (!setup_pairing_start(state.pairing_code)) {
        set_hidden(state.description_label, false);
        lv_label_set_text(
            state.description_label, i18n_get(STR_HA_PAIRING_FAILED));
        return;
    } else {
        state.pairing_started = true;
        // refresh_ui re-reads the code with its generation.
        forget_code();
    }
    refresh_ui();
}

static void read_only_btn_cb(lv_event_t* event)
{
    (void)event;
    setup_pairing_downgrade();
    refresh_ui();
}

static void new_code_btn_cb(lv_event_t* event)
{
    (void)event;
    setup_pairing_regenerate(nullptr);
    refresh_ui();
}

static void remove_cancel_cb(lv_event_t* event)
{
    (void)event;
    dismiss_remove_overlay();
}

// Same call as the web's per-client remove (POST /api/ha/revoke {"id"}).
static void remove_confirm_cb(lv_event_t* event)
{
    (void)event;
    const uint32_t id = state.remove_id;
    state.remove_id = 0;
    dismiss_remove_overlay();
    if (id != 0) {
        auth_mgr_revoke_integration_client(id);
    }
    refresh_ui();
}

static void remove_btn_cb(lv_event_t* event)
{
    const intptr_t index = (intptr_t)lv_event_get_user_data(event);
    if (state.remove_overlay || index < 0 ||
        index >= AUTH_INTEGRATION_MAX_CLIENTS || state.rows[index].id == 0) {
        return;
    }
    state.remove_id = state.rows[index].id;
    char title[AUTH_INTEGRATION_NAME_MAX + 48];
    snprintf(title, sizeof(title), i18n_get(STR_HA_REMOVE_TITLE),
             lv_label_get_text(state.rows[index].name_label));
    state.remove_overlay = ui_dialog_create_ex(
        title, i18n_get(STR_HA_REMOVE_BODY), UI_DIALOG_LAYOUT_CENTER,
        "home_assistant_remove_overlay", "home_assistant_remove_panel");
    if (!state.remove_overlay) {
        state.remove_id = 0;
        return;
    }
    // The dialog lives on the top layer, so it can also be torn down by the
    // shell's lv_obj_clean(lv_layer_top()); clear our handle either way.
    ui_overlay_track(state.remove_overlay, &state.remove_overlay);
    ui_dialog_add_action(state.remove_overlay, i18n_get(STR_CANCEL),
                         "home_assistant_remove_cancel",
                         UI_DIALOG_ACTION_SECONDARY, remove_cancel_cb);
    ui_dialog_add_action(state.remove_overlay, i18n_get(STR_HA_REMOVE),
                         "home_assistant_remove_confirm",
                         UI_DIALOG_ACTION_DANGER, remove_confirm_cb);
}

static lv_obj_t* create_text(
    lv_obj_t* parent,
    const char* tag,
    const lv_font_t* font,
    lv_color_t color)
{
    lv_obj_t* label = lv_label_create(parent);
    if (tag != nullptr) {
        lv_obj_set_user_data(label, (void*)tag);
    }
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, color, LV_PART_MAIN);
    return label;
}

static void create_client_rows(lv_obj_t* parent)
{
    for (int i = 0; i < AUTH_INTEGRATION_MAX_CLIENTS; ++i) {
        client_row_t& row = state.rows[i];
        row.row = lv_obj_create(parent);
        lv_obj_set_size(row.row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row.row, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_radius(row.row, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(row.row, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(row.row, 14, LV_PART_MAIN);
        lv_obj_set_style_border_width(row.row, i == 0 ? 0 : 1, LV_PART_MAIN);
        lv_obj_set_style_border_side(row.row, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
        lv_obj_set_style_border_color(row.row, COLOR_ROW_RULE, LV_PART_MAIN);
        lv_obj_set_flex_flow(row.row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row.row, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row.row, 16, LV_PART_MAIN);
        disable_scrolling(row.row);

        lv_obj_t* text = lv_obj_create(row.row);
        lv_obj_set_height(text, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(text, 1);
        lv_obj_set_style_bg_opa(text, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(text, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(text, 0, LV_PART_MAIN);
        lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(text, 4, LV_PART_MAIN);
        disable_scrolling(text);
        row.name_label = create_text(text, ROW_NAME_TAGS[i], FONT_NORMAL, COLOR_TEXT);
        row.detail_label =
            create_text(text, ROW_DETAIL_TAGS[i], &montserrat_20_latin, COLOR_TEXT_DIM);

        lv_obj_t* remove = lv_btn_create(row.row);
        lv_obj_set_size(remove, 64, 64);
        lv_obj_set_style_bg_color(remove, COLOR_TRASH_BG, LV_PART_MAIN);
        lv_obj_set_style_radius(remove, 12, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(remove, 0, LV_PART_MAIN);
        lv_obj_set_user_data(remove, (void*)ROW_REMOVE_TAGS[i]);
        lv_obj_add_event_cb(remove, remove_btn_cb, LV_EVENT_CLICKED,
                            (void*)(intptr_t)i);
        lv_obj_t* icon = lv_label_create(remove);
        lv_label_set_text(icon, LV_SYMBOL_TRASH);
        lv_obj_set_style_text_font(icon, FONT_NORMAL, LV_PART_MAIN);
        lv_obj_set_style_text_color(icon, COLOR_TRASH, LV_PART_MAIN);
        lv_obj_center(icon);
        lv_obj_add_flag(row.row, LV_OBJ_FLAG_HIDDEN);
    }
}

void home_assistant_screen_create(
    const home_assistant_screen_config_t* config)
{
    if (state.visible) {
        return;
    }

    memset(&state, 0, sizeof(state));
    if (config) {
        state.config = *config;
    }

    state.screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(state.screen, COLOR_BG, LV_PART_MAIN);
    disable_scrolling(state.screen);

    const int32_t screen_height =
        lv_display_get_vertical_resolution(lv_display_get_default());
    const int32_t header_height =
        screen_height * HEADER_HEIGHT_PCT / 100;

    lv_obj_t* header = lv_obj_create(state.screen);
    lv_obj_set_size(header, LV_PCT(100), header_height);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(header, COLOR_HEADER, LV_PART_MAIN);
    lv_obj_set_style_border_width(header, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(header, 0, LV_PART_MAIN);
    disable_scrolling(header);

    lv_obj_t* back = lv_btn_create(header);
    lv_obj_set_size(back, 50, 50);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 15, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x3d4f6f), LV_PART_MAIN);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_user_data(back, (void*)"home_assistant_back");
    lv_obj_add_event_cb(back, back_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* back_label = lv_label_create(back);
    lv_label_set_text(back_label, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(back_label, FONT_LARGE, LV_PART_MAIN);
    lv_obj_set_style_text_color(back_label, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_center(back_label);

    lv_obj_t* title = lv_label_create(header);
    lv_label_set_text(title, i18n_get(STR_HA_TITLE));
    lv_obj_set_style_text_font(title, UI_FONT_HEADER, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, COLOR_TEXT, LV_PART_MAIN);
    lv_obj_center(title);

    // Scrolls if an open window and four clients don't fit.
    lv_obj_t* content = lv_obj_create(state.screen);
    lv_obj_set_size(content, LV_PCT(100), screen_height - header_height);
    lv_obj_set_pos(content, 0, header_height);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(content, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(content, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(content, 20, LV_PART_MAIN);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 16, LV_PART_MAIN);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_AUTO);

    lv_obj_t* card = create_card(content);

    state.status_label = lv_label_create(card);
    lv_obj_set_user_data(
        state.status_label, (void*)"home_assistant_status");
    lv_obj_set_style_text_font(state.status_label, FONT_LARGE, LV_PART_MAIN);

    state.device_name_label = create_text(
        card, "home_assistant_device_name", FONT_NORMAL, COLOR_TEXT_DIM);
    {
        const char* device_id = arctic::ha::deviceId();
        const size_t id_len = strlen(device_id);
        char last4[5] = {};
        const char* suffix =
            id_len >= 4 ? device_id + (id_len - 4) : device_id;
        for (size_t i = 0; i < 4 && suffix[i] != '\0'; ++i) {
            last4[i] = (char)toupper((unsigned char)suffix[i]);
        }
        char device_name[64];
        snprintf(
            device_name, sizeof(device_name), "%s %s",
            HA_DEVICE_NAME_PREFIX, last4);
        lv_label_set_text(state.device_name_label, device_name);
    }

    state.expired_label = create_text(
        card, "home_assistant_expired", FONT_LARGE, COLOR_WARNING);
    lv_label_set_text(state.expired_label, i18n_get(STR_HA_CODE_EXPIRED));

    state.grant_label =
        create_text(card, "home_assistant_grant", FONT_LARGE, COLOR_TEXT);
    state.requester_label = create_text(
        card, "home_assistant_requester", FONT_NORMAL, COLOR_TEXT_DIM);
    state.replaces_label = create_text(
        card, "home_assistant_replaces", FONT_NORMAL, COLOR_WARNING);
    state.description_label = create_text(
        card, "home_assistant_description", FONT_NORMAL, COLOR_TEXT_DIM);

    state.code_title = lv_label_create(card);
    lv_label_set_text(state.code_title, i18n_get(STR_HA_PAIRING_CODE));
    lv_obj_set_style_text_font(state.code_title, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.code_title, COLOR_TEXT_DIM, LV_PART_MAIN);

    state.code_label = lv_label_create(card);
    lv_obj_set_user_data(
        state.code_label, (void*)"home_assistant_code");
    lv_obj_set_width(state.code_label, LV_PCT(100));
    lv_obj_set_style_text_font(
        state.code_label, &montserrat_40_latin, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.code_label, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(state.code_label, 12, LV_PART_MAIN);
    lv_obj_set_style_text_align(
        state.code_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    // "Expires in 4:12" with the new-code button right beside it.
    state.countdown_row = lv_obj_create(card);
    lv_obj_set_size(state.countdown_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(state.countdown_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.countdown_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(state.countdown_row, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(state.countdown_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(state.countdown_row, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(state.countdown_row, 20, LV_PART_MAIN);
    disable_scrolling(state.countdown_row);

    state.countdown_label = lv_label_create(state.countdown_row);
    lv_obj_set_user_data(
        state.countdown_label, (void*)"home_assistant_countdown");
    lv_label_set_text(state.countdown_label, "");
    lv_obj_set_style_text_font(
        state.countdown_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(
        state.countdown_label, COLOR_WARNING, LV_PART_MAIN);

    state.new_code_btn = lv_btn_create(state.countdown_row);
    lv_obj_set_size(state.new_code_btn, 64, 64);
    lv_obj_set_style_bg_color(state.new_code_btn, COLOR_ICON_BTN, LV_PART_MAIN);
    lv_obj_set_style_radius(state.new_code_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(state.new_code_btn, 0, LV_PART_MAIN);
    lv_obj_set_user_data(state.new_code_btn, (void*)"home_assistant_new_code");
    lv_obj_add_event_cb(state.new_code_btn, new_code_btn_cb, LV_EVENT_CLICKED, NULL);
    {
        lv_obj_t* icon = lv_label_create(state.new_code_btn);
        lv_label_set_text(icon, LV_SYMBOL_REFRESH);
        lv_obj_set_style_text_font(icon, FONT_NORMAL, LV_PART_MAIN);
        lv_obj_set_style_text_color(icon, COLOR_ACCENT, LV_PART_MAIN);
        lv_obj_center(icon);
    }

    state.clients_header = lv_label_create(content);
    lv_obj_set_user_data(state.clients_header, (void*)"home_assistant_clients_header");
    lv_label_set_text(state.clients_header, i18n_get(STR_HA_PAIRED_CLIENTS));
    lv_obj_set_style_text_font(state.clients_header, &montserrat_20_latin, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.clients_header, COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(state.clients_header, 1, LV_PART_MAIN);
    lv_obj_set_style_pad_left(state.clients_header, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_top(state.clients_header, 8, LV_PART_MAIN);

    state.clients_card = create_card(content);
    lv_obj_set_user_data(state.clients_card, (void*)"home_assistant_clients");
    lv_obj_set_style_pad_ver(state.clients_card, 4, LV_PART_MAIN);
    lv_obj_set_style_pad_row(state.clients_card, 0, LV_PART_MAIN);
    create_client_rows(state.clients_card);

    state.read_only_btn = create_button(
        content,
        i18n_get(STR_HA_GRANT_READ_ONLY),
        COLOR_ACCENT,
        read_only_btn_cb,
        "home_assistant_read_only");

    state.pairing_btn = create_button(
        content,
        i18n_get(STR_HA_START_PAIRING),
        COLOR_ACCENT,
        pairing_btn_cb,
        "home_assistant_pair");
    state.pairing_btn_label = lv_obj_get_child(state.pairing_btn, 0);

    state.visible = true;
    state.timer = lv_timer_create(timer_cb, 1000, NULL);
    refresh_ui();
    lv_screen_load_anim(
        state.screen, LV_SCR_LOAD_ANIM_MOVE_LEFT, 300, 0, false);
}

void home_assistant_screen_close(void)
{
    if (!state.visible) {
        return;
    }
    if (state.timer) {
        lv_timer_delete(state.timer);
        state.timer = NULL;
    }
    if (state.pairing_started) {
        setup_pairing_cancel();
    }
    // The confirmation lives on the top layer, so it would outlive this
    // screen unless it is dismissed explicitly.
    dismiss_remove_overlay();
    forget_code();
    state.visible = false;
    state.screen = NULL;
}

bool home_assistant_screen_is_visible(void)
{
    return state.visible;
}
