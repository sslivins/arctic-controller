/*
 * Arctic Heat Pump Controller
 * Heat Pump Parameters Screen - Technician P-Parameters
 * 
 * Display-only rows with click-to-edit dialogs.
 * Portrait mode: 720x1280
 */

#include "heatpump_control_screen.h"
#include "nav_bar.h"
#include "heatpump_controller.h"
#include "heatpump_types.h"
#include "macon_state.h"  // arctic::setpoint_limits / SetpointKind
#include "macon_advanced_params.h"  // arctic::AdvancedParam, AP reg map
#include <initializer_list>
#include "advanced_params.h"        // advanced_param_read/write (controller IO)

#include "ui_common.h"
#include "fonts/fonts.h"
#include "app_preferences.h"
#include "i18n/i18n.h"
#include <esp_log.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

static const char* TAG = "hp_params";

// ============================================================================
// Colors (matching other screens)
// ============================================================================
#define COLOR_BG            lv_color_hex(0x1a1a2e)
#define COLOR_CARD_BG       lv_color_hex(0x16213e)
#define COLOR_CARD_BORDER   lv_color_hex(0x0f3460)
#define COLOR_TEXT          lv_color_hex(0xeaeaea)
#define COLOR_TEXT_DIM      lv_color_hex(0x888888)
#define COLOR_ACCENT        lv_color_hex(0x00d4ff)
#define COLOR_SUCCESS       lv_color_hex(0x4ade80)
#define COLOR_WARNING       lv_color_hex(0xfbbf24)
#define COLOR_ERROR         lv_color_hex(0xef4444)

// Map advanced-parameter category string (from arctic-macon) to i18n string ID
static const char* get_category_i18n(const char* category) {
    if (strcmp(category, "EEV") == 0)          return i18n_get(STR_HP_CAT_EEV);
    if (strcmp(category, "Frequency") == 0)    return i18n_get(STR_HP_CAT_FREQUENCY);
    if (strcmp(category, "Defrost") == 0)      return i18n_get(STR_HP_CAT_DEFROST);
    if (strcmp(category, "Protection") == 0)   return i18n_get(STR_HP_CAT_PROTECTION);
    if (strcmp(category, "Auto Mode") == 0)    return i18n_get(STR_HP_CAT_AUTO_MODE);
    if (strcmp(category, "Pump & Valve") == 0) return i18n_get(STR_HP_CAT_PUMP_VALVE);
    return category;  // Fallback to original
}

static const char* display_unit_i18n(const char* unit) {
    if (!unit) return "";
    if (strcmp(unit, "steps") == 0) return i18n_get(STR_HP_UNIT_STEPS);
    return unit;
}

// ============================================================================
// State
// ============================================================================
static struct {
    bool shown = false;
    lv_obj_t* screen = nullptr;
    lv_obj_t* scroll_container = nullptr;
    lv_obj_t* disconnected_banner = nullptr;
    heatpump_control_close_cb_t on_close = nullptr;
    
    // Setpoint rows (Basic Settings section)
    lv_obj_t* cooling_value_label = nullptr;
    lv_obj_t* heating_value_label = nullptr;
    lv_obj_t* hotwater_value_label = nullptr;
    
    // Power button
    lv_obj_t* power_btn = nullptr;
    lv_obj_t* power_btn_label = nullptr;
    lv_obj_t* power_hold_bar = nullptr;
    lv_obj_t* power_unavailable_note = nullptr;  // shown when power control isn't available
    lv_timer_t* power_update_timer = nullptr;
    lv_timer_t* power_hold_timer = nullptr;
    uint32_t power_hold_start = 0;
    bool power_holding = false;
    bool power_hold_completed = false;  // Suppress CLICKED after successful hold
    
    // Mode selector
    lv_obj_t* mode_btns[4] = {};
    lv_obj_t* mode_labels[4] = {};
    // Shown only when the unit is in a mode with no button (2/3/4).
    lv_obj_t* mode_other_label = nullptr;
    int active_mode_idx = -1;
    int shown_working_mode = -1;   // mode mode_other_label was last set for
    int power_update_ticks = 0;
    

    // Advanced ("AP") parameter rows (arctic-macon table, verified regs only).
    // Parallel arrays: ap number <-> its live-value label. Populated by
    // create_ap_section() in canonical category order.
    lv_obj_t* ap_value_labels[64] = {};
    uint32_t ap_change_seen = 0;           // advanced_param_change_count() last applied
    lv_obj_t* ap_default_labels[64] = {};  // "Default: X", shown only when modified
    uint8_t   ap_display_nums[64] = {};
    int       ap_display_count = 0;
    int       current_ap = -1;   // AP being edited (-1 = not editing a AP param)
    
    // Staggered loading
    lv_timer_t* load_timer = nullptr;
    int load_index = 0;
    
    // Edit dialog
    lv_obj_t* edit_dialog = nullptr;
    lv_obj_t* edit_title = nullptr;
    lv_obj_t* edit_code = nullptr;
    lv_obj_t* edit_detail = nullptr;
    lv_obj_t* edit_description = nullptr;
    lv_obj_t* edit_value_label = nullptr;
    lv_obj_t* edit_value_row = nullptr;
    lv_obj_t* edit_slider = nullptr;
    lv_obj_t* edit_roller = nullptr;
    lv_obj_t* edit_save_btn = nullptr;
    lv_obj_t* edit_default_btn = nullptr;
    lv_obj_t* edit_default_lbl = nullptr;
    float edit_value = 0;       // Float for F mode precision
    int edit_initial = 0;       // value the dialog opened with; Save needs a change
    int16_t edit_value_celsius = 0;  // Original value in Celsius (for non-temp params too)
    bool edit_value_unknown = false; // true when disconnected: show "--", no live value
    bool edit_uses_enum = false;
    int edit_slider_min = 0;
    int edit_slider_step = 1;
    // Sign-flag params (AP40): the slider edits the magnitude and this switch
    // the sign (e.g. "Glycol loop"); the library joins them on save.
    lv_obj_t* edit_flag_row = nullptr;
    lv_obj_t* edit_flag_label = nullptr;
    lv_obj_t* edit_flag_switch = nullptr;
    bool edit_uses_sign_flag = false;
    bool edit_flag = false;
    bool edit_flag_initial = false;
    
    // Setpoint editing (uses same dialog, different handling)
    // -1 = editing P-parameter, 0/1/2 = editing cooling/heating/hotwater
    int current_setpoint_type = -1;
} state;

// Setpoint definitions are initialized lazily to pick up i18n language.
// min_val/max_val are owned by the shared arctic-macon library (setpoint_limits)
// and synced in via sync_setpoint_limits() — never hardcode ranges here.
struct SetpointDef {
    string_id_t name_id;
    const char* description;  // Technical - not translated
    arctic::SetpointKind kind;
    int16_t min_val;    // In Celsius (synced from library; see sync_setpoint_limits)
    int16_t max_val;    // In Celsius (synced from library; see sync_setpoint_limits)
};

static SetpointDef s_setpoints[] = {
    {STR_HP_COOLING_SETPOINT, "Target water temperature for cooling mode.", arctic::SetpointKind::Cooling, 0, 0},
    {STR_HP_HEATING_SETPOINT, "Target water temperature for floor/fan heating mode.", arctic::SetpointKind::Heating, 0, 0},
    {STR_HP_HOT_WATER_SETPOINT, "Target temperature for hot water tank.", arctic::SetpointKind::HotWater, 0, 0},
};

// Pull the current min/max for every setpoint from the shared library so the
// Tab5 UI enforces/displays the exact same guardrails as the web UI and the
// REST write path. Cheap; call before any read of s_setpoints[*].min/max_val.
static void sync_setpoint_limits(void) {
    for (auto& sp : s_setpoints) {
        const arctic::SetpointLimits lim = arctic::setpoint_limits(sp.kind);
        sp.min_val = static_cast<int16_t>(lim.min_c);
        sp.max_val = static_cast<int16_t>(lim.max_c);
    }
}

// ============================================================================
// Forward Declarations
// ============================================================================
static void close_btn_cb(lv_event_t* e);
static void edit_cancel_cb(lv_event_t* e);
static void edit_default_cb(lv_event_t* e);
static void edit_save_cb(lv_event_t* e);
static void edit_slider_cb(lv_event_t* e);
static void edit_roller_cb(lv_event_t* e);
static void edit_flag_cb(lv_event_t* e);
static void ap_sign_default(const arctic::AdvancedParam* p, bool* flag, int16_t* mag);
static void set_edit_flag(bool on);
static void hide_edit_dialog(void);
static void update_edit_value_display(void);
static void load_timer_cb(lv_timer_t* timer);
static void setpoint_row_cb(lv_event_t* e);
static void show_setpoint_edit(int setpoint_type);  // 0=cooling, 1=heating, 2=hotwater
static void power_btn_event_cb(lv_event_t* e);
static void power_hold_timer_cb(lv_timer_t* timer);
static void power_hold_cancel(void);
static void power_update_timer_cb(lv_timer_t* timer);
// The mode buttons are checked every tick; power button, banner and AP rows
// every kPowerUpdateSlowTicks (2 s).
static constexpr uint32_t kPowerUpdatePeriodMs = 250;
static constexpr int kPowerUpdateSlowTicks = 8;
static void update_power_btn_appearance(bool power_on);
static void mode_btn_event_cb(lv_event_t* e);
static void update_mode_btn_styles(int selected_idx);
static int mode_button_index(arctic::WorkingMode mode);
static void update_mode_other_label(arctic::WorkingMode mode);
static void set_mode_controls_enabled(bool enabled);
// Advanced ("AP") parameter section
static void ap_row_cb(lv_event_t* e);
static void show_ap_edit_dialog(uint8_t ap);
static void show_ap_trigger_confirm(uint8_t ap);
static void ap_trigger_run_cb(lv_event_t* e);
static void create_ap_section(lv_obj_t* parent);
static void ap_update_display(int slot);
static const char* enum_option_label(uint8_t ap, int index);
static void enum_option_desc(uint8_t ap, int index, char* buf, size_t n);

// ============================================================================
// Demo Setpoints (screen-local)
// ============================================================================
static int16_t s_demo_setpoints[3] = {-1, -1, -1};  // Demo setpoints: cooling, heating, hot water (-1 = not set)
static bool s_demo_setpoints_initialized = false;

static void init_demo_setpoints(void) {
    if (s_demo_setpoints_initialized) return;
    sync_setpoint_limits();
    
    // Initialize setpoints to midpoint of range
    for (int i = 0; i < 3; i++) {
        s_demo_setpoints[i] = (s_setpoints[i].min_val + s_setpoints[i].max_val) / 2;
    }
    
    s_demo_setpoints_initialized = true;
}

static int16_t get_demo_setpoint(int setpoint_type) {
    if (setpoint_type < 0 || setpoint_type > 2) return 0;
    init_demo_setpoints();
    return s_demo_setpoints[setpoint_type];
}

static void set_demo_setpoint(int setpoint_type, int16_t value) {
    if (setpoint_type < 0 || setpoint_type > 2) return;
    init_demo_setpoints();
    s_demo_setpoints[setpoint_type] = value;
}

// Helper: show error popup for write failures. "Communication Error" is for
// real bus/connection failures; a refusal uses "Change not applied".
static void show_settings_write_error(const char* message,
                                      string_id_t title = STR_HP_COMMUNICATION_ERROR) {
    lv_obj_t* dialog = ui_dialog_create(i18n_get(title), message);
    ui_dialog_add_action(dialog, i18n_get(STR_CLOSE), "hp_error_close",
                         UI_DIALOG_ACTION_PRIMARY, ui_dialog_dismiss_cb);
}

// A connected write that did not take effect: the unit refused it, or this
// controller is passive (LISTEN) and sends nothing.
static void show_write_rejected() {
    show_settings_write_error(i18n_get(arctic::controlWritesAvailable() ? STR_HP_WRITE_REJECTED
                                                                        : STR_HP_CHANGES_UNAVAILABLE),
                              STR_HP_CHANGE_NOT_APPLIED);
}

