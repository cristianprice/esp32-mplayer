#pragma once
/*
 * Media keys for the PC (HID consumer control, interface 2 of the USB device; see usb_desc.h). Internal to
 * src/usbaudio: the public call is usb_audio_media_key() in usb_audio.h.
 *
 * The UI queues a key (any task, one atomic); the TinyUSB task sends it as a press report followed by a
 * release report, in usb_media_keys_poll() and TinyUSB's report-complete callback. Only the TinyUSB task
 * touches TinyUSB. Memory: a few bytes of statics here; TinyUSB's HID driver adds its interface state and
 * three CFG_TUD_HID_EP_BUFSIZE (8-byte) buffers in internal RAM.
 */

/* Sends a queued key, or the release of the last one if it could not go out yet. TinyUSB task only, after
 * each tud_task_ext() round. */
void usb_media_keys_poll(void);
