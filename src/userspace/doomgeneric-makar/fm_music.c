/* fm_music.c -- MUS and MIDI files on two-operator FM voices.  See fm_music.h.
 *
 * The voices follow Yamaha's OPL2, the chip Doom's instruments were made for: its
 * four waveforms, 13-bit operator output that shifts the next one's phase, feedback
 * and rate-scaled envelopes in decibels.  Envelopes advance once per short block
 * rather than per sample, which cannot be heard.
 */
#include "fm_music.h"

typedef unsigned char u8;
typedef unsigned int  u32;

#define VOICES    18
#define TRACKS    32
#define BLOCK     32                    /* samples between envelope steps */
#define SILENT    96.0f                 /* dB */
#define DRUMS     9                     /* MIDI's channel for them */
#define INSTR_LEN 36

enum { OFF, ATTACK, DECAY, SUSTAIN, RELEASE };

typedef struct {
    const u8 *def;                      /* tremolo.., attack/decay, sustain/release, wave, scale, level */
    u32   phase, step;
    int   stage;
    float att;                          /* envelope, dB below full */
    float level;                        /* fixed part, dB */
    float up, down, fade;               /* envelope change a second */
    int   gain;                         /* 16.16, as last rendered */
    int   out[2];                       /* last two samples */
} op_t;

typedef struct {
    op_t mod, car;
    int  used, chan, key, second;
    int  feedback, additive;
    int  left, right;                   /* 0-256 */
    u32  age;
    float vel, pitch;                   /* 0-1; in semitones, without the bend */
} voice_t;

typedef struct { int instr; float volume, expression, bend; int pan; } chan_t;

typedef struct { const u8 *p, *end, *start; u32 due; int running; } track_t;

static const u8 *s_instr;
static float   s_rate;
static short   s_wave[4][1024];         /* +-4095 */
static int     s_lin[513];              /* 16.16 gain for steps of 3/16 dB */
static voice_t s_voice[VOICES];
static chan_t  s_chan[16];
static track_t s_track[TRACKS];
static int     s_tracks, s_mus, s_loop, s_playing, s_division;
static u32     s_tick, s_age;
static float   s_per_tick, s_wait;      /* samples */
static float   s_lfo;                   /* seconds */
static int     s_mus_vel[16];
static int     s_mean[2];               /* times 1024 */

/* ---- tables ----------------------------------------------------------------- */

static float pow2(float x)
{
    int i = (int)x;
    if ((float)i > x) i--;
    double f = (double)(x - (float)i) * 0.69314718056, sum = 1, term = 1;
    for (int n = 1; n < 10; n++) { term *= f / n; sum += term; }
    for (; i > 0; i--) sum *= 2;
    for (; i < 0; i++) sum *= 0.5;
    return (float)sum;
}

int fm_init(const void *genmidi, int len, int rate)
{
    static const char magic[] = "#OPL_II#";
    s_playing = 0;
    s_instr = 0;
    if (!genmidi || len < 8 + 175 * INSTR_LEN) return -1;
    for (int i = 0; i < 8; i++)
        if (((const char *)genmidi)[i] != magic[i]) return -1;
    s_instr = (const u8 *)genmidi + 8;
    s_rate = (float)rate;

    /* One turn in 1024 steps, starting half a step in as the chip does. */
    double c = 1, s = 0.00306796, dc = 0.99998117528, ds = 0.00613588465;
    for (int i = 0; i < 1024; i++) {
        int v = (int)(s * 4095);
        s_wave[0][i] = (short)v;
        s_wave[1][i] = (short)(i < 512 ? v : 0);
        s_wave[2][i] = (short)(v < 0 ? -v : v);
        s_wave[3][i] = (short)((i & 256) ? 0 : v < 0 ? -v : v);
        double nc = c * dc - s * ds;
        s = s * dc + c * ds;
        c = nc;
    }
    for (int i = 0; i < 512; i++)
        s_lin[i] = (int)(65536.0f * pow2(-(float)i * 0.1875f / 6.0206f));
    s_lin[512] = 0;
    return 0;
}

static int gain_of(float db)
{
    return s_lin[db <= 0 ? 0 : db >= SILENT ? 512 : (int)(db / 0.1875f)];
}

/* ---- voices ------------------------------------------------------------------ */

