/*
 * Arctic Heat Pump Controller
 * Settings memory warning UI (#461 stage 1).
 *
 * When the saved settings didn't mount from flash (nvs_guard: RAM or
 * Defaults mode) the touch screen shows, for the whole boot:
 *   - a warning icon in the status bar (status_bar.cpp),
 *   - a banner on Home and at the top of the Settings list,
 *   - a detail dialog when either is tapped,
 *   - a notice in the factory-reset confirmation.
 * Amber in RAM mode, red in Defaults mode. Nothing shows in the normal case.
 * User text never names the storage: it is "settings memory".
 * LVGL thread only.
 */
#pragma once

#include <lvgl.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** True when a warning is shown (the settings store isn't flash). */
bool settings_memory_ui_active(void);

/** Amber (RAM) or red (Defaults). */
lv_color_t settings_memory_ui_color(void);

/** Banner / dialog title in the current language. */
const char* settings_memory_ui_title(void);

/**
 * Add the full-width banner as a child of `parent` (hidden when inactive, so
 * it can be created unconditionally). Tapping it opens the detail dialog.
 * Tags: settings_memory_banner / settings_memory_banner_label.
 */
lv_obj_t* settings_memory_ui_create_banner(lv_obj_t* parent);

/** Open the detail dialog (tag settings_memory_dialog). */
void settings_memory_ui_show_dialog(void);

/** What "Set Up WiFi" in the Defaults dialog opens (main registers it). */
void settings_memory_ui_set_wifi_handler(void (*open_wifi)(void));

/**
 * Add the factory-reset notice to a dialog built with ui_dialog_create*
 * (no-op when inactive). Tag factory_reset_settings_memory_notice.
 */
void settings_memory_ui_add_factory_reset_notice(lv_obj_t* dialog);

#ifdef __cplusplus
}
#endif
