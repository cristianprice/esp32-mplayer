/*
 * Timer screen and timer alert. See ui_screens.h.
 *
 * Screen, two modes:
 *  - Set: hour / minute / second rollers (knob edits the focused one, tap a roller to focus it),
 *    1 / 5 / 10 minute presets and a Start button. The last started duration is remembered in NVS.
 *  - Run (running or paused): large remaining time, a rim arc that shrinks as time passes,
 *    Pause/Resume and Cancel.
 * The mode follows the countdown engine (timer/countdown.c), which keeps running when the screen is left.
 *
 * Alert: a watcher timer that exists for the whole run polls the engine. When the countdown rings it
 * wakes the screen, shows a full-screen "Time's up" overlay on top of whatever screen is open, beeps
 * (audio_alarm) and vibrates every ALERT_PULSE_MS. A tap on the overlay or a knob turn dismisses it;
 * after ALERT_MAX_MS the sound and vibration stop but the overlay stays until it is acknowledged.
 */
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "audio.h"
#include "countdown.h"
#include "haptics.h"
#include "idle.h"
#include "settings.h"

#define ALERT_POLL_MS   200     /* how often the watcher checks the countdown */
#define ALERT_PULSE_MS  2000    /* vibration repeat interval while ringing */
#define ALERT_MAX_MS    60000   /* ringing gives up after this long (the audio alarm stops itself too) */
#define ARC_RANGE       1000    /* rim arc resolution: value = remaining / total * ARC_RANGE */

/* ---- Screen widgets (NULL while the screen is not open) ---- */
static lv_obj_t *timer_scr;                       /* screen owning the widgets below */
static lv_obj_t *arc;                             /* rim progress arc */
static lv_obj_t *set_box, *run_box;               /* containers for the two modes; one is hidden */
static lv_obj_t *roll_h, *roll_m, *roll_s;        /* duration rollers (set mode) */
static lv_obj_t *time_label, *state_label;        /* remaining time and "Paused" / total (run mode) */
static lv_obj_t *pause_btn, *pause_label;         /* Pause/Resume button and its text */
static lv_timer_t *refresh_timer;                 /* updates the run mode display */
static int shown_mode = -1;                      /* countdown_state_t the screen was last laid out for; -1 = none */

/* ---- Alert ---- */
static lv_obj_t *alert;            /* full-screen overlay on the top layer, NULL when not shown */
static bool ringing;               /* sound + vibration active for the current alert */
static uint32_t ring_start, last_pulse;

/* Roller option strings "00\n01\n...": built once, shared by every screen instance */
static char opts_24[24 * 3], opts_60[60 * 3];

static void build_options(char *out, int count)
{
    char *p = out;
    for (int i = 0; i < count; i++) {
        *p++ = '0' + i / 10;
        *p++ = '0' + i % 10;
        *p++ = i + 1 < count ? '\n' : '\0';
    }
}

