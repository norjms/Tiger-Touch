/* The spool card: what an NFC chip says, drawn over the screen on show. Only the
 * Pi has a reader, so the card lives here and not in firmware/main; it uses the
 * firmware's colours, faces and translation table. */
#include "spool_card.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "fonts/font_cjk_extra.h"
#include "i18n.h"
#include "lvgl.h"
#include "pandatouch_board.h"
#include "pandatouch_display.h"
#include "screen.h"
#include "ui_theme.h"

static const char *TAG = "spool";

#define CARD_W 660
#define CARD_H 420
#define CARD_PAD 24
/* Two tiles to a row, inside the padding and the 1 px border. */
#define TILE_W ((CARD_W - 2 * CARD_PAD - 2 - 16) / 2)
#define SHOW_MS 30000

static lv_obj_t *s_backdrop;
static lv_timer_t *s_timer;

static void close_card(void)
{
    if (s_timer)
    {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_backdrop)
    {
        lv_obj_delete(s_backdrop);
        s_backdrop = NULL;
    }
}

static void on_tap(lv_event_t *e)
{
    (void)e;
    close_card();
}

static void on_timeout(lv_timer_t *t)
{
    (void)t;
    s_timer = NULL; /* the timer deletes itself: a one-shot */
    close_card();
}

static lv_obj_t *text(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *s)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, s);
    return l;
}

static lv_obj_t *box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_clickable(o, false);
    lv_obj_set_scrollable(o, false);
    return o;
}

