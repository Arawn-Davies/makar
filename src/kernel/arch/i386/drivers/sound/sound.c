/*
 * sound.c - /dev/dsp and /dev/mixer: OSS streams mixed onto one sound card.
 *
 * Writers convert to the card's rate and format as they fill their stream's
 * ring.  The timer tick is the only reader: it adds the streams up a block at a
 * time and keeps a few blocks queued on the card.
 */

#include <kernel/sound.h>
#include <kernel/asm.h>
#include <kernel/fd.h>
#include <kernel/heap.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/timer.h>
#include <makar_abi.h>
#include <makar_sound.h>
#include <string.h>

#define EAGAIN 11
#define ENOMEM 12
#define EBUSY  16
#define ENODEV 19
#define EINVAL 22

#define STREAMS      8
#define RING         8192u          /* frames; a power of two, 171 ms */
#define QUEUE_AHEAD  3              /* blocks on the card, about 32 ms */
#define START_AT     (SOUND_BLOCK * 2)
#define IDLE_TICKS   (TIMER_HZ / 25)

typedef struct {
    int      open;
    int      pid, volume;
    char     name[16];
    int16_t *ring;                  /* kept for the next to use this slot */
    volatile uint32_t head, tail;   /* frames written, frames mixed */
    uint32_t limit;                 /* frames to hold at most */
    volatile int playing;           /* cleared when it runs dry */
    uint32_t last_write;            /* tick */
    int      rate, channels, bits;
    uint32_t frac;                  /* where the next output frame lies, 16.16 */
    int      prev[2];               /* the last frame written */
} stream_t;

static stream_t s_streams[STREAMS];
static const sound_card_t *s_card;
static int s_volume[2] = { 100, 100 };
static int s_muted;

const sound_card_t *sound_card(void) { return s_card; }

const sound_card_t *sound_set_card(const sound_card_t *card)
{
    const sound_card_t *old = s_card;
    s_card = card;
    return old;
}

/* ---- mixing (timer interrupt) --------------------------------------------- */

static uint32_t used(const stream_t *s) { return s->head - s->tail; }

/* Collecting a little before starting keeps a program that writes small pieces
 * from stuttering at first.  A short sound never reaches that, so what has been
 * waiting for a while starts too. */
static int ready(stream_t *s, uint32_t tick)
{
    if (used(s) == 0)
        s->playing = 0;
    else if (used(s) >= START_AT || !s->open || tick - s->last_write > IDLE_TICKS)
        s->playing = 1;
    return s->playing;
}

