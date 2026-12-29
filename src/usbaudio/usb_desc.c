/* USB descriptors of the sound card: TinyUSB's descriptor callbacks. See usb_desc.h for the topology.
 *
 * The controller enumerates at high speed whenever the host allows it; behind a full-speed-only hub or host
 * it falls back to full speed, where the same function is described with 1 ms packets (USB 2.0, 9.6.2:
 * a high-speed capable device must also answer the device-qualifier and other-speed-configuration requests).
 * The descriptors are const (flash) except the other-speed copy and the string buffer, which are small (the
 * HID interface adds 25 bytes to the other-speed copy). Only the TinyUSB task calls these. */
#include <stdio.h>
#include <string.h>
#include "esp_mac.h"
#include "tusb.h"
#include "usb_desc.h"

/* Espressif's USB vendor ID with the TinyUSB-style product ID for "audio + HID" (0x4000 | 1 << 4 | 1 << 2;
 * audio only was 0x4010). Windows remembers drivers per VID:PID, so this must change if the set of
 * interfaces ever changes. */
#define USB_VID   0x303A
#define USB_PID   0x4014

enum { STR_LANGID, STR_MANUFACTURER, STR_PRODUCT, STR_SERIAL, STR_FUNCTION, STR_HID, STR_COUNT };

/* HID report: one 16-bit Consumer Page usage (HID Usage Tables 1.4, chapter 15), 0 = no key pressed. No
 * report ID: this is the interface's only report. */
static const uint8_t hid_report[] = {TUD_HID_REPORT_DESC_CONSUMER()};

static const tusb_desc_device_t device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    /* Interface Association Descriptor in use: class/subclass/protocol must be MISC/common/IAD (IAD ECN) */
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUFACTURER,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};

/* Same device seen at the other speed (USB 2.0, 9.6.2) */
static const tusb_desc_device_qualifier_t qualifier = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 1,
    .bReserved = 0,
};

/* Length of the class-specific AudioControl descriptors that follow the AC header (its wTotalLength) */
#define AC_BODY_LEN (TUD_AUDIO20_DESC_CLK_SRC_LEN + TUD_AUDIO20_DESC_INPUT_TERM_LEN \
                     + TUD_AUDIO20_DESC_FEATURE_UNIT_LEN(2) + TUD_AUDIO20_DESC_OUTPUT_TERM_LEN)

#define FUNCTION_LEN (TUD_AUDIO20_DESC_IAD_LEN + TUD_AUDIO20_DESC_STD_AC_LEN + TUD_AUDIO20_DESC_CS_AC_LEN \
                      + AC_BODY_LEN + TUD_AUDIO20_DESC_STD_AC_INT_EP_LEN \
                      + TUD_AUDIO20_DESC_STD_AS_LEN + TUD_AUDIO20_DESC_STD_AS_LEN + TUD_AUDIO20_DESC_CS_AS_INT_LEN \
                      + TUD_AUDIO20_DESC_TYPE_I_FORMAT_LEN + TUD_AUDIO20_DESC_STD_AS_ISO_EP_LEN \
                      + TUD_AUDIO20_DESC_CS_AS_ISO_EP_LEN)

#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + FUNCTION_LEN + TUD_HID_DESC_LEN)

#define STEREO (AUDIO20_CHANNEL_CONFIG_FRONT_LEFT | AUDIO20_CHANNEL_CONFIG_FRONT_RIGHT)
#define RW(pos) (AUDIO20_CTRL_RW << (pos))

/* The whole configuration. Only the packet size and the polling intervals differ between the speeds:
 *  - data: one packet every (micro)frame: 125 us at high speed (bInterval 1 = 2^0 microframes), 1 ms at
 *    full speed. Adaptive synchronisation: the device follows the host's rate (drift FIFO in uac_core.c), so
 *    no feedback endpoint is needed (Windows' UAC2 driver would require one for asynchronous mode);
 *  - interrupt (audio control changes and HID media keys): polled every 16 ms (bInterval 8 = 2^7 microframes
 *    at high speed, 16 frames at full speed). */
