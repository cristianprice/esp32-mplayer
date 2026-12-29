/* Round spectrum visualiser widget. See ui_viz.h.
 *
 * Runs in the LVGL task only. Each widget keeps its own view (lv_malloc'd, freed with the object): the bar
 * lengths last drawn and a 40 ms timer that starts/stops the analysis (audio/viz.h) and pulls new bars.
 *
 * Drawing stays cheap: one object, one draw event, no canvas. The bars are grouped in sectors of four; a frame
 * invalidates only the sectors whose bars changed (at most 16 small rectangles, below LVGL's 32-area limit,
 * beyond which it would redraw the whole screen), and the draw event skips bars outside the area being
 * redrawn. The display refresh time is logged every 5 s while the visualiser runs, next to the analysis
 * time, so the cost per frame can be read from the serial log ("viz: ..." lines).
 *
 * The cover-mode hint is a label child of the object (LVGL deletes it, and its fade animation, with the
 * object). The geometry constants the screens lay out against live in ui_viz.h. */
#include <math.h>
#include "audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "settings.h"
#include "ui_theme.h"
#include "ui_viz.h"
#include "viz.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BANDS        VIZ_BANDS
#define PERIOD_MS    40      /* bar refresh, matches the analysis rate */
#define IDLE_PERIOD_MS 250   /* poll period while the visualiser is idle */
#define LINGER_MS    1500    /* keep analysing this long after playback stops, so the bars fall smoothly */
#define LOG_MS       5000    /* diagnostic log period while running */
#define SIZE         360     /* the object covers the whole round screen */
#define R_DISC       UI_VIZ_R_DISC   /* centre disc radius; taps inside it toggle the mode */
#define R_IN         UI_VIZ_R_IN     /* bar base radius */
#define BAR_MAX      48      /* longest bar: ends at r 156, inside the radio buffer arc (r 164) */
#define BAR_W        4       /* bar thickness; bars are ~7.5 px apart at R_IN */
#define PEAK_GAP     2       /* gap between a bar and its peak marker */
#define PEAK_LEN     2
#define R_OUT        (R_IN + BAR_MAX + PEAK_GAP + PEAK_LEN)
_Static_assert(R_OUT == UI_VIZ_R_OUT, "keep UI_VIZ_R_OUT in ui_viz.h in step with the bar geometry");
/* Each side spans these angles, in degrees clockwise from 12 o'clock: the gaps leave the status icons (top)
 * and the Back button (bottom) clear */
#define ANGLE_TOP    ((float)UI_VIZ_ANGLE_TOP)
#define ANGLE_BOTTOM (180.0f - ANGLE_TOP)
#define HINT_SHOW_MS 3000    /* cover-mode hint: fully visible this long, then ... */
#define HINT_FADE_MS 600     /* ... fades out over this */
#define PER_SECTOR   4
#define SECTORS      (BANDS / PER_SECTOR)

#define DISC_FILL    lv_color_hex(0x140A00)   /* nearly black orange behind the centre text */
#define BASS_COLOR   lv_color_hex(0xFF4A1C)   /* bar colours run from red-orange (bass) ... */
#define TREBLE_COLOR lv_color_hex(0xFFC83D)   /* ... to amber (treble) */
#define PEAK_COLOR   lv_color_hex(0xFFE2B0)

static const char *TAG = "viz";

typedef struct {
    lv_obj_t *obj;
    lv_obj_t *hint;                /* "Tap for visualiser" label, a child of obj; NULL if it could not be made */
    lv_timer_t *timer;
    ui_viz_mode_cb_t on_mode;
    void *user;
    bool running;                  /* holds a viz_start() */
    uint32_t idle_ms;              /* time since playback stopped */
    uint32_t period_ms;            /* current timer period */
    uint8_t len[BANDS], pk[BANDS]; /* bar and peak lengths drawn, pixels */
    /* Display refresh timing, for the log */
    int64_t refr_start;
    bool rendered;                 /* this refresh cycle actually rendered something */
    uint32_t refr_sum, refr_max, refr_count, log_ms;
} viz_view_t;

/* Geometry shared by all widgets, relative to the centre: unit vector of each band's bar on the right side
 * (the left side mirrors x), its colour, and the bounding box of each sector of bars on each side. Computed
 * once and kept in PSRAM (internal RAM is the scarce resource). */
typedef struct {
    float ux[BANDS], uy[BANDS];
    lv_color_t band_color[BANDS];
    lv_area_t sector_box[2][SECTORS];
} geometry_t;
static geometry_t *geo;

