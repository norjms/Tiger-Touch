/* The PandaTouch display and touch API on Linux.
 *
 * Picture: one of three LVGL drivers, chosen at start (tt_conf key "backend"):
 *   sdl    a desktop window, for trying the firmware on a PC (needs DISPLAY);
 *   fbdev  /dev/fb0, the Pi's default: LVGL turns the picture itself, so the
 *          180 degree setting works without a restart;
 *   drm    DRM/KMS dumb buffers. LVGL draws straight into the scan-out buffer
 *          and cannot turn it, so with drm the screen is only upright; asking
 *          for 180 degrees then uses fbdev when the build has it.
 *   auto   sdl when there is a desktop, else fbdev, else drm.
 *
 * Touch: on sdl the mouse; otherwise an evdev device, found by itself
 * (the XPT2046 through the kernel's ads7846 driver reports ABS_X, ABS_Y and
 * BTN_TOUCH) unless the key "touch" names one, or is "none".
 *
 * LVGL runs on its own thread, under a recursive lock that the firmware takes
 * with PT_LVGL_SCOPE_LOCK(), as on the ESP32. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "pandatouch_board.h"
#include "pandatouch_display.h"
#include "pandatouch_touch.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"
#include "tt_conf.h"

static const char *TAG = "board";

typedef enum
{
    BK_NONE,
    BK_SDL,
    BK_FBDEV,
    BK_DRM,
} backend_t;

static pthread_mutex_t s_lock;
static pthread_once_t s_lock_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_ready_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_ready_cv = PTHREAD_COND_INITIALIZER;
static int s_ready; /* 0 starting, 1 up, -1 failed */

static backend_t s_backend;
static lv_display_t *s_disp;
static lv_indev_t *s_touch;
static lv_indev_read_cb_t s_touch_read;
static bool s_rot180;
static uint32_t s_backlight = 100;
static lv_obj_t *s_dim; /* black veil standing in for a backlight */
static char s_bl_dir[300]; /* /sys/class/backlight/<x> when there is one */
static int s_bl_max;

/* ---- lock -------------------------------------------------------------- */

static void lock_make(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_lock, &a);
    pthread_mutexattr_destroy(&a);
}

void pt_lvgl_lock(void)
{
    pthread_once(&s_lock_once, lock_make);
    pthread_mutex_lock(&s_lock);
}

void pt_lvgl_unlock(void)
{
    pthread_mutex_unlock(&s_lock);
}

/* ---- helpers ----------------------------------------------------------- */

static uint32_t tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static bool exists(const char *path)
{
    return path && *path && access(path, F_OK) == 0;
}

#define BIT_SET(bits, n) ((bits)[(n) / (8 * sizeof(long))] & (1UL << ((n) % (8 * sizeof(long)))))

/* A touch screen: absolute X and Y and a touch key. Scored so that a device
 * named like the Pi panel's driver wins over, say, a graphics tablet. */