/* Loudness 0-1 of a 0-1 volume or velocity, about as Doom's driver has it. */
static float curve(float v) { return v * (1.6f - 0.6f * v); }

/* Envelope speed: `rate` 0-15, raised for high notes; 4 more doubles it. */
static float speed(int rate, int scale, float at4)
{
    if (rate == 0) return 0;
    int r = rate * 4 + scale;
    if (r > 60) r = 60;
    return at4 * (float)(1 << (r / 4 - 1)) * (1.0f + (float)(r % 4) * 0.25f);
}

static float hertz(const voice_t *v, float bend)
{
    return 440.0f * pow2((v->pitch + bend - 57.0f) / 12.0f);
}

static void op_pitch(op_t *o, float hz)
{
    static const u8 twice[16] = { 1, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 20, 24, 24, 30, 30 };
    float turns = hz * (float)twice[o->def[0] & 15] * 0.5f / s_rate;
    o->step = turns < 0.5f ? (u32)(turns * 4294967296.0f) : 0;
}

static void op_start(op_t *o, const u8 *def, float hz)
{
    o->def = def;
    o->phase = 0;
    o->out[0] = o->out[1] = 0;
    o->gain = 0;
    o->att = SILENT;
    o->stage = ATTACK;
    op_pitch(o, hz);

    /* The chip's own pitch notation: an octave of fnum from 343 up. */
    float fnum = hz * 21.0913f;
    int block = 0;
    while (fnum >= 687.0f && block < 7) { fnum *= 0.5f; block++; }
    int scale = block * 2 + (fnum >= 512.0f);
    if (!(def[0] & 0x10)) scale >>= 2;
    o->up   = speed(def[1] >> 4, scale, 6.24f / 2.826f);
    if ((def[1] >> 4) == 15) o->up = 1e9f;
    o->down = speed(def[1] & 15, scale, SILENT / 39.28f);
    o->fade = speed(def[2] & 15, scale, SILENT / 39.28f);
}

/* Volume may change while a note sounds. */
static void voice_volume(voice_t *v)
{
    const chan_t *c = &s_chan[v->chan];
    float db = 47.25f * (1.0f - curve(v->vel) * curve(c->volume * c->expression));
    /* High notes are quieter by 0, 3, 1.5 or 6 dB an octave. */
    static const float per_octave[4] = { 0, 1.0f, 0.5f, 2.0f };
    float q = ((v->pitch - 57.0f) / 12.0f - 2.82f) * 3.0f + 18.0f;
    if (q < 0) q = 0;
    float own = (float)(v->mod.def[5] & 63) * 0.75f;
    /* The driver sets the output's level by volume alone; where the first operator
     * is heard as well, it is made no louder than that. */
    v->car.level = db + q * per_octave[v->car.def[4] >> 6];
    v->mod.level = (v->additive && own < db ? db : own) + q * per_octave[v->mod.def[4] >> 6];
    v->left  = c->pan < 64 ? 256 : (127 - c->pan) * 256 / 63;
    v->right = c->pan > 64 ? 256 : c->pan * 256 / 64;
}

static voice_t *voice_get(void)
{
    voice_t *best = 0;
    int best_rank = -1;
    for (int i = 0; i < VOICES; i++) {
        voice_t *v = &s_voice[i];
        if (!v->used) return v;
        /* Give up fading notes first, then second layers, then the oldest. */
        int rank = v->car.stage == RELEASE ? 2 : v->second;
        if (rank > best_rank || (rank == best_rank && v->age < best->age)) {
            best = v;
            best_rank = rank;
        }
    }
    return best;
}

static void key_off(voice_t *v)
{
    if (v->mod.stage != OFF) v->mod.stage = RELEASE;
    if (v->car.stage != OFF) v->car.stage = RELEASE;
}

static void note_off(int chan, int key)
{
    for (int i = 0; i < VOICES; i++)
        if (s_voice[i].used && s_voice[i].chan == chan && s_voice[i].key == key)
            key_off(&s_voice[i]);
}

