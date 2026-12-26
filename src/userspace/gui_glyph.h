#ifndef GUI_GLYPH_H
#define GUI_GLYPH_H

#include "gui_gfx.h"

/* Draw code point `cp` in the 8x8 cell at (x,y).  A character the font lacks is
 * drawn as an empty box.  Returns 0 in that case, else 1. */
int gfx_glyph(gfx_surface *s, int x, int y, unsigned int cp, gfx_u32 fg);

#endif /* GUI_GLYPH_H */