static int mix_block(int16_t *out, uint32_t tick)
{
    static int32_t sum[SOUND_BLOCK * 2];
    int any = 0;

    for (int i = 0; i < STREAMS; i++) {
        stream_t *s = &s_streams[i];
        if (!s->ring || !ready(s, tick))
            continue;
        if (!any)
            memset(sum, 0, sizeof(sum));
        any = 1;
        uint32_t n = used(s);
        if (n > SOUND_BLOCK)
            n = SOUND_BLOCK;
        for (uint32_t f = 0; f < n; f++) {
            const int16_t *in = &s->ring[((s->tail + f) % RING) * 2];
            sum[f * 2]     += in[0] * s->volume / 100;
            sum[f * 2 + 1] += in[1] * s->volume / 100;
        }
        s->tail += n;
    }
    if (!any)
        return 0;
    for (uint32_t i = 0; i < SOUND_BLOCK * 2; i++) {
        int32_t v = s_muted ? 0 : sum[i] * s_volume[i & 1] / 100;
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    return 1;
}

void sound_tick(uint32_t tick)
{
    /* With nothing to play the card runs out of blocks and stops by itself. */
    while (s_card && s_card->queued() < QUEUE_AHEAD && mix_block(s_card->buffer(), tick))
        s_card->submit();
}

/* ---- the files -------------------------------------------------------------- */

static stream_t *stream_of(const fd_entry_t *e)
{
    return e->dev_node >= 0 ? &s_streams[e->dev_node] : NULL;
}

int sound_open(fd_entry_t *e, int mixer)
{
    if (!s_card)
        return -ENODEV;
    if (mixer) {
        e->kind = FD_KIND_SOUND;
        e->dev_node = -1;
        return 0;
    }

    preempt_disable();
    stream_t *s = NULL;
    for (int i = 0; i < STREAMS && !s; i++)
        if (!s_streams[i].open && used(&s_streams[i]) == 0)
            s = &s_streams[i];
    if (s)
        s->open = 1;
    preempt_enable();
    if (!s)
        return -EBUSY;

    if (!s->ring && !(s->ring = (int16_t *)kmalloc(RING * 4u))) {
        s->open = 0;
        return -ENOMEM;
    }
    const task_t *t = task_current();
    s->pid = t ? t->pid : 0;
    s->volume = 100;
    strncpy(s->name, t ? t->name : "", sizeof(s->name) - 1);
    s->playing = 0;
    s->limit = RING;
    s->rate = 8000;                 /* what OSS starts with */
    s->channels = 1;
    s->bits = 8;
    s->frac = 0;
    s->prev[0] = s->prev[1] = 0;
    e->kind = FD_KIND_SOUND;
    e->dev_node = (int)(s - s_streams);
    return 0;
}

void sound_close(fd_entry_t *e)
{
    stream_t *s = stream_of(e);
    if (s)
        s->open = 0;
}

static uint32_t frame_bytes(const stream_t *s)
{
    return (uint32_t)(s->channels * s->bits / 8);
}

/* Output frames as bytes of the program's format. */
static uint32_t in_bytes(const stream_t *s, uint32_t frames)
{
    return frames * (uint32_t)s->rate / SOUND_RATE * frame_bytes(s);
}

static uint32_t space(const stream_t *s)
{
    uint32_t n = used(s);
    return n < s->limit ? s->limit - n : 0;
}

/* The most output frames one input frame can turn into. */
static uint32_t per_frame(const stream_t *s)
{
    return SOUND_RATE / (uint32_t)s->rate + 1u;
}

static void read_frame(const stream_t *s, const uint8_t *in, int out[2])
{
    for (int c = 0; c < s->channels; c++)
        out[c] = s->bits == 8 ? (in[c] - 128) * 256
                              : (int16_t)(in[c * 2] | in[c * 2 + 1] << 8);
    if (s->channels == 1)
        out[1] = out[0];
}

/* Add one frame, stretched to the card's rate along straight lines. */
static void push_frame(stream_t *s, const int cur[2])
{
    uint32_t step = ((uint32_t)s->rate << 16) / SOUND_RATE, head = s->head;
    for (; s->frac < 0x10000u; s->frac += step, head++)
        for (int c = 0; c < 2; c++)
            s->ring[(head % RING) * 2 + (uint32_t)c] = (int16_t)
                (s->prev[c] + (cur[c] - s->prev[c]) / 2 * (int)(s->frac >> 1) / 0x4000);
    s->frac -= 0x10000u;
    s->prev[0] = cur[0];
    s->prev[1] = cur[1];
    __asm__ volatile ("" : : : "memory");   /* the mixer sees the samples first */
    s->head = head;
}

long sound_write(fd_entry_t *e, const void *buf, uint32_t len)
{
    stream_t *s = stream_of(e);
    if (!s)
        return -EINVAL;
    uint32_t size = frame_bytes(s), n = len / size;
    if (n == 0)
        return len ? -EINVAL : 0;

    for (uint32_t i = 0; i < n; i++) {
        while (space(s) < per_frame(s)) {
            s->playing = 1;
            if (e->flags & FD_FLAG_NONBLOCK)
                return i ? (long)(i * size) : -EAGAIN;
            if (sig_interrupted())
                return i ? (long)(i * size) : ERESTARTSYS_RET;
            task_yield();
        }
        int cur[2];
        read_frame(s, (const uint8_t *)buf + i * size, cur);
        push_frame(s, cur);
    }
    s->last_write = timer_get_ticks();
    return (long)(n * size);
}

int sound_poll(const fd_entry_t *e)
{
    const stream_t *s = stream_of(e);
    return !s || space(s) >= SOUND_BLOCK ? FD_POLLOUT : 0;
}

/* count << 16 | log2(bytes): programs ask for little so as to be heard soon. */
static void set_fragment(stream_t *s, uint32_t v)
{
    uint32_t count = v >> 16, shift = v & 0xFFFFu;
    if (shift > 16) shift = 16;
    if (count > 1024) count = 1024;
    uint32_t frames = (count << shift) / frame_bytes(s);
    if (frames > RING)
        frames = RING;
    frames = frames * (SOUND_RATE / 100) / ((uint32_t)s->rate / 100);
    s->limit = frames < START_AT * 2 ? START_AT * 2 : frames > RING ? RING : frames;
}

static int percent(int v) { return v < 0 ? 0 : v > 100 ? 100 : v; }

void sound_volume_key(int step)
{
    s_muted = step ? 0 : !s_muted;
    for (int c = 0; c < 2; c++)
        s_volume[c] = percent(s_volume[c] + step);
}

static long mixer_ioctl(uint32_t req, int *v)
{
    sound_stream_t *info = (sound_stream_t *)v;
    switch (req) {
    case SOUND_MIXER_WRITE_VOLUME:
        s_volume[0] = percent(*v & 0xFF);
        s_volume[1] = percent((*v >> 8) & 0xFF);
        /* fall through */
    case SOUND_MIXER_READ_VOLUME:
        *v = s_volume[0] | s_volume[1] << 8;
        return 0;
    case SOUND_MIXER_WRITE_MUTE:
        s_muted = *v != 0;
        return 0;
    case SOUND_MIXER_READ_MUTE:
        *v = s_muted;
        return 0;
    case SOUND_MIXER_GET_STREAM: {
        if (info->index < 0 || info->index >= STREAMS)
            return -EINVAL;
        const stream_t *s = &s_streams[info->index];
        info->pid = s->open ? s->pid : 0;
        info->volume = s->volume;
        info->playing = s->playing;
        memcpy(info->name, s->name, sizeof(info->name));
        return 0;
    }
    case SOUND_MIXER_SET_STREAM:
        for (int i = 0; i < STREAMS; i++)
            if (s_streams[i].open && s_streams[i].pid == info->pid)
                s_streams[i].volume = percent(info->volume);
        return 0;
    default:
        return -EINVAL;
    }
}

long sound_ioctl(fd_entry_t *e, uint32_t req, uint32_t arg)
{
    stream_t *s = stream_of(e);
    int *v = (int *)(uintptr_t)arg;

    if (!s || ((req >> 8) & 0xFFu) != 'P')      /* programs use either file for these */
        return mixer_ioctl(req, v);

    switch (req) {
    case SNDCTL_DSP_RESET:
        preempt_disable();
        s->tail = s->head;
        s->playing = 0;
        preempt_enable();
        return 0;
    case SNDCTL_DSP_SYNC:
        s->playing = 1;
        while (used(s)) {
            if (sig_interrupted())
                return ERESTARTSYS_RET;
            task_yield();
        }
        return 0;
    case SNDCTL_DSP_POST:
        s->playing = 1;
        return 0;
    case SNDCTL_DSP_NONBLOCK:
        e->flags |= FD_FLAG_NONBLOCK;
        return 0;
    case SNDCTL_DSP_SPEED:
        s->rate = *v < 4000 ? 4000 : *v > (int)SOUND_RATE ? (int)SOUND_RATE : *v;
        *v = s->rate;
        return 0;
    case SNDCTL_DSP_STEREO:
        s->channels = *v ? 2 : 1;
        *v = s->channels - 1;
        return 0;
    case SNDCTL_DSP_CHANNELS:
        s->channels = *v >= 2 ? 2 : 1;
        *v = s->channels;
        return 0;
    case SNDCTL_DSP_SETFMT:
        if (*v != AFMT_QUERY)
            s->bits = *v == AFMT_U8 ? 8 : 16;
        *v = s->bits == 8 ? AFMT_U8 : AFMT_S16_LE;
        return 0;
    case SNDCTL_DSP_GETFMTS:
        *v = AFMT_U8 | AFMT_S16_LE;
        return 0;
    case SNDCTL_DSP_GETCAPS:
        *v = 0;
        return 0;
    case SNDCTL_DSP_GETBLKSIZE:
        *v = 1024;
        return 0;
    case SNDCTL_DSP_SETFRAGMENT:
        set_fragment(s, (uint32_t)*v);
        return 0;
    case SNDCTL_DSP_GETODELAY:
        *v = (int)in_bytes(s, used(s) + (s->playing ? (uint32_t)s_card->queued() * SOUND_BLOCK : 0));
        return 0;
    case SNDCTL_DSP_GETOSPACE: {
        audio_buf_info *info = (audio_buf_info *)v;
        uint32_t room = space(s), keep = per_frame(s);
        info->fragsize = 1024;
        info->bytes = (int)in_bytes(s, room > keep ? room - keep : 0);
        info->fragments = info->bytes / info->fragsize;
        info->fragstotal = (int)in_bytes(s, s->limit) / info->fragsize;
        return 0;
    }
    default:
        return -EINVAL;
    }
}
