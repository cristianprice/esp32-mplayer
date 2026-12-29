#pragma once
/*
 * USB descriptors of the sound card (usb_desc.c implements TinyUSB's descriptor callbacks).
 *
 * One USB Audio Class 2.0 function, "speaker" topology (UAC2 spec, 4.7):
 *
 *   USB OUT endpoint -> Input Terminal (USB streaming, 2 ch) -> Feature Unit (master mute + volume)
 *                    -> Output Terminal (speaker), all clocked by one programmable Clock Source (44.1/48 kHz)
 *
 * Interface 0 is AudioControl (with an interrupt IN endpoint for "control changed" messages), interface 1 is
 * AudioStreaming (alt 0 = idle, alt 1 = 16-bit stereo PCM on an adaptive isochronous OUT endpoint). Both are
 * grouped by an Interface Association Descriptor.
 *
 * Interface 2, outside the audio function, is a HID consumer-control device (media keys: Play/Pause, Next,
 * Previous; usb_media_keys.c) with one interrupt IN endpoint. The PC's own media key handling routes these to
 * whichever player has focus. No volume keys: the volume is already shared through the feature unit.
 */

/* Interface numbers */
#define UAC_ITF_CONTROL     0
#define UAC_ITF_STREAMING   1
#define UAC_ITF_COUNT       2      /* interfaces of the audio function (the IAD's count) */
#define USB_ITF_HID         2      /* media keys */
#define USB_ITF_TOTAL       3      /* interfaces of the configuration */

/* Entity IDs (arbitrary, unique within the function) */
#define UAC_ENTITY_INPUT    0x01   /* Input Terminal: the USB stream */
#define UAC_ENTITY_FEATURE  0x02   /* Feature Unit: mute + volume */
#define UAC_ENTITY_OUTPUT   0x03   /* Output Terminal: the speaker (DAC or Bluetooth) */
#define UAC_ENTITY_CLOCK    0x04   /* Clock Source */

/* Endpoints */
#define UAC_EP_OUT          0x01   /* isochronous audio data, host -> device */
#define UAC_EP_INT          0x82   /* interrupt, device -> host */
#define USB_EP_HID          0x83   /* HID reports (media keys), interrupt, device -> host */
