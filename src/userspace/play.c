/*
 * play.elf - play WAV files, or set the volume.
 *
 *   play [-v 0-100] [file.wav ...]      -v alone shows it
 *   play -t                             a test tone, left then right
 */
#include "syscall.h"
#include "string.h"
#include <makar_sound.h>

static void put_s(const char *s) { sys_write(1, s, strlen(s)); }

static void put_n(unsigned int v)
{
    char b[12];
    int i = sizeof(b);
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    sys_write(1, b + i, sizeof(b) - (unsigned int)i);
}

static unsigned int le(const unsigned char *p, int n)
{
    unsigned int v = 0;
    while (n--) v = v << 8 | p[n];
    return v;
}

static int fail(const char *file, const char *why)
{
    put_s("play: "); put_s(file); put_s(": "); put_s(why);
    put_s("\n");
    return 1;
}

static int read_all(int fd, unsigned char *p, unsigned int n)
{
    unsigned int got = 0;
    while (got < n) {
        long r = sys_read(fd, (char *)p + got, n - got);
        if (r <= 0) return -1;
        got += (unsigned int)r;
    }
    return 0;
}

static int play(const char *file)
{
    static unsigned char buf[16384];
    unsigned int len = 0;
    int rate = 0, channels = 0, bits = 0;
    int fd = sys_open(file, O_RDONLY);
    if (fd < 0) return fail(file, "cannot open");
    if (read_all(fd, buf, 12) || memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4))
        return fail(file, "not a WAV file");

    /* Chunks up to the samples; each is padded to an even length. */
    while (read_all(fd, buf, 8) == 0) {
        int data = memcmp(buf, "data", 4) == 0, fmt = memcmp(buf, "fmt ", 4) == 0;
        len = le(buf + 4, 4);
        if (data) break;
        if (fmt && len >= 16) {
            if (read_all(fd, buf, 16)) break;
            /* 0xFFFE is the longer header; what it holds is nearly always PCM. */
            if (le(buf, 2) != 1 && le(buf, 2) != 0xFFFE) return fail(file, "compressed");
            channels = (int)le(buf + 2, 2);
            rate = (int)le(buf + 4, 4);
            bits = (int)le(buf + 14, 2);
            len -= 16;
        }
        if (sys_lseek(fd, (long)(len + (len & 1)), SEEK_CUR) < 0) break;
        len = 0;
    }
    if (!rate || !len) return fail(file, "no sound in it");
    if ((bits != 8 && bits != 16) || channels < 1 || channels > 2)
        return fail(file, "only 8 or 16 bits, mono or stereo");

    int dsp = sys_open("/dev/dsp", O_WRONLY);
    if (dsp < 0) return fail(file, "no sound card, or too many programs use it");
    int format = bits == 8 ? AFMT_U8 : AFMT_S16_LE;
    sys_ioctl(dsp, SNDCTL_DSP_SETFMT, (long)&format);
    sys_ioctl(dsp, SNDCTL_DSP_CHANNELS, (long)&channels);
    sys_ioctl(dsp, SNDCTL_DSP_SPEED, (long)&rate);

    while (len) {
        long n = sys_read(fd, (char *)buf, len < sizeof(buf) ? len : sizeof(buf));
        if (n <= 0 || sys_write(dsp, (char *)buf, (unsigned int)n) < 0) break;
        len -= (unsigned int)n;
    }
    sys_ioctl(dsp, SNDCTL_DSP_SYNC, 0);
    sys_close(dsp);
    sys_close(fd);
    return 0;
}

/* Half a second of 440 Hz on each side. */
static int tone(void)
{
    enum { RATE = 22050 };
    static short pcm[RATE][2];
    int dsp = sys_open("/dev/dsp", O_WRONLY);
    if (dsp < 0) { put_s("play: no sound card\n"); return 1; }
    int format = AFMT_S16_LE, channels = 2, rate = RATE;
    sys_ioctl(dsp, SNDCTL_DSP_SETFMT, (long)&format);
    sys_ioctl(dsp, SNDCTL_DSP_CHANNELS, (long)&channels);
    sys_ioctl(dsp, SNDCTL_DSP_SPEED, (long)&rate);
    for (int i = 0; i < RATE; i++) {
        /* A parabola for each half wave, close enough to a sine. */
        int t = i * 440 % RATE * 512 / RATE, h = t % 256;
        int v = h * (256 - h) / 2;
        pcm[i][i >= RATE / 2] = (short)(t < 256 ? v : -v);
    }
    long n = sys_write(dsp, (char *)pcm, sizeof(pcm));
    int rc = sys_ioctl(dsp, SNDCTL_DSP_SYNC, 0);
    sys_close(dsp);
    return n != (long)sizeof(pcm) || rc != 0;
}

int main(int argc, char **argv)
{
    int i = 1, rc = 0;
    if (argc == 2 && !strcmp(argv[1], "-t")) return tone();
    if (argc > 1 && !strcmp(argv[1], "-v")) {
        int mixer = sys_open("/dev/mixer", O_RDWR), v = 0;
        if (mixer < 0) { put_s("play: no sound card\n"); return 1; }
        i = 2;
        if (argc > 2 && argv[2][0] >= '0' && argv[2][0] <= '9') {
            for (const char *p = argv[2]; *p >= '0' && *p <= '9' && v <= 100; p++)
                v = v * 10 + (*p - '0');
            if (v > 100) v = 100;
            v |= v << 8;
            sys_ioctl(mixer, SOUND_MIXER_WRITE_VOLUME, (long)&v);
            i = 3;
        } else {
            sys_ioctl(mixer, SOUND_MIXER_READ_VOLUME, (long)&v);
            put_s("volume "); put_n((unsigned int)v & 0xFF); put_s("\n");
        }
        sys_close(mixer);
    } else if (argc < 2) {
        put_s("Usage: play [-v 0-100] [file.wav ...]  or  play -t\n");
        return 1;
    }
    for (; i < argc; i++) rc |= play(argv[i]);
    return rc;
}
