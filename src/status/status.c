/* Status bar: network + battery icons. See status.h. */
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "status.h"
#include "pins.h"
#include "report.h"

static const char *TAG = "status";

/* ---- Battery measurement ---- */
#define BAT_ADC_UNIT      ADC_UNIT_2
#define BAT_ADC_CHANNEL   ADC_CHANNEL_5    /* GPIO55 is ADC2 channel 5 on the ESP32-S31 */
/* Assumed 1:2 resistor divider (typical for these boards). If the reported voltage is off, fix this
 * number: real battery voltage = pin voltage * divider. Check the schematic/multimeter. */
#define BAT_DIVIDER       2.0f
/* The ESP32-S31 ADC only supports 0 dB attenuation (ESP_ERR_INVALID_ARG for anything else), whose
 * full scale is about 1.1 V. A rough conversion without per-chip calibration (good to maybe +-10 %),
 * enough for a level icon. The divider on the board must bring 4.2 V under this to be readable. */
#define ADC_FULLSCALE_MV  1100
/* This chip reports 17-bit ADC readings (SOC_ADC_RTC_MAX_BITWIDTH), so full scale is 2^17-1 */
#define ADC_MAX_RAW       131071
#define BAT_EMPTY_MV      3300             /* LiPo ~0 % */
#define BAT_FULL_MV       4200             /* LiPo 100 % */
/* Below this battery voltage we assume the pin is floating (nothing connected) and show a USB icon */
#define BAT_PRESENT_MV    2500
#define BAT_POLL_MS       5000             /* how often the battery is sampled */
#define BAT_SAMPLES       16               /* readings averaged per sample, to reduce ADC noise */

static adc_oneshot_unit_handle_t adc;
static int battery_pct = -1;               /* -1 = no battery detected */
static int battery_mv;

/* ---- Icons ---- */
static lv_obj_t *net_icon;
static lv_obj_t *bat_icon;
static void (*tap_handler)(void);   /* set by status_on_network_tap */
static net_state_t net_state = NET_OFF;
static int net_rssi;

