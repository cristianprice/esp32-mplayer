/* USB audio screen (SCREEN_USB_AUDIO) and the watcher that opens it when the PC starts streaming.
 * See ui_screens.h and usbaudio/usb_audio.h.
 *
 * The screen shows the volume as an arc around the rim (the PC's volume slider and the knob both move it),
 * "Muted" when the PC mutes, the sample rate, where the sound goes (DAC or Bluetooth) and the connection
 * state. While a PC is connected, previous / play-pause / next buttons send media keys to the PC
 * (usb_audio_media_key(), USB HID), which control whatever player has focus there. One exception: when the PC
 * streams but this player is not playing it (stopped by an alarm, a local track...), the middle button takes
 * the PC's stream back instead. The knob has no push button, so the knob only turns the volume here.
 * Playback runs in the audio task, so leaving the screen does not stop the sound.
 * It is opened from Settings (the chevron on the USB pill; Back returns there) or by the watcher below
 * (Back goes Home).
 * Everything here runs in the LVGL task (timers and events); the USB and audio state is read through their
 * thread-safe getters and changed only through the audio engine's requests (audio_play_usb) and the media
 * key queue. */
#include <stdint.h>
#include <string.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "audio.h"
#include "output.h"
#include "usb_audio.h"

#define REFRESH_MS 200   /* screen update and watcher period */

static lv_obj_t *usb_scr;   /* to ignore stale delete events after reopening */
static screen_id_t back_to = SCREEN_HOME;   /* where Back goes: Settings when opened from there, else Home */
static lv_obj_t *volume_arc, *volume_label, *info_label, *status_label;
static lv_obj_t *prev_btn, *play_btn, *play_label, *next_btn;
static lv_timer_t *refresh_timer;

/* True while the audio engine is busy with the USB stream (loading, playing or paused) */
static bool usb_playing(void)
{
    audio_state_t as = audio_state();
    return audio_is_usb() && (as == AUDIO_PLAYING || as == AUDIO_LOADING || as == AUDIO_PAUSED);
}

/* True when the middle button should take the PC's stream (the PC streams, this player is elsewhere) rather
 * than send Play/Pause to the PC */
static bool take_stream(void)
{
    return usb_audio_status() == USB_AUDIO_STREAMING && !usb_playing();
}

/* Brings the arc, the labels and the buttons up to date */
static void refresh_cb(lv_timer_t *t)
{
    int volume = audio_volume();
    if (lv_arc_get_value(volume_arc) != volume) lv_arc_set_value(volume_arc, volume);
    if (usb_audio_muted()) lv_label_set_text(volume_label, LV_SYMBOL_MUTE " Muted");
    else lv_label_set_text_fmt(volume_label, "%d%%", volume);

    usb_audio_status_t st = usb_audio_status();
    audio_state_t as = audio_state();
    unsigned rate = usb_audio_rate();
    lv_label_set_text_fmt(info_label, "%u.%u kHz  " LV_SYMBOL_RIGHT "  %s", rate / 1000, rate % 1000 / 100,
                          output_is_bluetooth() ? LV_SYMBOL_BLUETOOTH " Bluetooth" : "Speaker");
    const char *text;
    switch (st) {
    case USB_AUDIO_OFF:       text = "Off - turn it on in Settings"; break;
    case USB_AUDIO_WAITING:   text = "Waiting for a PC..."; break;
    case USB_AUDIO_CONNECTED: text = "Connected, not playing"; break;
    default:
        /* The PC streams; the player may still have been stopped here (alarm, headphone button, a local track) */
        if (!usb_playing()) text = "PC is streaming - tap play";
        else if (as == AUDIO_PLAYING) text = "Playing from PC";
        else if (as == AUDIO_PAUSED) text = "Paused";
        else text = "Starting...";
        break;
    }
    if (strcmp(lv_label_get_text(status_label), text)) lv_label_set_text(status_label, text);

    /* Media keys need a PC that has configured the device */
    bool pc = st == USB_AUDIO_CONNECTED || st == USB_AUDIO_STREAMING;
    lv_obj_set_hidden(prev_btn, !pc);
    lv_obj_set_hidden(play_btn, !pc);
    lv_obj_set_hidden(next_btn, !pc);
    /* Pause while the PC's sound plays here; otherwise play (start the PC's player, or take its stream) */
    const char *symbol = !take_stream() && st == USB_AUDIO_STREAMING && as == AUDIO_PLAYING ? LV_SYMBOL_PAUSE
                                                                                           : LV_SYMBOL_PLAY;
    if (strcmp(lv_label_get_text(play_label), symbol)) lv_label_set_text(play_label, symbol);
}

/* Middle button: Play/Pause key to the PC; or, when the PC streams but this player plays something else (or
 * was stopped), take the PC's open stream again, replacing whatever plays. */
static void play_cb(lv_event_t *e)
{
    if (take_stream()) audio_play_usb();
    else usb_audio_media_key(USB_MEDIA_PLAY_PAUSE);
}

