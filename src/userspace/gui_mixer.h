/* gui_mixer.h -- the volume controls, for the desktop's tray and for Settings. */
#ifndef GUI_MIXER_H
#define GUI_MIXER_H

#include "gui_ui.h"

/* Volume 0-100 and mute of everything.  -1 without a sound card. */
int  mixer_get(int *volume, int *muted);
void mixer_set(int volume, int muted);

/* Master volume, mute, and a slider for each program with sound open. */
int  mixer_height(void);
void mixer_panel(ui_ctx *c, gfx_surface *s, int x, int y, int w);

/* A speaker, 16 x 12. */
void mixer_icon(gfx_surface *s, int x, int y, int volume, int muted);

#endif
