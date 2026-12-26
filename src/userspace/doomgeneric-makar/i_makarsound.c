/* i_makarsound.c -- Doom's sound effects and music on Makar's /dev/dsp.
 *
 * Each has its own stream, which the kernel mixes: effects are written just ahead
 * of being heard so that a shot is not late, music as far ahead as the kernel takes
 * so that a slow frame does not interrupt it.  Everything happens in the once-a-frame
 * update; nothing here waits.
 */
#include "syscall.h"
#include "string.h"
#include "fm_music.h"
#include <makar_sound.h>

#include "deh_str.h"
#include "i_sound.h"
#include "m_misc.h"
#include "w_wad.h"
#include "z_zone.h"

#define RATE       48000
#define CHANNELS   16                   /* Doom uses 8 unless told otherwise */
#define PIECE      256                  /* frames made at a time */
#define SFX_AHEAD  (RATE * 80 / 1000 * 4)   /* bytes, including the card's 32 ms */

/* i_sound.c puts these into the config file for its SDL module. */
int use_libsamplerate = 0;
float libsamplerate_scale = 1.0f;

static snddevice_t s_devices[] = {
    SNDDEVICE_SB, SNDDEVICE_PAS, SNDDEVICE_GUS, SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS, SNDDEVICE_AWE32,
};

static int open_dsp(void)
{
    int fd = sys_open("/dev/dsp", O_WRONLY | O_NONBLOCK);
    int rate = RATE, channels = 2, format = AFMT_S16_LE;
    if (fd < 0) return -1;
    sys_fcntl(fd, F_SETFD, FD_CLOEXEC);
    sys_ioctl(fd, SNDCTL_DSP_SETFMT, (long)&format);
    sys_ioctl(fd, SNDCTL_DSP_CHANNELS, (long)&channels);
    sys_ioctl(fd, SNDCTL_DSP_SPEED, (long)&rate);
    return fd;
}

static void close_dsp(int *fd)
{
    if (*fd < 0) return;
    sys_ioctl(*fd, SNDCTL_DSP_RESET, 0);
    sys_close(*fd);
    *fd = -1;
}

