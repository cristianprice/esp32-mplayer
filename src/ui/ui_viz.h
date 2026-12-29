#pragma once
/*
 * Round spectrum visualiser for the player screens (Now Playing and the radio player): radial bars around a
 * centre disc, mirrored left/right, bass at the bottom and treble at the top, with gaps at the top (status
 * icons) and bottom (Back button). The bars come from audio/viz.h.
 *
 * The widget is one full-screen object at the back of the screen that draws in its own draw event. Tapping
 * the centre disc toggles between the visualiser and the cover art; the choice is saved in settings
 * (show_art) and shared by both player screens. While the cover is chosen (or nothing plays, or the screen is
 * off) the analysis is stopped.
 */
#include <stdbool.h>
#include "lvgl.h"

/* Called after a tap toggled the centre between visualiser and cover art */
typedef void (*ui_viz_mode_cb_t)(bool show_art, void *user);

/* Creates the visualiser on `scr`. Create it before the screen's other widgets so it stays behind them.
 * `on_mode` (may be NULL) is told when the user toggles the mode. The widget cleans up when deleted. */
lv_obj_t *ui_viz_create(lv_obj_t *scr, ui_viz_mode_cb_t on_mode, void *user);

/* True if the cover art (not the visualiser) is chosen for the centre */
bool ui_viz_show_art(void);
