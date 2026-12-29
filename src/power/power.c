/* Power management. See power.h. */
#include "power.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "settings.h"
#include "pins.h"

static const char *TAG = "power";

#define LOAD_LOG_S 30   /* how often CPU load is logged (to size the clocks per feature) */

/* Clock limits of each mode, in MHz. The S31 supports 40 (crystal), 80, 160, 240 and 320. */
typedef struct {
    int min_mhz, max_mhz, boost_mhz;   /* boost_mhz: maximum while video/network is active */
    bool light_sleep;
} mode_cfg_t;

static const mode_cfg_t MODES[POWER_MODE_COUNT] = {
    [POWER_AUTO]        = {80, 320, 320, true},
    [POWER_SAVER]       = {40, 160, 320, true},
    [POWER_PERFORMANCE] = {320, 320, 320, false},
};

static const char *const NAMES[POWER_MODE_COUNT] = {"Auto", "Saver", "Performance"};

static SemaphoreHandle_t mtx;         /* serialises apply(); created in power_init() */
static power_mode_t mode;
static uint32_t act_mask;             /* bit per power_activity_t */
static uint16_t holds[POWER_ACT_COUNT];   /* holders per activity for power_activity_hold(); guarded by mtx */
static bool started;                  /* power_init() done: before that, activities are only recorded */

#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t awake_lock;   /* ESP_PM_NO_LIGHT_SLEEP, held while any activity is active */
static bool awake_held;
static esp_pm_config_t applied;           /* last configuration given to esp_pm_configure() */

/* Brings esp_pm in line with the mode and the activity mask. Caller holds mtx. */
static void apply(void)
{
    const mode_cfg_t *m = &MODES[mode];
    bool boost = act_mask & ((1u << POWER_ACT_VIDEO) | (1u << POWER_ACT_SCAN) | (1u << POWER_ACT_FTP));
    esp_pm_config_t cfg = {
        .max_freq_mhz = boost ? m->boost_mhz : m->max_mhz,
        .min_freq_mhz = m->min_mhz,
        .light_sleep_enable = m->light_sleep,
    };
    if (cfg.max_freq_mhz != applied.max_freq_mhz || cfg.min_freq_mhz != applied.min_freq_mhz ||
        cfg.light_sleep_enable != applied.light_sleep_enable) {
        esp_err_t err = esp_pm_configure(&cfg);
        if (err == ESP_OK) {
            applied = cfg;
            ESP_LOGI(TAG, "%s: %d..%d MHz, light sleep %s", NAMES[mode], cfg.min_freq_mhz, cfg.max_freq_mhz,
                     cfg.light_sleep_enable ? "allowed" : "off");
        } else {
            ESP_LOGE(TAG, "esp_pm_configure: %s", esp_err_to_name(err));
        }
    }
    /* One lock for all activities: taken when the first starts, released when the last ends */
    bool need = act_mask != 0;
    if (need != awake_held) {
        if (need) esp_pm_lock_acquire(awake_lock);
        else esp_pm_lock_release(awake_lock);
        awake_held = need;
    }
}
#else
static void apply(void) {}
#endif

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
/* Logs the busy share of each core every LOAD_LOG_S seconds: the idle task's run time (which includes time
 * spent in light sleep) against the elapsed time. The run-time counter is in microseconds (esp_timer). */
static void load_task(void *arg)
{
    configRUN_TIME_COUNTER_TYPE idle_prev[CONFIG_FREERTOS_NUMBER_OF_CORES];
    for (int c = 0; c < CONFIG_FREERTOS_NUMBER_OF_CORES; c++) idle_prev[c] = ulTaskGetIdleRunTimeCounterForCore(c);
    int64_t t_prev = esp_timer_get_time();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(LOAD_LOG_S * 1000));
        int64_t t = esp_timer_get_time();
        char line[64];
        int len = 0;
        for (int c = 0; c < CONFIG_FREERTOS_NUMBER_OF_CORES; c++) {
            configRUN_TIME_COUNTER_TYPE idle = ulTaskGetIdleRunTimeCounterForCore(c);
            int busy = 100 - (int)((uint64_t)(idle - idle_prev[c]) * 100 / (uint64_t)(t - t_prev));
            if (busy < 0) busy = 0;
            len += snprintf(line + len, sizeof(line) - len, " core%d %d%%", c, busy);
            idle_prev[c] = idle;
        }
        t_prev = t;
        ESP_LOGI(TAG, "load:%s | mode %s, active 0x%lx", line, NAMES[mode], (unsigned long)act_mask);
    }
}
#endif

esp_err_t power_init(void)
{
    mtx = xSemaphoreCreateMutex();
    if (!mtx) return ESP_ERR_NO_MEM;
    uint8_t saved = settings_get()->power_mode;
    mode = saved < POWER_MODE_COUNT ? (power_mode_t)saved : POWER_AUTO;

#if CONFIG_PM_ENABLE
    esp_err_t err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "awake", &awake_lock);
    if (err != ESP_OK) return err;
    /* Wake-up pins: touch INT and both knob pins idle high and go low on a touch / knob detent. GPIO wake-up is
     * level based, so "low" is used; while a pin stays low the chip simply stays awake. */
    gpio_wakeup_enable(PIN_TP_INT, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(PIN_KNOB_A, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(PIN_KNOB_B, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
#else
    ESP_LOGW(TAG, "CONFIG_PM_ENABLE is off: fixed clock, no light sleep");
#endif

    xSemaphoreTake(mtx, portMAX_DELAY);
    started = true;
    apply();
    xSemaphoreGive(mtx);

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    xTaskCreate(load_task, "load", 3072, NULL, 1, NULL);
#endif
    return ESP_OK;
}

void power_set_mode(power_mode_t m)
{
    if (m >= POWER_MODE_COUNT) return;
    settings_set_power_mode(m);
    if (!mtx) {
        mode = m;
        return;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    mode = m;
    apply();
    xSemaphoreGive(mtx);
}

power_mode_t power_mode(void)
{
    return mode;
}

const char *power_mode_name(power_mode_t m)
{
    return m < POWER_MODE_COUNT ? NAMES[m] : "?";
}

void power_activity(power_activity_t act, bool active)
{
    if (act >= POWER_ACT_COUNT) return;
    uint32_t bit = 1u << act;
    if (!mtx) {   /* before power_init(): just remember, applied at init */
        act_mask = active ? act_mask | bit : act_mask & ~bit;
        return;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    uint32_t before = act_mask;
    act_mask = active ? act_mask | bit : act_mask & ~bit;
    if (started && act_mask != before) apply();
    xSemaphoreGive(mtx);
}

void power_activity_hold(power_activity_t act, bool hold)
{
    if (act >= POWER_ACT_COUNT) return;
    if (!mtx) {   /* before power_init(): no other task can race us yet */
        if (hold) holds[act]++;
        else if (holds[act]) holds[act]--;
        act_mask = holds[act] ? act_mask | (1u << act) : act_mask & ~(1u << act);
        return;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    if (hold) holds[act]++;
    else if (holds[act]) holds[act]--;   /* an unmatched release is ignored rather than wrapping around */
    uint32_t before = act_mask;
    act_mask = holds[act] ? act_mask | (1u << act) : act_mask & ~(1u << act);
    if (started && act_mask != before) apply();
    xSemaphoreGive(mtx);
}
