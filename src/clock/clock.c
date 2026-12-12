/* Time zone and SNTP. See clock.h. */
#include <stdlib.h>
#include <time.h>
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "clock.h"

static const char *TAG = "clock";
static bool started;

void clock_init(void)
{
    /* Eastern Europe: UTC+2, daylight saving from the last Sunday of March to the last Sunday of October */
    setenv("TZ", "EET-2EEST,M3.5.0/3,M10.5.0/4", 1);
    tzset();
}

void clock_sync_start(void)
{
    if (started) return;   /* the SNTP client keeps re-syncing by itself, also after Wi-Fi reconnects */
    started = true;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sntp init failed: %s", esp_err_to_name(err));
        started = false;
    }
}

bool clock_valid(void)
{
    /* Any date after 2024 means the SNTP reply has been applied */
    return time(NULL) > 1704067200;
}
