/* gui_mixer.c -- see gui_mixer.h.  Everything goes through /dev/mixer. */
#include "gui_mixer.h"
#include "syscall.h"
#include <makar_sound.h>

#define ROW      30
#define NAME_W   88
#define VALUE_W  36
#define PROGRAMS 8

static int device(void)
{
    static int fd = -1;
    if (fd < 0 && (fd = sys_open("/dev/mixer", O_RDWR)) >= 0)
        sys_fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

int mixer_get(int *volume, int *muted)
{
    int v = 0;
    if (sys_ioctl(device(), SOUND_MIXER_READ_VOLUME, (long)&v) < 0) return -1;
    sys_ioctl(device(), SOUND_MIXER_READ_MUTE, (long)muted);
    *volume = v & 0xFF;
    return 0;
}

void mixer_set(int volume, int muted)
{
    int v = volume | volume << 8;
    sys_ioctl(device(), SOUND_MIXER_WRITE_VOLUME, (long)&v);
    sys_ioctl(device(), SOUND_MIXER_WRITE_MUTE, (long)&muted);
}

/* The programs with sound open, each once: Doom has a stream for its music. */
static int programs(sound_stream_t *out)
{
    int n = 0;
    sound_stream_t st;
    for (st.index = 0; n < PROGRAMS && sys_ioctl(device(), SOUND_MIXER_GET_STREAM, (long)&st) == 0; st.index++) {
        int seen = 0;
        for (int i = 0; i < n; i++) seen |= out[i].pid == st.pid;
        if (st.pid && !seen) out[n++] = st;
    }
    return n;
}

int mixer_height(void)
{
    sound_stream_t p[PROGRAMS];
    int n = programs(p);
    return ROW * (2 + (n ? n : 1));
}

/* Name, slider, value.  1 when moved. */
static int row(ui_ctx *c, gfx_surface *s, int x, int y, int w, const char *name, int *v)
{
    char num[8];
    int n = 0, moved;
    gfx_str_clip(s, x, y + 6, name, UI_COL_TEXT, x + NAME_W - 8);
    moved = ui_slider(c, s, x + NAME_W, y, w - NAME_W - VALUE_W, 20, v, 0, 100);
    if (*v >= 100) num[n++] = (char)('0' + *v / 100);
    if (*v >= 10)  num[n++] = (char)('0' + *v / 10 % 10);
    num[n++] = (char)('0' + *v % 10);
    num[n] = 0;
    gfx_str(s, x + w - n * 8, y + 6, num, UI_COL_MUTED);
    return moved;
}

void mixer_panel(ui_ctx *c, gfx_surface *s, int x, int y, int w)
{
    int volume, muted;
    if (mixer_get(&volume, &muted) < 0) {
        gfx_str(s, x, y + 6, "No sound card found.", UI_COL_MUTED);
        return;
    }
    if (row(c, s, x, y, w, "Volume", &volume)) mixer_set(volume, 0);
    gfx_str(s, x, y + ROW + 6, "Mute", UI_COL_TEXT);
    if (ui_toggle(c, s, x + NAME_W, y + ROW, &muted)) mixer_set(volume, muted);
    y += ROW * 2;

    sound_stream_t p[PROGRAMS];
    int n = programs(p);
    if (!n) gfx_str(s, x, y + 6, "No program is using sound.", UI_COL_MUTED);
    for (int i = 0; i < n; i++, y += ROW) {
        char name[sizeof p[i].name + 1];
        int k = 0;
        for (; k < (int)sizeof p[i].name && p[i].name[k] && p[i].name[k] != '.'; k++) name[k] = p[i].name[k];
        name[k] = 0;
        if (row(c, s, x, y, w, name, &p[i].volume))
            sys_ioctl(device(), SOUND_MIXER_SET_STREAM, (long)&p[i]);
    }
}

void mixer_icon(gfx_surface *s, int x, int y, int volume, int muted)
{
    gfx_u32 on = UI_COL_TEXT, off = GFX_RGB(0x55, 0x60, 0x70), red = GFX_RGB(0xe0, 0x40, 0x30);
    gfx_fill(s, x, y + 4, 3, 4, on);
    for (int i = 0; i < 4; i++) gfx_fill(s, x + 3 + i, y + 3 - i + (i == 3), 1, 6 + i * 2 - (i == 3) * 2, on);
    if (muted) {
        for (int k = 0; k < 6; k++) { gfx_px(s, x + 9 + k, y + 3 + k, red); gfx_px(s, x + 14 - k, y + 3 + k, red); }
        return;
    }
    for (int i = 0; i < 3; i++)
        gfx_fill(s, x + 9 + i * 3, y + 4 - i * 2, 1, 4 + i * 4, volume > i * 33 ? on : off);
}
