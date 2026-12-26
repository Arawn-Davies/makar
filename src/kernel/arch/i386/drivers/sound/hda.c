/*
 * hda.c - Intel High Definition Audio, which PCs have had since about 2005.
 *
 * The controller only moves samples.  What plays them is a codec behind it, a
 * graph of "widgets" that differs on every machine: each output pin is followed
 * back to a converter (DAC), and everything on the way is switched on.  All the
 * pins get the same sound.
 *
 * Playback is a ring that never stops by itself.  Blocks are silenced once they
 * have been played, so running dry is silence and not a repeat.
 */

#include <kernel/paging.h>
#include <kernel/pci.h>
#include <kernel/serial.h>
#include <kernel/sound.h>
#include <kernel/timer.h>
#include <string.h>

/* Controller registers (BAR 0) */
#define GCAP          0x00          /* bits 11:8: number of input streams */
#define GCTL          0x08
#define STATESTS      0x0E          /* a bit for each codec that is there */
#define INTCTL        0x20
#define CORBLBASE     0x40          /* commands to the codecs */
#define CORBUBASE     0x44
#define CORBWP        0x48
#define CORBRP        0x4A
#define CORBCTL       0x4C
#define CORBSIZE      0x4E
#define RIRBLBASE     0x50          /* and their answers */
#define RIRBUBASE     0x54
#define RIRBWP        0x58
#define RINTCNT       0x5A
#define RIRBCTL       0x5C
#define RIRBSTS       0x5D
#define RIRBSIZE      0x5E
#define STREAM(n)     (0x80u + 0x20u * (n))
#define MMIO_SIZE     0x4000u

#define GCTL_RUN      0x01          /* 0 holds the controller in reset */
#define RING_RUN      0x02          /* CORBCTL and RIRBCTL */
#define RING_RESET    0x8000        /* CORBRP and RIRBWP */
#define RING_256      0x02          /* CORBSIZE and RIRBSIZE */

/* Stream registers, from STREAM(n) */
#define SD_CTL        0x00
#define SD_LPIB       0x04          /* position in the buffer, in bytes */
#define SD_CBL        0x08
#define SD_LVI        0x0C
#define SD_FMT        0x12
#define SD_BDPL       0x18
#define SD_BDPU       0x1C
#define SD_RESET      0x01
#define SD_RUN        0x02
#define STREAM_TAG    1u            /* ties the converters to our stream */
#define FMT_48K_S16   0x0011        /* 48 kHz, 16 bits, two channels */

/* Codec commands */
#define GET_PARAM     0xF0000u
#define GET_CONN      0xF0200u
#define GET_PIN_CFG   0xF1C00u
#define SET_FORMAT    0x20000u
#define SET_AMP       0x30000u
#define SET_CONN      0x70100u
#define SET_POWER     0x70500u      /* 0 is fully on */
#define SET_STREAM    0x70600u
#define SET_PIN       0x70700u
#define SET_EAPD      0x70C00u      /* the external amplifier of a laptop */

#define PAR_NODES     0x04
#define PAR_FUNCTION  0x05
#define PAR_WIDGET    0x09
#define PAR_PIN       0x0C
#define PAR_AMP_IN    0x0D
#define PAR_CONNS     0x0E
#define PAR_AMP_OUT   0x12

#define W_TYPE(caps)  (((caps) >> 20) & 0xFu)
#define W_AMP_IN      0x002u
#define W_AMP_OUT     0x004u
#define W_AMP_OWN     0x008u        /* else the function group's limits apply */
#define W_DIGITAL     0x200u
#define W_POWER       0x400u
enum { W_DAC = 0, W_MIXER = 2, W_PIN = 4 };

#define AMP_OUT       0x8000u
#define AMP_IN        0x4000u
#define AMP_BOTH      0x3000u       /* left and right */
#define AMP_MUTE      0x0080u

#define NO_ANSWER     0xFFFFFFFFu
#define MAX_CONNS     32
#define MAX_STEPS     5             /* from a pin to a converter; mostly 1 to 3 */