// Power control isn't available on this unit: repeat the note in a dialog.
static void show_power_unavailable_dialog() {
    lv_obj_t* dialog = ui_dialog_create(
        i18n_get(STR_HP_POWER_CTRL_UNAVAIL_TITLE), i18n_get(STR_HP_POWER_CTRL_UNAVAIL_NOTE));
    ui_dialog_add_action(dialog, i18n_get(STR_CLOSE), "hp_power_unavailable_close",
                         UI_DIALOG_ACTION_PRIMARY, ui_dialog_dismiss_cb);
}

// A power write failed: say so, never pretend it worked.
static void show_power_failed_dialog(bool turning_on) {
    lv_obj_t* dialog = ui_dialog_create(
        i18n_get(turning_on ? STR_HP_POWER_ON_FAILED : STR_HP_POWER_OFF_FAILED),
        i18n_get(STR_HP_POWER_FAILED_BODY));
    ui_dialog_add_action(dialog, i18n_get(STR_CLOSE), "hp_power_failed_close",
                         UI_DIALOG_ACTION_PRIMARY, ui_dialog_dismiss_cb);
}

// ============================================================================
// Power Button
// ============================================================================

#define POWER_HOLD_DURATION_MS 3000
#define POWER_HOLD_TICK_MS     100

static void update_power_btn_appearance(bool power_on) {
    if (!state.power_btn || !state.power_btn_label) return;

    // Disconnected (and not demo): the pump state is unknown, so avoid the
    // misleading red "POWERED OFF". Show a neutral, disabled-looking button —
    // the separate disconnected banner already explains why controls are off.
    arctic::HeatPumpState hp = arctic::getState();
    if (!hp.connected && !app_prefs_is_demo_mode()) {
        lv_obj_set_style_bg_color(state.power_btn, COLOR_CARD_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(state.power_btn, LV_OPA_50, LV_PART_MAIN);
        lv_obj_set_style_border_width(state.power_btn, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(state.power_btn, COLOR_CARD_BORDER, LV_PART_MAIN);
        lv_label_set_text(state.power_btn_label, i18n_get(STR_HP_POWER_UNAVAILABLE));
        lv_obj_set_style_text_color(state.power_btn_label, COLOR_TEXT_DIM, LV_PART_MAIN);
        if (state.power_hold_bar) {
            lv_bar_set_value(state.power_hold_bar, 0, LV_ANIM_OFF);
            lv_obj_add_flag(state.power_hold_bar, LV_OBJ_FLAG_HIDDEN);
        }
        if (state.power_unavailable_note) lv_obj_add_flag(state.power_unavailable_note, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    // Connected, but this unit can't be switched from here (#433): a view-only
    // status with the reason under it. The state shown is real, so full text.
    if (!arctic::unitPowerSupported()) {
        lv_obj_set_style_bg_color(state.power_btn, COLOR_CARD_BG, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(state.power_btn, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(state.power_btn, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(state.power_btn, COLOR_CARD_BORDER, LV_PART_MAIN);
        lv_label_set_text(state.power_btn_label, i18n_get(power_on ? STR_HP_POWER_ON : STR_HP_POWER_OFF));
        lv_obj_set_style_text_color(state.power_btn_label, COLOR_TEXT, LV_PART_MAIN);
        if (state.power_hold_bar) {
            lv_bar_set_value(state.power_hold_bar, 0, LV_ANIM_OFF);
            lv_obj_add_flag(state.power_hold_bar, LV_OBJ_FLAG_HIDDEN);
        }
        if (state.power_unavailable_note) lv_obj_remove_flag(state.power_unavailable_note, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (state.power_unavailable_note) lv_obj_add_flag(state.power_unavailable_note, LV_OBJ_FLAG_HIDDEN);

    // Connected (or demo): restore full-opacity coloured button.
    lv_obj_set_style_bg_opa(state.power_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.power_btn, 0, LV_PART_MAIN);
    if (power_on) {
        lv_obj_set_style_bg_color(state.power_btn, COLOR_SUCCESS, LV_PART_MAIN);
        lv_label_set_text(state.power_btn_label, i18n_get(STR_HP_POWER_ON));
        lv_obj_set_style_text_color(state.power_btn_label, lv_color_hex(0x0a2010), LV_PART_MAIN);
    } else {
        lv_obj_set_style_bg_color(state.power_btn, COLOR_ERROR, LV_PART_MAIN);
        lv_label_set_text(state.power_btn_label, i18n_get(STR_HP_POWER_OFF));
        lv_obj_set_style_text_color(state.power_btn_label, COLOR_TEXT, LV_PART_MAIN);
    }
    // Hide progress bar when not holding
    if (state.power_hold_bar) {
        lv_bar_set_value(state.power_hold_bar, 0, LV_ANIM_OFF);
        lv_obj_add_flag(state.power_hold_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

// Enable/disable the working-mode buttons together. When disabled (pump
// disconnected) they are dimmed and non-interactive so the user cannot trigger
// a doomed write that just pops a communication-error modal.
static constexpr int MODE_BTN_COUNT = 4;

static void set_mode_controls_enabled(bool enabled) {
    for (int i = 0; i < MODE_BTN_COUNT; i++) {
        if (!state.mode_btns[i]) continue;
        if (enabled) {
            lv_obj_add_flag(state.mode_btns[i], LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_opa(state.mode_btns[i], LV_OPA_COVER, LV_PART_MAIN);
        } else {
            lv_obj_remove_flag(state.mode_btns[i], LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_opa(state.mode_btns[i], LV_OPA_40, LV_PART_MAIN);
        }
    }
}

static void power_hold_cancel(void) {
    if (!state.power_holding) return;
    state.power_holding = false;
    
    if (state.power_hold_timer) {
        lv_timer_del(state.power_hold_timer);
        state.power_hold_timer = nullptr;
    }
    
    // Restore normal appearance
    arctic::HeatPumpState hp = arctic::getState();
    update_power_btn_appearance(hp.connected ? hp.unit_on : false);
}

static void power_hold_timer_cb(lv_timer_t* timer) {
    if (!state.power_holding || !state.power_btn) {
        power_hold_cancel();
        return;
    }
    
    uint32_t elapsed = lv_tick_elaps(state.power_hold_start);
    int pct = (int)((elapsed * 100) / POWER_HOLD_DURATION_MS);
    if (pct > 100) pct = 100;
    
    // Update progress bar
    if (state.power_hold_bar) {
        lv_bar_set_value(state.power_hold_bar, pct, LV_ANIM_OFF);
    }
    
    // Update countdown label: "Powering off in 3..."
    int remaining = (int)((POWER_HOLD_DURATION_MS - elapsed + 999) / 1000);
    if (remaining < 1) remaining = 1;
    char buf[64];
    snprintf(buf, sizeof(buf), i18n_get(STR_HP_HOLD_POWER_OFF), remaining);
    lv_label_set_text(state.power_btn_label, buf);
    lv_obj_set_style_text_color(state.power_btn_label, lv_color_hex(0x0a2010), LV_PART_MAIN);
    
    // Blend button color from green toward red as hold progresses
    uint8_t r = (uint8_t)(0x4a + (0xef - 0x4a) * pct / 100);
    uint8_t g = (uint8_t)(0xde - (0xde - 0x44) * pct / 100);
    uint8_t b = (uint8_t)(0x80 - (0x80 - 0x44) * pct / 100);
    lv_obj_set_style_bg_color(state.power_btn, lv_color_make(r, g, b), LV_PART_MAIN);
    
    if (elapsed >= POWER_HOLD_DURATION_MS) {
        // Hold complete — power off!
        state.power_holding = false;
        state.power_hold_completed = true;  // Suppress the upcoming CLICKED event
        if (state.power_hold_timer) {
            lv_timer_del(state.power_hold_timer);
            state.power_hold_timer = nullptr;
        }
        if (arctic::setUnitPower(false)) {
            update_power_btn_appearance(false);
        } else {
            update_power_btn_appearance(arctic::getState().unit_on);
            show_power_failed_dialog(false);
        }
    }
}

static void power_btn_event_cb(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    
    if (code == LV_EVENT_PRESSED) {
        arctic::HeatPumpState hp = arctic::getState();
        
        if (!hp.connected && !app_prefs_is_demo_mode()) {
            return;  // Will show error on CLICKED
        }
        if (!arctic::unitPowerSupported()) {
            return;  // View-only: the tap explains why on CLICKED, no hold.
        }
        
        if (hp.unit_on) {
            // Start hold-to-off sequence
            state.power_holding = true;
            state.power_hold_start = lv_tick_get();
            
            // Show countdown immediately
            int secs = POWER_HOLD_DURATION_MS / 1000;
            char buf[64];
            snprintf(buf, sizeof(buf), i18n_get(STR_HP_HOLD_POWER_OFF), secs);
            lv_label_set_text(state.power_btn_label, buf);
            lv_obj_set_style_text_color(state.power_btn_label, lv_color_hex(0x0a2010), LV_PART_MAIN);
            if (state.power_hold_bar) {
                lv_bar_set_value(state.power_hold_bar, 0, LV_ANIM_OFF);
                lv_obj_remove_flag(state.power_hold_bar, LV_OBJ_FLAG_HIDDEN);
            }
            
            // Start tick timer
            state.power_hold_timer = lv_timer_create(power_hold_timer_cb, POWER_HOLD_TICK_MS, nullptr);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (state.power_holding) {
            power_hold_cancel();
        }
    } else if (code == LV_EVENT_CLICKED) {
        // Suppress click after a successful hold (hold sets power_hold_completed)
        if (state.power_hold_completed) {
            state.power_hold_completed = false;
            return;
        }
        if (state.power_holding) return;  // Was a hold attempt, ignore click
        
        arctic::HeatPumpState hp = arctic::getState();
        if (!hp.connected && !app_prefs_is_demo_mode()) {
            return;  // Button is shown disabled/neutral while disconnected — no-op.
        }
        if (!arctic::unitPowerSupported()) {
            show_power_unavailable_dialog();
            return;
        }
        
        if (!hp.unit_on) {
            // Only the real state is shown: on failure the button stays as it
            // was and a dialog says the command didn't go through.
            if (arctic::setUnitPower(true)) {
                update_power_btn_appearance(true);
            } else {
                update_power_btn_appearance(arctic::getState().unit_on);
                show_power_failed_dialog(true);
            }
        }
    }
}

// Re-read every AP row: at once in demo mode, else one bus read per 100 ms.
static void refresh_ap_rows() {
    state.ap_change_seen = advanced_param_change_count();
    if (app_prefs_is_demo_mode()) {
        for (int i = 0; i < state.ap_display_count; i++) ap_update_display(i);
    } else if (arctic::getState().connected && !state.load_timer) {
        state.load_index = 0;
        state.load_timer = lv_timer_create(load_timer_cb, 100, nullptr);
    }
}

static void power_update_timer_cb(lv_timer_t* timer) {
    if (!state.power_btn || state.power_holding) return;  // Don't overwrite hold animation
    arctic::HeatPumpState hp = arctic::getState();

    // Mode buttons follow a mode change (from the web UI, API or the unit)
    // within a tick; everything else only needs the slower cadence.
    const int mode_idx = mode_button_index(hp.working_mode);
    if (mode_idx != state.active_mode_idx) {
        state.active_mode_idx = mode_idx;
        update_mode_btn_styles(mode_idx);
    }
    if ((int)hp.working_mode != state.shown_working_mode) {
        state.shown_working_mode = (int)hp.working_mode;
        update_mode_other_label(hp.working_mode);
    }
    if (++state.power_update_ticks < kPowerUpdateSlowTicks) return;
    state.power_update_ticks = 0;

    update_power_btn_appearance(hp.connected ? hp.unit_on : false);

    // Show the single disconnected banner whenever the pump is offline (demo
    // mode counts as connected for editing purposes).
    if (state.disconnected_banner) {
        bool disconnected = !hp.connected && !app_prefs_is_demo_mode();
        if (disconnected) lv_obj_remove_flag(state.disconnected_banner, LV_OBJ_FLAG_HIDDEN);
        else              lv_obj_add_flag(state.disconnected_banner, LV_OBJ_FLAG_HIDDEN);
        // Disable mode buttons while disconnected so taps can't trigger a
        // communication-error modal.
        set_mode_controls_enabled(!disconnected);
    }

    // A parameter changed from the web UI or API: refresh the rows. Skipped
    // while the initial staggered load or an edit dialog is in progress.
    const uint32_t changes = advanced_param_change_count();
    if (changes != state.ap_change_seen && !state.load_timer && state.current_ap < 0) {
        state.ap_change_seen = changes;
        refresh_ap_rows();
    }
}

// ============================================================================
// Mode Selector
// ============================================================================

// Only the selectable modes get a button; modes 2-4 are reported via
// mode_other_label instead.
static const arctic::WorkingMode s_mode_values[MODE_BTN_COUNT] = {
    arctic::WorkingMode::COOLING,
    arctic::WorkingMode::HEATING,
    arctic::WorkingMode::HOT_WATER,
    arctic::WorkingMode::HOT_WATER_COOLING,
};

static const string_id_t s_mode_labels[MODE_BTN_COUNT] = {
    STR_HP_MODE_COOLING,
    STR_HP_MODE_HEATING,
    STR_HP_MODE_HOT_WATER,
    STR_HP_MODE_HOT_WATER_COOLING,
};

static const uint32_t s_mode_colors[MODE_BTN_COUNT] = {
    0x3b82f6,  // Cooling - blue
    0xf97316,  // Heating - orange
    0xef4444,  // Hot water - red
    0x8b5cf6,  // Hot water / cooling - purple
};

static int mode_button_index(arctic::WorkingMode mode) {
    for (int i = 0; i < MODE_BTN_COUNT; i++) {
        if (s_mode_values[i] == mode) return i;
    }
    return -1;
}

static void update_mode_other_label(arctic::WorkingMode mode) {
    if (!state.mode_other_label) return;
    string_id_t name;
    switch (mode) {
        case arctic::WorkingMode::FREEZE_PROTECTION: name = STR_HP_MODE_FREEZE_PROTECTION; break;
        case arctic::WorkingMode::MODE_3: name = STR_HP_MODE_MODE_3; break;
        case arctic::WorkingMode::MODE_4: name = STR_HP_MODE_MODE_4; break;
        default:
            lv_obj_add_flag(state.mode_other_label, LV_OBJ_FLAG_HIDDEN);
            return;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), i18n_get(STR_HP_MODE_CURRENT_FMT), i18n_get(name));
    lv_label_set_text(state.mode_other_label, buf);
    lv_obj_remove_flag(state.mode_other_label, LV_OBJ_FLAG_HIDDEN);
}

static void update_mode_btn_styles(int selected_idx) {
    for (int i = 0; i < MODE_BTN_COUNT; i++) {
        if (!state.mode_btns[i]) continue;
        if (i == selected_idx) {
            lv_obj_set_style_bg_color(state.mode_btns[i], lv_color_hex(s_mode_colors[i]), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(state.mode_btns[i], LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(state.mode_btns[i], lv_color_hex(s_mode_colors[i]), LV_PART_MAIN);
            if (state.mode_labels[i]) {
                lv_obj_set_style_text_color(state.mode_labels[i], lv_color_hex(0xffffff), LV_PART_MAIN);
            }
        } else {
            lv_obj_set_style_bg_color(state.mode_btns[i], COLOR_CARD_BG, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(state.mode_btns[i], LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(state.mode_btns[i], COLOR_CARD_BORDER, LV_PART_MAIN);
            if (state.mode_labels[i]) {
                lv_obj_set_style_text_color(state.mode_labels[i], COLOR_TEXT_DIM, LV_PART_MAIN);
            }
        }
    }
}

static void mode_btn_event_cb(lv_event_t* e) {
    lv_obj_t* btn = (lv_obj_t*)lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);
    if (idx < 0 || idx >= MODE_BTN_COUNT) return;
    if (idx == state.active_mode_idx) return;  // Already selected
    
    arctic::HeatPumpState hp = arctic::getState();
    if (!hp.connected && !app_prefs_is_demo_mode()) {
        return;  // Mode buttons are disabled while disconnected — no-op.
    }
    
    bool success = arctic::setWorkingMode(s_mode_values[idx]);
    if (success) {
        state.active_mode_idx = idx;
        update_mode_btn_styles(idx);
        ESP_LOGI(TAG, "Mode changed to %s", arctic::workingModeToString(s_mode_values[idx]));
    } else {
        show_write_rejected();
    }
}

// ============================================================================
// Helper Functions
// ============================================================================

static void load_timer_cb(lv_timer_t* timer) {
    (void)timer;

    if (!state.shown || state.load_index >= state.ap_display_count) {
        // Done loading - delete timer
        if (state.load_timer) {
            lv_timer_del(state.load_timer);
            state.load_timer = nullptr;
        }
        return;
    }

    // Don't load if an edit dialog is open
    if (state.current_ap >= 0 || state.current_setpoint_type >= 0) return;

    // Read and display one advanced parameter.
    ap_update_display(state.load_index);

    state.load_index++;
}

// OEM code pill ("AP14") leading AP rows and the edit dialog title, styled
// like the Status tab's pills.
static constexpr int AP_PILL_W = 66;

static void set_ap_code_text(lv_obj_t* pill, uint8_t ap) {
    lv_label_set_text_fmt(pill, "AP%u", (unsigned)ap);
}

static lv_obj_t* create_ap_code_pill(lv_obj_t* parent, uint8_t ap) {
    lv_obj_t* pill = lv_label_create(parent);
    set_ap_code_text(pill, ap);
    lv_obj_set_size(pill, AP_PILL_W, 34);
    lv_obj_set_style_radius(pill, 8, LV_PART_MAIN);
    lv_obj_set_style_border_width(pill, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(pill, lv_color_hex(0x3a4a72), LV_PART_MAIN);
    lv_obj_set_style_text_color(pill, lv_color_hex(0x9fb0d6), LV_PART_MAIN);
    lv_obj_set_style_text_font(pill, &montserrat_20_latin, LV_PART_MAIN);
    lv_obj_set_style_text_align(pill, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_pad_top(pill, 4, LV_PART_MAIN);
    lv_obj_add_flag(pill, LV_OBJ_FLAG_EVENT_BUBBLE);
    return pill;
}

static lv_obj_t* create_section_header(lv_obj_t* parent, const char* title) {
    lv_obj_t* header = lv_obj_create(parent);
    lv_obj_set_size(header, LV_PCT(100), 50);
    lv_obj_set_style_bg_color(header, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(header, LV_OPA_20, LV_PART_MAIN);
    lv_obj_set_style_border_width(header, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(header, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(header, 10, LV_PART_MAIN);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    
    lv_obj_t* lbl = lv_label_create(header);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_font(lbl, UI_FONT_SECTION, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
    
    return header;
}

static lv_obj_t* create_setpoint_row(lv_obj_t* parent, int setpoint_type, lv_obj_t** value_label_out) {
    const SetpointDef& sp = s_setpoints[setpoint_type];
    
    lv_obj_t* row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), 70);
    lv_obj_set_style_bg_color(row, COLOR_CARD_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(row, COLOR_CARD_BORDER, LV_PART_MAIN);
    lv_obj_set_style_border_width(row, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(row, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(row, 20, LV_PART_MAIN);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    
    // Store setpoint type in user data (offset by 1000 to distinguish from params)
    lv_obj_set_user_data(row, (void*)(intptr_t)(1000 + setpoint_type));
    lv_obj_add_event_cb(row, setpoint_row_cb, LV_EVENT_CLICKED, nullptr);
    
    // Color based on setpoint type
    lv_color_t row_color;
    if (setpoint_type == 0) row_color = lv_color_hex(0x00bcd4);       // Cooling - cyan
    else if (setpoint_type == 2) row_color = lv_color_hex(0xef4444); // Hot water - red/orange
    else row_color = lv_color_hex(0xff9800);                          // Heating - orange
    
    // Setpoint name (left)
    lv_obj_t* name_lbl = lv_label_create(row);
    lv_label_set_text(name_lbl, i18n_get(sp.name_id));
    lv_obj_set_style_text_font(name_lbl, UI_FONT_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(name_lbl, row_color, LV_PART_MAIN);
    lv_obj_align(name_lbl, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_width(name_lbl, 400);
    
    // Value (right)
    lv_obj_t* val_lbl = lv_label_create(row);
    lv_label_set_text(val_lbl, "---");
    lv_obj_set_style_text_font(val_lbl, UI_FONT_TITLE, LV_PART_MAIN);
    lv_obj_set_style_text_color(val_lbl, row_color, LV_PART_MAIN);
    lv_obj_align(val_lbl, LV_ALIGN_RIGHT_MID, -58, 0);
    
    // Arrow indicator
    lv_obj_t* arrow = lv_label_create(row);
    lv_label_set_text(arrow, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(arrow, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(arrow, COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, 0, 0);
    
    *value_label_out = val_lbl;
    return row;
}

static void create_edit_dialog(void) {
    // Full-screen overlay
    state.edit_dialog = lv_obj_create(state.screen);
    lv_obj_set_size(state.edit_dialog, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(state.edit_dialog, COLOR_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(state.edit_dialog, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.edit_dialog, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(state.edit_dialog, 0, LV_PART_MAIN);
    lv_obj_clear_flag(state.edit_dialog, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(state.edit_dialog, LV_OBJ_FLAG_HIDDEN);
    
    // Content card — a flex column that vertically centres its whole stack and
    // auto-sizes to its content, so the dialog looks balanced no matter how
    // much explanation text a given parameter carries (no fixed height => no
    // dead space, no manual per-param tuning). Children, top→bottom:
    //   (1) title  (2) detail paragraph  (3) +/- value control
    //   (4) live value-meaning / (5) numeric range  (mutually exclusive)
    lv_obj_t* content = lv_obj_create(state.edit_dialog);
    lv_obj_set_width(content, LV_PCT(95));
    lv_obj_set_height(content, LV_SIZE_CONTENT);
    lv_obj_align(content, LV_ALIGN_CENTER, 0, -60);
    lv_obj_set_style_bg_color(content, COLOR_CARD_BG, LV_PART_MAIN);
    lv_obj_set_style_border_width(content, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(content, 20, LV_PART_MAIN);
    lv_obj_set_style_pad_all(content, 30, LV_PART_MAIN);
    lv_obj_set_style_pad_row(content, 22, LV_PART_MAIN);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    
    // (1) Title: OEM code pill (AP params only), then the clean parameter
    // name, e.g. [AP14] "Frequency Ratio K1".
    state.edit_code = create_ap_code_pill(content, 0);
    lv_obj_add_flag(state.edit_code, LV_OBJ_FLAG_HIDDEN);
    state.edit_title = lv_label_create(content);
    lv_label_set_text(state.edit_title, i18n_get(STR_HP_EDIT_PARAMETER));
    lv_obj_set_style_text_font(state.edit_title, UI_FONT_DIALOG_TITLE, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.edit_title, COLOR_TEXT, LV_PART_MAIN);
    lv_obj_set_width(state.edit_title, LV_PCT(100));
    lv_obj_set_style_text_align(state.edit_title, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_long_mode(state.edit_title, LV_LABEL_LONG_WRAP);
    
    // (2) Detail — the full plain-language explanation of what the parameter
    // does and when it applies (sourced from the shared macon library, so an
    // installer can operate the control without the vendor manual). Hidden when
    // a dialog has no detail text (e.g. plain setpoints).
    state.edit_detail = lv_label_create(content);
    lv_label_set_text(state.edit_detail, "");
    lv_obj_set_style_text_font(state.edit_detail, UI_FONT_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.edit_detail, COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_set_width(state.edit_detail, LV_PCT(100));
    lv_label_set_long_mode(state.edit_detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(state.edit_detail, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    // (2b) Sign-flag toggle (e.g. "Glycol loop"), shown only for params whose
    // sign encodes a separate setting.
    state.edit_flag_row = lv_obj_create(content);
    lv_obj_set_size(state.edit_flag_row, 560, 80);
    lv_obj_set_style_bg_opa(state.edit_flag_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.edit_flag_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(state.edit_flag_row, 0, LV_PART_MAIN);
    lv_obj_clear_flag(state.edit_flag_row, LV_OBJ_FLAG_SCROLLABLE);
    state.edit_flag_label = lv_label_create(state.edit_flag_row);
    lv_label_set_text(state.edit_flag_label, "");
    lv_obj_set_style_text_font(state.edit_flag_label, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.edit_flag_label, COLOR_TEXT, LV_PART_MAIN);
    lv_obj_align(state.edit_flag_label, LV_ALIGN_LEFT_MID, 0, 0);
    state.edit_flag_switch = lv_switch_create(state.edit_flag_row);
    lv_obj_set_size(state.edit_flag_switch, 80, 40);
    lv_obj_align(state.edit_flag_switch, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(state.edit_flag_switch, lv_color_hex(0x555555), LV_PART_MAIN);
    lv_obj_set_style_bg_color(state.edit_flag_switch, COLOR_ACCENT,
                              (lv_style_selector_t)LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_user_data(state.edit_flag_switch, (void*)"edit_sign_flag_switch");
    lv_obj_add_event_cb(state.edit_flag_switch, edit_flag_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_flag(state.edit_flag_row, LV_OBJ_FLAG_HIDDEN);

    // (3) Value editor. Numeric spans use a slider; discrete enums use a roller.
    lv_obj_t* value_row = lv_obj_create(content);
    state.edit_value_row = value_row;
    lv_obj_set_size(value_row, 600, 150);
    lv_obj_set_style_bg_opa(value_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(value_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(value_row, 0, LV_PART_MAIN);
    lv_obj_clear_flag(value_row, LV_OBJ_FLAG_SCROLLABLE);
    
    // Numeric value above the slider.
    state.edit_value_label = lv_label_create(value_row);
    lv_label_set_text(state.edit_value_label, "25");
    lv_obj_set_style_text_font(state.edit_value_label, &montserrat_32_latin, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.edit_value_label, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_align(state.edit_value_label, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_user_data(state.edit_value_label, (void*)"edit_value");

    state.edit_slider = lv_slider_create(value_row);
    lv_obj_set_size(state.edit_slider, 540, 24);
    lv_obj_align(state.edit_slider, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_set_style_bg_color(state.edit_slider, lv_color_hex(0x334155), LV_PART_MAIN);
    lv_obj_set_style_bg_color(state.edit_slider, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(state.edit_slider, COLOR_ACCENT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(state.edit_slider, 10, LV_PART_KNOB);
    lv_obj_set_user_data(state.edit_slider, (void*)"edit_slider");
    lv_obj_add_event_cb(state.edit_slider, edit_slider_cb, LV_EVENT_VALUE_CHANGED, nullptr);

    state.edit_roller = lv_roller_create(value_row);
    lv_obj_set_size(state.edit_roller, 560, 280);
    lv_roller_set_visible_row_count(state.edit_roller, 7);
    lv_obj_center(state.edit_roller);
    lv_obj_set_style_text_font(state.edit_roller, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_font(state.edit_roller, UI_FONT_TITLE, LV_PART_SELECTED);
    lv_obj_set_user_data(state.edit_roller, (void*)"edit_roller");
    lv_obj_add_event_cb(state.edit_roller, edit_roller_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_flag(state.edit_roller, LV_OBJ_FLAG_HIDDEN);
    
    // (4) Live value-meaning — helper text that updates with the +/- control
    // (e.g. K-ratio "Reduce 2-step opening each 4 Hz"), or a plain setpoint
    // description. Sits directly below the control. Hidden when empty.
    state.edit_description = lv_label_create(content);
    lv_label_set_text(state.edit_description, "");
    lv_obj_set_style_text_font(state.edit_description, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.edit_description, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_set_width(state.edit_description, LV_PCT(100));
    lv_label_set_long_mode(state.edit_description, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(state.edit_description, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    // (6) "Use default (60 min)" — moves the editor to the vendor default; the
    // user still has to press Save. Advanced parameters only.
    state.edit_default_btn = lv_btn_create(content);
    lv_obj_set_height(state.edit_default_btn, 64);
    lv_obj_set_width(state.edit_default_btn, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(state.edit_default_btn, 24, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(state.edit_default_btn, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(state.edit_default_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(state.edit_default_btn, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.edit_default_btn, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(state.edit_default_btn, COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_set_style_opa(state.edit_default_btn, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_add_event_cb(state.edit_default_btn, edit_default_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_set_user_data(state.edit_default_btn, (void*)"edit_use_default");
    lv_obj_add_flag(state.edit_default_btn, LV_OBJ_FLAG_HIDDEN);
    state.edit_default_lbl = lv_label_create(state.edit_default_btn);
    lv_label_set_text(state.edit_default_lbl, i18n_get(STR_HP_AP_USE_DEFAULT));
    lv_obj_set_style_text_font(state.edit_default_lbl, UI_FONT_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.edit_default_lbl, COLOR_TEXT, LV_PART_MAIN);
    lv_obj_center(state.edit_default_lbl);
    
    // Bottom action bar — worded Cancel (left, ghost) + Save (right, accent).
    // UX convention: primary action bottom-right and visually dominant, dismiss
    // bottom-left and quiet. Committing is always an explicit Save tap; closing
    // via Cancel never writes. In view-only (disconnected) mode the Save button
    // is hidden (see set_edit_dialog_readonly) so only Cancel remains.
    lv_obj_t* action_bar = lv_obj_create(state.edit_dialog);
    lv_obj_set_size(action_bar, LV_PCT(100), 120);
    lv_obj_align(action_bar, LV_ALIGN_BOTTOM_MID, 0, -NAV_BAR_H);
    lv_obj_set_style_bg_color(action_bar, COLOR_CARD_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(action_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(action_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(action_bar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(action_bar, 30, LV_PART_MAIN);
    lv_obj_clear_flag(action_bar, LV_OBJ_FLAG_SCROLLABLE);

    // Cancel — ghost/outline, left, quiet.
    lv_obj_t* cancel_btn = lv_btn_create(action_bar);
    lv_obj_set_size(cancel_btn, 300, 80);
    lv_obj_align(cancel_btn, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(cancel_btn, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(cancel_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(cancel_btn, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(cancel_btn, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(cancel_btn, COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_add_event_cb(cancel_btn, edit_cancel_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_set_user_data(cancel_btn, (void*)"edit_cancel");

    lv_obj_t* cancel_lbl = lv_label_create(cancel_btn);
    lv_label_set_text(cancel_lbl, i18n_get(STR_CANCEL));
    lv_obj_set_style_text_font(cancel_lbl, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(cancel_lbl, COLOR_TEXT, LV_PART_MAIN);
    lv_obj_center(cancel_lbl);

    // Save — filled accent, right, primary/dominant.
    lv_obj_t* save_btn = lv_btn_create(action_bar);
    state.edit_save_btn = save_btn;
    lv_obj_set_size(save_btn, 300, 80);
    lv_obj_align(save_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(save_btn, COLOR_ACCENT, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(save_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(save_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(save_btn, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(save_btn, 0, LV_PART_MAIN);
    // Disabled: solid slate fill with dim text, so "Save" stays legible.
    lv_obj_set_style_bg_color(save_btn, lv_color_hex(0x334155), LV_STATE_DISABLED);
    lv_obj_set_style_recolor_opa(save_btn, LV_OPA_TRANSP, LV_STATE_DISABLED);  // drop the theme's grey tint
    lv_obj_add_event_cb(save_btn, edit_save_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_set_user_data(save_btn, (void*)"edit_save");

    lv_obj_t* save_lbl = lv_label_create(save_btn);
    lv_label_set_text(save_lbl, i18n_get(STR_SAVE));
    lv_obj_set_style_text_font(save_lbl, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(save_lbl, COLOR_BG, LV_PART_MAIN);
    lv_obj_set_style_text_color(save_lbl, COLOR_TEXT_DIM, LV_STATE_DISABLED);
    lv_obj_center(save_lbl);
}

static void show_configured_editor(void) {
    if (state.edit_value_row) {
        lv_obj_set_height(state.edit_value_row, state.edit_uses_enum ? 300 : 150);
    }
    if (state.edit_value_unknown) {
        lv_obj_remove_flag(state.edit_value_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(state.edit_slider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(state.edit_roller, LV_OBJ_FLAG_HIDDEN);
    } else if (state.edit_uses_enum) {
        lv_obj_add_flag(state.edit_value_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(state.edit_slider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(state.edit_roller, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(state.edit_value_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(state.edit_slider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(state.edit_roller, LV_OBJ_FLAG_HIDDEN);
    }
}

// Toggle the edit dialog between interactive and view-only modes. A missing live
// value hides the editor rather than showing a fabricated slider/roller position.
static void set_edit_dialog_readonly(bool readonly) {
    if (readonly) {
        lv_obj_add_state(state.edit_slider, LV_STATE_DISABLED);
        lv_obj_add_state(state.edit_roller, LV_STATE_DISABLED);
        lv_obj_add_state(state.edit_flag_switch, LV_STATE_DISABLED);
        lv_obj_add_flag(state.edit_save_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(state.edit_default_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_state(state.edit_slider, LV_STATE_DISABLED);
        lv_obj_remove_state(state.edit_roller, LV_STATE_DISABLED);
        lv_obj_remove_state(state.edit_flag_switch, LV_STATE_DISABLED);
        lv_obj_remove_flag(state.edit_save_btn, LV_OBJ_FLAG_HIDDEN);
        if (state.current_ap >= 0) lv_obj_remove_flag(state.edit_default_btn, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(state.edit_default_btn, LV_OBJ_FLAG_HIDDEN);
    }
    show_configured_editor();
}

static void close_btn_cb(lv_event_t* e) {
    (void)e;
    ESP_LOGI(TAG, "Close button clicked");
    heatpump_control_hide();
}

static void setpoint_row_cb(lv_event_t* e) {
    lv_obj_t* row = (lv_obj_t*)lv_event_get_target(e);
    int user_data = (int)(intptr_t)lv_obj_get_user_data(row);
    int setpoint_type = user_data - 1000;  // Decode from 1000+ encoding
    if (setpoint_type >= 0 && setpoint_type <= 2) {
        show_setpoint_edit(setpoint_type);
    }
}

static void edit_cancel_cb(lv_event_t* e) {
    (void)e;
    hide_edit_dialog();
}

// The editor value (option id for a choice) that stands for the AP's default.
static int ap_default_editor_value(const arctic::AdvancedParam* p) {
    const int16_t def = arctic::advanced_display_value(p->ap, p->default_val);
    if (arctic::advanced_enum_option_count(p->ap) > 0) {
        const int idx = arctic::advanced_enum_option_index_for_wire(p->ap, def);
        return idx < 0 ? 0 : idx;
    }
    return def;
}

static void edit_default_cb(lv_event_t* e) {
    (void)e;
    if (state.current_ap < 0) return;
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup((uint8_t)state.current_ap);
    if (!p) return;
    if (state.edit_uses_sign_flag) {
        bool def_flag;
        int16_t def_mag;
        ap_sign_default(p, &def_flag, &def_mag);
        set_edit_flag(def_flag);
        lv_slider_set_value(state.edit_slider, def_mag, LV_ANIM_OFF);
        state.edit_value = (float)def_mag;
        update_edit_value_display();
        return;
    }
    const int v = ap_default_editor_value(p);
    if (state.edit_uses_enum) lv_roller_set_selected(state.edit_roller, (uint32_t)v, LV_ANIM_OFF);
    else lv_slider_set_value(state.edit_slider, v, LV_ANIM_OFF);
    state.edit_value = (float)v;
    update_edit_value_display();
}

static void edit_save_cb(lv_event_t* e) {
    (void)e;

    // Advanced ("AP") parameter save — routed through the arctic-macon guardrail.
    if (state.current_ap >= 0) {
        uint8_t ap = (uint8_t)state.current_ap;
        int16_t save_val = (int16_t)roundf(state.edit_value);
        bool bus_ok = false;
        // Enum ("choice") params store an opaque option id in edit_value; the
        // library maps the id to a wire code behind advanced_param_write_option.
        // Scalars write their value directly. The controller never sees the wire code.
        arctic::AdvWriteResult r;
        if (arctic::advanced_enum_option_count(ap) > 0) {
            r = advanced_param_write_option(ap, (size_t)save_val, &bus_ok);
        } else if (state.edit_uses_sign_flag) {
            int16_t joined = 0;
            r = arctic::advanced_sign_join(ap, state.edit_flag, save_val, &joined);
            if (r == arctic::AdvWriteResult::OK) {
                save_val = joined;
                r = advanced_param_write(ap, save_val, &bus_ok);
            }
        } else {
            r = advanced_param_write(ap, save_val, &bus_ok);
        }
        if (r == arctic::AdvWriteResult::OK && bus_ok) {
            ESP_LOGI(TAG, "Saved AP%u = %d", (unsigned)ap, save_val);
            state.ap_change_seen = advanced_param_change_count();  // our own write
            // Refresh the row label for this AP.
            for (int i = 0; i < state.ap_display_count; i++) {
                if (state.ap_display_nums[i] == ap) { ap_update_display(i); break; }
            }
        } else {
            ESP_LOGE(TAG, "Failed to save AP%u: %s", (unsigned)ap,
                     arctic::adv_write_result_name(r));
            // Connected but refused is not "not connected": say what happened.
            arctic::HeatPumpState hp_now = arctic::getState();
            if (hp_now.connected) show_write_rejected();
            else show_settings_write_error(i18n_get(STR_HP_CANNOT_SAVE));
        }
        hide_edit_dialog();
        return;
    }

    if (state.current_setpoint_type >= 0 && state.current_setpoint_type <= 2) {
        // Saving a setpoint - convert F back to C (setpoints are always TEMP_ABSOLUTE)
        int16_t celsius_val = app_prefs_temp_to_celsius_from_f(state.edit_value);
        
        arctic::HeatPumpState hp = arctic::getState();
        bool success = false;
        
        if (!hp.connected && !app_prefs_is_demo_mode()) {
            // Disconnected - show error
            show_settings_write_error(i18n_get(STR_HP_CANNOT_SAVE_SETPOINT));
            hide_edit_dialog();
            return;
        } else {
            switch (state.current_setpoint_type) {
                case 0: success = arctic::setCoolingSetpoint(celsius_val); break;
                case 1: success = arctic::setHeatingSetpoint(celsius_val); break;
                case 2: success = arctic::setHotWaterSetpoint(celsius_val); break;
            }
            // Demo mode also keeps the screen's own copy, as before.
            if (success && app_prefs_is_demo_mode()) {
                set_demo_setpoint(state.current_setpoint_type, celsius_val);
            }
        }
        
        if (success) {
            ESP_LOGI(TAG, "Saved setpoint %d = %d°C", state.current_setpoint_type, celsius_val);
            
            // Update the displayed value in the list (show in display units)
            lv_obj_t** label_ptr = nullptr;
            switch (state.current_setpoint_type) {
                case 0: label_ptr = &state.cooling_value_label; break;
                case 1: label_ptr = &state.heating_value_label; break;
                case 2: label_ptr = &state.hotwater_value_label; break;
            }
            if (label_ptr && *label_ptr) {
                char buf[32];
                int display_val = (int)roundf(state.edit_value);
                snprintf(buf, sizeof(buf), "%d %s", display_val, app_prefs_temp_unit_str());
                lv_label_set_text(*label_ptr, buf);
            }
        } else {
            // Never silent: the label keeps the real value and a dialog says why.
            ESP_LOGE(TAG, "Failed to save setpoint %d", state.current_setpoint_type);
            show_write_rejected();
        }
        
        hide_edit_dialog();
        return;
    }
    
    hide_edit_dialog();
}

static void edit_slider_cb(lv_event_t* e) {
    (void)e;
    int value = lv_slider_get_value(state.edit_slider);
    if (state.edit_slider_step > 1) {
        int relative = value - state.edit_slider_min;
        int snapped = state.edit_slider_min +
                      ((relative + state.edit_slider_step / 2) /
                       state.edit_slider_step) * state.edit_slider_step;
        int max_value = lv_slider_get_max_value(state.edit_slider);
        if (snapped > max_value) snapped = max_value;
        if (snapped != value) {
            lv_slider_set_value(state.edit_slider, snapped, LV_ANIM_OFF);
        }
        value = snapped;
    }
    state.edit_value = (float)value;
    update_edit_value_display();
}

static void edit_roller_cb(lv_event_t* e) {
    (void)e;
    if (state.current_ap < 0) return;
    const arctic::AdvancedParam* p =
        arctic::advanced_param_lookup((uint8_t)state.current_ap);
    if (!p || arctic::advanced_enum_option_count(p->ap) == 0) return;
    uint32_t idx = lv_roller_get_selected(state.edit_roller);
    if (idx >= arctic::advanced_enum_option_count(p->ap)) return;
    state.edit_value = (float)idx;  // opaque option id (list index)
    update_edit_value_display();
}

static void edit_flag_cb(lv_event_t* e) {
    (void)e;
    state.edit_flag = lv_obj_has_state(state.edit_flag_switch, LV_STATE_CHECKED);
    update_edit_value_display();
}

// Factory default of a sign-flag param, split into toggle + magnitude.
static void ap_sign_default(const arctic::AdvancedParam* p, bool* flag, int16_t* mag) {
    *flag = false;
    *mag = 0;
    arctic::advanced_sign_split(p->ap, arctic::advanced_display_value(p->ap, p->default_val),
                                flag, mag);
}

static void set_edit_flag(bool on) {
    state.edit_flag = on;
    if (on) lv_obj_add_state(state.edit_flag_switch, LV_STATE_CHECKED);
    else lv_obj_remove_state(state.edit_flag_switch, LV_STATE_CHECKED);
}

// Set a flex-child label's text, hiding it entirely when the text is empty so
// the flex column doesn't reserve a blank row (keeps the card tight/centred).
static void edit_label_set_or_hide(lv_obj_t* lbl, const char* text) {
    if (!lbl) return;
    if (text && text[0]) {
        lv_label_set_text(lbl, text);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void configure_slider_editor(int min_val, int max_val, int value,
                                    int step = 1) {
    state.edit_uses_enum = false;
    state.edit_slider_min = min_val;
    state.edit_slider_step = step > 0 ? step : 1;
    lv_slider_set_range(state.edit_slider, min_val, max_val);
    lv_slider_set_value(state.edit_slider, value, LV_ANIM_OFF);
    show_configured_editor();
}

static void configure_enum_editor(const arctic::AdvancedParam* p, int wire_value) {
    const size_t count = arctic::advanced_enum_option_count(p->ap);
    if (!p || count == 0) return;

    char options[256] = {};
    size_t used = 0;
    int sel = arctic::advanced_enum_option_index_for_wire(p->ap, (int16_t)wire_value);
    uint32_t selected = (sel >= 0) ? (uint32_t)sel : 0;
    for (size_t i = 0; i < count; i++) {
        const arctic::AdvEnumOption* option = arctic::advanced_enum_option_at(p->ap, i);
        char numeric[16];
        const char* label = nullptr;
        if (option && option->label && option->label[0]) {
            label = i18n_get_key(option->msg_id, option->label);
        } else {
            snprintf(numeric, sizeof(numeric), "%u", (unsigned)i);
            label = numeric;
        }
        int written = snprintf(options + used, sizeof(options) - used, "%s%s",
                               i == 0 ? "" : "\n", label);
        if (written < 0 || (size_t)written >= sizeof(options) - used) break;
        used += (size_t)written;
    }

    state.edit_uses_enum = true;
    state.edit_value = (float)selected;  // opaque option id (list index)
    lv_roller_set_options(state.edit_roller, options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_selected(state.edit_roller, selected, LV_ANIM_OFF);
    show_configured_editor();
}

static void show_setpoint_edit(int setpoint_type) {
    if (setpoint_type < 0 || setpoint_type > 2) return;
    sync_setpoint_limits();
    
    state.current_setpoint_type = setpoint_type;
    const SetpointDef& sp = s_setpoints[setpoint_type];
    
    // Read current value in Celsius
    int16_t celsius_val;
    arctic::HeatPumpState hp = arctic::getState();
    state.edit_value_unknown = false;
    if (app_prefs_is_demo_mode()) {
        // Demo mode - use in-memory value
        celsius_val = get_demo_setpoint(setpoint_type);
    } else if (!hp.connected) {
        // Disconnected - no live value; seed midpoint but flag as unknown so the
        // display shows "--" rather than a placeholder that looks like a reading.
        celsius_val = (sp.min_val + sp.max_val) / 2;
        state.edit_value_unknown = true;
    } else {
        switch (setpoint_type) {
            case 0: celsius_val = hp.cooling_setpoint; break;
            case 1: celsius_val = hp.heating_setpoint; break;
            case 2: celsius_val = hp.hot_water_setpoint; break;
            default: celsius_val = sp.min_val; break;
        }
    }
    
    // Store Celsius value and convert to display units
    state.edit_value_celsius = celsius_val;
    state.edit_value = app_prefs_convert_temp_f(celsius_val);
    
    // Update dialog content
    lv_label_set_text(state.edit_title, i18n_get(sp.name_id));
    lv_obj_add_flag(state.edit_code, LV_OBJ_FLAG_HIDDEN);
    edit_label_set_or_hide(state.edit_detail, "");  // setpoints have no detail paragraph
    edit_label_set_or_hide(state.edit_description, sp.description);
    state.edit_uses_sign_flag = false;
    lv_obj_add_flag(state.edit_flag_row, LV_OBJ_FLAG_HIDDEN);

    int display_min = app_prefs_convert_temp(sp.min_val);
    int display_max = app_prefs_convert_temp(sp.max_val);
    configure_slider_editor(display_min, display_max, (int)roundf(state.edit_value));
    state.edit_initial = (int)roundf(state.edit_value);
    update_edit_value_display();
    
    // Disconnected heat pump: present the setpoint as view-only rather than
    // letting the user adjust it and hit a write error on Save.
    {
        arctic::HeatPumpState hp = arctic::getState();
        set_edit_dialog_readonly(!hp.connected && !app_prefs_is_demo_mode());
    }

    // Show dialog
    lv_obj_remove_flag(state.edit_dialog, LV_OBJ_FLAG_HIDDEN);
}

static void hide_edit_dialog(void) {
    lv_obj_add_flag(state.edit_dialog, LV_OBJ_FLAG_HIDDEN);
    state.current_setpoint_type = -1;
    state.current_ap = -1;
}

static void update_edit_value_display(void) {
    const char* unit = "";
    int display_val = (int)roundf(state.edit_value);  // Round float to int for display

    // Nothing to save until the value differs from the one the dialog opened with.
    if (state.edit_save_btn) {
        const bool same = display_val == state.edit_initial &&
                          (!state.edit_uses_sign_flag || state.edit_flag == state.edit_flag_initial);
        // The label takes the state too so its disabled text colour applies.
        for (lv_obj_t* o : {state.edit_save_btn, lv_obj_get_child(state.edit_save_btn, 0)}) {
            if (same) lv_obj_add_state(o, LV_STATE_DISABLED);
            else lv_obj_remove_state(o, LV_STATE_DISABLED);
        }
    }

    // Disconnected/unavailable: live values are never cached, so there is nothing
    // real to show — display "--" rather than a fabricated default, and clear any
    // enum meaning line.
    if (state.edit_value_unknown) {
        lv_label_set_text(state.edit_value_label, "--");
        if (state.current_ap >= 0 && state.edit_description) {
            const arctic::AdvancedParam* p = arctic::advanced_param_lookup((uint8_t)state.current_ap);
            if (p && arctic::advanced_enum_option_count(p->ap) > 0)
                lv_label_set_text(state.edit_description, "");
        }
        return;
    }

    // Advanced ("AP") param: K-ratio codes render as their display decimal,
    // with a live plain-language description below (both library-sourced).
    if (state.current_ap >= 0) {
        const arctic::AdvancedParam* p = arctic::advanced_param_lookup((uint8_t)state.current_ap);
        char val_buf[32];
        if (p && arctic::advanced_enum_option_count(p->ap) > 0) {
            const char* s = enum_option_label((uint8_t)state.current_ap, display_val);
            if (s) snprintf(val_buf, sizeof(val_buf), "%s", s);
            else   snprintf(val_buf, sizeof(val_buf), "%d", display_val);
            // Update the description line to match the selected value.
            if (state.edit_description) {
                char desc_buf[96];
                enum_option_desc((uint8_t)state.current_ap, display_val, desc_buf, sizeof(desc_buf));
                lv_label_set_text(state.edit_description, desc_buf);
            }
        } else if (p && arctic::advanced_display_unit(p->ap)) {
            snprintf(val_buf, sizeof(val_buf), "%d %s", display_val,
                     display_unit_i18n(arctic::advanced_display_unit(p->ap)));
        } else {
            snprintf(val_buf, sizeof(val_buf), "%d", display_val);
        }
        lv_label_set_text(state.edit_value_label, val_buf);
        if (p && state.edit_default_btn) {
            bool at_default;
            if (state.edit_uses_sign_flag) {
                bool def_flag;
                int16_t def_mag;
                ap_sign_default(p, &def_flag, &def_mag);
                at_default = display_val == def_mag && state.edit_flag == def_flag;
            } else {
                at_default = display_val == ap_default_editor_value(p);
            }
            if (at_default)
                lv_obj_add_state(state.edit_default_btn, LV_STATE_DISABLED);
            else
                lv_obj_remove_state(state.edit_default_btn, LV_STATE_DISABLED);
        }
        return;
    }

    if (state.current_setpoint_type >= 0 && state.current_setpoint_type <= 2) {
        // Setpoints are always TEMP_ABSOLUTE
        unit = app_prefs_temp_unit_str();
    } else {
        return;
    }
    
    char val_buf[32];
    if (unit[0]) {
        snprintf(val_buf, sizeof(val_buf), "%d %s", display_val, unit);
    } else {
        snprintf(val_buf, sizeof(val_buf), "%d", display_val);
    }
    lv_label_set_text(state.edit_value_label, val_buf);
}

// ============================================================================
// Advanced ("AP") Parameter Section
// ============================================================================
// Driven entirely by the shared arctic-macon advanced-param table. Only
// change-and-capture verified registers are shown; the safe writable subset
// (AP13-20) is click-to-edit, the manual-override block (AP48-51) is displayed
// read-only. K-ratio codes render as their vendor display decimal + a live
// plain-language description; both come from the shared macon library so the
// controller never hardcodes the wire-code<->meaning mapping.

// Display label for an enum option id (list index), sourced from the macon library.
static const char* enum_option_label(uint8_t ap, int index) {
    if (index < 0) return nullptr;
    const arctic::AdvEnumOption* o =
        arctic::advanced_enum_option_at(ap, (size_t)index);
    return o ? o->label : nullptr;
}

// Localized human description of an enum choice by option id. K-ratio options use
// structured arguments; other enums use their keyed library fallback directly.
static void enum_option_desc(uint8_t ap, int index, char* buf, size_t n) {
    const arctic::AdvEnumOption* o = (index < 0) ? nullptr
        : arctic::advanced_enum_option_at(ap, (size_t)index);
    if (!o) { if (n) buf[0] = '\0'; return; }
    if (strcmp(o->msg_id, "kratio_none") == 0) {
        snprintf(buf, n, "%s", i18n_get(STR_HP_KRATIO_NONE));
    } else if (strcmp(o->msg_id, "kratio_reduce") == 0) {
        snprintf(buf, n, i18n_get(STR_HP_KRATIO_REDUCE), (int)o->arg_a, (int)o->arg_b);
    } else {
        snprintf(buf, n, "%s", i18n_get_key(o->msg_id, o->en_default));
    }
}

// Format a AP parameter's raw register value into a display string. Sign-flag
// params render as "<magnitude> <unit> · <flag label>" unless `magnitude_only`.
static void format_ap_value(const arctic::AdvancedParam* p, int16_t raw,
                            char* buf, size_t n, bool magnitude_only = false) {
    const arctic::AdvSignFlag* sf = arctic::advanced_sign_flag(p->ap);
    bool flag = false;
    int16_t mag = 0;
    if (sf && arctic::advanced_sign_split(p->ap, raw, &flag, &mag)) {
        const char* unit = display_unit_i18n(arctic::advanced_display_unit(p->ap));
        if (magnitude_only) {
            snprintf(buf, n, "%d %s", mag, unit);
        } else {
            snprintf(buf, n, "%d %s · %s", mag, unit,
                     flag ? i18n_get_key(sf->on_msg_id, sf->on_label)
                          : i18n_get_key(sf->off_msg_id, sf->off_label));
        }
        return;
    }
    if (arctic::advanced_enum_option_count(p->ap) > 0) {
        int idx = arctic::advanced_enum_option_index_for_wire(p->ap, raw);
        const char* s = enum_option_label(p->ap, idx);
        if (s) snprintf(buf, n, "%s", s);
        else   snprintf(buf, n, "%d", raw);
    } else if (arctic::advanced_display_unit(p->ap)) {
        snprintf(buf, n, "%d %s", raw,
                 display_unit_i18n(arctic::advanced_display_unit(p->ap)));
    } else {
        snprintf(buf, n, "%d", raw);
    }
}

// Refresh the live value label for the AP row at display slot `slot`.
static void ap_update_display(int slot) {
    if (slot < 0 || slot >= state.ap_display_count) return;
    if (!state.ap_value_labels[slot]) return;
    uint8_t ap = state.ap_display_nums[slot];
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup(ap);
    if (!p) return;

    // Momentary command registers do not latch a stored value — show a static
    // "Ready" affordance instead of the (always-0) register read-back.
    if (p->is_trigger) {
        lv_label_set_text(state.ap_value_labels[slot], "Ready");
        return;
    }

    int16_t val = 0;
    bool modified = false;
    bool show_line = false;
    const arctic::AdvSignFlag* sf = arctic::advanced_sign_flag(ap);
    if (advanced_param_read(ap, &val)) {
        char buf[32];
        // Sign-flag rows keep the right-hand value short (the magnitude) and
        // show the flag state on the second line.
        format_ap_value(p, val, buf, sizeof(buf), sf != nullptr);
        lv_label_set_text(state.ap_value_labels[slot], buf);
        const int16_t def = arctic::advanced_display_value(ap, p->default_val);
        modified = val != def;
        show_line = modified || sf;
        if (show_line && state.ap_default_labels[slot]) {
            char def_val[40], line[96];
            line[0] = '\0';
            if (modified) {
                format_ap_value(p, def, def_val, sizeof(def_val));
                snprintf(line, sizeof(line), i18n_get(STR_HP_AP_DEFAULT_FMT), def_val);
            }
            bool flag = false;
            char with_flag[160];
            const char* text = line;
            if (sf && arctic::advanced_sign_split(ap, val, &flag, nullptr)) {
                snprintf(with_flag, sizeof(with_flag), "%s%s%s",
                         flag ? i18n_get_key(sf->on_msg_id, sf->on_label)
                              : i18n_get_key(sf->off_msg_id, sf->off_label),
                         line[0] ? " · " : "", line);
                text = with_flag;
            }
            lv_label_set_text(state.ap_default_labels[slot], text);
            lv_obj_set_style_text_color(state.ap_default_labels[slot],
                                        modified ? COLOR_WARNING : COLOR_TEXT_DIM, LV_PART_MAIN);
        }
    } else {
        lv_label_set_text(state.ap_value_labels[slot], "--");
    }

    // A changed parameter gets a second line under its name with the default.
    if (lv_obj_t* def_lbl = state.ap_default_labels[slot]) {
        if (show_line) lv_obj_remove_flag(def_lbl, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(def_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void ap_row_cb(lv_event_t* e) {
    lv_obj_t* row = (lv_obj_t*)lv_event_get_target(e);
    uint8_t ap = (uint8_t)(intptr_t)lv_obj_get_user_data(row);
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup(ap);
    if (p && p->is_trigger) {
        show_ap_trigger_confirm(ap);
    } else {
        show_ap_edit_dialog(ap);
    }
}

static void create_ap_row(lv_obj_t* parent, const arctic::AdvancedParam* p) {
    if (state.ap_display_count >= 64) return;
    const int slot = state.ap_display_count;
    const bool reg_known = arctic::advanced_param_reg_known(p->ap);
    // Three interactive kinds + a passive locked kind:
    //   trigger   -> tappable, fires a momentary command (confirm dialog)
    //   read_only -> reg known but purpose unclear: displayed, not tappable
    //   writable  -> tappable stepper edit
    //   locked    -> manual block (needs_sim_confirm): displayed, not tappable
    const bool is_trigger = reg_known && p->is_trigger;
    const bool read_only  = reg_known && p->read_only;
    const bool writable   = reg_known && !p->needs_sim_confirm && !read_only && !is_trigger;
    const bool clickable  = writable || is_trigger;
    const bool active_col = writable || is_trigger;  // accent vs dim text

    lv_obj_t* row = lv_obj_create(parent);
    // Grows past 70 px when a long name wraps or the default line is shown.
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(row, 70, LV_PART_MAIN);
    lv_obj_set_style_bg_color(row, COLOR_CARD_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(row, COLOR_CARD_BORDER, LV_PART_MAIN);
    lv_obj_set_style_border_width(row, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(row, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(row, 20, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(row, 8, LV_PART_MAIN);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    if (clickable) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(row, (void*)(intptr_t)p->ap);
        lv_obj_add_event_cb(row, ap_row_cb, LV_EVENT_CLICKED, nullptr);
    }

    // OEM code pill (left), then the name, and under it the default when the
    // value differs from it.
    lv_obj_t* code = create_ap_code_pill(row, p->ap);
    lv_obj_align(code, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t* text_col = lv_obj_create(row);
    lv_obj_set_size(text_col, 400, LV_SIZE_CONTENT);
    lv_obj_align(text_col, LV_ALIGN_LEFT_MID, AP_PILL_W + 14, 0);
    lv_obj_set_style_bg_opa(text_col, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(text_col, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(text_col, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_row(text_col, 2, LV_PART_MAIN);
    lv_obj_set_flex_flow(text_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(text_col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(text_col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(text_col, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t* name_lbl = lv_label_create(text_col);
    lv_label_set_text(name_lbl, i18n_get_key(p->name_msg_id, p->name));
    lv_obj_set_style_text_font(name_lbl, UI_FONT_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(name_lbl, active_col ? COLOR_TEXT : COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_set_width(name_lbl, LV_PCT(100));
    lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);

    lv_obj_t* def_lbl = lv_label_create(text_col);
    lv_label_set_text(def_lbl, "");
    lv_obj_set_style_text_font(def_lbl, &montserrat_16_latin, LV_PART_MAIN);
    lv_obj_set_style_text_color(def_lbl, COLOR_WARNING, LV_PART_MAIN);
    lv_obj_set_width(def_lbl, LV_PCT(100));
    lv_obj_add_flag(def_lbl, LV_OBJ_FLAG_HIDDEN);

    // Value (right)
    lv_obj_t* val_lbl = lv_label_create(row);
    lv_label_set_text(val_lbl, "---");
    lv_obj_set_style_text_font(val_lbl, UI_FONT_TITLE, LV_PART_MAIN);
    lv_obj_set_style_text_color(val_lbl, active_col ? COLOR_ACCENT : COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_align(val_lbl, LV_ALIGN_RIGHT_MID, -58, 0);

    // Indicator glyph, per kind:
    //   trigger   -> play (action), accent
    //   writable  -> right arrow (edit), dim
    //   read_only -> eye (view-only), dim
    //   locked    -> warning, warning color
    const char* glyph;
    lv_color_t  glyph_col;
    if (is_trigger)      { glyph = LV_SYMBOL_PLAY;    glyph_col = COLOR_ACCENT; }
    else if (writable)   { glyph = LV_SYMBOL_RIGHT;   glyph_col = COLOR_TEXT_DIM; }
    else if (read_only)  { glyph = LV_SYMBOL_EYE_OPEN;glyph_col = COLOR_TEXT_DIM; }
    else                 { glyph = LV_SYMBOL_WARNING; glyph_col = COLOR_WARNING; }
    lv_obj_t* ind = lv_label_create(row);
    lv_label_set_text(ind, glyph);
    lv_obj_set_style_text_font(ind, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(ind, glyph_col, LV_PART_MAIN);
    lv_obj_align(ind, LV_ALIGN_RIGHT_MID, 0, 0);

    state.ap_value_labels[slot] = val_lbl;
    state.ap_default_labels[slot] = def_lbl;
    state.ap_display_nums[slot] = p->ap;
    state.ap_display_count++;
}

static void create_ap_section(lv_obj_t* parent) {
    state.ap_display_count = 0;

    // One top-level header, then rows grouped in canonical category order.
    create_section_header(parent, i18n_get(STR_HP_ADVANCED_PARAMETERS));

    const size_t ncat = arctic::advanced_category_count();
    const size_t nparam = arctic::advanced_param_count();
    for (size_t c = 0; c < ncat; c++) {
        const char* cat = arctic::advanced_category_at(c);
        bool header_done = false;
        for (size_t i = 0; i < nparam; i++) {
            const arctic::AdvancedParam* p = arctic::advanced_param_at(i);
            if (!p || !cat) continue;
            if (strcmp(p->category, cat) != 0) continue;
            if (!arctic::advanced_param_reg_known(p->ap)) continue;  // hide unverified
            if (!header_done) {
                create_section_header(parent, get_category_i18n(cat));
                header_done = true;
            }
            create_ap_row(parent, p);
        }
    }
}

// Substitute {T:<celsius>} tokens in a library detail template with the value
// converted to the user's chosen unit (°C/°F) plus the unit suffix. Canonical
// temperatures live in the library as Celsius; unit conversion is a presentation
// concern handled here so the library stays unit-agnostic. Non-token text is
// copied verbatim, so any detail without tokens passes through unchanged.
static void format_detail_temps(const char* tmpl, char* out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!tmpl) return;

    size_t o = 0;
    const char* s = tmpl;
    while (*s && o < out_sz - 1) {
        if (s[0] == '{' && s[1] == 'T' && s[2] == ':') {
            const char* p = s + 3;
            bool neg = false;
            if (*p == '-') { neg = true; p++; }
            if (*p >= '0' && *p <= '9') {
                int val = 0;
                while (*p >= '0' && *p <= '9') { val = val * 10 + (*p - '0'); p++; }
                if (*p == '}') {
                    int16_t c = (int16_t)(neg ? -val : val);
                    int written = snprintf(out + o, out_sz - o, "%d%s",
                                           (int)app_prefs_convert_temp(c),
                                           app_prefs_temp_unit_str());
                    if (written > 0) {
                        o += ((size_t)written < out_sz - o) ? (size_t)written
                                                            : (out_sz - o - 1);
                    }
                    s = p + 1;
                    continue;
                }
            }
        }
        out[o++] = *s++;
    }
    out[o] = '\0';
}

static void show_ap_edit_dialog(uint8_t ap) {
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup(ap);
    if (!p || !arctic::advanced_param_reg_known(ap) || p->needs_sim_confirm) return;

    state.current_ap = ap;
    state.current_setpoint_type = -1;

    // Seed with the live value. When the read fails (disconnected) fall back to
    // the vendor default for range/stepping math, but flag the value as unknown
    // so the display shows "--" instead of presenting the default as a reading.
    int16_t v = 0;
    bool read_ok = advanced_param_read(ap, &v);
    if (!read_ok) v = arctic::advanced_display_value(ap, p->default_val);
    state.edit_value = (float)v;
    state.edit_value_celsius = v;
    state.edit_value_unknown = !read_ok;

    lv_label_set_text(state.edit_title, i18n_get_key(p->name_msg_id, p->name));
    set_ap_code_text(state.edit_code, ap);
    lv_obj_remove_flag(state.edit_code, LV_OBJ_FLAG_HIDDEN);

    // Full plain-language explanation of the parameter (library-sourced English,
    // localized via detail_msg_id where a translation exists). {T:<c>} tokens are
    // expanded to the user's chosen unit at render time.
    {
        char def_val[32], def_buf[64];
        format_ap_value(p, arctic::advanced_display_value(ap, p->default_val), def_val, sizeof(def_val));
        snprintf(def_buf, sizeof(def_buf), "%s (%s)", i18n_get(STR_HP_AP_USE_DEFAULT), def_val);
        lv_label_set_text(state.edit_default_lbl, def_buf);
    }

    char detail_buf[320];
    format_detail_temps(i18n_get_key(p->detail_msg_id, p->detail), detail_buf, sizeof(detail_buf));
    edit_label_set_or_hide(state.edit_detail, detail_buf);

    // Enum choices have a live meaning line; numeric sliders do not.
    const arctic::AdvSignFlag* sf = arctic::advanced_sign_flag(ap);
    state.edit_uses_sign_flag = sf != nullptr;
    if (sf) {
        bool flag = false;
        int16_t mag = 0;
        arctic::advanced_sign_split(ap, v, &flag, &mag);
        if (mag < sf->magnitude_min) mag = sf->magnitude_min;  // raw 0 can't carry a sign
        state.edit_flag_initial = flag;
        set_edit_flag(flag);
        lv_label_set_text(state.edit_flag_label, i18n_get_key(sf->name_msg_id, sf->name));
        lv_obj_remove_flag(state.edit_flag_row, LV_OBJ_FLAG_HIDDEN);
        edit_label_set_or_hide(state.edit_description, "");
        state.edit_value = (float)mag;
        configure_slider_editor(sf->magnitude_min, arctic::advanced_sign_magnitude_max(ap), mag);
    } else if (arctic::advanced_enum_option_count(ap) > 0) {
        lv_obj_add_flag(state.edit_flag_row, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(state.edit_description, LV_OBJ_FLAG_HIDDEN);
        configure_enum_editor(p, v);
    } else {
        lv_obj_add_flag(state.edit_flag_row, LV_OBJ_FLAG_HIDDEN);
        edit_label_set_or_hide(state.edit_description, "");
        configure_slider_editor(
            arctic::advanced_display_value(ap, p->min_val),
            arctic::advanced_display_value(ap, p->max_val),
            v, arctic::advanced_display_step(ap));
    }

    state.edit_initial = (int)roundf(state.edit_value);
    update_edit_value_display();

    // Disconnected heat pump: view-only so the user can read the parameter and
    // its explanation but can't trigger a doomed write that only errors out.
    {
        arctic::HeatPumpState hp = arctic::getState();
        set_edit_dialog_readonly(!hp.connected && !app_prefs_is_demo_mode());
    }

    lv_obj_remove_flag(state.edit_dialog, LV_OBJ_FLAG_HIDDEN);
}

// Momentary "trigger" AP params (e.g. AP47 water-system cleaning) do not store
// a value — they are self-clearing command registers.  Tapping the row opens a
// confirmation before firing the command (writes the trigger value 1).
static uint8_t s_trigger_ap = 0;

static void ap_trigger_run_cb(lv_event_t* e) {
    lv_obj_t* dialog = (lv_obj_t*)lv_event_get_user_data(e);
    uint8_t ap = s_trigger_ap;
    bool bus_ok = false;
    arctic::AdvWriteResult r = advanced_param_write(ap, 1, &bus_ok);
    if (r != arctic::AdvWriteResult::OK || !bus_ok) {
        ESP_LOGE(TAG, "Trigger AP%u failed: %s", (unsigned)ap,
                 arctic::adv_write_result_name(r));
        arctic::HeatPumpState hp_now = arctic::getState();
        if (hp_now.connected) show_write_rejected();
        else show_settings_write_error(i18n_get(STR_HP_CANNOT_SAVE));
    } else {
        ESP_LOGI(TAG, "Triggered AP%u (momentary command)", (unsigned)ap);
    }
    if (dialog) lv_obj_delete(dialog);
}

static void show_ap_trigger_confirm(uint8_t ap) {
    const arctic::AdvancedParam* p = arctic::advanced_param_lookup(ap);
    if (!p || !p->is_trigger || !arctic::advanced_param_reg_known(ap)) return;
    s_trigger_ap = ap;

    lv_obj_t* dialog = ui_dialog_create(i18n_get_key(p->name_msg_id, p->name),
                                        i18n_get(STR_HP_AP_TRIGGER_PROMPT));
    ui_dialog_add_action(dialog, i18n_get(STR_CANCEL), "ap_trigger_cancel",
                         UI_DIALOG_ACTION_SECONDARY, ui_dialog_dismiss_cb);
    ui_dialog_add_action(dialog, i18n_get(STR_HP_AP_TRIGGER_RUN), "ap_trigger_run",
                         UI_DIALOG_ACTION_PRIMARY, ap_trigger_run_cb);
}

// ============================================================================
// Public Functions
// ============================================================================

void heatpump_control_create_in(lv_obj_t* parent) {
    if (state.shown) {
        return;
    }

    ESP_LOGI(TAG, "Building control tab");
    state.on_close = nullptr;

    // The panel provided by the tab shell is our root; build directly into it.
    state.screen = parent;

    // Scrollable content fills the panel; reserve room for the persistent nav
    // bar (drawn by the tab shell) at the bottom.
    state.scroll_container = lv_obj_create(state.screen);
    lv_obj_set_size(state.scroll_container, LV_PCT(100), LV_PCT(100));
    lv_obj_align(state.scroll_container, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_opa(state.scroll_container, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.scroll_container, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(state.scroll_container, 15, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(state.scroll_container, NAV_BAR_H + 15, LV_PART_MAIN);
    lv_obj_set_flex_flow(state.scroll_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(state.scroll_container, 10, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(state.scroll_container, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_user_data(state.scroll_container, (void*)"control_scroll");
    
    // =========================================================================
    // DISCONNECTED BANNER — a single screen-level notice (first child) shown
    // when the heat pump isn't connected, so we don't repeat the message inside
    // every parameter/setpoint dialog. Toggled by power_update_timer_cb. Hidden
    // by default; visibility is reconciled on show + every 2 s.
    // =========================================================================
    state.disconnected_banner = lv_obj_create(state.scroll_container);
    lv_obj_set_size(state.disconnected_banner, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(state.disconnected_banner, COLOR_CARD_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(state.disconnected_banner, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(state.disconnected_banner, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(state.disconnected_banner, COLOR_ERROR, LV_PART_MAIN);
    lv_obj_set_style_radius(state.disconnected_banner, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(state.disconnected_banner, 16, LV_PART_MAIN);
    lv_obj_clear_flag(state.disconnected_banner, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_user_data(state.disconnected_banner, (void*)"disconnected_banner");
    lv_obj_add_flag(state.disconnected_banner, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* banner_lbl = lv_label_create(state.disconnected_banner);
    char banner_buf[96];
    snprintf(banner_buf, sizeof(banner_buf), LV_SYMBOL_WARNING "  %s", i18n_get(STR_HP_NOT_CONNECTED));
    lv_label_set_text(banner_lbl, banner_buf);
    lv_obj_set_style_text_font(banner_lbl, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(banner_lbl, COLOR_ERROR, LV_PART_MAIN);
    lv_obj_set_width(banner_lbl, LV_PCT(100));
    lv_label_set_long_mode(banner_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(banner_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_center(banner_lbl);

    // =========================================================================
    // POWER BUTTON (prominent at top of advanced screen)
    // =========================================================================
    state.power_btn = lv_btn_create(state.scroll_container);
    lv_obj_set_size(state.power_btn, LV_PCT(100), 80);
    lv_obj_set_style_bg_color(state.power_btn, COLOR_ERROR, LV_PART_MAIN);
    lv_obj_set_style_radius(state.power_btn, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(state.power_btn, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(state.power_btn, power_btn_event_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(state.power_btn, power_btn_event_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(state.power_btn, power_btn_event_cb, LV_EVENT_PRESS_LOST, nullptr);
    lv_obj_add_event_cb(state.power_btn, power_btn_event_cb, LV_EVENT_CLICKED, nullptr);
    
    // Progress bar (hidden until hold starts)
    state.power_hold_bar = lv_bar_create(state.power_btn);
    lv_obj_set_size(state.power_hold_bar, LV_PCT(92), 8);
    lv_obj_align(state.power_hold_bar, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_bar_set_range(state.power_hold_bar, 0, 100);
    lv_bar_set_value(state.power_hold_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(state.power_hold_bar, lv_color_hex(0x333333), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(state.power_hold_bar, LV_OPA_50, LV_PART_MAIN);
    lv_obj_set_style_bg_color(state.power_hold_bar, COLOR_TEXT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(state.power_hold_bar, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(state.power_hold_bar, 4, LV_PART_INDICATOR);
    lv_obj_add_flag(state.power_hold_bar, LV_OBJ_FLAG_HIDDEN);
    
    state.power_btn_label = lv_label_create(state.power_btn);
    lv_label_set_text(state.power_btn_label, i18n_get(STR_HP_POWER_OFF));
    lv_obj_set_style_text_font(state.power_btn_label, UI_FONT_HEADER, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.power_btn_label, COLOR_TEXT, LV_PART_MAIN);
    lv_obj_align(state.power_btn_label, LV_ALIGN_CENTER, 0, -4);
    lv_obj_set_user_data(state.power_btn, (void*)"power_btn");

    // Shown under the button when this unit can't be switched on/off from here.
    state.power_unavailable_note = lv_label_create(state.scroll_container);
    lv_label_set_text(state.power_unavailable_note, i18n_get(STR_HP_POWER_CTRL_UNAVAIL_NOTE));
    lv_obj_set_width(state.power_unavailable_note, LV_PCT(100));
    lv_label_set_long_mode(state.power_unavailable_note, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(state.power_unavailable_note, UI_FONT_BODY, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.power_unavailable_note, COLOR_TEXT_DIM, LV_PART_MAIN);
    // The container's 10 px row gap sits above it; add 6 px below so the note
    // is 16 px clear of the next section header and reads with the button.
    lv_obj_set_style_pad_bottom(state.power_unavailable_note, 6, LV_PART_MAIN);
    lv_obj_set_user_data(state.power_unavailable_note, (void*)"power_unavailable_note");
    lv_obj_add_flag(state.power_unavailable_note, LV_OBJ_FLAG_HIDDEN);
    
    // Set initial appearance based on current state
    {
        arctic::HeatPumpState hp_state = arctic::getState();
        update_power_btn_appearance(hp_state.connected ? hp_state.unit_on : false);
        if (state.disconnected_banner) {
            bool disconnected = !hp_state.connected && !app_prefs_is_demo_mode();
            if (disconnected) lv_obj_remove_flag(state.disconnected_banner, LV_OBJ_FLAG_HIDDEN);
            else              lv_obj_add_flag(state.disconnected_banner, LV_OBJ_FLAG_HIDDEN);
        }
    }
    
    // Keeps the power button, banner, mode buttons and AP rows in sync
    state.power_update_ticks = 0;
    state.power_update_timer = lv_timer_create(power_update_timer_cb, kPowerUpdatePeriodMs, nullptr);
    
    // =========================================================================
    // MODE SELECTOR (below power button)
    // =========================================================================
    create_section_header(state.scroll_container, i18n_get(STR_HP_MODE));
    
    // Determine current mode index
    {
        arctic::HeatPumpState hp_mode = arctic::getState();
        state.active_mode_idx = mode_button_index(hp_mode.working_mode);
    }
    
    // Mode buttons in a 2x2 grid
    lv_obj_t* mode_grid = lv_obj_create(state.scroll_container);
    lv_obj_set_size(mode_grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(mode_grid, COLOR_CARD_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(mode_grid, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(mode_grid, COLOR_CARD_BORDER, LV_PART_MAIN);
    lv_obj_set_style_border_width(mode_grid, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(mode_grid, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(mode_grid, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_row(mode_grid, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_column(mode_grid, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(mode_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(mode_grid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(mode_grid, LV_OBJ_FLAG_SCROLLABLE);
    
    for (int i = 0; i < MODE_BTN_COUNT; i++) {
        lv_obj_t* btn = lv_btn_create(mode_grid);
        lv_obj_set_size(btn, 320, 60);
        lv_obj_set_style_radius(btn, 10, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(btn, 2, LV_PART_MAIN);
        lv_obj_set_user_data(btn, (void*)(intptr_t)i);
        lv_obj_add_event_cb(btn, mode_btn_event_cb, LV_EVENT_CLICKED, nullptr);
        
        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text(lbl, i18n_get(s_mode_labels[i]));
        lv_obj_set_style_text_font(lbl, UI_FONT_SMALL, LV_PART_MAIN);
        // FR/ES "hot water / cooling" doesn't fit on one line
        lv_obj_set_width(lbl, 300);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_center(lbl);
        
        state.mode_btns[i] = btn;
        state.mode_labels[i] = lbl;
    }

    state.mode_other_label = lv_label_create(mode_grid);
    lv_obj_set_width(state.mode_other_label, LV_PCT(100));
    lv_obj_set_style_text_font(state.mode_other_label, UI_FONT_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(state.mode_other_label, COLOR_TEXT_DIM, LV_PART_MAIN);
    lv_obj_set_style_text_align(state.mode_other_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_add_flag(state.mode_other_label, LV_OBJ_FLAG_HIDDEN);
    {
        arctic::HeatPumpState hp_mode = arctic::getState();
        update_mode_other_label(hp_mode.working_mode);
        state.shown_working_mode = (int)hp_mode.working_mode;
    }
    
    update_mode_btn_styles(state.active_mode_idx);

    // Apply initial enabled/disabled state to the mode buttons based on connection.
    {
        arctic::HeatPumpState hp_conn = arctic::getState();
        bool disconnected = !hp_conn.connected && !app_prefs_is_demo_mode();
        set_mode_controls_enabled(!disconnected);
    }
    create_section_header(state.scroll_container, i18n_get(STR_HP_SETPOINTS));
    
    // Cooling setpoint row
    create_setpoint_row(state.scroll_container, 0, &state.cooling_value_label);
    
    // Heating setpoint row  
    create_setpoint_row(state.scroll_container, 1, &state.heating_value_label);
    
    // Hot water setpoint row
    create_setpoint_row(state.scroll_container, 2, &state.hotwater_value_label);
    
    // =========================================================================
    // ADVANCED PARAMETERS - arctic-macon table, write-verified registers only.
    // (The old "P-parameter" list was an unverified mapping with wrong register
    //  addresses and no sign-decode; it has been retired in favour of this.)
    // =========================================================================
    create_ap_section(state.scroll_container);

    // Create edit dialog (hidden initially)
    create_edit_dialog();
    
    state.shown = true;
    
    // Load setpoint values first (these are quick, just read from cached state)
    arctic::HeatPumpState hp = arctic::getState();
    bool demo_mode = app_prefs_is_demo_mode();
    {
        char buf[32];
        int16_t cooling_sp, heating_sp, hotwater_sp;
        
        if (demo_mode) {
            // Demo mode - simulated values
            cooling_sp = 18;
            heating_sp = 45;
            hotwater_sp = 50;
        } else if (hp.connected) {
            // Real values
            cooling_sp = hp.cooling_setpoint;
            heating_sp = hp.heating_setpoint;
            hotwater_sp = hp.hot_water_setpoint;
        } else {
            // Disconnected - values unknown, will show as 0
            cooling_sp = 0;
            heating_sp = 0;
            hotwater_sp = 0;
        }
        
        if (state.cooling_value_label) {
            if (!demo_mode && !hp.connected) {
                lv_label_set_text(state.cooling_value_label, "--");
            } else {
                snprintf(buf, sizeof(buf), "%d %s", 
                         app_prefs_convert_temp(cooling_sp), app_prefs_temp_unit_str());
                lv_label_set_text(state.cooling_value_label, buf);
            }
        }
        if (state.heating_value_label) {
            if (!demo_mode && !hp.connected) {
                lv_label_set_text(state.heating_value_label, "--");
            } else {
                snprintf(buf, sizeof(buf), "%d %s", 
                         app_prefs_convert_temp(heating_sp), app_prefs_temp_unit_str());
                lv_label_set_text(state.heating_value_label, buf);
            }
        }
        if (state.hotwater_value_label) {
            if (!demo_mode && !hp.connected) {
                lv_label_set_text(state.hotwater_value_label, "--");
            } else {
                snprintf(buf, sizeof(buf), "%d %s", 
                         app_prefs_convert_temp(hotwater_sp), app_prefs_temp_unit_str());
                lv_label_set_text(state.hotwater_value_label, buf);
            }
        }
    }
    
    // Start staggered loading of parameter values
    // Reads one parameter every 100ms to avoid blocking UI
    state.load_index = 0;
    state.ap_change_seen = advanced_param_change_count();
    if (demo_mode) {
        // Demo mode: load all simulated values immediately
        ESP_LOGI(TAG, "Using demo values");
        for (int i = 0; i < state.ap_display_count; i++) {
            ap_update_display(i);  // advanced_param_read returns the vendor default in demo
        }
    } else if (!hp.connected) {
        // Disconnected: show placeholder values
        ESP_LOGI(TAG, "Disconnected - showing placeholders");
        for (int i = 0; i < state.ap_display_count; i++) {
            if (state.ap_value_labels[i]) {
                lv_label_set_text(state.ap_value_labels[i], "--");
            }
        }
    } else {
        // Connected: stagger reads to avoid blocking the UI.
        state.load_timer = lv_timer_create(load_timer_cb, 100, nullptr);
    }
    
    // Persistent bottom navigation bar is created by the tab shell, not here.
}

void heatpump_control_set_active(bool active) {
    if (state.power_update_timer) {
        if (active) {
            lv_timer_resume(state.power_update_timer);
        } else {
            lv_timer_pause(state.power_update_timer);
        }
    }

    // The tab stays built while hidden, so re-read parameters on return to pick
    // up changes made from the web UI or API in the meantime.
    if (active && state.shown && !state.load_timer) refresh_ap_rows();
}

void heatpump_control_dismiss_overlays(void) {
    if (state.edit_dialog) {
        hide_edit_dialog();
    }
}

void heatpump_control_hide(void) {
    if (!state.shown) {
        return;
    }
    
    ESP_LOGI(TAG, "Hiding heat pump settings screen");
    
    // Stop load timer if running
    if (state.load_timer) {
        lv_timer_del(state.load_timer);
        state.load_timer = nullptr;
    }
    
    // Stop power timers
    if (state.power_hold_timer) {
        lv_timer_del(state.power_hold_timer);
        state.power_hold_timer = nullptr;
    }
    if (state.power_update_timer) {
        lv_timer_del(state.power_update_timer);
        state.power_update_timer = nullptr;
    }
    
    heatpump_control_close_cb_t cb = state.on_close;
    
    // Reset state
    state.shown = false;
    state.on_close = nullptr;
    state.screen = nullptr;
    state.scroll_container = nullptr;
    state.disconnected_banner = nullptr;
    state.power_btn = nullptr;
    state.power_btn_label = nullptr;
    state.power_hold_bar = nullptr;
    state.power_unavailable_note = nullptr;
    state.power_holding = false;
    state.power_hold_completed = false;
    memset(state.mode_btns, 0, sizeof(state.mode_btns));
    memset(state.mode_labels, 0, sizeof(state.mode_labels));
    state.mode_other_label = nullptr;
    state.active_mode_idx = -1;
    state.shown_working_mode = -1;
    state.cooling_value_label = nullptr;
    state.heating_value_label = nullptr;
    state.hotwater_value_label = nullptr;
    state.load_index = 0;
    state.edit_dialog = nullptr;
    state.edit_title = nullptr;
    state.edit_code = nullptr;
    state.edit_detail = nullptr;
    state.edit_description = nullptr;
    state.edit_value_label = nullptr;
    state.edit_value_row = nullptr;
    state.edit_slider = nullptr;
    state.edit_roller = nullptr;
    state.edit_save_btn = nullptr;
    state.edit_default_btn = nullptr;
    state.edit_default_lbl = nullptr;
    state.edit_uses_enum = false;
    state.edit_slider_min = 0;
    state.edit_slider_step = 1;
    state.current_setpoint_type = -1;
    state.current_ap = -1;
    memset(state.ap_value_labels, 0, sizeof(state.ap_value_labels));
    memset(state.ap_default_labels, 0, sizeof(state.ap_default_labels));
    memset(state.ap_display_nums, 0, sizeof(state.ap_display_nums));
    state.ap_display_count = 0;
    
    // Call callback to load the previous screen (animation will delete this screen)
    if (cb) {
        cb();
    }
}

bool heatpump_control_is_shown(void) {
    return state.shown;
}