/* Previous / next track on the PC; the key is the button's user data */
static void key_cb(lv_event_t *e)
{
    usb_audio_media_key((usb_media_key_t)(uintptr_t)lv_event_get_user_data(e));
}

/* A round transport button at (x, y) from the centre */
static lv_obj_t *round_button(lv_obj_t *scr, int size, int x, int y, const char *symbol, lv_event_cb_t cb,
                              void *user, lv_obj_t **label_out)
{
    lv_obj_t *b = lv_button_create(scr);
    lv_obj_set_size(b, size, size);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    theme_button(b);
    lv_obj_t *label = lv_label_create(b);
    lv_label_set_text(label, symbol);
    lv_obj_center(label);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    if (label_out) *label_out = label;
    return b;
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != usb_scr) return;
    lv_timer_delete(refresh_timer);
    refresh_timer = NULL;
    usb_scr = NULL;
}

lv_obj_t *ui_usbaudio_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_set_scrollable(scr, false);
    if (refresh_timer) lv_timer_delete(refresh_timer);   /* previous screen not deleted yet */
    usb_scr = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    /* Volume around the rim, same geometry as the other player screens. Display only: the knob (while
     * playing) and the PC change the volume. */
    volume_arc = lv_arc_create(scr);
    lv_obj_set_size(volume_arc, 340, 340);
    lv_obj_center(volume_arc);
    lv_arc_set_rotation(volume_arc, 135);
    lv_arc_set_bg_angles(volume_arc, 0, 270);
    lv_arc_set_range(volume_arc, 0, 100);
    lv_arc_set_value(volume_arc, audio_volume());
    lv_obj_set_style_arc_width(volume_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(volume_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(volume_arc, lv_color_hex(0x2A1800), LV_PART_MAIN);
    lv_obj_set_style_arc_color(volume_arc, THEME_ACCENT, LV_PART_INDICATOR);
    lv_obj_remove_style(volume_arc, NULL, LV_PART_KNOB);
    lv_obj_set_clickable(volume_arc, false);   /* display only */
    lv_group_remove_obj(volume_arc);

    lv_obj_t *icon = lv_label_create(scr);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(icon, THEME_ACCENT, 0);
    lv_label_set_text(icon, LV_SYMBOL_USB);
    lv_obj_align(icon, LV_ALIGN_CENTER, 0, -110);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, THEME_DIM, 0);
    lv_label_set_text(title, "USB audio");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -76);

    volume_label = lv_label_create(scr);
    lv_obj_set_style_text_font(volume_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(volume_label, THEME_ACCENT, 0);
    lv_label_set_text(volume_label, "");
    lv_obj_align(volume_label, LV_ALIGN_CENTER, 0, -30);

    info_label = lv_label_create(scr);
    lv_obj_set_style_text_color(info_label, THEME_TEXT, 0);
    lv_label_set_text(info_label, "");
    lv_obj_align(info_label, LV_ALIGN_CENTER, 0, 6);

    status_label = lv_label_create(scr);
    lv_obj_set_style_text_color(status_label, THEME_DIM, 0);
    lv_label_set_text(status_label, "");
    lv_obj_align(status_label, LV_ALIGN_CENTER, 0, 34);

    /* Previous / play-pause / next: the middle one 52 px, the sides 44 px, all clear of the back button below
     * (top edge 110 px under the centre) and inside the volume arc */
    prev_btn = round_button(scr, 44, -66, 76, LV_SYMBOL_PREV, key_cb, (void *)(uintptr_t)USB_MEDIA_PREVIOUS, NULL);
    play_btn = round_button(scr, 52, 0, 76, LV_SYMBOL_PLAY, play_cb, NULL, &play_label);
    next_btn = round_button(scr, 44, 66, 76, LV_SYMBOL_NEXT, key_cb, (void *)(uintptr_t)USB_MEDIA_NEXT, NULL);

    ui_nav_add_back_button_to(scr, back_to);
    refresh_timer = lv_timer_create(refresh_cb, REFRESH_MS, NULL);
    refresh_cb(refresh_timer);
    return scr;
}

void ui_usbaudio_open(screen_id_t back)
{
    back_to = back;
    ui_nav_open(SCREEN_USB_AUDIO);
}

/* ---------------------------------------------------------------- watcher */

/* Opens the USB audio screen each time the audio engine starts playing the PC's stream (unless it is already
 * showing). It reacts to a new USB "track" id, so leaving the screen while the PC keeps streaming does not
 * bring it back until the next stream starts. */
static void watch_cb(lv_timer_t *t)
{
    static unsigned shown_id;
    if (!audio_is_usb()) return;
    unsigned id = audio_track(NULL, 0);
    if (id == shown_id) return;
    shown_id = id;
    if (!usb_scr) ui_usbaudio_open(SCREEN_HOME);
}

void ui_usbaudio_watch_init(void)
{
    lv_timer_create(watch_cb, REFRESH_MS, NULL);
}
