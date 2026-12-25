/* vt100.c -- ANSI/VT100+ terminal emulator core.  See vt100.h. */
#include "vt100.h"

/* Local mem helpers so the emulator stays freestanding (mxterm links without
 * libc.a, like the other makx clients). */
static void *memset(void *d, int v, unsigned long n)
{ unsigned char *p = d; while (n--) *p++ = (unsigned char)v; return d; }
static void *memcpy(void *d, const void *s, unsigned long n)
{ unsigned char *a = d; const unsigned char *b = s; while (n--) *a++ = *b++; return d; }

enum { VT_GROUND=0, VT_ESC, VT_CSI, VT_OSC, VT_STRING, VT_STRING_ESC, VT_CHARSET, VT_SKIP };

#define BAD_CHAR 0xFFFDu

/* ---- character widths ---------------------------------------------------- */

typedef struct { unsigned int lo, hi; } range;

static int in_ranges(const range *r, int n, unsigned int cp)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (cp < r[mid].lo) hi = mid - 1;
        else if (cp > r[mid].hi) lo = mid + 1;
        else return 1;
    }
    return 0;
}

/* Cells taken by `cp`.  The common scripts only: combining marks for the rest
 * would need the full Unicode tables, and the font can't draw them anyway. */
static int char_width(unsigned int cp)
{
    static const range zero[] = {
        {0x300,0x36F}, {0x483,0x489}, {0x591,0x5BD}, {0x610,0x61A}, {0x64B,0x65F},
        {0x200B,0x200F}, {0x202A,0x202E}, {0x2060,0x2064}, {0x20D0,0x20FF},
        {0x302A,0x302D}, {0x3099,0x309A}, {0xFE00,0xFE0F}, {0xFE20,0xFE2F},
        {0xFEFF,0xFEFF}, {0xE0001,0xE01EF}
    };
    static const range wide[] = {
        {0x1100,0x115F}, {0x231A,0x231B}, {0x2329,0x232A}, {0x23E9,0x23EC},
        {0x23F0,0x23F0}, {0x23F3,0x23F3}, {0x25FD,0x25FE}, {0x2614,0x2615},
        {0x2648,0x2653}, {0x267F,0x267F}, {0x2693,0x2693}, {0x26A1,0x26A1},
        {0x26AA,0x26AB}, {0x26BD,0x26BE}, {0x26C4,0x26C5}, {0x26CE,0x26CE},
        {0x26D4,0x26D4}, {0x26EA,0x26EA}, {0x26F2,0x26F3}, {0x26F5,0x26F5},
        {0x26FA,0x26FA}, {0x26FD,0x26FD}, {0x2705,0x2705}, {0x270A,0x270B},
        {0x2728,0x2728}, {0x274C,0x274C}, {0x274E,0x274E}, {0x2753,0x2755},
        {0x2757,0x2757}, {0x2795,0x2797}, {0x27B0,0x27B0}, {0x27BF,0x27BF},
        {0x2B1B,0x2B1C}, {0x2B50,0x2B50}, {0x2B55,0x2B55}, {0x2E80,0x303E},
        {0x3041,0x4DBF}, {0x4E00,0xA4CF}, {0xA960,0xA97F}, {0xAC00,0xD7A3},
        {0xF900,0xFAFF}, {0xFE30,0xFE6F}, {0xFF00,0xFF60}, {0xFFE0,0xFFE6},
        {0x16FE0,0x18DFF}, {0x1B000,0x1B2FF}, {0x1F004,0x1F004}, {0x1F0CF,0x1F0CF},
        {0x1F18E,0x1F18E}, {0x1F191,0x1F19A}, {0x1F200,0x1F320}, {0x1F32D,0x1F335},
        {0x1F337,0x1F37C}, {0x1F37E,0x1F393}, {0x1F3A0,0x1F3CA}, {0x1F3CF,0x1F3D3},
        {0x1F3E0,0x1F3F0}, {0x1F3F4,0x1F3F4}, {0x1F3F8,0x1F43E}, {0x1F440,0x1F440},
        {0x1F442,0x1F4FC}, {0x1F4FF,0x1F53D}, {0x1F54B,0x1F54E}, {0x1F550,0x1F567},
        {0x1F57A,0x1F57A}, {0x1F595,0x1F596}, {0x1F5A4,0x1F5A4}, {0x1F5FB,0x1F64F},
        {0x1F680,0x1F6C5}, {0x1F6CC,0x1F6CC}, {0x1F6D0,0x1F6D2}, {0x1F6D5,0x1F6D7},
        {0x1F6DC,0x1F6DF}, {0x1F6EB,0x1F6EC}, {0x1F6F4,0x1F6FC}, {0x1F7E0,0x1F7EB},
        {0x1F7F0,0x1F7F0}, {0x1F90C,0x1F93A}, {0x1F93C,0x1F945}, {0x1F947,0x1F9FF},
        {0x1FA70,0x1FAFF}, {0x20000,0x3FFFD}
    };
    if (cp < 0x300) return 1;
    if (in_ranges(zero, (int)(sizeof zero / sizeof zero[0]), cp)) return 0;
    return in_ranges(wide, (int)(sizeof wide / sizeof wide[0]), cp) ? 2 : 1;
}