#define CONFIGURATION(_ep_size, _int_interval) \
    TUD_CONFIG_DESCRIPTOR(1, USB_ITF_TOTAL, 0, CONFIG_LEN, 0x00, 500), \
    TUD_AUDIO20_DESC_IAD(UAC_ITF_CONTROL, UAC_ITF_COUNT, 0), \
    /* AudioControl interface, one endpoint (interrupt) */ \
    TUD_AUDIO20_DESC_STD_AC(UAC_ITF_CONTROL, 1, STR_FUNCTION), \
    TUD_AUDIO20_DESC_CS_AC(0x0200, AUDIO20_FUNC_DESKTOP_SPEAKER, AC_BODY_LEN, 0), \
    /* Clock: internal, programmable (host picks 44.1 or 48 kHz), frequency read/write, validity read-only */ \
    TUD_AUDIO20_DESC_CLK_SRC(UAC_ENTITY_CLOCK, AUDIO20_CLOCK_SOURCE_ATT_INT_PRO_CLK, \
                             RW(AUDIO20_CLOCK_SOURCE_CTRL_CLK_FRQ_POS) | (AUDIO20_CTRL_R << AUDIO20_CLOCK_SOURCE_CTRL_CLK_VAL_POS), \
                             0, 0), \
    TUD_AUDIO20_DESC_INPUT_TERM(UAC_ENTITY_INPUT, AUDIO_TERM_TYPE_USB_STREAMING, 0, UAC_ENTITY_CLOCK, UAC_CHANNELS, \
                                STEREO, 0, 0, 0), \
    /* Master (channel 0) mute and volume only; the two channels have no controls of their own */ \
    TUD_AUDIO20_DESC_FEATURE_UNIT(UAC_ENTITY_FEATURE, UAC_ENTITY_INPUT, 0, \
                                  RW(AUDIO20_FEATURE_UNIT_CTRL_MUTE_POS) | RW(AUDIO20_FEATURE_UNIT_CTRL_VOLUME_POS), \
                                  0, 0), \
    TUD_AUDIO20_DESC_OUTPUT_TERM(UAC_ENTITY_OUTPUT, AUDIO_TERM_TYPE_OUT_GENERIC_SPEAKER, 0, UAC_ENTITY_FEATURE, \
                                 UAC_ENTITY_CLOCK, 0, 0), \
    TUD_AUDIO20_DESC_STD_AC_INT_EP(UAC_EP_INT, _int_interval), \
    /* AudioStreaming interface: alt 0 = no bandwidth, alt 1 = 16-bit stereo PCM */ \
    TUD_AUDIO20_DESC_STD_AS_INT(UAC_ITF_STREAMING, 0, 0, 0), \
    TUD_AUDIO20_DESC_STD_AS_INT(UAC_ITF_STREAMING, 1, 1, 0), \
    TUD_AUDIO20_DESC_CS_AS_INT(UAC_ENTITY_INPUT, AUDIO20_CTRL_NONE, AUDIO20_FORMAT_TYPE_I, \
                               AUDIO20_DATA_FORMAT_TYPE_I_PCM, UAC_CHANNELS, STEREO, 0), \
    TUD_AUDIO20_DESC_TYPE_I_FORMAT(UAC_BYTES_PER_SAMPLE, UAC_BITS_PER_SAMPLE), \
    TUD_AUDIO20_DESC_STD_AS_ISO_EP(UAC_EP_OUT, \
                                   (uint8_t)(TUSB_XFER_ISOCHRONOUS | TUSB_ISO_EP_ATT_ADAPTIVE | TUSB_ISO_EP_ATT_DATA), \
                                   _ep_size, 1), \
    TUD_AUDIO20_DESC_CS_AS_ISO_EP(AUDIO20_CS_AS_ISO_DATA_EP_ATT_NON_MAX_PACKETS_OK, AUDIO20_CTRL_NONE, \
                                  AUDIO20_CS_AS_ISO_DATA_EP_LOCK_DELAY_UNIT_MILLISEC, 1), \
    /* Media keys: HID, no boot protocol, one IN endpoint */ \
    TUD_HID_DESCRIPTOR(USB_ITF_HID, STR_HID, HID_ITF_PROTOCOL_NONE, sizeof(hid_report), USB_EP_HID, \
                       CFG_TUD_HID_EP_BUFSIZE, _int_interval)

static const uint8_t config_hs[] = {CONFIGURATION(UAC_EP_SIZE_HS, 8)};
static const uint8_t config_fs[] = {CONFIGURATION(UAC_EP_SIZE_FS, 16)};
TU_VERIFY_STATIC(sizeof(config_hs) == CONFIG_LEN, "USB audio configuration length");
TU_VERIFY_STATIC(sizeof(config_fs) == CONFIG_LEN, "USB audio configuration length");

/* The other-speed configuration is the other table with the descriptor type changed (USB 2.0, 9.6.4) */
static uint8_t other_speed[CONFIG_LEN];

uint8_t const *tud_descriptor_device_cb(void)
{
    return (uint8_t const *)&device;
}

uint8_t const *tud_descriptor_device_qualifier_cb(void)
{
    return (uint8_t const *)&qualifier;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return tud_speed_get() == TUSB_SPEED_HIGH ? config_hs : config_fs;
}

/* The HID report descriptor, read by the host after the configuration */
uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return hid_report;
}

uint8_t const *tud_descriptor_other_speed_configuration_cb(uint8_t index)
{
    (void)index;
    memcpy(other_speed, tud_speed_get() == TUSB_SPEED_HIGH ? config_fs : config_hs, CONFIG_LEN);
    other_speed[1] = TUSB_DESC_OTHER_SPEED_CONFIG;
    return other_speed;
}

/* Strings are built in UTF-16 on request. The serial number is the chip's MAC address, so two players on one
 * PC are told apart. Windows shows the product name as "Speakers (ESP32 Media Player)". */
uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    static uint16_t out[1 + 32];   /* header + up to 32 characters */
    (void)langid;
    char text[33];
    size_t n;
    if (index == STR_LANGID) {
        out[1] = 0x0409;   /* English (US) */
        n = 1;
    } else {
        switch (index) {
        case STR_MANUFACTURER: strcpy(text, "esp32-mplayer"); break;
        case STR_PRODUCT:      strcpy(text, "ESP32 Media Player"); break;
        case STR_FUNCTION:     strcpy(text, "ESP32 Media Player Speaker"); break;
        case STR_HID:          strcpy(text, "ESP32 Media Player Controls"); break;
        case STR_SERIAL: {
            uint8_t mac[6] = {0};
            esp_efuse_mac_get_default(mac);
            snprintf(text, sizeof(text), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            break;
        }
        default: return NULL;   /* unknown index: stall */
        }
        n = strlen(text);
        for (size_t i = 0; i < n; i++) out[1 + i] = (uint8_t)text[i];
    }
    out[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
    return out;
}
