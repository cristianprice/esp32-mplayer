#pragma once
/*
 * TinyUSB configuration for the USB sound card (managed component espressif/tinyusb, which has no Kconfig and
 * reads this file from its include path; src/CMakeLists.txt adds src/usbaudio to it).
 *
 * The ESP32-S31's USB-OTG controller (Synopsys DWC2) only has the internal UTMI high-speed PHY on its own
 * dedicated pads (no full-speed PHY, SOC_USB_FSLS_PHY_NUM = 0), so the device always runs as a high-speed
 * device; usb_desc.c still serves a full-speed configuration for full-speed-only hosts and hubs. The DMA and
 * memory settings follow Espressif's esp_tinyusb 3.0.1 for this chip: DMA on, transfer buffers in
 * DMA-capable internal RAM, no cache maintenance (internal SRAM is not behind the L1 cache on the S31).
 */
#include "sdkconfig.h"
#include "esp_attr.h"

/* ---- Port and OS ---- */
#define CFG_TUSB_RHPORT0_MODE       (OPT_MODE_DEVICE | OPT_MODE_HIGH_SPEED)
#define CFG_TUD_MAX_SPEED           OPT_MODE_HIGH_SPEED
#define CFG_TUSB_OS                 OPT_OS_FREERTOS
#define CFG_TUSB_DEBUG              0
#define CFG_TUD_ENABLED             1

/* ---- DMA and memory ---- */
#define CFG_TUD_DWC2_DMA_ENABLE     1
#if CONFIG_CACHE_L1_CACHE_LINE_SIZE && CONFIG_SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE
#define CFG_TUD_MEM_DCACHE_ENABLE    1
#define CFG_TUD_MEM_DCACHE_LINE_SIZE CONFIG_CACHE_L1_CACHE_LINE_SIZE
#else
#define CFG_TUD_MEM_DCACHE_ENABLE    0
#endif
#define CFG_TUSB_MEM_SECTION        DRAM_DMA_ALIGNED_ATTR
#define CFG_TUSB_MEM_ALIGN          TU_ATTR_ALIGNED(4)
#define CFG_TUD_ENDPOINT0_SIZE      64

/* ---- Classes: one UAC2 function (speaker) and one HID interface (media keys) ---- */
#define CFG_TUD_AUDIO               1
#define CFG_TUD_CDC                 0
#define CFG_TUD_MSC                 0
#define CFG_TUD_HID                 1
/* HID endpoint/control buffers (TinyUSB keeps three, static internal RAM): the consumer report is 2 bytes */
#define CFG_TUD_HID_EP_BUFSIZE      8
#define CFG_TUD_MIDI                0
#define CFG_TUD_VENDOR              0

/* ---- Audio class: 16-bit stereo OUT (PC -> device) at up to 48 kHz, plus the AC interrupt endpoint used to
 *      tell the host that the volume was changed on the device (knob) ---- */
#define UAC_MAX_RATE                48000
#define UAC_CHANNELS                2
#define UAC_BYTES_PER_SAMPLE        2
#define UAC_BITS_PER_SAMPLE         16
/* Largest packet: full speed, one packet per 1 ms frame = 49 frames (48 + 1 for 44.1 kHz rounding) x 4 bytes.
 * At high speed (one packet per 125 us microframe) a packet is only 7 frames = 28 bytes. */
#define UAC_EP_SIZE_FS              TUD_AUDIO_EP_SIZE(false, UAC_MAX_RATE, UAC_BYTES_PER_SAMPLE, UAC_CHANNELS)
#define UAC_EP_SIZE_HS              TUD_AUDIO_EP_SIZE(true, UAC_MAX_RATE, UAC_BYTES_PER_SAMPLE, UAC_CHANNELS)

#define CFG_TUD_AUDIO_ENABLE_EP_OUT             1
#define CFG_TUD_AUDIO_ENABLE_INTERRUPT_EP       1
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX      UAC_EP_SIZE_FS
/* TinyUSB's own (internal RAM) FIFO only bridges one packet to the interrupt callback, which moves the samples
 * on to the PSRAM drift FIFO at once (usb_audio.c), so a few packets of room are plenty. */
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ   (4 * UAC_EP_SIZE_FS)
#define CFG_TUD_AUDIO_CTRL_BUF_SZ               64