static void note_on(int chan, int key, int vel)
{
    if (vel == 0) { note_off(chan, key); return; }
    int drum = chan == DRUMS;
    if (drum && (key < 35 || key > 81)) return;
    note_off(chan, key);

    const u8 *ins = s_instr + (drum ? 128 + key - 35 : s_chan[chan].instr) * INSTR_LEN;
    int flags = ins[0] | ins[1] << 8;
    for (int layer = 0; layer < ((flags & 4) ? 2 : 1); layer++) {
        const u8 *def = ins + 4 + layer * 16;
        int note = (flags & 1) ? ins[3] : drum ? 60 : key;
        if (!(flags & 1)) note += (short)(def[14] | def[15] << 8);
        while (note < 0) note += 12;
        while (note > 95) note -= 12;

        voice_t *v = voice_get();
        v->used = 1;
        v->chan = chan;
        v->key = key;
        v->second = layer;
        v->age = ++s_age;
        v->vel = (float)vel / 127.0f;
        v->pitch = (float)note + (layer ? (float)(ins[2] / 2 - 64) / 32.0f : 0);
        v->feedback = (def[6] >> 1) & 7;
        v->additive = def[6] & 1;
        float hz = hertz(v, s_chan[chan].bend);
        op_start(&v->mod, def, hz);
        op_start(&v->car, def + 7, hz);
        voice_volume(v);
    }
}

static void quiet(int chan, int at_once)            /* chan -1 = all */
{
    for (int i = 0; i < VOICES; i++)
        if (s_voice[i].used && (chan < 0 || s_voice[i].chan == chan)) {
            key_off(&s_voice[i]);
            if (at_once) s_voice[i].used = 0;
        }
}

static void op_envelope(op_t *o, float dt)
{
    switch (o->stage) {
    case ATTACK:
        o->att -= (o->att + 0.4f) * (o->up * dt < 1.0f ? o->up * dt : 1.0f);
        if (o->att <= 0) { o->att = 0; o->stage = DECAY; }
        break;
    case DECAY: {
        int s = o->def[2] >> 4;
        float to = s == 15 ? 93.0f : (float)s * 3.0f;
        o->att += o->down * dt;
        if (o->att >= to) { o->att = to; o->stage = SUSTAIN; }
        break;
    }
    case SUSTAIN:
        if (!(o->def[0] & 0x20)) o->att += o->fade * dt;
        break;
    case RELEASE:
        o->att += o->fade * dt;
        break;
    default:
        break;
    }
    if (o->att >= SILENT && o->stage > ATTACK) { o->att = SILENT; o->stage = OFF; }
}

static void voice_render(voice_t *v, int *out, int n)
{
    float dt = (float)n / s_rate;
    /* Tremolo: 1 dB at 3.7 Hz.  Vibrato: 7 cents at 6.1 Hz.  Both triangles. */
    float t = s_lfo * 3.7f, w = s_lfo * 6.1f;
    t -= (float)(int)t;
    w -= (float)(int)w;
    float trem = t < 0.5f ? t * 2 : 2 - t * 2, vib = (w < 0.5f ? w * 4 - 1 : 3 - w * 4) * 0.07f;

    op_t *ops[2] = { &v->mod, &v->car };
    int gain[2], slope[2];
    for (int i = 0; i < 2; i++) {
        op_t *o = ops[i];
        op_envelope(o, dt);
        int to = o->stage == OFF ? 0
               : gain_of(o->att + o->level + ((o->def[0] & 0x80) ? trem : 0));
        gain[i] = o->gain;
        slope[i] = (to - o->gain) / n;
        o->gain = to;
        if (o->def[0] & 0x40) op_pitch(o, hertz(v, s_chan[v->chan].bend + vib));
    }

    const short *mw = s_wave[v->mod.def[3] & 3], *cw = s_wave[v->car.def[3] & 3];
    for (int i = 0; i < n; i++) {
        int bent = v->feedback ? (v->mod.out[0] + v->mod.out[1]) >> (9 - v->feedback) : 0;
        int m = (mw[((v->mod.phase >> 22) + (u32)bent) & 1023] * (gain[0] >> 4)) >> 12;
        v->mod.out[1] = v->mod.out[0];
        v->mod.out[0] = m;
        int c = (cw[((v->car.phase >> 22) + (u32)(v->additive ? 0 : m)) & 1023] * (gain[1] >> 4)) >> 12;
        if (v->additive) c += m;
        out[i * 2]     += c * v->left >> 8;
        out[i * 2 + 1] += c * v->right >> 8;
        v->mod.phase += v->mod.step;
        v->car.phase += v->car.step;
        gain[0] += slope[0];
        gain[1] += slope[1];
    }
    if (v->car.stage == OFF && (!v->additive || v->mod.stage == OFF)) v->used = 0;
}