/* Fills geo on first use; false if there is no memory for it */
static bool make_geometry(void)
{
    if (geo) return true;
    geometry_t *g = heap_caps_malloc(sizeof(*g), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g) return false;
    float *ux = g->ux, *uy = g->uy;
    for (int b = 0; b < BANDS; b++) {
        float deg = ANGLE_BOTTOM - b * (ANGLE_BOTTOM - ANGLE_TOP) / (BANDS - 1);
        float a = deg * (float)M_PI / 180.0f;
        ux[b] = sinf(a);
        uy[b] = -cosf(a);
        g->band_color[b] = lv_color_mix(TREBLE_COLOR, BASS_COLOR, (uint8_t)(b * 255 / (BANDS - 1)));
    }
    for (int side = 0; side < 2; side++) {
        float sx = side ? 1.0f : -1.0f;
        for (int s = 0; s < SECTORS; s++) {
            lv_area_t *box = &g->sector_box[side][s];
            box->x1 = box->y1 = SIZE;
            box->x2 = box->y2 = -SIZE;
            for (int b = s * PER_SECTOR; b < (s + 1) * PER_SECTOR; b++) {
                const int radii[2] = {R_IN, R_OUT};
                for (int r = 0; r < 2; r++) {
                    int x = (int)lroundf(sx * ux[b] * radii[r]), y = (int)lroundf(uy[b] * radii[r]);
                    box->x1 = LV_MIN(box->x1, x);
                    box->x2 = LV_MAX(box->x2, x);
                    box->y1 = LV_MIN(box->y1, y);
                    box->y2 = LV_MAX(box->y2, y);
                }
            }
            lv_area_increase(box, BAR_W / 2 + 2, BAR_W / 2 + 2);   /* line width and anti-aliasing */
        }
    }
    geo = g;
    return true;
}

bool ui_viz_show_art(void)
{
    return settings_get()->show_art != 0;
}

int32_t ui_viz_text_width(int32_t y1, int32_t y2)
{
    int32_t e = LV_MAX(LV_ABS(y1), LV_ABS(y2));
    if (e >= UI_VIZ_TEXT_R) return 0;
    return 2 * (int32_t)sqrtf((float)(UI_VIZ_TEXT_R * UI_VIZ_TEXT_R - e * e));
}

int32_t ui_viz_gap_width(int32_t y)
{
    return 2 * (int32_t)(LV_ABS(y) * tanf((UI_VIZ_ANGLE_TOP - 2) * (float)M_PI / 180.0f));
}

/* Cover mode: show the hint at full strength, then fade it out. Visualiser mode: hide it at once (the bars
 * are back, which says enough). The fade animates the label's own opacity, so it is restarted from scratch. */
static void update_hint(viz_view_t *view)
{
    if (!view->hint) return;
    lv_anim_delete(view->hint, NULL);
    if (ui_viz_show_art()) {
        lv_obj_set_style_opa(view->hint, LV_OPA_COVER, 0);
        lv_obj_fade_out(view->hint, HINT_FADE_MS, HINT_SHOW_MS);
    } else {
        lv_obj_set_style_opa(view->hint, LV_OPA_TRANSP, 0);
    }
}

/* Screen coordinates of the centre */
static void centre(lv_obj_t *obj, int32_t *cx, int32_t *cy)
{
    lv_area_t c;
    lv_obj_get_coords(obj, &c);
    *cx = c.x1 + lv_area_get_width(&c) / 2;
    *cy = c.y1 + lv_area_get_height(&c) / 2;
}

/* True if the two areas share at least one pixel (LVGL keeps its own intersect helper private) */
static bool overlaps(const lv_area_t *a, const lv_area_t *b)
{
    return a->x1 <= b->x2 && b->x1 <= a->x2 && a->y1 <= b->y2 && b->y1 <= a->y2;
}

/* Sector box of one side in screen coordinates */
static lv_area_t sector_area(int side, int sector, int32_t cx, int32_t cy)
{
    lv_area_t a = geo->sector_box[side][sector];
    lv_area_move(&a, cx, cy);
    return a;
}

/* One radial line from radius r0 to r1 for band b on one side */
static void radial_line(lv_layer_t *layer, lv_draw_line_dsc_t *dsc, int side, int b, int32_t cx, int32_t cy,
                        int r0, int r1)
{
    float sx = side ? geo->ux[b] : -geo->ux[b];
    dsc->p1.x = cx + (int32_t)lroundf(sx * r0);
    dsc->p1.y = cy + (int32_t)lroundf(geo->uy[b] * r0);
    dsc->p2.x = cx + (int32_t)lroundf(sx * r1);
    dsc->p2.y = cy + (int32_t)lroundf(geo->uy[b] * r1);
    lv_draw_line(layer, dsc);
}

