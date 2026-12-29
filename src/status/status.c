/* Status bar: network + battery icons. See status.h. */
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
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
/* What GPIO55 sees (vendor schematic JC3636F118, sheet "other"): BATT_ADC is the middle of
 * R6 = 15k (top) / R63 = 10k (bottom) on the board's 5V rail, so rail = pin * (15 + 10) / 10.
 * That rail is NOT the battery itself. The power sheet feeds it from either:
 *   - USB VBUS through Schottky diode D2  -> about 4.6-4.8 V; the battery is invisible then, or
 *   - the LiPo (VBAT) through P-MOSFET Q1 when USB is unplugged -> the rail is the cell voltage.
 * The TP4055 charger's status pin is not wired to the ESP32, so charging cannot be detected directly. */
#define BAT_DIVIDER       2.5f
/* The ESP32-S31 ADC only supports 0 dB attenuation. Its raw result is not proportional to the voltage
 * (the converter uses weighted, redundant bits), so readings are turned into millivolts with ESP-IDF's
 * line-fitting calibration, which applies the per-chip values burnt into eFuse. */
/* Rail above this = USB power (a LiPo never exceeds 4.2 V); the icon then shows "charging" */
#define BAT_USB_MV        4300
/* Rail below this = implausible reading (ADC fault); the icon shows USB as a safe fallback */
#define BAT_PRESENT_MV    2500
#define BAT_POLL_MS       5000             /* how often the battery is sampled */
#define BAT_SAMPLES       16               /* readings averaged per sample, to reduce ADC noise */

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t cali;            /* raw -> millivolt conversion for the battery channel */
static int battery_pct = -1;               /* -1 = level unknown (USB powered or ADC fault) */
static int battery_mv;                     /* last 5V-rail voltage (smoothed when on battery) */
static bool on_usb;                        /* rail is fed from USB: battery is charging/unmeasurable */

/* ---- Icons ---- */
static lv_obj_t *net_icon;
static lv_obj_t *bat_icon;
static lv_obj_t *bt_icon;
static void (*tap_handler)(void);   /* set by status_on_network_tap */
static void (*bt_tap_handler)(void);   /* set by status_on_bluetooth_tap */
static bool bt_connected;
static net_state_t net_state = NET_OFF;
static int net_rssi;

/* Reads the 5V rail in millivolts (averaged); returns -1 if the ADC is unavailable.
 * On battery this is the cell voltage; on USB it is VBUS minus a diode drop. */
