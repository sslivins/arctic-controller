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

#include <mbedtls/platform_util.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

// The pairing screen shows the exact name Home Assistant will display for the
// device so a user with more than one controller can tell them apart. This
// must stay in sync with the title produced by the hass-macon integration
// (custom_components/macon/config_flow.py): "Macon Heat Pump Controller <LAST4>"
// where <LAST4> is the upper-cased last 4 characters of the device_id.
static const char* HA_DEVICE_NAME_PREFIX = "Macon Heat Pump Controller";

// The pairing window can be opened here, from the web dashboard or by a
// client's request landing on an open window; the screen shows whichever is
// active. The web handlers never touch these widgets: the 1 s timer reads the
// window's state and re-reads the code when its generation changes.
typedef struct {
    bool visible;
    // This screen opened the window, so leaving it closes the window.
    bool pairing_started;
    // Generation of the code in pairing_code (see setup_pairing_status_t).
    uint32_t code_generation;
    bool have_code;
    home_assistant_screen_config_t config;
    lv_obj_t* screen;
    lv_obj_t* status_label;
    lv_obj_t* clients_label;
    lv_obj_t* device_name_label;
    lv_obj_t* description_label;
    lv_obj_t* code_title;
    lv_obj_t* code_label;
    lv_obj_t* countdown_label;
    lv_obj_t* grant_label;
    lv_obj_t* requester_label;
    lv_obj_t* replaces_label;
    lv_obj_t* pairing_btn;
    lv_obj_t* pairing_btn_label;
    lv_obj_t* read_only_btn;
    lv_obj_t* new_code_btn;
    lv_timer_t* timer;
    char pairing_code[SETUP_PAIRING_CODE_LEN + 1];
} home_assistant_screen_state_t;

static home_assistant_screen_state_t state = {};

static void refresh_ui(void);
static void back_btn_cb(lv_event_t* event);
static void pairing_btn_cb(lv_event_t* event);
static void read_only_btn_cb(lv_event_t* event);
static void new_code_btn_cb(lv_event_t* event);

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