/* ---- colours ------------------------------------------------------------- */

/* The nearest of the 256 colours. */
static unsigned char nearest_colour(int r, int g, int b)
{
    static const int level[6] = { 0, 95, 135, 175, 215, 255 };
    int want[3] = { r & 255, g & 255, b & 255 }, idx[3], cube = 0, grey = 0;
    for (int i = 0; i < 3; i++) {
        int v = want[i];
        idx[i] = v < 48 ? 0 : v < 115 ? 1 : (v - 35) / 40;
        cube += (v - level[idx[i]]) * (v - level[idx[i]]);
    }
    int gi = ((want[0] + want[1] + want[2]) / 3 - 3) / 10;
    if (gi < 0) gi = 0;
    if (gi > 23) gi = 23;
    for (int i = 0; i < 3; i++) grey += (want[i] - 8 - 10*gi) * (want[i] - 8 - 10*gi);
    return (unsigned char)(grey < cube ? 232 + gi : 16 + 36*idx[0] + 6*idx[1] + idx[2]);
}

/* ---- cell helpers -------------------------------------------------------- */

/* Final fg/bg for a write, applying bold (brightens 0-7) then reverse-video. */
static void cur_colours(vt_term *t, unsigned char *fg, unsigned char *bg)
{
    unsigned char f = t->cur_fg, b = t->cur_bg;
    if (t->bold && f < 8) f += 8;
    if (t->reverse) { unsigned char x = f; f = b; b = x; }
    *fg = f; *bg = b;
}
static vt_cell blank_cell(vt_term *t)
{
    vt_cell c; unsigned char f, b; cur_colours(t, &f, &b);
    c.ch = ' '; c.fg = f; c.bg = b; return c;
}
static void clear_region(vt_term *t, int r0, int c0, int r1, int c1)
{
    vt_cell bl = blank_cell(t);
    for (int r = r0; r <= r1 && r < t->rows; r++)
        for (int c = (r==r0?c0:0); c <= (r==r1?c1:t->cols-1) && c < t->cols; c++)
            t->cell[r][c] = bl;
}

/* ---- scrolling within the current region --------------------------------- */
/* Copy a primary-screen row into the scrollback ring before it is overwritten. */
static void sb_push(vt_term *t, int row)
{
    if (t->alt_active) return;                       /* alt-screen: no history */
    vt_cell bl = blank_cell(t);
    vt_cell *dst = t->sb[t->sb_head];
    for (int c = 0; c < t->cols; c++)          dst[c] = t->cell[row][c];
    for (int c = t->cols; c < VT_MAXCOLS; c++)  dst[c] = bl;
    t->sb_head = (t->sb_head + 1) % VT_SCROLLBACK;
    if (t->sb_count < VT_SCROLLBACK) t->sb_count++;
}
static void scroll_up(vt_term *t, int n)
{
    if (n < 1) return;
    /* A full-screen scroll evicts the top n rows -> save them to scrollback. */
    if (t->s_top == 0 && t->s_bot == t->rows - 1) {
        int k = n; if (k > t->rows) k = t->rows;
        for (int i = 0; i < k; i++) sb_push(t, i);
    }
    vt_cell bl = blank_cell(t);
    for (int r = t->s_top; r <= t->s_bot; r++) {
        int src = r + n;
        for (int c = 0; c < t->cols; c++)
            t->cell[r][c] = (src <= t->s_bot) ? t->cell[src][c] : bl;
    }
}
static void scroll_down(vt_term *t, int n)
{
    if (n < 1) return;
    vt_cell bl = blank_cell(t);
    for (int r = t->s_bot; r >= t->s_top; r--) {
        int src = r - n;
        for (int c = 0; c < t->cols; c++)
            t->cell[r][c] = (src >= t->s_top) ? t->cell[src][c] : bl;
    }
}