/* ---- songs -------------------------------------------------------------------- */

static int get(track_t *t) { return t->p < t->end ? *t->p++ : 0; }

static u32 get_length(track_t *t)
{
    u32 v = 0;
    for (int i = 0; i < 4; i++) {
        int b = get(t);
        v = v << 7 | (u32)(b & 127);
        if (!(b & 128)) break;
    }
    return v;
}

static void controller(int chan, int nr, int v)
{
    chan_t *c = &s_chan[chan];
    v &= 127;
    switch (nr) {
    case 7:   c->volume = (float)v / 127.0f; break;
    case 10:  c->pan = v; break;
    case 11:  c->expression = (float)v / 127.0f; break;
    case 120: quiet(chan, 1); return;
    case 123: quiet(chan, 0); return;
    case 121: c->expression = 1; c->bend = 0; break;
    default:  return;
    }
    for (int i = 0; i < VOICES; i++)
        if (s_voice[i].used && s_voice[i].chan == chan) voice_volume(&s_voice[i]);
}

static void bend(int chan, float semitones)
{
    s_chan[chan].bend = semitones;
    for (int i = 0; i < VOICES; i++)
        if (s_voice[i].used && s_voice[i].chan == chan) {
            float hz = hertz(&s_voice[i], semitones);
            op_pitch(&s_voice[i].mod, hz);
            op_pitch(&s_voice[i].car, hz);
        }
}

/* One event; sets when the next is due.  0 at the end of the track. */
static int mus_event(track_t *t)
{
    static const u8 ctrl[10] = { 0, 0, 1, 7, 10, 11, 91, 93, 64, 67 };
    if (t->p >= t->end) return 0;
    int e = get(t), chan = e & 15, a, b;
    /* MUS has the drums last, MIDI on channel 9. */
    chan = chan == 15 ? DRUMS : chan >= DRUMS ? chan + 1 : chan;
    if (chan > 15) chan = 15;
    switch ((e >> 4) & 7) {
    case 0:
        note_off(chan, get(t) & 127);
        break;
    case 1:
        a = get(t);
        if (a & 128) s_mus_vel[chan] = get(t) & 127;
        note_on(chan, a & 127, s_mus_vel[chan]);
        break;
    case 2:
        bend(chan, (float)(get(t) - 128) / 64.0f);
        break;
    case 3:
        a = get(t);
        controller(chan, a == 10 ? 120 : a == 11 ? 123 : a == 14 ? 121 : 0, 0);
        break;
    case 4:
        a = get(t);
        b = get(t) & 127;
        if (a == 0) s_chan[chan].instr = b;
        else if (a < 10) controller(chan, ctrl[a], b);
        break;
    case 6:
        return 0;
    case 7:
        get(t);
        break;
    default:
        break;
    }
    if (e & 128) t->due += get_length(t);
    return 1;
}

static void tempo(u32 us_per_quarter)
{
    s_per_tick = (float)us_per_quarter / 1e6f * s_rate / (float)s_division;
}

static int midi_event(track_t *t)
{
    if (t->p >= t->end) return 0;
    int e = *t->p;
    if (e & 128) t->p++;
    else e = t->running;
    if (e < 0xF0) t->running = e;

    int chan = e & 15, a, b;
    switch (e >> 4) {
    case 0x8: a = get(t); get(t); note_off(chan, a & 127); break;
    case 0x9: a = get(t); b = get(t); note_on(chan, a & 127, b & 127); break;
    case 0xA: get(t); get(t); break;
    case 0xB: a = get(t); b = get(t); controller(chan, a, b); break;
    case 0xC: s_chan[chan].instr = get(t) & 127; break;
    case 0xD: get(t); break;
    case 0xE:
        a = get(t) & 127;
        a |= (get(t) & 127) << 7;
        bend(chan, (float)(a - 8192) / 4096.0f);
        break;
    case 0xF: {
        int type = e == 0xFF ? get(t) : 0;
        u32 len = get_length(t);
        if (type == 0x2F || len > (u32)(t->end - t->p)) return 0;
        if (type == 0x51 && len == 3) tempo((u32)(t->p[0] << 16 | t->p[1] << 8 | t->p[2]));
        t->p += len;
        break;
    }
    default:                                    /* data without a status: broken */
        return 0;
    }
    t->due += get_length(t);
    return 1;
}

