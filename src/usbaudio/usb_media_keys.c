/* Media keys over USB HID (consumer control). See usb_media_keys.h and usb_audio.h.
 *
 * The report (usb_desc.c) is one 16-bit Consumer Page usage: the key held down, 0 for none. One key stroke is
 * therefore two reports, the usage and then 0 (HID 1.11, 8.3: an array input reports the keys currently
 * down). The release goes out from tud_hid_report_complete_cb() as soon as the press has been collected by
 * the host (one interrupt interval, 16 ms), so the PC never sees a held key and does not auto-repeat it.
 *
 * Tasks: usb_audio_media_key() runs on any task (normally the LVGL task) and only writes `pending`; all
 * other state and every TinyUSB call belong to the TinyUSB task. Memory: static internal RAM, a few bytes. */
#include <stdatomic.h>
#include <stdbool.h>
#include "tusb.h"
#include "usb_audio.h"
#include "usb_media_keys.h"

static atomic_uint pending;     /* usage waiting to be sent, 0 = none (any task -> TinyUSB task) */
static bool key_down;           /* a press was sent and its release has not been queued yet (TinyUSB task) */

/* HID Usage Tables 1.4, Consumer Page (0x0C) */
static const uint16_t usages[] = {
    [USB_MEDIA_PLAY_PAUSE] = HID_USAGE_CONSUMER_PLAY_PAUSE,          /* 0xCD */
    [USB_MEDIA_NEXT]       = HID_USAGE_CONSUMER_SCAN_NEXT_TRACK,     /* 0xB5 */
    [USB_MEDIA_PREVIOUS]   = HID_USAGE_CONSUMER_SCAN_PREVIOUS_TRACK, /* 0xB6 */
};

bool usb_audio_media_key(usb_media_key_t key)
{
    if ((unsigned)key >= sizeof(usages) / sizeof(usages[0])) return false;
    usb_audio_status_t st = usb_audio_status();
    if (st != USB_AUDIO_CONNECTED && st != USB_AUDIO_STREAMING) return false;
    atomic_store(&pending, usages[key]);   /* a key not sent yet is replaced by the newer one */
    return true;
}

/* Queues one report (little-endian usage) on the HID endpoint */
static bool send(uint16_t usage)
{
    const uint8_t report[2] = {(uint8_t)usage, (uint8_t)(usage >> 8)};
    return tud_hid_ready() && tud_hid_report(0, report, sizeof(report));
}

void usb_media_keys_poll(void)
{
    if (!tud_mounted() || tud_suspended()) {
        /* No host to talk to (TinyUSB resets the HID driver on the next configuration): drop everything */
        key_down = false;
        atomic_store(&pending, 0);
        return;
    }
    if (key_down) {
        if (send(0)) key_down = false;     /* the release could not be queued from the callback: retry */
        return;
    }
    unsigned usage = atomic_exchange(&pending, 0);
    if (!usage) return;
    if (send((uint16_t)usage)) {
        key_down = true;
    } else {
        unsigned none = 0;                 /* endpoint busy: put it back unless a newer key came meanwhile */
        atomic_compare_exchange_strong(&pending, &none, usage);
    }
}

/* ---------------------------------------------------------------- TinyUSB HID callbacks (TinyUSB task) */

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len)
{
    (void)instance;
    if (key_down && len == 2 && (report[0] | report[1])) {
        if (send(0)) key_down = false;     /* the press was collected: release now */
    } else if (!key_down) {
        usb_media_keys_poll();             /* the release was collected: a key queued meanwhile can go */
    }
}

/* GET_REPORT over the control pipe: nothing to report outside key strokes; a zero length stalls it */
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer,
                               uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

/* SET_REPORT: the consumer-control interface has no output reports */
void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer,
                           uint16_t bufsize)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)bufsize;
}