#define BUFFERS       16u           /* 170 ms, longer than ticks ever stay away */
/* 64 ms.  The card does not wait for us, and QEMU's fetches up to 43 ms in one go
 * after a pause, such as when it was busy drawing its window. */
#define QUEUE_AHEAD   6
#define BLOCK_BYTES   (SOUND_BLOCK * 4u)

typedef struct {
    uint32_t addr, addr_high, len, flags;
} descriptor_t;

static descriptor_t      s_ring[BUFFERS]              __attribute__((aligned(128)));
static int16_t           s_buf[BUFFERS][SOUND_BLOCK * 2] __attribute__((aligned(128)));
static volatile uint32_t s_corb[256]                  __attribute__((aligned(1024)));
static volatile uint32_t s_rirb[256][2]               __attribute__((aligned(2048)));

static volatile uint8_t *s_mmio;
static uint32_t          s_sd;              /* our stream's registers */
static uint8_t           s_corb_wp, s_rirb_rp;
static uint32_t          s_codec, s_group;  /* the ones being set up */
static uint32_t          s_next, s_playing; /* blocks: to fill, last seen playing */
static uint32_t          s_left;            /* submitted, not finished */

static uint16_t r16(uint32_t r) { return *(volatile uint16_t *)(s_mmio + r); }
static uint32_t r32(uint32_t r) { return *(volatile uint32_t *)(s_mmio + r); }
static void w8 (uint32_t r, uint8_t v)  { s_mmio[r] = v; }
static void w16(uint32_t r, uint16_t v) { *(volatile uint16_t *)(s_mmio + r) = v; }
static void w32(uint32_t r, uint32_t v) { *(volatile uint32_t *)(s_mmio + r) = v; }

/* Playback ----------------------------------------------------------------- */

static int16_t *hda_buffer(void) { return s_buf[s_next]; }

static int hda_queued(void)
{
    uint32_t now = r32(s_sd + SD_LPIB) / BLOCK_BYTES % BUFFERS;
    while (s_playing != now) {
        memset(s_buf[s_playing], 0, BLOCK_BYTES);
        s_playing = (s_playing + 1u) % BUFFERS;
        if (s_left)
            s_left--;
    }
    if (!s_left)            /* the card may have fetched some of the next one */
        s_next = (now + 2u) % BUFFERS;
    return (int)s_left;
}

static void hda_submit(void)
{
    s_next = (s_next + 1u) % BUFFERS;
    s_left = (s_next - s_playing) % BUFFERS;
}

static const sound_card_t s_card = {
    .name = "HD Audio", .ahead = QUEUE_AHEAD,
    .buffer = hda_buffer, .submit = hda_submit, .queued = hda_queued,
};

/* Codecs ------------------------------------------------------------------- */

static uint32_t command(uint32_t node, uint32_t verb)
{
    s_corb[++s_corb_wp] = s_codec << 28 | node << 20 | verb;
    w16(CORBWP, s_corb_wp);
    for (int wait = 0; wait < 100000; wait++) {
        if ((uint8_t)r16(RIRBWP) == s_rirb_rp)
            continue;
        s_rirb_rp++;
        w8(RIRBSTS, 0x05);
        return s_rirb[s_rirb_rp][0];
    }
    return NO_ANSWER;
}

static uint32_t param(uint32_t node, uint32_t which)
{
    uint32_t v = command(node, GET_PARAM | which);
    return v == NO_ANSWER ? 0 : v;
}

/* The widgets `node` can take its sound from. */
static int connections(uint32_t node, uint16_t *list)
{
    uint32_t len = param(node, PAR_CONNS);
    uint32_t bits = len & 0x80u ? 16 : 8, range = 1u << (bits - 1u);
    uint32_t word = 0;
    int n = 0;
    len &= 0x7Fu;
    for (uint32_t i = 0; i < len && n < MAX_CONNS; i++) {
        uint32_t in_word = i % (32u / bits);
        if (!in_word)
            word = command(node, GET_CONN | i);
        uint32_t e = word >> (in_word * bits) & (range * 2u - 1u);
        uint32_t id = e & (range - 1u);
        if ((e & range) && n)       /* all from the one before up to this one */
            for (uint32_t k = list[n - 1] + 1u; k < id && n < MAX_CONNS; k++)
                list[n++] = (uint16_t)k;
        if (n < MAX_CONNS)
            list[n++] = (uint16_t)id;
    }
    return n;
}

