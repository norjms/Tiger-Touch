#pragma once
/* The PandaTouch display API on Linux: LVGL on SDL (a desktop window), DRM/KMS
 * or a framebuffer, with the touch read from evdev (the XPT2046's ads7846
 * driver on the Pi). Same calls as firmware/components/PandaTouch_IDF. */
#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

esp_err_t pt_display_init(void);
bool pt_backlight_set(uint32_t percent);
uint32_t pt_backlight_get(void);
void pt_display_set_rotation180(bool on);
bool pt_display_rotation180(void);
bool pt_display_direct(void);

typedef void (*pt_ui_fn_t)(void *arg);
void pt_display_schedule_ui(pt_ui_fn_t fn, void *arg);
lv_display_t *pt_get_display(void);

void pt_lvgl_lock(void);
void pt_lvgl_unlock(void);

#define PT_LVGL_SCOPE_LOCK()              \
    for (int _once = 1; _once; _once = 0) \
        for (pt_lvgl_lock(); _once; _once = (pt_lvgl_unlock(), 0))

#ifdef __cplusplus
}
#endif
