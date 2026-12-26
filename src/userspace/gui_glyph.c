/* gui_glyph.c -- see gui_glyph.h.  Freestanding; no libc. */
#include "gui_glyph.h"
#include "font8x8_ext.h"

#define COUNT(a) ((int)(sizeof (a) / sizeof (a)[0]))
#define MISSING 0xFFFDu

static const unsigned char *symbol(unsigned int cp)
{
    int lo = 0, hi = COUNT(FONT_SYMBOL) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (FONT_SYMBOL[mid].cp == cp) return FONT_SYMBOL[mid].row;
        if (FONT_SYMBOL[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

static unsigned int alias(unsigned int cp)
{
    int lo = 0, hi = COUNT(FONT_ALIAS) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (FONT_ALIAS[mid][0] == cp) return FONT_ALIAS[mid][1];
        if (FONT_ALIAS[mid][0] < cp) lo = mid + 1; else hi = mid - 1;
    }
    return cp;
}

/* Braille patterns, which progress spinners use: eight dots, one bit each. */
static void braille(gfx_surface *s, int x, int y, unsigned int dots, gfx_u32 fg)
{
    static const unsigned char at[8][2] = {
        {1,0}, {1,2}, {1,4}, {5,0}, {5,2}, {5,4}, {1,6}, {5,6}
    };
    for (int i = 0; i < 8; i++)
        if (dots & (1u << i)) gfx_fill(s, x + at[i][0], y + at[i][1], 2, 1, fg);
}

int gfx_glyph(gfx_surface *s, int x, int y, unsigned int cp, gfx_u32 fg)
{
    const unsigned char *g;
    int found = 1;

    cp = alias(cp);
    if (cp < 0x80) { gfx_char(s, x, y, (unsigned char)cp, fg); return 1; }
    if (cp >= 0x2800 && cp <= 0x28FF) { braille(s, x, y, cp - 0x2800, fg); return 1; }

    if (cp >= 0xA0 && cp <= 0xFF)                    g = FONT_LATIN[cp - 0xA0];
    else if (cp >= 0x390 && cp - 0x390 < (unsigned)COUNT(FONT_GREEK)) g = FONT_GREEK[cp - 0x390];
    else if (cp >= 0x2500 && cp <= 0x257F)           g = FONT_BOX[cp - 0x2500];
    else if (cp >= 0x2580 && cp <= 0x259F)           g = FONT_BLOCK[cp - 0x2580];
    else                                             g = symbol(cp);
    if (!g) { g = symbol(MISSING); found = 0; }

    for (int row = 0; row < 8; row++)
        for (int col = 0; col < 8; col++)
            if (g[row] & (1u << col)) gfx_px(s, x + col, y + row, fg);
    return found;
}