/* ---- cursor / output ----------------------------------------------------- */
static void clampc(vt_term *t)
{
    if (t->cx < 0) t->cx = 0; if (t->cx >= t->cols) t->cx = t->cols-1;
    if (t->cy < 0) t->cy = 0; if (t->cy >= t->rows) t->cy = t->rows-1;
}
static void line_feed(vt_term *t)
{
    if (t->cy == t->s_bot) scroll_up(t, 1);
    else if (t->cy < t->rows-1) t->cy++;
}
static void put_glyph(vt_term *t, unsigned int cp)
{
    int width = char_width(cp);
    if (width == 0) return;                          /* no way to combine marks */
    if (width > t->cols) width = 1;
    if (t->cx + width > t->cols) { t->cx = 0; line_feed(t); }

    unsigned char f, b; cur_colours(t, &f, &b);
    vt_cell *row = t->cell[t->cy];
    int end = t->cx + width;
    /* Half of a wide character may be left on either side. */
    if (row[t->cx].ch == VT_WIDE_REST && t->cx > 0) row[t->cx-1].ch = ' ';
    if (end < t->cols && row[end].ch == VT_WIDE_REST) row[end].ch = ' ';

    row[t->cx].ch = (unsigned short)(cp <= 0xFFFFu ? cp : BAD_CHAR);
    if (width == 2) row[t->cx+1].ch = VT_WIDE_REST;
    for (; t->cx < end; t->cx++) { row[t->cx].fg = f; row[t->cx].bg = b; }
}

/* ESC ( 0: ASCII letters stand for lines.  Programs without UTF-8 use it. */
static unsigned int line_drawing(unsigned char b)
{
    static const unsigned short set[] = {            /* from '`' to '~' */
        0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1,
        0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C, 0x2500,
        0x2500, 0x2500, 0x2500, 0x2500, 0x251C, 0x2524, 0x2534, 0x252C,
        0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7
    };
    return b >= '`' && b <= '~' ? set[b - '`'] : b;
}

/* ---- init / resize ------------------------------------------------------- */
void vt_init(vt_term *t, int cols, int rows)
{
    memset(t, 0, sizeof(*t));
    if (cols < 1) cols = 1; if (cols > VT_MAXCOLS) cols = VT_MAXCOLS;
    if (rows < 1) rows = 1; if (rows > VT_MAXROWS) rows = VT_MAXROWS;
    t->cols = cols; t->rows = rows;
    t->cur_fg = 7; t->cur_bg = 0;
    t->s_top = 0; t->s_bot = rows-1;
    t->cursor_visible = 1;
    vt_cell bl = blank_cell(t);
    for (int r = 0; r < rows; r++) for (int c = 0; c < cols; c++) t->cell[r][c] = bl;
}
void vt_resize(vt_term *t, int cols, int rows)
{
    if (cols < 1) cols = 1; if (cols > VT_MAXCOLS) cols = VT_MAXCOLS;
    if (rows < 1) rows = 1; if (rows > VT_MAXROWS) rows = VT_MAXROWS;
    /* Blank any newly-exposed cells; keep existing content in place. */
    vt_cell bl = blank_cell(t);
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++)
            if (r >= t->rows || c >= t->cols) t->cell[r][c] = bl;
    t->cols = cols; t->rows = rows;
    t->s_top = 0; t->s_bot = rows-1;        /* reset scroll region on resize */
    clampc(t);
}