/* "H:MM:SS" when an hour or more, else "MM:SS". Rounds up so the display reaches 00:00 only at the end. */
static void format_time(char *out, size_t n, uint32_t ms)
{
    uint32_t s = (ms + 999) / 1000;
    if (s >= 3600) lv_snprintf(out, n, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else lv_snprintf(out, n, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

/* Duration currently chosen on the rollers, in seconds */
static uint32_t rollers_seconds(void)
{
    return lv_roller_get_selected(roll_h) * 3600 + lv_roller_get_selected(roll_m) * 60 + lv_roller_get_selected(roll_s);
}

static void set_rollers(uint32_t seconds)
{
    lv_roller_set_selected(roll_h, seconds / 3600, LV_ANIM_ON);
    lv_roller_set_selected(roll_m, seconds / 60 % 60, LV_ANIM_ON);
    lv_roller_set_selected(roll_s, seconds % 60, LV_ANIM_ON);
}

/* Shows the widgets for the engine's current state and refreshes the run-mode numbers */
static void refresh_screen(void)
{
    countdown_state_t st = countdown_state();
    bool running = st == COUNTDOWN_RUNNING || st == COUNTDOWN_PAUSED;
    if (shown_mode != (int)st) {
        bool was_running = shown_mode == COUNTDOWN_RUNNING || shown_mode == COUNTDOWN_PAUSED;
        shown_mode = (int)st;
        if (running) {
            lv_obj_add_flag(set_box, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(run_box, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(pause_label, st == COUNTDOWN_PAUSED ? LV_SYMBOL_PLAY " Resume" : LV_SYMBOL_PAUSE " Pause");
            if (!was_running) lv_group_focus_obj(pause_btn);
        } else {
            lv_obj_add_flag(run_box, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(set_box, LV_OBJ_FLAG_HIDDEN);
            lv_arc_set_value(arc, ARC_RANGE);   /* full ring while setting up */
            if (was_running || st == COUNTDOWN_IDLE) lv_group_focus_obj(roll_m);
        }
    }
    if (!running) return;

    uint32_t left = countdown_remaining_ms(), total = countdown_total_ms();
    char buf[16];
    format_time(buf, sizeof(buf), left);
    lv_label_set_text(time_label, buf);
    lv_arc_set_value(arc, total ? (int32_t)((uint64_t)left * ARC_RANGE / total) : 0);
    if (st == COUNTDOWN_PAUSED) {
        lv_label_set_text(state_label, "Paused");
    } else {
        format_time(buf, sizeof(buf), total);
        lv_label_set_text_fmt(state_label, "of %s", buf);
    }
}

static void refresh_cb(lv_timer_t *t)
{
    refresh_screen();
}

static void start_cb(lv_event_t *e)
{
    uint32_t s = rollers_seconds();
    if (!s) return;   /* 00:00:00: nothing to count */
    settings_set_timer(s);
    countdown_start(s);
    refresh_screen();
}

/* Preset buttons carry their duration in seconds as user data: they only fill in the rollers,
 * so the time can still be adjusted before pressing Start */
static void preset_cb(lv_event_t *e)
{
    set_rollers((uint32_t)(uintptr_t)lv_event_get_user_data(e));
}

static void pause_cb(lv_event_t *e)
{
    if (countdown_state() == COUNTDOWN_PAUSED) countdown_resume();
    else countdown_pause();
    shown_mode = -1;   /* force the button text to be redone */
    refresh_screen();
}

static void cancel_cb(lv_event_t *e)
{
    countdown_cancel();
    refresh_screen();
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != timer_scr) return;   /* a stale screen deleted after reopening */
    if (refresh_timer) lv_timer_delete(refresh_timer);
    refresh_timer = NULL;
    timer_scr = NULL;
}

/* Rounded border-only button with a text label */
static lv_obj_t *add_button(lv_obj_t *parent, const char *text, int w, int h, int x, int y,
                            lv_event_cb_t cb, void *user, lv_obj_t **label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    theme_button(b);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    lv_group_add_obj(lv_group_get_default(), b);
    if (label) *label = l;
    return b;
}

/* Roller in the same border-only style as the settings screen */
static lv_obj_t *add_roller(lv_obj_t *parent, const char *options, int x, const char *caption)
{
    lv_obj_t *r = lv_roller_create(parent);
    lv_roller_set_options(r, options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(r, 3);
    lv_obj_set_width(r, 68);
    lv_obj_align(r, LV_ALIGN_CENTER, x, -4);
    lv_obj_set_style_text_font(r, &lv_font_montserrat_20, 0);
    lv_obj_set_style_bg_color(r, THEME_BG, 0);
    lv_obj_set_style_border_width(r, 2, 0);
    lv_obj_set_style_border_color(r, THEME_DIM, 0);
    lv_obj_set_style_border_color(r, THEME_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_width(r, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_text_color(r, THEME_DIM, 0);
    lv_obj_set_style_text_color(r, THEME_ACCENT, LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, LV_PART_SELECTED);
    lv_group_add_obj(lv_group_get_default(), r);

    lv_obj_t *c = lv_label_create(parent);
    lv_obj_set_style_text_color(c, THEME_DIM, 0);
    lv_label_set_text(c, caption);
    lv_obj_align(c, LV_ALIGN_CENTER, x, -66);
    return r;
}

/* Invisible full-screen container holding one mode's widgets */
static lv_obj_t *add_box(lv_obj_t *scr)
{
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

lv_obj_t *ui_timer_create(void)
{
    if (!opts_24[0]) {
        build_options(opts_24, 24);
        build_options(opts_60, 60);
    }
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    timer_scr = scr;
    shown_mode = -1;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    /* Rim arc, full circle from 12 o'clock; shrinks counter-clockwise towards 12 as time runs out */
    arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 346, 346);
    lv_obj_center(arc);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_range(arc, 0, ARC_RANGE);
    lv_arc_set_value(arc, ARC_RANGE);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(arc, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, THEME_DIM, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, THEME_ACCENT, LV_PART_INDICATOR);

    /* Set mode. refresh_screen() gives the minutes roller the knob focus. */
    set_box = add_box(scr);
    static const struct { const char *text; uint32_t s; int x; } presets[] = {
        {"1m", 60, -68}, {"5m", 300, 0}, {"10m", 600, 68},
    };
    for (unsigned i = 0; i < sizeof(presets) / sizeof(presets[0]); i++)
        add_button(set_box, presets[i].text, 58, 36, presets[i].x, -102, preset_cb,
                   (void *)(uintptr_t)presets[i].s, NULL);
    roll_h = add_roller(set_box, opts_24, -78, "h");
    roll_m = add_roller(set_box, opts_60, 0, "min");
    roll_s = add_roller(set_box, opts_60, 78, "s");
    uint32_t saved = settings_get()->timer_s;
    lv_roller_set_selected(roll_h, saved / 3600, LV_ANIM_OFF);
    lv_roller_set_selected(roll_m, saved / 60 % 60, LV_ANIM_OFF);
    lv_roller_set_selected(roll_s, saved % 60, LV_ANIM_OFF);
    add_button(set_box, LV_SYMBOL_PLAY " Start", 110, 44, 0, 74, start_cb, NULL, NULL);

    /* Run mode */
    run_box = add_box(scr);
    lv_obj_add_flag(run_box, LV_OBJ_FLAG_HIDDEN);
    time_label = lv_label_create(run_box);
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(time_label, THEME_ACCENT, 0);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -30);
    state_label = lv_label_create(run_box);
    lv_obj_set_style_text_color(state_label, THEME_DIM, 0);
    lv_obj_align(state_label, LV_ALIGN_CENTER, 0, 18);
    pause_btn = add_button(run_box, LV_SYMBOL_PAUSE " Pause", 108, 44, -58, 74, pause_cb, NULL, &pause_label);
    add_button(run_box, LV_SYMBOL_STOP " Cancel", 108, 44, 58, 74, cancel_cb, NULL, NULL);

    ui_nav_add_back_button(scr);
    refresh_timer = lv_timer_create(refresh_cb, 200, NULL);
    refresh_screen();
    return scr;
}

/* ---- Alert ---- */

/* Stops sound and vibration (the overlay may stay) and acknowledges the engine */
static void stop_ringing(void)
{
    if (!ringing) return;
    ringing = false;
    audio_stop();
    countdown_dismiss();
}

bool ui_timer_alert_dismiss(void)
{
    if (!alert) return false;
    stop_ringing();
    /* Async: this may run inside the overlay's own click event, where deleting it directly is unsafe */
    lv_obj_delete_async(alert);
    alert = NULL;
    return true;
}

static void alert_tap_cb(lv_event_t *e)
{
    ui_timer_alert_dismiss();
}

/* Full-screen black overlay with a bell, "Time's up" and a hint; created on the top layer so it covers
 * every screen and the status icons */
static void show_alert(void)
{
    alert = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(alert);
    lv_obj_set_size(alert, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(alert, THEME_BG, 0);
    lv_obj_set_style_bg_opa(alert, LV_OPA_COVER, 0);
    lv_obj_add_flag(alert, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(alert, alert_tap_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ring = lv_arc_create(alert);   /* solid orange rim, to be visible from a distance */
    lv_obj_set_size(ring, 346, 346);
    lv_obj_center(ring);
    lv_arc_set_bg_angles(ring, 0, 360);
    lv_obj_remove_style(ring, NULL, LV_PART_KNOB);
    lv_obj_remove_style(ring, NULL, LV_PART_INDICATOR);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(ring, 12, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring, THEME_ACCENT, LV_PART_MAIN);

    lv_obj_t *icon = lv_label_create(alert);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(icon, THEME_ACCENT, 0);
    lv_label_set_text(icon, LV_SYMBOL_BELL);
    lv_obj_align(icon, LV_ALIGN_CENTER, 0, -50);

    lv_obj_t *title = lv_label_create(alert);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, THEME_ACCENT, 0);
    lv_label_set_text(title, "Time's up");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 12);

    lv_obj_t *hint = lv_label_create(alert);
    lv_obj_set_style_text_color(hint, THEME_DIM, 0);
    lv_label_set_text(hint, "Tap or turn to dismiss");
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 56);
}

/* Watcher, runs every ALERT_POLL_MS for the whole run: starts and paces the alert */
static void alert_watch_cb(lv_timer_t *t)
{
    uint32_t now = lv_tick_get();
    if (!ringing && countdown_state() == COUNTDOWN_RINGING) {
        if (alert) lv_obj_delete_async(alert);   /* an old overlay still open after going quiet: replace it */
        show_alert();
        ringing = true;
        ring_start = last_pulse = now;
        idle_wake();
        audio_alarm();
        haptics_alarm();
        return;
    }
    if (!ringing) return;
    if (lv_tick_diff(now, ring_start) >= ALERT_MAX_MS) {
        stop_ringing();   /* nobody around: go quiet, leave the overlay as a notice */
    } else if (lv_tick_diff(now, last_pulse) >= ALERT_PULSE_MS) {
        last_pulse = now;
        haptics_alarm();
        idle_wake();      /* keep the screen from dimming while it rings */
    }
}

void ui_timer_alert_init(void)
{
    lv_timer_create(alert_watch_cb, ALERT_POLL_MS, NULL);
}