static void rewind_song(void)
{
    s_tick = 0;
    for (int i = 0; i < 16; i++) {
        s_chan[i] = (chan_t){ .instr = 0, .volume = 100 / 127.0f, .expression = 1, .pan = 64 };
        s_mus_vel[i] = 127;
    }
    s_division = s_division > 0 ? s_division : 96;
    if (s_mus) s_per_tick = s_rate / 140.0f;
    else tempo(500000);
    for (int i = 0; i < s_tracks; i++) {
        track_t *t = &s_track[i];
        t->p = t->start;
        t->running = 0;
        t->due = s_mus ? 0 : get_length(t);
    }
}

/* Everything due now; then how long until the next event. */
static void song_step(void)
{
    u32 next = 0;
    int left = 0;
    for (int i = 0; i < s_tracks; i++) {
        track_t *t = &s_track[i];
        while (t->p && t->due <= s_tick)
            if (!(s_mus ? mus_event(t) : midi_event(t))) t->p = 0;
        if (t->p && (!left || t->due < next)) { next = t->due; left = 1; }
    }
    if (left) {
        s_wait += (float)(next - s_tick) * s_per_tick;
        s_tick = next;
        return;
    }
    quiet(-1, 0);
    if (s_loop && s_tick > 0) rewind_song();    /* one without any length would hang */
    else s_playing = 0;
}

static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

int fm_play(const void *song, int len, int loop)
{
    const u8 *p = song, *end = p + len;
    fm_stop();
    if (!s_instr || len < 16) return -1;
    s_tracks = 0;
    if (p[0] == 'M' && p[1] == 'U' && p[2] == 'S' && p[3] == 0x1A) {
        int size = p[4] | p[5] << 8, at = p[6] | p[7] << 8;
        if (at >= len) return -1;
        s_mus = 1;
        s_track[0].start = p + at;
        s_track[0].end = at + size < len ? p + at + size : end;
        s_tracks = 1;
    } else if (be32(p) == 0x4D546864) {         /* MThd */
        s_mus = 0;
        s_division = p[12] << 8 | p[13];
        if (s_division & 0x8000) return -1;     /* film frames, not beats */
        if (be32(p + 4) > (u32)len - 8u) return -1;
        p += 8 + be32(p + 4);
        while (end - p >= 8 && s_tracks < TRACKS) {
            u32 size = be32(p + 4);
            int is_track = be32(p) == 0x4D54726B;
            p += 8;
            if (size > (u32)(end - p)) size = (u32)(end - p);
            if (is_track) {
                s_track[s_tracks].start = p;
                s_track[s_tracks++].end = p + size;
            }
            p += size;
        }
    }
    if (!s_tracks) return -1;
    s_loop = loop;
    s_wait = 0;
    s_playing = 1;
    rewind_song();
    return 0;
}

void fm_stop(void)
{
    s_playing = 0;
    quiet(-1, 0);
}

int fm_playing(void)
{
    if (s_playing) return 1;
    for (int i = 0; i < VOICES; i++)
        if (s_voice[i].used) return 1;
    return 0;
}

void fm_render(int *out, int frames)
{
    while (frames > 0) {
        while (s_playing && s_wait < 1.0f) song_step();
        int n = frames < BLOCK ? frames : BLOCK;
        if (s_playing && (float)n > s_wait) n = (int)s_wait;
        for (int i = 0; i < n * 2; i++) out[i] = 0;
        for (int i = 0; i < VOICES; i++)
            if (s_voice[i].used) voice_render(&s_voice[i], out, n);
        for (int i = 0; i < n * 2; i++) {
            /* Half waves have a constant part, which a card's output filters. */
            out[i] = out[i] * 3 - s_mean[i & 1] / 1024;
            s_mean[i & 1] += out[i];
        }
        s_lfo += (float)n / s_rate;
        if (s_lfo > 100.0f) s_lfo -= 100.0f;    /* a whole number of both waves */
        if (s_playing) s_wait -= (float)n;
        out += n * 2;
        frames -= n;
    }
}