/* Reads the battery voltage in millivolts (averaged); returns -1 if the ADC is unavailable */
static int read_battery_mv(void)
{
    if (!adc) return -1;
    int sum = 0, n = 0, raw;
    for (int i = 0; i < BAT_SAMPLES; i++)
        if (adc_oneshot_read(adc, BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            sum += raw;
            n++;
        }
    if (!n) return -1;
    ESP_LOGI(TAG, "battery ADC raw avg %d", sum / n);   /* for calibrating the divider on real hardware */
    /* A reading stuck at full scale means the pin is above the ADC range (floating or no suitable divider):
     * it carries no battery information, so report "no battery" instead of a bogus level */
    if (sum / n > ADC_MAX_RAW * 98 / 100) return -1;
    float pin_mv = (float)sum / n * ADC_FULLSCALE_MV / ADC_MAX_RAW;   /* raw value to pin millivolts */
    return (int)(pin_mv * BAT_DIVIDER);
}

/* Redraws the network icon for the current state: colour = signal quality */
static void refresh_network(void)
{
    lv_color_t c;
    if (net_state == NET_CONNECTED) {
        if (net_rssi > -60) c = lv_color_hex(0xFF8C00);        /* strong: orange */
        else if (net_rssi > -75) c = lv_color_hex(0xC06800);   /* medium: darker orange */
        else c = lv_color_hex(0x7A4400);                       /* weak: dim orange */
    } else {
        c = lv_color_hex(0x4A2900);                            /* not connected: very dark orange */
    }
    lv_obj_set_style_text_color(net_icon, c, 0);
    /* LVGL has no "wifi off" glyph, so the off state shows a crossed-out look with a close symbol */
    lv_label_set_text(net_icon, net_state == NET_OFF ? LV_SYMBOL_CLOSE : LV_SYMBOL_WIFI);
}

/* Redraws the battery icon from battery_pct */
static void refresh_battery(void)
{
    if (battery_pct < 0) {
        lv_label_set_text(bat_icon, LV_SYMBOL_USB);   /* no battery: powered from USB */
        lv_obj_set_style_text_color(bat_icon, lv_color_hex(0x7A4400), 0);
        return;
    }
    /* Five battery glyphs from empty to full */
    static const char *const glyph[] = {LV_SYMBOL_BATTERY_EMPTY, LV_SYMBOL_BATTERY_1, LV_SYMBOL_BATTERY_2,
                                        LV_SYMBOL_BATTERY_3, LV_SYMBOL_BATTERY_FULL};
    int idx = (battery_pct * 4 + 50) / 100;           /* 0..4, rounded */
    lv_label_set_text_fmt(bat_icon, "%s %d%%", glyph[idx], battery_pct);
    lv_obj_set_style_text_color(bat_icon, battery_pct <= 15 ? lv_color_hex(0xFF3010) : lv_color_hex(0xFF8C00), 0);
}

/* LVGL timer: samples the battery and refreshes its icon */
static void battery_timer_cb(lv_timer_t *t)
{
    int mv = read_battery_mv();
    battery_mv = mv;
    if (mv < BAT_PRESENT_MV) {
        battery_pct = -1;
    } else {
        int p = (mv - BAT_EMPTY_MV) * 100 / (BAT_FULL_MV - BAT_EMPTY_MV);
        battery_pct = p < 0 ? 0 : (p > 100 ? 100 : p);
    }
    refresh_battery();
}

static void net_tap_cb(lv_event_t *e)
{
    if (tap_handler) tap_handler();
}

void status_on_network_tap(void (*handler)(void))
{
    tap_handler = handler;
}

esp_err_t status_init(void)
{
    /* ADC setup. If it fails the battery icon simply stays on "USB". */
    adc_oneshot_unit_init_cfg_t uc = {.unit_id = BAT_ADC_UNIT};
    esp_err_t e = adc_oneshot_new_unit(&uc, &adc);
    if (e == ESP_OK) {
        adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT};
        e = adc_oneshot_config_channel(adc, BAT_ADC_CHANNEL, &cc);
    }
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "battery ADC unavailable: %s", esp_err_to_name(e));
        adc = NULL;
    }

    /* Icons live on the top layer so they show over every screen. Positions are near the top centre,
     * where the round display still has about 140 px of width. Small montserrat 14 font. */
    lv_obj_t *top = lv_layer_top();
    net_icon = lv_label_create(top);
    lv_obj_align(net_icon, LV_ALIGN_TOP_MID, -34, 8);
    lv_obj_add_flag(net_icon, LV_OBJ_FLAG_CLICKABLE);   /* tap the Wi-Fi icon to open Wi-Fi settings */
    lv_obj_set_ext_click_area(net_icon, 16);            /* the glyph is small: enlarge the touch target */
    lv_obj_add_event_cb(net_icon, net_tap_cb, LV_EVENT_CLICKED, NULL);
    bat_icon = lv_label_create(top);
    lv_obj_align(bat_icon, LV_ALIGN_TOP_MID, 22, 8);

    refresh_network();
    battery_timer_cb(NULL);   /* first reading right away, then every BAT_POLL_MS */
    lv_timer_create(battery_timer_cb, BAT_POLL_MS, NULL);

    if (battery_pct < 0) report_set(REPORT_BATTERY, "none detected (raw %d mV) - USB powered", battery_mv);
    else report_set(REPORT_BATTERY, "%d mV = %d%%", battery_mv, battery_pct);
    return e;
}

void status_set_network(net_state_t state, int rssi_dbm)
{
    lvgl_port_lock(0);   /* called from the network task, not the LVGL task */
    net_state = state;
    net_rssi = rssi_dbm;
    if (net_icon) refresh_network();
    lvgl_port_unlock();
}

int status_battery_percent(void)
{
    return battery_pct;
}
