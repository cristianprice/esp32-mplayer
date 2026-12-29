/* SD card mount. See sdcard.h. Modelled on the vendor demo's sd_card.c. */
#include <dirent.h>
#include <stdio.h>
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "sdcard.h"
#include "pins.h"
#include "report.h"

static const char *TAG = "sdcard";

/* FatFs's lock table is what stops FTP (or anything else) from deleting/overwriting a file the player is
 * reading. It must track at least max_files (8, below) plus open folders. sdkconfig.defaults sets it, but an
 * sdkconfig generated before that change keeps the old 0, so fail the build loudly instead of shipping
 * an unprotected card. */
#if CONFIG_FATFS_FS_LOCK < 9
#error "CONFIG_FATFS_FS_LOCK is too small: delete sdkconfig.esp32s31_lcd180 so it is regenerated from sdkconfig.defaults"
#endif

esp_err_t sdcard_init(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;   /* 40 MHz, the fastest this card/board combination supports */

    /* Route the SDMMC signals to this board's pins and use all four data lines */
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = PIN_SDMMC_CLK; slot.cmd = PIN_SDMMC_CMD;
    slot.d0 = PIN_SDMMC_D0; slot.d1 = PIN_SDMMC_D1; slot.d2 = PIN_SDMMC_D2; slot.d3 = PIN_SDMMC_D3;
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;   /* the board has no external pull-ups on the data lines */

    esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = false,   /* never erase a user's card automatically */
        .max_files = 8,                    /* 3 FTP transfers + audio + video/photo + radio.json, with room to spare */
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t *card = NULL;
    esp_err_t e = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc, &card);
    if (e != ESP_OK) {
        report_set(REPORT_SDCARD, "FAILED %s (no card / unformatted / bad pins)", esp_err_to_name(e));
        return e;
    }
    sdmmc_card_print_info(stdout, card);
    report_set(REPORT_SDCARD, "OK %s %llu MB", card->cid.name,
               ((uint64_t)card->csd.capacity * card->csd.sector_size) >> 20);

    /* List the root folder (first 30 entries) so the log shows what is on the card */
    DIR *d = opendir("/sdcard");
    struct dirent *de;
    int n = 0;
    while (d && (de = readdir(d)) && n++ < 30) ESP_LOGI(TAG, "  /sdcard/%s", de->d_name);
    if (d) closedir(d);
    return ESP_OK;
}

esp_err_t sdcard_get_space(uint64_t *total_bytes, uint64_t *free_bytes)
{
    /* esp_vfs_fat_info asks FATFS for cluster counts of the volume mounted at /sdcard */
    return esp_vfs_fat_info("/sdcard", total_bytes, free_bytes);
}
