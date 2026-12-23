// Shared by /api/screenshot and /api/test/screenshot on TEST firmware only, so
// both show open dialogs (#433). Production screenshots don't composite
// (extra ~3.5 MiB PSRAM and a second render under the LVGL lock).
#pragma once

#include "sdkconfig.h"
#ifndef CONFIG_TEST_ENDPOINTS
#error "screenshot_top_layer.h is test-firmware only (CONFIG_TEST_ENDPOINTS)"
#endif

#include <stddef.h>
#include <stdint.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"

/*
 * Dialogs and popups live on lv_layer_top(), which a snapshot of the active
 * screen leaves out, so screenshots missed any open dialog (#433). Draw the
 * top layer on its own as ARGB8888 (it is transparent where nothing is
 * shown) and blend it over the screen shot. Take it under the display lock;
 * blend after unlocking. Returns nullptr when the top layer is empty or on
 * any failure, in which case the screen shot is sent as before.
 */
inline uint8_t* screenshot_take_top_layer(int32_t w, int32_t h, uint32_t* stride_out)
{
    lv_obj_t* top = lv_layer_top();
    if (!top || lv_obj_get_child_count(top) == 0) return nullptr;
    lv_obj_update_layout(top);
    if (lv_obj_get_width(top) != w || lv_obj_get_height(top) != h) {
        return nullptr;
    }
    const uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_ARGB8888);
    const uint32_t size = stride * (uint32_t)h;
    uint8_t* buf = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGW("screenshot", "No memory for the top-layer snapshot; dialog not shown");
        return nullptr;
    }
    lv_draw_buf_t layer;
    lv_draw_buf_init(&layer, w, h, LV_COLOR_FORMAT_ARGB8888, stride, buf, size);
    if (lv_snapshot_take_to_draw_buf(top, LV_COLOR_FORMAT_ARGB8888, &layer) != LV_RESULT_OK) {
        heap_caps_free(buf);
        return nullptr;
    }
    *stride_out = stride;
    return buf;
}

// Blend a straight-alpha ARGB8888 top layer (B,G,R,A in memory) over the
// RGB888 screen shot (B,G,R in memory), in place, then free it.
inline void screenshot_blend_top_layer(uint8_t* rgb, uint32_t rgb_stride, uint8_t* top,
                                       uint32_t top_stride, int32_t w, int32_t h)
{
    for (int32_t y = 0; y < h; y++) {
        uint8_t* d = rgb + (size_t)y * rgb_stride;
        const uint8_t* s = top + (size_t)y * top_stride;
        for (int32_t x = 0; x < w; x++, d += 3, s += 4) {
            const uint32_t a = s[3];
            if (a == 0) continue;
            if (a == 255) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; continue; }
            for (int c = 0; c < 3; c++) {
                d[c] = (uint8_t)((s[c] * a + d[c] * (255 - a) + 127) / 255);
            }
        }
    }
    heap_caps_free(top);
}