/* ---- CSI dispatch -------------------------------------------------------- */
static int pget(vt_term *t, int i, int def)       /* param i, 0/absent -> def */
{
    int v = (i < t->nparam) ? t->params[i] : 0;
    return v ? v : def;
}
static void csi_dispatch(vt_term *t, unsigned char f)
{
    int n;
    if (t->priv && f != 'h' && f != 'l') return;     /* queries, key modes: none kept */
    switch (f) {
    case 'A': t->cy -= pget(t,0,1); if (t->cy < t->s_top) t->cy = t->s_top; break;
    case 'B': t->cy += pget(t,0,1); if (t->cy > t->s_bot) t->cy = t->s_bot; break;
    case 'C': t->cx += pget(t,0,1); if (t->cx > t->cols-1) t->cx = t->cols-1; break;
    case 'D': t->cx -= pget(t,0,1); if (t->cx < 0) t->cx = 0; break;
    case 'E': t->cy += pget(t,0,1); t->cx = 0; clampc(t); break;
    case 'F': t->cy -= pget(t,0,1); t->cx = 0; clampc(t); break;
    case 'G': case '`': t->cx = pget(t,0,1)-1; clampc(t); break;
    case 'd': t->cy = pget(t,0,1)-1; clampc(t); break;
    case 'H': case 'f':
        t->cy = pget(t,0,1)-1; t->cx = pget(t,1,1)-1; clampc(t); break;
    case 'J': {                                   /* ED */
        int m = (0 < t->nparam) ? t->params[0] : 0;
        if (m == 0)      clear_region(t, t->cy, t->cx, t->rows-1, t->cols-1);
        else if (m == 1) clear_region(t, 0, 0, t->cy, t->cx);
        else             clear_region(t, 0, 0, t->rows-1, t->cols-1);
        break; }
    case 'K': {                                   /* EL */
        int m = (0 < t->nparam) ? t->params[0] : 0;
        if (m == 0)      clear_region(t, t->cy, t->cx, t->cy, t->cols-1);
        else if (m == 1) clear_region(t, t->cy, 0, t->cy, t->cx);
        else             clear_region(t, t->cy, 0, t->cy, t->cols-1);
        break; }
    case 'S': scroll_up(t, pget(t,0,1)); break;
    case 'T': scroll_down(t, pget(t,0,1)); break;
    case 'L': {                                   /* IL: insert lines at cy */
        if (t->cy < t->s_top || t->cy > t->s_bot) break;
        n = pget(t,0,1);
        for (int i = 0; i < n; i++) {
            for (int r = t->s_bot; r > t->cy; r--)
                memcpy(t->cell[r], t->cell[r-1], sizeof(vt_cell)*t->cols);
            vt_cell bl = blank_cell(t);
            for (int c = 0; c < t->cols; c++) t->cell[t->cy][c] = bl;
        }
        break; }
    case 'M': {                                   /* DL: delete lines at cy */
        if (t->cy < t->s_top || t->cy > t->s_bot) break;
        n = pget(t,0,1);
        for (int i = 0; i < n; i++) {
            for (int r = t->cy; r < t->s_bot; r++)
                memcpy(t->cell[r], t->cell[r+1], sizeof(vt_cell)*t->cols);
            vt_cell bl = blank_cell(t);
            for (int c = 0; c < t->cols; c++) t->cell[t->s_bot][c] = bl;
        }
        break; }
    case '@': {                                   /* ICH: insert blanks */
        n = pget(t,0,1); vt_cell bl = blank_cell(t);
        for (int c = t->cols-1; c >= t->cx; c--)
            t->cell[t->cy][c] = (c-n >= t->cx) ? t->cell[t->cy][c-n] : bl;
        break; }
    case 'P': {                                   /* DCH: delete chars */
        n = pget(t,0,1); vt_cell bl = blank_cell(t);
        for (int c = t->cx; c < t->cols; c++)
            t->cell[t->cy][c] = (c+n < t->cols) ? t->cell[t->cy][c+n] : bl;
        break; }
    case 'X': {                                   /* ECH: erase chars */
        n = pget(t,0,1);
        clear_region(t, t->cy, t->cx, t->cy, t->cx+n-1 < t->cols ? t->cx+n-1 : t->cols-1);
        break; }
    case 'r':                                     /* DECSTBM scroll region */
        t->s_top = pget(t,0,1)-1;
        t->s_bot = pget(t,1,t->rows)-1;
        if (t->s_top < 0) t->s_top = 0;
        if (t->s_bot > t->rows-1) t->s_bot = t->rows-1;
        if (t->s_top >= t->s_bot) { t->s_top = 0; t->s_bot = t->rows-1; }
        t->cx = 0; t->cy = t->s_top;
        break;
    case 'h': case 'l': {                          /* DECSET/RST (private) */
        int set = (f == 'h');
        if (t->priv != '?') break;
        for (int i = 0; i < t->nparam; i++) {
            int m = t->params[i];
            if (m == 25) t->cursor_visible = set;
            else if (m == 1049) {                  /* alt-screen */
                if (set && !t->alt_active) {
                    memcpy(t->alt_save, t->cell, sizeof(t->cell));
                    t->alt_cx = t->cx; t->alt_cy = t->cy;
                    t->alt_active = 1;
                    clear_region(t, 0, 0, t->rows-1, t->cols-1);
                    t->cx = t->cy = 0;
                } else if (!set && t->alt_active) {
                    memcpy(t->cell, t->alt_save, sizeof(t->cell));
                    t->cx = t->alt_cx; t->cy = t->alt_cy;
                    t->alt_active = 0;
                }
            }
        }
        break; }
    case 'm': {                                    /* SGR */
        if (t->nparam == 0) { t->cur_fg = 7; t->cur_bg = 0; t->bold = t->reverse = 0; break; }
        for (int i = 0; i < t->nparam; i++) {
            int p = t->params[i];
            if (p == 0)              { t->cur_fg = 7; t->cur_bg = 0; t->bold = t->reverse = 0; }
            else if (p == 1)         t->bold = 1;
            else if (p == 22)        t->bold = 0;
            else if (p == 7)         t->reverse = 1;
            else if (p == 27)        t->reverse = 0;
            else if (p >= 30 && p <= 37)   t->cur_fg = (unsigned char)(p-30);
            else if (p == 39)        t->cur_fg = 7;
            else if (p == 38 || p == 48) {         /* ;5;index or ;2;r;g;b */
                int left = t->nparam - i - 1, c = -1;
                if (left >= 2 && t->params[i+1] == 5) {
                    c = t->params[i+2] & 255; i += 2;
                } else if (left >= 4 && t->params[i+1] == 2) {
                    c = nearest_colour(t->params[i+2], t->params[i+3], t->params[i+4]); i += 4;
                } else {
                    break;                         /* the rest can't be told apart */
                }
                if (p == 38) t->cur_fg = (unsigned char)c; else t->cur_bg = (unsigned char)c;
            }
            else if (p >= 40 && p <= 47)   t->cur_bg = (unsigned char)(p-40);
            else if (p == 49)        t->cur_bg = 0;
            else if (p >= 90 && p <= 97)   t->cur_fg = (unsigned char)(p-90+8);
            else if (p >= 100 && p <= 107) t->cur_bg = (unsigned char)(p-100+8);
        }
        break; }
    default: break;                                /* swallow unknown */
    }
}