static short clip(int v)
{
    return (short)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

/* ---- effects --------------------------------------------------------------- */

typedef struct {
    int lump;
    const unsigned char *data;          /* 8-bit unsigned; NULL = silent */
    unsigned int len, pos, frac, step;  /* samples; the last two 16.16 */
    int left, right;                    /* 0-254 */
} voice_t;

static voice_t s_ch[CHANNELS];
static int s_sfx = -1;
static boolean s_prefix;

static boolean sfx_init(boolean use_sfx_prefix)
{
    s_prefix = use_sfx_prefix;
    s_sfx = open_dsp();
    return s_sfx >= 0;
}

static void sfx_shutdown(void) { close_dsp(&s_sfx); }

static int find_lump(sfxinfo_t *sfx)            /* -1 if the WAD lacks it */
{
    char name[9];
    if (sfx->link) sfx = sfx->link;
    M_snprintf(name, sizeof(name), s_prefix ? "ds%s" : "%s", DEH_String(sfx->name));
    return W_CheckNumForName(name);
}

static int sfx_lump(sfxinfo_t *sfx)
{
    int lump = find_lump(sfx);
    return lump < 0 ? 0 : lump;                 /* lump 0 is no sound: not started */
}

static void sfx_stop(int ch)
{
    if (ch < 0 || ch >= CHANNELS || !s_ch[ch].data) return;
    s_ch[ch].data = NULL;
    for (int i = 0; i < CHANNELS; i++)
        if (s_ch[i].data && s_ch[i].lump == s_ch[ch].lump) return;
    W_ReleaseLumpNum(s_ch[ch].lump);
}

static void sfx_params(int ch, int vol, int sep)
{
    if (ch < 0 || ch >= CHANNELS) return;
    s_ch[ch].left = (254 - sep) * vol / 127;
    s_ch[ch].right = sep * vol / 127;
}

static int sfx_start(sfxinfo_t *sfx, int ch, int vol, int sep)
{
    if (ch < 0 || ch >= CHANNELS) return -1;
    sfx_stop(ch);

    /* Type 3, rate, count; then 16 samples of padding at either end. */
    int size = W_LumpLength(sfx->lumpnum);
    const unsigned char *p = W_CacheLumpNum(sfx->lumpnum, PU_STATIC);
    unsigned int len = size < 8 ? 0 : p[4] | p[5] << 8 | p[6] << 16 | (unsigned int)p[7] << 24;
    unsigned int rate = size < 8 ? 0 : p[2] | p[3] << 8;
    voice_t *c = &s_ch[ch];
    c->lump = sfx->lumpnum;
    c->data = p + 8 + 16;
    if (size < 8 || p[0] != 3 || p[1] != 0 || len > (unsigned int)size - 8 || len <= 48 || !rate) {
        sfx_stop(ch);
        return -1;
    }
    c->len = len - 32;
    c->pos = c->frac = 0;
    c->step = (rate << 16) / RATE;
    sfx_params(ch, vol, sep);
    return ch;
}

static boolean sfx_playing(int ch)
{
    return ch >= 0 && ch < CHANNELS && s_ch[ch].data != NULL;
}

static void sfx_mix(int *out)
{
    memset(out, 0, PIECE * 2 * sizeof(int));
    for (int i = 0; i < CHANNELS; i++) {
        voice_t *c = &s_ch[i];
        for (int n = 0; c->data && n < PIECE; n++) {
            int a = c->data[c->pos] - 128;
            int b = c->pos + 1 < c->len ? c->data[c->pos + 1] - 128 : 0;
            int v = a * 256 + (b - a) * (int)(c->frac >> 8);
            out[n * 2]     += v * c->left >> 8;
            out[n * 2 + 1] += v * c->right >> 8;
            c->frac += c->step;
            c->pos += c->frac >> 16;
            c->frac &= 0xFFFF;
            if (c->pos >= c->len) sfx_stop(i);
        }
    }
}

static void sfx_update(void)
{
    static int mix[PIECE * 2];
    static short pcm[PIECE * 2];
    int ahead = 0;
    if (s_sfx < 0 || sys_ioctl(s_sfx, SNDCTL_DSP_GETODELAY, (long)&ahead) < 0) return;
    for (; ahead < SFX_AHEAD; ahead += (int)sizeof(pcm)) {
        int any = 0;
        for (int i = 0; i < CHANNELS; i++) any |= s_ch[i].data != NULL;
        if (!any) return;
        sfx_mix(mix);
        for (int i = 0; i < PIECE * 2; i++) pcm[i] = clip(mix[i]);
        sys_write(s_sfx, (char *)pcm, sizeof(pcm));
    }
}

static void sfx_cache(sfxinfo_t *sounds, int n)
{
    for (int i = 0; i < n; i++)
        sounds[i].lumpnum = find_lump(&sounds[i]);
}

sound_module_t DG_sound_module = {
    s_devices, sizeof(s_devices) / sizeof(s_devices[0]),
    sfx_init, sfx_shutdown, sfx_lump, sfx_update, sfx_params, sfx_start, sfx_stop,
    sfx_playing, sfx_cache,
};

/* ---- music ------------------------------------------------------------------ */

static int s_music = -1, s_volume = 127, s_paused, s_song_len;

static boolean music_init(void)
{
    int lump = W_CheckNumForName("GENMIDI");
    if (lump < 0 || fm_init(W_CacheLumpNum(lump, PU_STATIC), W_LumpLength(lump), RATE) < 0)
        return false;
    s_music = open_dsp();
    return s_music >= 0;
}

static void music_shutdown(void) { close_dsp(&s_music); }
static void music_volume(int v)  { s_volume = v; }
static void music_pause(void)    { s_paused = 1; }
static void music_resume(void)   { s_paused = 0; }
static boolean music_playing(void) { return fm_playing() != 0; }

/* The lump stays in memory until Doom stops the song. */
static void *music_register(void *data, int len)
{
    s_song_len = len;
    return data;
}

static void music_unregister(void *song) { (void)song; }

static void music_play(void *song, boolean looping)
{
    s_paused = 0;
    if (s_music >= 0 && song) fm_play(song, s_song_len, looping);
}

static void music_poll(void)
{
    static int mix[PIECE * 2];
    static short pcm[PIECE * 2];
    audio_buf_info room;
    if (s_music < 0 || s_paused || sys_ioctl(s_music, SNDCTL_DSP_GETOSPACE, (long)&room) < 0)
        return;
    for (; room.bytes >= (int)sizeof(pcm) && fm_playing(); room.bytes -= (int)sizeof(pcm)) {
        fm_render(mix, PIECE);
        for (int i = 0; i < PIECE * 2; i++) pcm[i] = clip(mix[i] * s_volume / 128);
        sys_write(s_music, (char *)pcm, sizeof(pcm));
    }
}

music_module_t DG_music_module = {
    s_devices, sizeof(s_devices) / sizeof(s_devices[0]),
    music_init, music_shutdown, music_volume, music_pause, music_resume,
    music_register, music_unregister, music_play, fm_stop, music_playing, music_poll,
};