// One line per paired client: "Name - Control". Read-only: revoking here could
// cut Home Assistant off with one tap, so that lives in the web dashboard. Only
// re-set when it changes, since this runs every second.
static void refresh_clients(bool hidden)
{
    auth_integration_client_t clients[AUTH_INTEGRATION_MAX_CLIENTS];
    const int count =
        auth_mgr_list_integration_clients(clients, AUTH_INTEGRATION_MAX_CLIENTS);
    char text[AUTH_INTEGRATION_MAX_CLIENTS * (AUTH_INTEGRATION_NAME_MAX + 32)] = {};
    size_t used = 0;
    for (int i = 0; i < count && used < sizeof(text); ++i) {
        const int written = snprintf(
            text + used, sizeof(text) - used, "%s%s - %s", i > 0 ? "\n" : "",
            clients[i].name,
            clients[i].scope == AUTH_INTEGRATION_SCOPE_CONTROL
                ? i18n_get(STR_HA_SCOPE_CONTROL)
                : i18n_get(STR_HA_SCOPE_READ));
        if (written < 0) {
            break;
        }
        used += (size_t)written;
    }
    if (strcmp(lv_label_get_text(state.clients_label), text) != 0) {
        lv_label_set_text(state.clients_label, text);
    }
    set_hidden(state.clients_label, hidden || count == 0);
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
        char hint[256];
        snprintf(hint, sizeof(hint), i18n_get(STR_HA_PAIRING_ACTIVE),
                 pairing.name);
        set_text_if_changed(state.description_label, hint);
        refresh_grant(pairing);
        set_hidden(state.status_label, requesting);
        set_hidden(state.device_name_label, requesting);
        set_hidden(state.grant_label, false);
        set_hidden(state.code_title, requesting);
        set_hidden(state.code_label, false);
        set_hidden(state.countdown_label, false);
        set_text_if_changed(state.code_label, state.pairing_code);

        char countdown[64];
        snprintf(
            countdown,
            sizeof(countdown),
            i18n_get(STR_HA_EXPIRES_IN),
            pairing.remaining_seconds / 60,
            pairing.remaining_seconds % 60);
        lv_label_set_text(state.countdown_label, countdown);
        lv_label_set_text(
            state.pairing_btn_label,
            i18n_get(requesting ? STR_HA_DENY : STR_HA_CANCEL_PAIRING));
        lv_obj_set_style_bg_color(
            state.pairing_btn, requesting ? COLOR_ERROR : COLOR_WARNING,
            LV_PART_MAIN);
        set_hidden(state.read_only_btn,
                   !requesting ||
                       pairing.scope != AUTH_INTEGRATION_SCOPE_CONTROL);
        set_hidden(state.new_code_btn, !requesting);
    } else {
        if (state.have_code) {
            forget_code();
        }
        set_hidden(state.status_label, false);
        set_hidden(state.device_name_label, false);
        state.pairing_started = false;
        lv_label_set_text(state.code_label, "");
        lv_label_set_text(
            state.description_label,
            paired ? i18n_get(STR_HA_PAIRED_DESCRIPTION) : i18n_get(STR_HA_PAIRING_DESCRIPTION));
        set_hidden(state.grant_label, true);
        set_hidden(state.requester_label, true);
        set_hidden(state.replaces_label, true);
        set_hidden(state.code_title, true);
        set_hidden(state.code_label, true);
        set_hidden(state.countdown_label, true);
        set_hidden(state.read_only_btn, true);
        set_hidden(state.new_code_btn, true);
        lv_label_set_text(
            state.pairing_btn_label,
            paired ? i18n_get(STR_HA_REPAIR) : i18n_get(STR_HA_START_PAIRING));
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

// Start pairing, or cancel it. With a request pending this is Deny, which
// also just closes the window.
static void pairing_btn_cb(lv_event_t* event)
{
    (void)event;
    const setup_pairing_status_t pairing = setup_pairing_get_status();
    if (pairing.state != SETUP_PAIRING_STATE_CLOSED) {
        setup_pairing_cancel();
        state.pairing_started = false;
        forget_code();
    } else if (!setup_pairing_start(state.pairing_code)) {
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

    lv_obj_t* content = lv_obj_create(state.screen);
    lv_obj_set_size(content, LV_PCT(100), screen_height - header_height);
    lv_obj_set_pos(content, 0, header_height);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(content, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(content, 20, LV_PART_MAIN);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 16, LV_PART_MAIN);
    disable_scrolling(content);

    lv_obj_t* card = lv_obj_create(content);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, COLOR_CARD, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 22, LV_PART_MAIN);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 12, LV_PART_MAIN);
    disable_scrolling(card);

    state.status_label = lv_label_create(card);
    lv_obj_set_user_data(
        state.status_label, (void*)"home_assistant_status");
    lv_obj_set_style_text_font(state.status_label, FONT_LARGE, LV_PART_MAIN);

    state.clients_label = lv_label_create(card);
    lv_obj_set_user_data(
        state.clients_label, (void*)"home_assistant_clients");
    lv_obj_set_width(state.clients_label, LV_PCT(100));
    lv_label_set_long_mode(state.clients_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(state.clients_label, "");
    lv_obj_set_style_text_font(state.clients_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.clients_label, COLOR_TEXT, LV_PART_MAIN);

    state.device_name_label = lv_label_create(card);
    lv_obj_t* device_name_label = state.device_name_label;
    lv_obj_set_user_data(
        device_name_label, (void*)"home_assistant_device_name");
    lv_obj_set_width(device_name_label, LV_PCT(100));
    lv_label_set_long_mode(device_name_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(device_name_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(device_name_label, COLOR_TEXT, LV_PART_MAIN);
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
        lv_label_set_text(device_name_label, device_name);
    }

    state.grant_label = lv_label_create(card);
    lv_obj_set_user_data(state.grant_label, (void*)"home_assistant_grant");
    lv_obj_set_width(state.grant_label, LV_PCT(100));
    lv_label_set_long_mode(state.grant_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(state.grant_label, "");
    lv_obj_set_style_text_font(state.grant_label, FONT_LARGE, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.grant_label, COLOR_TEXT, LV_PART_MAIN);

    state.requester_label = lv_label_create(card);
    lv_obj_set_user_data(
        state.requester_label, (void*)"home_assistant_requester");
    lv_obj_set_width(state.requester_label, LV_PCT(100));
    lv_label_set_text(state.requester_label, "");
    lv_obj_set_style_text_font(state.requester_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(
        state.requester_label, COLOR_TEXT_DIM, LV_PART_MAIN);

    state.replaces_label = lv_label_create(card);
    lv_obj_set_user_data(state.replaces_label, (void*)"home_assistant_replaces");
    lv_obj_set_width(state.replaces_label, LV_PCT(100));
    lv_label_set_long_mode(state.replaces_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(state.replaces_label, "");
    lv_obj_set_style_text_font(state.replaces_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.replaces_label, COLOR_WARNING, LV_PART_MAIN);

    state.description_label = lv_label_create(card);
    lv_obj_set_user_data(state.description_label, (void*)"home_assistant_description");
    lv_obj_set_width(state.description_label, LV_PCT(100));
    lv_label_set_long_mode(
        state.description_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(
        state.description_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(
        state.description_label, COLOR_TEXT_DIM, LV_PART_MAIN);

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

    state.countdown_label = lv_label_create(card);
    lv_obj_set_user_data(
        state.countdown_label, (void*)"home_assistant_countdown");
    lv_obj_set_width(state.countdown_label, LV_PCT(100));
    lv_obj_set_style_text_font(
        state.countdown_label, FONT_NORMAL, LV_PART_MAIN);
    lv_obj_set_style_text_color(
        state.countdown_label, COLOR_WARNING, LV_PART_MAIN);
    lv_obj_set_style_text_align(
        state.countdown_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    state.pairing_btn = create_button(
        content,
        i18n_get(STR_HA_START_PAIRING),
        COLOR_ACCENT,
        pairing_btn_cb,
        "home_assistant_pair");
    state.pairing_btn_label = lv_obj_get_child(state.pairing_btn, 0);

    state.read_only_btn = create_button(
        content,
        i18n_get(STR_HA_GRANT_READ_ONLY),
        COLOR_ACCENT,
        read_only_btn_cb,
        "home_assistant_read_only");
    state.new_code_btn = create_button(
        content,
        i18n_get(STR_HA_NEW_CODE),
        COLOR_ACCENT,
        new_code_btn_cb,
        "home_assistant_new_code");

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
    forget_code();
    state.visible = false;
    state.screen = NULL;
}

bool home_assistant_screen_is_visible(void)
{
    return state.visible;
}