/* ---- byte feed ----------------------------------------------------------- */
void vt_putc(vt_term *t, unsigned char b)
{
    switch (t->state) {
    case VT_ESC:
        switch (b) {
        case '[': t->state = VT_CSI; t->nparam = 0; t->priv = 0;
                  for (int i = 0; i < VT_MAXPARAM; i++) t->params[i] = 0; return;
        case ']': t->state = VT_OSC; return;
        case 'P': case 'X': case '^': case '_':                /* DCS, SOS, PM, APC */
                  t->state = VT_STRING; return;
        case '7': t->saved_cx = t->cx; t->saved_cy = t->cy; t->state = VT_GROUND; return;
        case '8': t->cx = t->saved_cx; t->cy = t->saved_cy; clampc(t); t->state = VT_GROUND; return;
        case 'M': if (t->cy == t->s_top) scroll_down(t,1); else if (t->cy>0) t->cy--;
                  t->state = VT_GROUND; return;
        case 'c': vt_init(t, t->cols, t->rows); return;        /* RIS */
        case '(': case ')': case '*': case '+': case '#': case '%':
                  t->g_sel = b - '('; t->state = VT_CHARSET; return;
        case 0x1B: return;
        default:  t->state = VT_GROUND; return;
        }
    case VT_CHARSET:                                           /* G2 and G3 are not kept */
        if (t->g_sel == 0 || t->g_sel == 1) t->g[t->g_sel] = (b == '0');
        t->state = VT_GROUND; return;
    case VT_SKIP:
        if (--t->skip <= 0) t->state = VT_GROUND;
        return;
    case VT_CSI:
        if (b == 0x1B) { t->state = VT_ESC; return; }
        if (b >= '<' && b <= '?') { t->priv = b; return; }
        if (b == ':') b = ';';                                 /* 38:5:n */
        if (b >= '0' && b <= '9') {
            int i = t->nparam ? t->nparam-1 : 0;
            if (t->params[i] < 10000) t->params[i] = t->params[i]*10 + (b-'0');
            if (!t->nparam) t->nparam = 1;
            return;
        }
        if (b == ';') {
            if (!t->nparam) t->nparam = 1;
            if (t->nparam < VT_MAXPARAM) t->nparam++;
            return;
        }
        if (b >= 0x40 && b <= 0x7E) { csi_dispatch(t, b); t->state = VT_GROUND; return; }
        return;                                                /* intermediates: ignore */
    case VT_OSC:
        /* TERM=linux has two that end by themselves: reset and set the palette. */
        if (b == 'R') { t->state = VT_GROUND; return; }
        if (b == 'P') { t->state = VT_SKIP; t->skip = 7; return; }
        t->state = VT_STRING;
        /* fall through */
    case VT_STRING:
        if (b == 0x07) t->state = VT_GROUND;                   /* BEL terminates */
        else if (b == 0x1B) t->state = VT_STRING_ESC;          /* maybe ST (ESC \) */
        return;
    case VT_STRING_ESC:
        t->state = VT_GROUND;
        if (b == '\\') return;                                 /* ST */
        t->state = VT_ESC; vt_putc(t, b); return;              /* a new sequence */
    default: break;                                            /* VT_GROUND below */
    }

    /* GROUND */
    if (t->u8_left && (b & 0xC0) != 0x80) {                    /* cut short */
        t->u8_left = 0;
        put_glyph(t, BAD_CHAR);
    }
    if (b == 0x1B) { t->state = VT_ESC; return; }
    if (b < 0x20) {                                            /* C0 controls */
        switch (b) {
        /* Down only: the pty has put a '\r' before it, unless the program turned
         * that off because it means exactly this. */
        case '\n': case 0x0B: case 0x0C: line_feed(t); break;
        case 0x0E: t->shift = 1; break;                        /* SO, SI: use G1, G0 */
        case 0x0F: t->shift = 0; break;
        case '\r': t->cx = 0; break;
        case '\b': if (t->cx > 0) t->cx--; break;
        case '\t': t->cx = (t->cx + 8) & ~7; if (t->cx > t->cols-1) t->cx = t->cols-1; break;
        case 0x07: break;                                      /* BEL: no-op */
        default: break;
        }
        return;
    }

    if (b < 0x7F) { put_glyph(t, t->g[t->shift] ? line_drawing(b) : b); return; }
    if (b == 0x7F) return;                                     /* DEL: no-op */

    if ((b & 0xC0) == 0x80) {                                  /* continuation */
        if (!t->u8_left) { put_glyph(t, BAD_CHAR); return; }
        t->u8_cp = (t->u8_cp << 6) | (b & 0x3Fu);
        if (--t->u8_left == 0) {
            unsigned int cp = t->u8_cp;
            int bad = cp < t->u8_min || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu);
            if (cp >= 0x80u && cp < 0xA0u) return;             /* C1 controls */
            put_glyph(t, bad ? BAD_CHAR : cp);
        }
        return;
    }
    if ((b & 0xE0) == 0xC0)      { t->u8_cp = b & 0x1F; t->u8_left = 1; t->u8_min = 0x80; }
    else if ((b & 0xF0) == 0xE0) { t->u8_cp = b & 0x0F; t->u8_left = 2; t->u8_min = 0x800; }
    else if ((b & 0xF8) == 0xF0) { t->u8_cp = b & 0x07; t->u8_left = 3; t->u8_min = 0x10000; }
    else put_glyph(t, BAD_CHAR);                               /* invalid lead */
}