/* The filament's colours, side by side in one disc. */
static void swatch(lv_obj_t *parent, const spool_info_t *s)
{
    lv_obj_t *disc = box(parent);
    lv_obj_set_size(disc, 88, 88);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(disc, true, 0);
    lv_obj_set_style_border_width(disc, 2, 0);
    lv_obj_set_style_border_color(disc, C_LINE, 0);
    lv_obj_set_flex_flow(disc, LV_FLEX_FLOW_ROW);
    const int n = s->colors < 1 ? 1 : s->colors > 3 ? 3 : s->colors;
    for (int i = 0; i < n; i++)
    {
        lv_obj_t *band = box(disc);
        lv_obj_set_height(band, LV_PCT(100));
        lv_obj_set_flex_grow(band, 1);
        lv_obj_set_style_bg_opa(band, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(band, lv_color_hex(s->color[i]), 0);
    }
}

/* One figure: a caption over a value, and an optional line under it. */
static void tile(lv_obj_t *grid, const char *caption, const char *value, const char *under)
{
    lv_obj_t *t = box(grid);
    lv_obj_set_size(t, TILE_W, 70);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(t, C_TILE, 0);
    lv_obj_set_style_radius(t, 12, 0);
    lv_obj_set_style_pad_hor(t, 16, 0);
    lv_obj_set_style_pad_ver(t, 8, 0);
    lv_obj_set_flex_flow(t, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(t, 2, 0);
    text(t, &FONT_CJK_EXTRA_14, C_MUTED, caption);
    lv_obj_t *v = box(t);
    lv_obj_set_size(v, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(v, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(v, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(v, 10, 0);
    text(v, &FONT_CJK_EXTRA_24, C_TEXT, value);
    if (under && under[0])
    {
        text(v, &FONT_CJK_EXTRA_14, C_MUTED, under);
    }
}

static void range(char *out, size_t n, int lo, int hi, const char *unit)
{
    if (lo && hi && lo != hi)
    {
        snprintf(out, n, "%d-%d %s", lo, hi, unit);
    }
    else
    {
        snprintf(out, n, "%d %s", hi ? hi : lo, unit);
    }
}

static const char *format_name(const spool_info_t *s)
{
    switch (s->format)
    {
    case SPOOL_TIGERTAG:
        return "TigerTag";
    case SPOOL_TIGERTAG_PLUS:
        return "TigerTag+";
    case SPOOL_OPENSPOOL:
        return "OpenSpool";
    default:
        return "";
    }
}

/* A chip with nothing this screen can show: a line, centred. */
static void build_notice(lv_obj_t *card, const spool_info_t *s)
{
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(card, 18, 0);
    lv_obj_t *icon = text(card, &lv_font_montserrat_48, C_MUTED, LV_SYMBOL_SD_CARD);
    (void)icon;
    lv_obj_t *l = text(card, &FONT_CJK_EXTRA_24, C_TEXT, tr(s->format == SPOOL_BLANK ? S_SPOOL_BLANK : S_SPOOL_UNKNOWN));
    lv_obj_set_width(l, CARD_W - 80);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
}

static void build_spool(lv_obj_t *card, const spool_info_t *s)
{
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 14, 0);

    /* The head: the colours, the name, what kind of chip. */
    lv_obj_t *head = box(card);
    lv_obj_set_size(head, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, 20, 0);
    swatch(head, s);
    lv_obj_t *names = box(head);
    lv_obj_set_flex_grow(names, 1);
    lv_obj_set_height(names, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(names, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(names, 4, 0);

    char title[64];
    if (s->brand[0] && s->material[0])
    {
        snprintf(title, sizeof title, "%s %s", s->brand, s->material);
    }
    else if (s->brand[0] || s->material[0])
    {
        snprintf(title, sizeof title, "%s", s->brand[0] ? s->brand : s->material);
    }
    else
    {
        snprintf(title, sizeof title, "%s", tr(S_SPOOL_UNNAMED));
    }
    lv_obj_t *t = text(names, &FONT_CJK_EXTRA_24, C_TEXT, title);
    lv_obj_set_width(t, LV_PCT(100));
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);

    char sub[96] = "";
    size_t k = 0;
    if (s->aspect[0])
    {
        k += (size_t)snprintf(sub + k, sizeof sub - k, "%s", s->aspect);
    }
    if (s->diameter[0] && k < sizeof sub)
    {
        k += (size_t)snprintf(sub + k, sizeof sub - k, "%s%s mm", k ? "  \xC2\xB7  " : "", s->diameter);
    }
    if (s->tag_count > 1 && s->tag_index > 0 && k < sizeof sub)
    {
        char chip[32];
        snprintf(chip, sizeof chip, tr(S_SPOOL_CHIP_OF), s->tag_index, s->tag_count);
        snprintf(sub + k, sizeof sub - k, "%s%s", k ? "  \xC2\xB7  " : "", chip);
    }
    if (sub[0])
    {
        text(names, &FONT_CJK_EXTRA_16, C_MUTED, sub);
    }

    lv_obj_t *badge = box(names);
    lv_obj_set_size(badge, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(badge, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(badge, 12, 0);
    text(badge, &FONT_CJK_EXTRA_16, C_ACCENT, format_name(s));
    if (s->signature == SIG_VALID)
    {
        char ok[96];
        snprintf(ok, sizeof ok, LV_SYMBOL_OK " %s", tr(S_SPOOL_CERTIFIED));
        text(badge, &FONT_CJK_EXTRA_16, C_GREEN, ok);
    }
    else if (s->signature == SIG_INVALID)
    {
        char bad[112];
        snprintf(bad, sizeof bad, LV_SYMBOL_WARNING " %s", tr(S_SPOOL_SIG_BAD));
        lv_obj_t *b = text(badge, &FONT_CJK_EXTRA_16, C_RED, bad);
        lv_obj_set_flex_grow(b, 1);
        lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
    }

    /* The figures, two to a row. */
    lv_obj_t *grid = box(card);
    lv_obj_set_size(grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(grid, 16, 0);
    lv_obj_set_style_pad_row(grid, 10, 0);
    char v[40], u[48];
    if (s->nozzle_min || s->nozzle_max)
    {
        range(v, sizeof v, s->nozzle_min, s->nozzle_max, "\xC2\xB0" "C");
        tile(grid, tr(s->resin ? S_SPOOL_WORK_TEMP : S_SPOOL_NOZZLE), v, NULL);
    }
    if (s->bed_min || s->bed_max)
    {
        range(v, sizeof v, s->bed_min, s->bed_max, "\xC2\xB0" "C");
        tile(grid, tr(S_SPOOL_BED), v, NULL);
    }
    if (s->dry_temp && s->dry_hours)
    {
        snprintf(v, sizeof v, "%d \xC2\xB0" "C  \xC2\xB7  %d h", s->dry_temp, s->dry_hours);
        tile(grid, tr(S_SPOOL_DRYING), v, NULL);
    }
    if (s->amount > 0 && s->unit[0])
    {
        snprintf(v, sizeof v, "%d %s", s->amount, s->unit);
        u[0] = '\0';
        if (s->left >= 0 && s->left != s->amount)
        {
            snprintf(u, sizeof u, tr(S_SPOOL_LEFT), s->left, s->unit);
        }
        tile(grid, tr(S_SPOOL_AMOUNT), v, u);
    }

    if (s->message[0])
    {
        char m[48];
        snprintf(m, sizeof m, "\"%s\"", s->message);
        lv_obj_t *l = text(card, &FONT_CJK_EXTRA_16, C_MUTED, m);
        lv_obj_set_width(l, LV_PCT(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
}

static void build(void *arg)
{
    spool_info_t *s = arg;
    close_card();

    s_backdrop = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_backdrop);
    lv_obj_set_size(s_backdrop, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_backdrop, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_backdrop, LV_OPA_70, 0);
    lv_obj_set_clickable(s_backdrop, true);
    lv_obj_set_scrollable(s_backdrop, false);
    lv_obj_add_event_cb(s_backdrop, on_tap, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = box(s_backdrop);
    lv_obj_set_size(card, CARD_W, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(card, 260, 0);
    lv_obj_set_style_max_height(card, CARD_H, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -8);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(card, C_CARD, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, C_LINE, 0);
    lv_obj_set_style_pad_all(card, CARD_PAD, 0);

    if (s->format == SPOOL_BLANK || s->format == SPOOL_UNKNOWN)
    {
        build_notice(card, s);
    }
    else
    {
        build_spool(card, s);
    }

    lv_obj_t *hint = text(s_backdrop, &FONT_CJK_EXTRA_14, C_MUTED, tr(S_SPOOL_TAP_CLOSE));
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -12);

    s_timer = lv_timer_create(on_timeout, SHOW_MS, NULL);
    lv_timer_set_repeat_count(s_timer, 1);
    lv_display_trigger_activity(NULL); /* a chip shown counts as a touch: no sleep under it */
    free(s);
}

void spool_card_show(const spool_info_t *s)
{
    spool_info_t *copy = malloc(sizeof *copy);
    if (!copy)
    {
        return;
    }
    *copy = *s;
    ESP_LOGI(TAG, "chip: format %d, %s %s", s->format, s->brand, s->material);
    if (screen_asleep())
    {
        pt_board_wake(); /* the firmware's sleep logic wakes it, as for a touch */
    }
    pt_display_schedule_ui(build, copy);
}