/* Unmute at 0 dB; the volume is the mixer's business. */
static void open_amp(uint32_t node, uint32_t caps, uint32_t dir, uint32_t index)
{
    uint32_t limits = param(caps & W_AMP_OWN ? node : s_group,
                            dir == AMP_OUT ? PAR_AMP_OUT : PAR_AMP_IN);
    command(node, SET_AMP | dir | AMP_BOTH | index << 8 | (limits & 0x7Fu));
}

/* Switch on a way from `node` back to a converter in at most `steps`.  0 if there
 * is none. */
static int open_path(uint32_t node, int steps, int is_start)
{
    uint32_t caps = param(node, PAR_WIDGET);
    uint16_t from[MAX_CONNS];
    int n = 0, use = 0;

    if (caps & W_DIGITAL)
        return 0;
    if (W_TYPE(caps) != W_DAC) {
        if (!steps || (W_TYPE(caps) == W_PIN && !is_start))
            return 0;
        n = connections(node, from);
        while (use < n && !open_path(from[use], steps - 1, 0))
            use++;
        if (use == n)
            return 0;
    }
    if (caps & W_POWER)
        command(node, SET_POWER);
    if (W_TYPE(caps) == W_DAC) {
        command(node, SET_FORMAT | FMT_48K_S16);
        command(node, SET_STREAM | STREAM_TAG << 4);
    } else if (W_TYPE(caps) == W_MIXER) {
        /* A mixer adds up its inputs; the others may be a microphone. */
        for (int i = 0; i < n && (caps & W_AMP_IN); i++)
            if (i != use)
                command(node, SET_AMP | AMP_IN | AMP_BOTH | (uint32_t)i << 8 | AMP_MUTE);
    } else if (n > 1) {
        command(node, SET_CONN | (uint32_t)use);
    }
    if ((caps & W_AMP_IN) && W_TYPE(caps) != W_DAC && W_TYPE(caps) != W_PIN)
        open_amp(node, caps, AMP_IN, (uint32_t)use);
    if (caps & W_AMP_OUT)
        open_amp(node, caps, AMP_OUT, 0);
    return 1;
}

static int open_pin(uint32_t node)
{
    uint32_t cfg = command(node, GET_PIN_CFG), can = param(node, PAR_PIN);
    uint32_t device = cfg >> 20 & 0xFu;     /* 0 line out, 1 speaker, 2 headphones */

    if (cfg >> 30 == 1 || device > 2 || !(can & 0x10u))
        return 0;                           /* not wired up, or not an output */
    /* The shortest way: codecs have loops in them, and those lead nowhere. */
    int steps = 1;
    while (!open_path(node, steps, 1))
        if (++steps > MAX_STEPS)
            return 0;
    command(node, SET_PIN | 0x40u | (device == 2 && (can & 0x08u) ? 0x80u : 0));
    if (can & 0x10000u)
        command(node, SET_EAPD | 0x02u);
    return 1;
}

/* Returns the number of outputs switched on. */
static int open_codec(void)
{
    uint32_t groups = param(0, PAR_NODES), outputs = 0;
    for (uint32_t g = 0; g < (groups & 0xFFu); g++) {
        s_group = (groups >> 16 & 0xFFu) + g;
        if ((param(s_group, PAR_FUNCTION) & 0xFFu) != 1)    /* a modem, say */
            continue;
        command(s_group, SET_POWER);
        ksleep(10);
        uint32_t nodes = param(s_group, PAR_NODES);
        for (uint32_t i = 0; i < (nodes & 0xFFu); i++) {
            uint32_t node = (nodes >> 16 & 0xFFu) + i;
            if (W_TYPE(param(node, PAR_WIDGET)) == W_PIN)
                outputs += (uint32_t)open_pin(node);
        }
    }
    return (int)outputs;
}

/* Bring-up ----------------------------------------------------------------- */

static int wait16(uint32_t reg, uint16_t mask, uint16_t want)
{
    for (int i = 0; i < 100; i++) {
        if ((r16(reg) & mask) == want)
            return 1;
        ksleep(1);
    }
    return 0;
}

