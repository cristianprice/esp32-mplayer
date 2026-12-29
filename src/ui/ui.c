/* LVGL start-up and input devices. See ui.h. */
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "ui.h"
#include "ui_nav.h"
#include "ui_screens.h"
#include "idle.h"
#include "status.h"
#include "display.h"
#include "touch.h"
#include "knob.h"
#include "haptics.h"
#include "pins.h"
#include "audio.h"
#include "video.h"
#include "ui_theme.h"

static const char *TAG = "ui";
static lv_obj_t *volume_arc;
static lv_timer_t *volume_timer;

static void hide_volume(lv_timer_t *timer)
{
    lv_obj_add_flag(volume_arc, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(timer);
}

static void show_volume(int volume)
{
    if (!volume_timer) return;
    lv_arc_set_value(volume_arc, volume);
    lv_obj_remove_flag(volume_arc, LV_OBJ_FLAG_HIDDEN);
    lv_timer_reset(volume_timer);
    lv_timer_resume(volume_timer);
}

static void init_volume_popup(void)
{
    volume_arc = lv_arc_create(lv_layer_top());
    lv_obj_set_size(volume_arc, 350, 350);
    lv_obj_center(volume_arc);
    lv_obj_remove_flag(volume_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_style(volume_arc, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_color(volume_arc, THEME_DIM, LV_PART_MAIN);
    lv_obj_set_style_arc_color(volume_arc, THEME_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(volume_arc, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_width(volume_arc, 5, LV_PART_INDICATOR);
    lv_obj_add_flag(volume_arc, LV_OBJ_FLAG_HIDDEN);
    volume_timer = lv_timer_create(hide_volume, 1500, NULL);
    if (volume_timer) lv_timer_pause(volume_timer);
}

/* Tapping the Wi-Fi icon in the status bar opens the Wi-Fi screen */
static void open_wifi(void)
{
    ui_nav_open(SCREEN_WIFI);
}

/* Tapping the Bluetooth icon (shown while headphones are connected) opens the Bluetooth screen */
static void open_bt(void)
{
    ui_nav_open(SCREEN_BT);
}

/* LVGL read callback for the knob. The knob is registered as an "encoder": enc_diff is the number of
 * detents turned since the last read. There is no push button, so the state is always "released". */
static void knob_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    int delta = knob_take_delta();
    if (delta && ui_timer_alert_dismiss()) {
        /* A turn while the timer alert shows only dismisses it */
        idle_knob_activity();
        delta = 0;
    } else if (delta && (audio_state() == AUDIO_PLAYING || video_state() == VIDEO_PLAYING)) {
        /* Music or a video playing: the knob is the volume (PLAN.md section 7) */
        idle_knob_activity();
        int volume = audio_volume();
        /* Clockwise is negative in the encoder's navigation mapping. */
        int updated = audio_adjust_volume(-delta);
        if (updated != volume) haptics_click();
        show_volume(updated);
        delta = 0;
    } else if (delta) {
        idle_knob_activity();
    }
    data->enc_diff = delta;
    data->state = LV_INDEV_STATE_RELEASED;
}

/* Gives a small vibration whenever the screen is touched */
static void press_feedback_cb(lv_event_t *e)
{
    haptics_click();
}

/* LVGL's clock, read from esp_timer (keeps counting through light sleep) */
static uint32_t tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

esp_err_t ui_init(void)
{
    /* LVGL port: creates the LVGL task and a tick timer */
    const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    esp_err_t e = lvgl_port_init(&port_cfg);
    if (e != ESP_OK) return e;

    /* The port advances LVGL's clock from a 5 ms periodic esp_timer, which would wake the CPU 200 times a second
     * and rule out light sleep. LVGL reads the time through tick_ms() instead and the port's timer is stopped
     * (lvgl_port_stop() also disables LVGL's timers, so they are re-enabled straight away). */
    lvgl_port_lock(0);
    lv_tick_set_cb(tick_ms);
    lvgl_port_stop();
    lv_timer_enable(true);
    lvgl_port_unlock();

    /* Display: partial rendering with two 360x40-line DMA buffers; the port copies them to the panel.
     * swap_bytes is needed because the panel expects big-endian RGB565 while LVGL renders little-endian. */
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = display_io(),
        .panel_handle = display_panel(),
        .buffer_size = LCD_H_RES * 40,
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = {.swap_xy = false, .mirror_x = false, .mirror_y = false},   /* orientation is handled by the panel driver */
        .flags = {.buff_dma = true, .swap_bytes = true},
    };
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
    if (!disp) {
        ESP_LOGE(TAG, "lvgl_port_add_disp failed");
        return ESP_FAIL;
    }

    /* Touch: the port polls the CST816 handle and feeds LVGL a pointer device */
    const lvgl_port_touch_cfg_t touch_cfg = {.disp = disp, .handle = touch_handle()};
    lv_indev_t *touch_indev = lvgl_port_add_touch(&touch_cfg);

    /* All LVGL object calls must hold the port lock because LVGL runs in its own task */
    lvgl_port_lock(0);

    /* Knob as an encoder input device */
    lv_indev_t *knob = lv_indev_create();
    lv_indev_set_type(knob, LV_INDEV_TYPE_ENCODER);
    lv_indev_set_read_cb(knob, knob_read_cb);
    lv_indev_set_display(knob, disp);

    /* One focus group shared by knob and touch: knob turns move/edit the focused control,
     * and tapping a control focuses it. */
    lv_group_t *group = lv_group_create();
    lv_group_set_default(group);
    lv_indev_set_group(knob, group);
    if (touch_indev) {
        lv_indev_set_group(touch_indev, group);
        lv_indev_add_event_cb(touch_indev, press_feedback_cb, LV_EVENT_PRESSED, NULL);
    }

    ui_nav_init(group);
    ui_nav_home();
    status_on_network_tap(open_wifi);
    status_on_bluetooth_tap(open_bt);
    status_init();     /* icons on the top layer, below the idle shield */
    idle_init(disp);   /* after the first screen so the wake-up shield sits on LVGL's top layer */
    init_volume_popup();
    ui_usbaudio_watch_init();   /* opens the USB audio screen when the PC starts streaming */
    ui_timer_alert_init();   /* last: its overlay must sit above the other top-layer objects */
    lvgl_port_unlock();
    return ESP_OK;
}
