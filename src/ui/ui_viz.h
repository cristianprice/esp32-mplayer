#pragma once
/*
 * Round spectrum visualiser for the player screens (Now Playing and the radio player): radial bars around a
 * centre disc, mirrored left/right, bass at the bottom and treble at the top, with gaps at the top (status
 * icons) and bottom (Back button). The bars come from audio/viz.h.
 *
 * The widget is one full-screen object at the back of the screen that draws in its own draw event. Tapping
 * the centre disc toggles between the visualiser and the cover art; the choice is saved in settings
 * (show_art) and shared by both player screens. While the cover is chosen (or nothing plays, or the screen is
 * off) the analysis is stopped. In cover mode a dim "Tap for visualiser" hint shows for a few seconds (when the
 * screen opens and after each switch), so the way back is not a secret on the radio, which has no cover.
 *
 * Geometry (pixels from the screen centre, angles clockwise from 12 o'clock), for laying out the screens:
 *
 *   r 0..100     centre disc: dark fill; text goes here (keep it inside UI_VIZ_TEXT_R)
 *   r 108..160   bar ring (bars up to r 156 plus the peak marker), only between 28 and 152 degrees on each side
 *   |angle| < 28 and > 152: bar-free gaps at the top and bottom, for the status icons, headings and Back
 *
 * Text that must never touch a bar is sized with ui_viz_text_width() (inside the disc) or ui_viz_gap_width()
 * (in the top/bottom gap), so the screens follow if the ring changes.
 */
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#define UI_VIZ_R_DISC     100   /* centre disc radius; taps inside it toggle the mode */
#define UI_VIZ_R_IN       108   /* bar base radius */
#define UI_VIZ_R_OUT      160   /* longest bar plus its peak marker */
#define UI_VIZ_ANGLE_TOP  28    /* bars start this many degrees from 12 o'clock (and end as far from 6 o'clock) */
#define UI_VIZ_TEXT_R     96    /* text stays inside this radius: the disc minus its 2 px rim and a 2 px margin */
#define UI_VIZ_HINT_Y     (-78) /* centre of the cover-mode hint line (its 16 px box: y -86..-70) */

/* Called after a tap toggled the centre between visualiser and cover art */
typedef void (*ui_viz_mode_cb_t)(bool show_art, void *user);

/* Creates the visualiser on `scr`. Create it before the screen's other widgets so it stays behind them.
 * `on_mode` (may be NULL) is told when the user toggles the mode. The widget cleans up when deleted. */
lv_obj_t *ui_viz_create(lv_obj_t *scr, ui_viz_mode_cb_t on_mode, void *user);

/* True if the cover art (not the visualiser) is chosen for the centre */
bool ui_viz_show_art(void);

/* Width of the widest horizontally centred box spanning y1..y2 (relative to the screen centre, y down) that
 * stays inside the centre disc (radius UI_VIZ_TEXT_R): 2 * sqrt(R^2 - e^2), e = the edge farther from the
 * centre. 0 if the box does not fit at all. */
int32_t ui_viz_text_width(int32_t y1, int32_t y2);

/* Width of the bar-free top (or bottom) gap at distance |y| from the centre, for a label whose edge nearest the
 * centre is at y: 2 * |y| * tan(UI_VIZ_ANGLE_TOP - 2 degrees). The 2 degrees cover the bar thickness and its
 * anti-aliasing. Only meaningful for |y| >= UI_VIZ_R_IN - 10 or so (closer in, the disc is the limit). */
int32_t ui_viz_gap_width(int32_t y);