static void start_rings(void)
{
    w8(CORBCTL, 0);
    w8(RIRBCTL, 0);
    w32(CORBLBASE, (uint32_t)kvirt_to_phys((const void *)s_corb));
    w32(CORBUBASE, 0);
    w32(RIRBLBASE, (uint32_t)kvirt_to_phys((const void *)s_rirb));
    w32(RIRBUBASE, 0);
    w8(CORBSIZE, RING_256);
    w8(RIRBSIZE, RING_256);
    /* Not every controller shows the reset bit, so going on without is right. */
    w16(CORBRP, RING_RESET);
    for (int i = 0; i < 1000 && !(r16(CORBRP) & RING_RESET); i++) { }
    w16(CORBRP, 0);
    wait16(CORBRP, RING_RESET, 0);
    w16(CORBWP, 0);
    w16(RIRBWP, RING_RESET);
    w16(RINTCNT, 1);
    s_corb_wp = s_rirb_rp = 0;
    /* Without the interrupt bit QEMU stops after RINTCNT answers.  INTCTL keeps
     * the interrupt from the CPU. */
    w8(RIRBCTL, RING_RUN | 1u);
    w8(CORBCTL, RING_RUN);
}

static void start_stream(void)
{
    w8(s_sd + SD_CTL, 0);
    w8(s_sd + SD_CTL, SD_RESET);
    wait16(s_sd + SD_CTL, SD_RESET, SD_RESET);
    w8(s_sd + SD_CTL, 0);
    wait16(s_sd + SD_CTL, SD_RESET, 0);

    for (uint32_t i = 0; i < BUFFERS; i++) {
        s_ring[i].addr = (uint32_t)kvirt_to_phys(s_buf[i]);
        s_ring[i].len = BLOCK_BYTES;
    }
    w32(s_sd + SD_BDPL, (uint32_t)kvirt_to_phys(s_ring));
    w32(s_sd + SD_BDPU, 0);
    w32(s_sd + SD_CBL, BUFFERS * BLOCK_BYTES);
    w16(s_sd + SD_LVI, BUFFERS - 1u);
    w16(s_sd + SD_FMT, FMT_48K_S16);
    w8(s_sd + SD_CTL + 2, STREAM_TAG << 4);
    w8(s_sd + SD_CTL, SD_RUN);
}

static int hda_probe(pci_device_t *d)
{
    uint32_t mem = pci_bar_mem(d, 0);
    int outputs = 0;

    if (sound_card() || !mem || ((d->bar[0] & 0x4u) && d->bar[1]))
        return -1;                          /* has one, or is above 4 GiB */
    pci_enable_bus_master(d);
    paging_map_region(mem, MMIO_SIZE);
    s_mmio = (volatile uint8_t *)(uintptr_t)mem;

    w32(GCTL, 0);
    wait16(GCTL, GCTL_RUN, 0);
    w32(GCTL, GCTL_RUN);
    if (!wait16(GCTL, GCTL_RUN, GCTL_RUN)) {
        Serial_WriteString("hda: controller stays in reset\n");
        return -1;
    }
    ksleep(2);                              /* codecs have 521 us to report */
    w32(INTCTL, 0);
    start_rings();
    uint32_t codecs = r16(STATESTS);
    for (s_codec = 0; s_codec < 15; s_codec++)
        if (codecs & 1u << s_codec)
            outputs += open_codec();
    if (!outputs) {
        /* A graphics card's, for HDMI; the next controller may have speakers. */
        Serial_WriteString("hda: no analogue output\n");
        w32(GCTL, 0);
        return -1;
    }

    s_sd = STREAM(r16(GCAP) >> 8 & 0xFu);   /* output streams follow the inputs */
    start_stream();
    sound_set_card(&s_card);
    timer_register_tick_hook(sound_tick);
    return 0;
}

static const pci_driver_t s_driver = {
    .name = "hda", .class_code = 0x04, .subclass = 0x03, .match_class = 1,
    .probe = hda_probe,
};

void hda_register(void) { pci_register_driver(&s_driver); }