static void draw_cb(lv_event_t *e)
{
    viz_view_t *view = lv_event_get_user_data(e);
    if (ui_viz_show_art()) return;   /* cover mode: the screen shows the cover, this object draws nothing */
    lv_layer_t *layer = lv_event_get_layer(e);
    /* The area being redrawn. Bars outside it are skipped here, so LVGL does not allocate draw tasks for them
     * only to clip them away. (_clip_area is LVGL's own public field for this.) */
    const lv_area_t *clip = &layer->_clip_area;
    int32_t cx, cy;
    centre(view->obj, &cx, &cy);

    /* Centre disc: dark fill with a thin dim rim, behind the title and status text */
    lv_area_t disc = {cx - R_DISC, cy - R_DISC, cx + R_DISC, cy + R_DISC};
    if (overlaps(&disc, clip)) {
        lv_draw_rect_dsc_t rect;
        lv_draw_rect_dsc_init(&rect);
        rect.radius = LV_RADIUS_CIRCLE;
        rect.bg_color = DISC_FILL;
        rect.bg_opa = LV_OPA_COVER;
        rect.border_color = THEME_DIM;
        rect.border_width = 2;
        rect.border_opa = LV_OPA_60;
        lv_draw_rect(layer, &rect, &disc);
    }

    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.width = BAR_W;
    for (int side = 0; side < 2; side++) {
        for (int s = 0; s < SECTORS; s++) {
            lv_area_t box = sector_area(side, s, cx, cy);
            if (!overlaps(&box, clip)) continue;
            for (int b = s * PER_SECTOR; b < (s + 1) * PER_SECTOR; b++) {
                int len = view->len[b];
                /* Silent bands keep a short dim stub, so the ring stays visible when nothing plays */
                line.color = len >= 2 ? geo->band_color[b] : THEME_DIM;
                line.opa = len >= 2 ? (lv_opa_t)(130 + 125 * len / BAR_MAX) : LV_OPA_50;
                radial_line(layer, &line, side, b, cx, cy, R_IN, R_IN + LV_MAX(len, 2));
                if (view->pk[b] > 2) {
                    int r = R_IN + view->pk[b] + PEAK_GAP;
                    line.color = PEAK_COLOR;
                    line.opa = LV_OPA_COVER;
                    radial_line(layer, &line, side, b, cx, cy, r, r + PEAK_LEN);
                }
            }
        }
    }
}

/* Takes new bars and invalidates only the sectors that changed */
static void update_bars(viz_view_t *view, const viz_bars_t *bars)
{
    uint32_t dirty = 0;   /* one bit per sector */
    for (int b = 0; b < BANDS; b++) {
        uint8_t len = bars->level[b] * BAR_MAX / 255, pk = bars->peak[b] * BAR_MAX / 255;
        if (len == view->len[b] && pk == view->pk[b]) continue;
        view->len[b] = len;
        view->pk[b] = pk;
        dirty |= 1u << (b / PER_SECTOR);
    }
    if (!dirty) return;
    int32_t cx, cy;
    centre(view->obj, &cx, &cy);
    for (int s = 0; s < SECTORS; s++) {
        if (!(dirty & (1u << s))) continue;
        for (int side = 0; side < 2; side++) {
            lv_area_t a = sector_area(side, s, cx, cy);
            lv_obj_invalidate_area(view->obj, &a);
        }
    }
}

static bool any_bar(const viz_view_t *view)
{
    for (int b = 0; b < BANDS; b++)
        if (view->len[b] || view->pk[b]) return true;
    return false;
}

/* Writes the analysis and display refresh cost to the log every LOG_MS while running */
static void log_stats(viz_view_t *view)
{
    view->log_ms += PERIOD_MS;
    if (view->log_ms < LOG_MS) return;
    view->log_ms = 0;
    unsigned avg, max, frames;
    viz_take_stats(&avg, &max, &frames);
    ESP_LOGI(TAG, "analysis %u us avg, %u us max (%u frames); display refresh %u us avg, %u us max (%u frames)",
             avg, max, frames, (unsigned)(view->refr_count ? view->refr_sum / view->refr_count : 0),
             (unsigned)view->refr_max, (unsigned)view->refr_count);
    view->refr_sum = view->refr_max = view->refr_count = 0;
}