static int read_battery_mv(void)
{
    if (!adc || !cali) return -1;
    int sum = 0, n = 0, raw, mv;
    for (int i = 0; i < BAT_SAMPLES; i++)
        if (adc_oneshot_read(adc, BAT_ADC_CHANNEL, &raw) == ESP_OK &&
            adc_cali_chan_raw_to_voltage(cali, BAT_ADC_CHANNEL, raw, &mv) == ESP_OK) {
            sum += mv;
            n++;
        }
    if (!n) return -1;
    int pin_mv = sum / n;
    ESP_LOGI(TAG, "battery pin %d mV (x%.1f divider = rail %d mV)", pin_mv, BAT_DIVIDER, (int)(pin_mv * BAT_DIVIDER));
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

/* Redraws the battery icon from on_usb / battery_pct */
static void refresh_battery(void)
{
    if (on_usb) {
        /* USB powered: the battery may be charging, but its level cannot be read (see BAT_DIVIDER) */
        lv_label_set_text(bat_icon, LV_SYMBOL_CHARGE);
        lv_obj_set_style_text_color(bat_icon, lv_color_hex(0xFF8C00), 0);
        return;
    }
    if (battery_pct < 0) {
        lv_label_set_text(bat_icon, LV_SYMBOL_USB);   /* no usable reading */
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

/* Typical single-cell LiPo resting voltage -> charge, from full to empty. The voltage does not fall
 * linearly: it drops fast near full and near empty and stays flat around 3.7-3.8 V in between.
 * Under load (screen, Wi-Fi, audio) the voltage sags a little, so the level reads somewhat low. */
static const struct { int mv, pct; } lipo_curve[] = {
    {4200, 100}, {4100, 90}, {4000, 80}, {3920, 70}, {3850, 60}, {3800, 50},
    {3750, 40}, {3700, 30}, {3650, 20}, {3550, 10}, {3400, 5}, {3300, 0},
};

/* Battery millivolts -> percent, interpolating linearly between the points of lipo_curve */
static int lipo_percent(int mv)
{
    if (mv >= lipo_curve[0].mv) return 100;
    for (size_t i = 1; i < sizeof(lipo_curve) / sizeof(lipo_curve[0]); i++) {
        if (mv >= lipo_curve[i].mv) {
            int span_mv = lipo_curve[i - 1].mv - lipo_curve[i].mv;
            int span_pct = lipo_curve[i - 1].pct - lipo_curve[i].pct;
            return lipo_curve[i].pct + (mv - lipo_curve[i].mv) * span_pct / span_mv;
        }
    }
    return 0;
}

/* LVGL timer: samples the battery and refreshes its icon */
static void battery_timer_cb(lv_timer_t *t)
{
    static int smoothed_mv = -1;   /* filtered voltage; -1 until the first valid reading */
    int mv = read_battery_mv();
    battery_mv = mv;
    on_usb = mv > BAT_USB_MV;
    if (on_usb || mv < BAT_PRESENT_MV) {
        /* USB power or a bad reading: no level. Restart the filter so that, after unplugging,
         * the first battery reading is used as is instead of being dragged down from ~4.7 V USB. */
        smoothed_mv = -1;
        battery_pct = -1;
    } else {
        /* Exponential moving average (1/4 new, 3/4 old) so ADC noise and short load spikes
         * do not make the percentage jump between samples. The first reading is taken as is. */
        smoothed_mv = smoothed_mv < 0 ? mv : (smoothed_mv * 3 + mv) / 4;
        battery_mv = smoothed_mv;
        battery_pct = lipo_percent(smoothed_mv);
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

static void bt_tap_cb(lv_event_t *e)
{
    if (bt_tap_handler) bt_tap_handler();
}

void status_on_bluetooth_tap(void (*handler)(void))
{
    bt_tap_handler = handler;
}

/* Shows the Bluetooth icon only while headphones or a speaker are connected */
static void refresh_bluetooth(void)
{
    if (bt_connected) lv_obj_remove_flag(bt_icon, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(bt_icon, LV_OBJ_FLAG_HIDDEN);
}

esp_err_t status_init(void)
{
    /* ADC setup. If it fails the battery icon shows "USB" (no reading). */
    adc_oneshot_unit_init_cfg_t uc = {.unit_id = BAT_ADC_UNIT};
    esp_err_t e = adc_oneshot_new_unit(&uc, &adc);
    if (e == ESP_OK) {
        adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT};
        e = adc_oneshot_config_channel(adc, BAT_ADC_CHANNEL, &cc);
    }
    if (e == ESP_OK) {
        adc_cali_line_fitting_config_t calc = {
            .unit_id = BAT_ADC_UNIT, .atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        e = adc_cali_create_scheme_line_fitting(&calc, &cali);
    }
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "battery ADC unavailable: %s", esp_err_to_name(e));
        if (adc) adc_oneshot_del_unit(adc);
        adc = NULL;
        cali = NULL;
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
    /* Bluetooth: left of the Wi-Fi icon, same orange as a strong Wi-Fi signal; tap opens the Bluetooth screen */
    bt_icon = lv_label_create(top);
    lv_label_set_text(bt_icon, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_style_text_color(bt_icon, lv_color_hex(0xFF8C00), 0);
    lv_obj_align(bt_icon, LV_ALIGN_TOP_MID, -58, 9);
    lv_obj_add_flag(bt_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(bt_icon, 12);
    lv_obj_add_event_cb(bt_icon, bt_tap_cb, LV_EVENT_CLICKED, NULL);
    refresh_bluetooth();

    refresh_network();
    battery_timer_cb(NULL);   /* first reading right away, then every BAT_POLL_MS */
    lv_timer_create(battery_timer_cb, BAT_POLL_MS, NULL);

    if (on_usb) report_set(REPORT_BATTERY, "USB powered (rail %d mV), level unknown", battery_mv);
    else if (battery_pct < 0) report_set(REPORT_BATTERY, "no valid reading (%d mV)", battery_mv);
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

void status_set_bluetooth(bool connected)
{
    lvgl_port_lock(0);   /* called from the Bluetooth stack's task */
    bt_connected = connected;
    if (bt_icon) refresh_bluetooth();
    lvgl_port_unlock();
}

int status_battery_percent(void)
{
    return battery_pct;
}