static int touch_score(const char *path, char *name, size_t name_cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
    {
        return -1;
    }
    unsigned long ev[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    unsigned long abs[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    unsigned long key[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    name[0] = 0;
    ioctl(fd, EVIOCGNAME(name_cap), name);
    ioctl(fd, EVIOCGBIT(0, sizeof ev), ev);
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key);
    close(fd);
    if (!BIT_SET(ev, EV_ABS) || !BIT_SET(abs, ABS_X) || !BIT_SET(abs, ABS_Y) || !BIT_SET(key, BTN_TOUCH))
    {
        return -1;
    }
    int score = 1;
    if (strcasestr(name, "ads7846") || strcasestr(name, "xpt2046"))
    {
        score = 3;
    }
    else if (strcasestr(name, "touch"))
    {
        score = 2;
    }
    return score;
}

static bool find_touch(char *out, size_t cap)
{
    DIR *d = opendir("/dev/input");
    if (!d)
    {
        return false;
    }
    int best = 0;
    struct dirent *e;
    while ((e = readdir(d)))
    {
        if (strncmp(e->d_name, "event", 5) != 0)
        {
            continue;
        }
        char path[300], name[128];
        snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
        int s = touch_score(path, name, sizeof name);
        if (s > best)
        {
            best = s;
            snprintf(out, cap, "%s", path);
            ESP_LOGI(TAG, "touch candidate %s (%s)", path, name);
        }
    }
    closedir(d);
    return best > 0;
}

static void find_backlight(void)
{
    const char *want = tt_conf_get("backlight", "auto");
    if (strcmp(want, "none") == 0)
    {
        return;
    }
    char dir[288] = "";
    if (strcmp(want, "auto") != 0)
    {
        snprintf(dir, sizeof dir, "%s", want);
    }
    else
    {
        DIR *d = opendir("/sys/class/backlight");
        struct dirent *e;
        while (d && (e = readdir(d)))
        {
            if (e->d_name[0] != '.')
            {
                snprintf(dir, sizeof dir, "/sys/class/backlight/%s", e->d_name);
                break;
            }
        }
        if (d)
        {
            closedir(d);
        }
    }
    if (!dir[0])
    {
        return;
    }
    char p[400];
    snprintf(p, sizeof p, "%s/max_brightness", dir);
    FILE *f = fopen(p, "r");
    int max = 0;
    if (f)
    {
        if (fscanf(f, "%d", &max) != 1)
        {
            max = 0;
        }
        fclose(f);
    }
    snprintf(p, sizeof p, "%s/brightness", dir);
    if (max > 0 && access(p, W_OK) == 0)
    {
        snprintf(s_bl_dir, sizeof s_bl_dir, "%s", dir);
        s_bl_max = max;
        ESP_LOGI(TAG, "backlight %s (0..%d)", dir, max);
    }
    else
    {
        ESP_LOGI(TAG, "no backlight to drive; a dark layer stands in for it");
    }
}

static void apply_rotation(void)
{
    if (s_disp && s_backend != BK_DRM)
    {
        lv_display_set_rotation(s_disp, s_rot180 ? LV_DISPLAY_ROTATION_180 : LV_DISPLAY_ROTATION_0);
    }
}

/* ---- start-up on the LVGL thread -------------------------------------- */

static backend_t pick_backend(void)
{
    const char *b = tt_conf_get("backend", "auto");
    bool desktop = getenv("DISPLAY") || getenv("WAYLAND_DISPLAY");
    const char *fb = tt_conf_get("fbdev", "/dev/fb0");
    if (strcmp(b, "sdl") == 0)
    {
        return BK_SDL;
    }
    if (strcmp(b, "fbdev") == 0)
    {
        return BK_FBDEV;
    }
    if (strcmp(b, "drm") == 0)
    {
#if LV_USE_LINUX_FBDEV
        if (s_rot180 && exists(fb))
        {
            ESP_LOGW(TAG, "drm cannot turn the picture: using %s for the 180 degree setting", fb);
            return BK_FBDEV;
        }
#endif
        return BK_DRM;
    }
#if LV_USE_SDL
    if (desktop)
    {
        return BK_SDL;
    }
#endif
#if LV_USE_LINUX_FBDEV
    if (exists(fb))
    {
        return BK_FBDEV;
    }
#endif
#if LV_USE_LINUX_DRM
    return BK_DRM;
#endif
    (void)desktop;
    (void)fb;
    return BK_NONE;
}

static bool make_display(void)
{
    s_backend = pick_backend();
    switch (s_backend)
    {
    case BK_SDL:
#if LV_USE_SDL
    {
        s_disp = lv_sdl_window_create(PT_LCD_H_RES, PT_LCD_V_RES);
        if (!s_disp)
        {
            return false;
        }
        int zoom = tt_conf_int("sdl_zoom", 100);
        if (zoom > 0 && zoom != 100)
        {
            lv_sdl_window_set_zoom(s_disp, zoom / 100.0f);
        }
        lv_sdl_window_set_title(s_disp, "Tiger Touch");
        ESP_LOGI(TAG, "picture in a desktop window (SDL)");
        return true;
    }
#else
        ESP_LOGE(TAG, "this build has no SDL window");
        return false;
#endif
    case BK_FBDEV:
#if LV_USE_LINUX_FBDEV
    {
        const char *fb = tt_conf_get("fbdev", "/dev/fb0");
        s_disp = lv_linux_fbdev_create();
        if (!s_disp)
        {
            return false;
        }
        lv_linux_fbdev_set_file(s_disp, fb);
        ESP_LOGI(TAG, "picture on %s", fb);
        return true;
    }
#else
        ESP_LOGE(TAG, "this build has no framebuffer driver");
        return false;
#endif
    case BK_DRM:
#if LV_USE_LINUX_DRM
    {
        s_disp = lv_linux_drm_create();
        if (!s_disp)
        {
            return false;
        }
        const char *card = tt_conf_get("drm_card", NULL);
        char *found = NULL;
        if (!card || !*card)
        {
            found = lv_linux_drm_find_device_path();
            card = found ? found : "/dev/dri/card0";
        }
        lv_result_t r = lv_linux_drm_set_file(s_disp, card, tt_conf_int("drm_connector", -1));
        ESP_LOGI(TAG, "picture on %s (DRM)", card);
        free(found);
        return r == LV_RESULT_OK;
    }
#else
        ESP_LOGE(TAG, "this build has no DRM driver");
        return false;
#endif
    default:
        ESP_LOGE(TAG, "no way to show a picture: set backend in /etc/tiger-touch/tiger-touch.conf");
        return false;
    }
}

static void make_touch(void)
{
    const char *want = tt_conf_get("touch", "auto");
    if (strcmp(want, "none") == 0)
    {
        return;
    }
#if LV_USE_SDL
    if (s_backend == BK_SDL && strcmp(want, "auto") == 0)
    {
        s_touch = lv_sdl_mouse_create();
        s_touch_read = s_touch ? lv_indev_get_read_cb(s_touch) : NULL;
        return;
    }
#endif
#if LV_USE_EVDEV
    char path[300];
    if (strcmp(want, "auto") == 0)
    {
        if (!find_touch(path, sizeof path))
        {
            ESP_LOGW(TAG, "no touch screen found under /dev/input");
            return;
        }
    }
    else
    {
        snprintf(path, sizeof path, "%s", want);
    }
    s_touch = lv_evdev_create(LV_INDEV_TYPE_POINTER, path);
    if (!s_touch)
    {
        ESP_LOGE(TAG, "cannot open the touch screen %s: %s", path, strerror(errno));
        return;
    }
    lv_indev_set_display(s_touch, s_disp);
    if (tt_conf_bool("touch_swap_xy", false))
    {
        lv_evdev_set_swap_axes(s_touch, true);
    }
    /* Calibration: the raw value at the left/top and right/bottom edges.
     * Without it LVGL uses the device's own range, which the ads7846 overlay
     * sets (xmin, xmax, ymin, ymax). A max below its min flips that axis. */
    const char *mx = tt_conf_get("touch_min_x", NULL);
    if (mx && *mx)
    {
        lv_evdev_set_calibration(s_touch, tt_conf_int("touch_min_x", 0), tt_conf_int("touch_min_y", 0),
                                 tt_conf_int("touch_max_x", 4095), tt_conf_int("touch_max_y", 4095));
    }
    s_touch_read = lv_indev_get_read_cb(s_touch);
    ESP_LOGI(TAG, "touch from %s", path);
#else
    ESP_LOGW(TAG, "this build reads no touch screen");
#endif
}

static void set_ready(int v)
{
    pthread_mutex_lock(&s_ready_mx);
    s_ready = v;
    pthread_cond_broadcast(&s_ready_cv);
    pthread_mutex_unlock(&s_ready_mx);
}

static void *lvgl_thread(void *arg)
{
    (void)arg;
    pt_lvgl_lock();
    lv_init();
    lv_tick_set_cb(tick_ms);
    bool ok = make_display();
    if (ok)
    {
        apply_rotation();
        make_touch();
        lv_obj_set_style_bg_color(lv_screen_active(), lv_color_black(), 0);
    }
    pt_lvgl_unlock();
    set_ready(ok ? 1 : -1);
    if (!ok)
    {
        return NULL;
    }
    for (;;)
    {
        pt_lvgl_lock();
        uint32_t wait = lv_timer_handler();
        pt_lvgl_unlock();
        if (wait == LV_NO_TIMER_READY || wait > 30)
        {
            wait = 30;
        }
        if (wait < 2)
        {
            wait = 2;
        }
        usleep(wait * 1000u);
    }
    return NULL;
}

esp_err_t pt_display_init(void)
{
    if (s_ready == 1)
    {
        return ESP_OK;
    }
    pthread_once(&s_lock_once, lock_make);
    find_backlight();
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 1024 * 1024);
    int rc = pthread_create(&t, &a, lvgl_thread, NULL);
    pthread_attr_destroy(&a);
    if (rc != 0)
    {
        return ESP_FAIL;
    }
    pthread_detach(t);
    pthread_mutex_lock(&s_ready_mx);
    while (s_ready == 0)
    {
        pthread_cond_wait(&s_ready_cv, &s_ready_mx);
    }
    int r = s_ready;
    pthread_mutex_unlock(&s_ready_mx);
    if (r == 1)
    {
        pt_backlight_set(s_backlight); /* a level asked before the picture was up */
    }
    return r == 1 ? ESP_OK : ESP_FAIL;
}

lv_display_t *pt_get_display(void)
{
    return s_disp;
}

void pt_display_schedule_ui(pt_ui_fn_t fn, void *arg)
{
    PT_LVGL_SCOPE_LOCK()
    {
        lv_async_call(fn, arg);
    }
}

/* ---- rotation ---------------------------------------------------------- */

void pt_display_set_rotation180(bool on)
{
    s_rot180 = on;
    if (s_ready == 1)
    {
        PT_LVGL_SCOPE_LOCK()
        {
            apply_rotation();
        }
    }
}

bool pt_display_rotation180(void)
{
    if (s_backend == BK_DRM)
    {
        return false; /* drawn upright whatever was asked */
    }
    return s_rot180;
}

bool pt_display_direct(void)
{
    /* Like the ESP32 in its direct mode: a change of way up is saved and the
     * program starts again, when the picture driver cannot turn it live. */
    return s_backend == BK_DRM;
}

/* ---- backlight --------------------------------------------------------- */

static void write_backlight(uint32_t percent)
{
    char p[400];
    snprintf(p, sizeof p, "%s/brightness", s_bl_dir);
    FILE *f = fopen(p, "w");
    if (!f)
    {
        return;
    }
    long v = (long)s_bl_max * percent / 100;
    if (percent > 0 && v == 0)
    {
        v = 1;
    }
    fprintf(f, "%ld\n", v);
    fclose(f);
}

bool pt_backlight_set(uint32_t percent)
{
    if (percent > 100)
    {
        percent = 100;
    }
    s_backlight = percent;
    if (s_bl_dir[0])
    {
        write_backlight(percent);
        return true;
    }
    if (s_ready != 1)
    {
        return true;
    }
    /* No backlight control (an HDMI panel): darken the picture instead, on
     * LVGL's top system layer, and let touches through it. */
    PT_LVGL_SCOPE_LOCK()
    {
        if (!s_dim)
        {
            s_dim = lv_obj_create(lv_layer_sys());
            lv_obj_remove_style_all(s_dim);
            lv_obj_set_size(s_dim, LV_PCT(100), LV_PCT(100));
            lv_obj_set_style_bg_color(s_dim, lv_color_black(), 0);
            lv_obj_set_clickable(s_dim, false);
            lv_obj_set_scrollable(s_dim, false);
        }
        /* Below 10 percent the panel is too dark to read, as the ESP's PWM. */
        uint32_t opa = percent == 0 ? 255 : (100 - percent) * 200 / 100;
        lv_obj_set_style_bg_opa(s_dim, (lv_opa_t)opa, 0);
        lv_obj_set_hidden(s_dim, opa == 0);
    }
    return true;
}

uint32_t pt_backlight_get(void)
{
    return s_backlight;
}

/* ---- touch ------------------------------------------------------------- */

esp_err_t pt_touch_begin(void)
{
    return ESP_OK;
}

bool pt_touch_i2c_ready(void)
{
    return s_touch != NULL;
}

/* A touch that no finger made: the next read reports one press, so that the
 * firmware's own sleep logic (ui/screen.c) wakes the panel the way a touch does,
 * and the read after it a release. */
static atomic_int s_wake_pulse;

void pt_board_wake(void)
{
    atomic_store(&s_wake_pulse, 1);
}

bool pt_touch_get_touch(pt_touch_event_t *ev)
{
    if (!ev)
    {
        return false;
    }
    memset(ev, 0, sizeof *ev);
    if (atomic_exchange(&s_wake_pulse, 0))
    {
        ev->number = 1;
        ev->point[0].size = 1;
        return true;
    }
    if (!s_touch || !s_touch_read)
    {
        return false;
    }
    lv_indev_data_t d;
    memset(&d, 0, sizeof d);
    PT_LVGL_SCOPE_LOCK()
    {
        /* The driver's own read, so this works while LVGL's input device is
         * switched off for sleep. */
        s_touch_read(s_touch, &d);
    }
    if (d.state == LV_INDEV_STATE_PRESSED)
    {
        ev->number = 1;
        ev->point[0].x = (uint16_t)(d.point.x < 0 ? 0 : d.point.x);
        ev->point[0].y = (uint16_t)(d.point.y < 0 ? 0 : d.point.y);
        ev->point[0].size = 1;
    }
    return true;
}