/* Timer: decides whether the analysis should run, then pulls the newest bars */
static void tick_cb(lv_timer_t *timer)
{
    viz_view_t *view = lv_timer_get_user_data(timer);
    audio_state_t st = audio_state();
    bool playing = st == AUDIO_PLAYING || st == AUDIO_LOADING;
    view->idle_ms = playing ? 0 : LV_MIN(view->idle_ms + view->period_ms, LINGER_MS);
    /* Only while the bars can be seen: visualiser chosen, audio (recently) playing, screen on and this screen
     * the active one (the old screen lives on for a moment during the slide to the next) */
    bool want = !ui_viz_show_art() && view->idle_ms < LINGER_MS && lv_display_is_invalidation_enabled(NULL) &&
                lv_obj_get_screen(view->obj) == lv_screen_active();
    if (want != view->running) {
        view->running = want;
        if (want) viz_start();
        else viz_stop();
    }
    if (view->running || any_bar(view)) {
        viz_bars_t bars;
        viz_get(&bars);
        if (!view->running) bars = (viz_bars_t){0};   /* stopped: drop what is left */
        update_bars(view, &bars);
    }
    if (view->running) log_stats(view);
    /* Idle (cover mode, nothing playing, screen off): tick slowly, so the LVGL task can sleep between polls */
    uint32_t period = view->running || any_bar(view) ? PERIOD_MS : IDLE_PERIOD_MS;
    if (period != view->period_ms) {
        view->period_ms = period;
        lv_timer_set_period(timer, period);
    }
}

/* Display events: times each refresh cycle that rendered something */
static void refresh_cb(lv_event_t *e)
{
    viz_view_t *view = lv_event_get_user_data(e);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_REFR_START:
        view->refr_start = esp_timer_get_time();
        view->rendered = false;
        break;
    case LV_EVENT_RENDER_START:
        view->rendered = true;
        break;
    case LV_EVENT_REFR_READY:
        if (view->rendered && view->running) {
            uint32_t us = (uint32_t)(esp_timer_get_time() - view->refr_start);
            view->refr_sum += us;
            view->refr_max = LV_MAX(view->refr_max, us);
            view->refr_count++;
        }
        break;
    default:
        break;
    }
}

/* Tap: toggles visualiser / cover art when it lands on the centre disc */
static void click_cb(lv_event_t *e)
{
    viz_view_t *view = lv_event_get_user_data(e);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    int32_t cx, cy;
    centre(view->obj, &cx, &cy);
    int32_t dx = p.x - cx, dy = p.y - cy;
    if (dx * dx + dy * dy > R_DISC * R_DISC) return;
    bool show_art = !ui_viz_show_art();
    settings_set_show_art(show_art);
    lv_obj_invalidate(view->obj);
    update_hint(view);
    if (view->on_mode) view->on_mode(show_art, view->user);
    tick_cb(view->timer);   /* start or stop the analysis right away */
}

static void deleted_cb(lv_event_t *e)
{
    viz_view_t *view = lv_event_get_user_data(e);
    lv_timer_delete(view->timer);
    if (view->running) viz_stop();
    lv_display_remove_event_cb_with_user_data(lv_obj_get_display(view->obj), refresh_cb, view);
    lv_free(view);
}

lv_obj_t *ui_viz_create(lv_obj_t *scr, ui_viz_mode_cb_t on_mode, void *user)
{
    lv_obj_t *obj = lv_obj_create(scr);
    lv_obj_remove_style_all(obj);   /* no background, border or padding: only the draw event paints */
    lv_obj_set_size(obj, SIZE, SIZE);
    lv_obj_center(obj);
    lv_obj_set_scrollable(obj, false);
    viz_view_t *view = make_geometry() ? lv_malloc_zeroed(sizeof(*view)) : NULL;
    if (!view) return obj;   /* out of memory: an empty object, no visualiser */
    view->obj = obj;
    view->on_mode = on_mode;
    view->user = user;
    view->period_ms = PERIOD_MS;
    view->timer = lv_timer_create(tick_cb, PERIOD_MS, view);
    if (!view->timer) {
        lv_free(view);
        return obj;
    }
    /* Clickable for the centre tap, but not a knob target (a plain lv_obj is in no group) */
    lv_obj_set_clickable(obj, true);
    lv_obj_add_event_cb(obj, draw_cb, LV_EVENT_DRAW_MAIN, view);
    lv_obj_add_event_cb(obj, click_cb, LV_EVENT_CLICKED, view);
    lv_obj_add_event_cb(obj, deleted_cb, LV_EVENT_DELETE, view);
    lv_display_add_event_cb(lv_obj_get_display(obj), refresh_cb, LV_EVENT_ALL, view);

    /* Cover-mode hint, above the screen's own text column (both player screens keep y -86..-70 free for it).
     * Only shown while the bars are off, so it may reach past the disc. Labels are not clickable, so taps go
     * through to obj. */
    view->hint = lv_label_create(obj);
    if (view->hint) {
        lv_obj_set_style_text_color(view->hint, THEME_DIM, 0);
        lv_label_set_text(view->hint, "Tap for visualiser");
        lv_obj_align(view->hint, LV_ALIGN_CENTER, 0, UI_VIZ_HINT_Y);
        update_hint(view);
    }
    return obj;
}
