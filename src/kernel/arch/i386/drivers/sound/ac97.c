/*
 * ac97.c - Intel ICH AC'97 sound (also what QEMU's AC97 and VirtualBox offer).
 *
 * The card plays a ring of 32 descriptors up to the "last valid" one, then
 * stops; moving that index on starts it again.  sound.c asks from the timer tick
 * how far it has got, so there is no interrupt handler.
 */

#include <kernel/asm.h>
#include <kernel/paging.h>
#include <kernel/pci.h>
#include <kernel/serial.h>
#include <kernel/sound.h>
#include <kernel/timer.h>
#include <string.h>

/* Codec (BAR 0) */
#define NAM_RESET     0x00
#define NAM_MASTER    0x02          /* attenuation; 0 is full volume */
#define NAM_PCM_OUT   0x18
#define VOL_0DB       0x0808        /* for NAM_PCM_OUT, which can also amplify */

/* Bus master (BAR 1), playback channel */
#define PO_BDBAR      0x10
#define PO_CIV        0x14          /* descriptor being played */
#define PO_LVI        0x15          /* last valid descriptor */
#define PO_SR         0x16
#define PO_CR         0x1B
#define GLOB_CNT      0x2C
#define GLOB_STA      0x30

#define SR_HALTED     0x01
#define SR_CLEAR      0x1C          /* write 1 to clear the event bits */
#define CR_RUN        0x01
#define CR_RESET      0x02
#define CNT_COLD      0x02          /* 0 holds the link in reset */
#define STA_READY     0x100         /* primary codec */

#define DESCRIPTORS   32u
#define BUFFERS       8u            /* more than sound.c ever queues; divides 32 */

typedef struct {
    uint32_t addr;
    uint16_t samples;               /* 16-bit ones, so two a frame */
    uint16_t flags;
} __attribute__((packed)) descriptor_t;

static descriptor_t s_ring[DESCRIPTORS] __attribute__((aligned(8)));
static int16_t      s_buf[BUFFERS][SOUND_BLOCK * 2] __attribute__((aligned(4)));
static uint16_t     s_nam, s_bm;
static uint32_t     s_next;         /* descriptor to fill */
static int          s_started;

static int16_t *ac97_buffer(void) { return s_buf[s_next % BUFFERS]; }

static int ac97_queued(void)
{
    if (!s_started || (inw((uint16_t)(s_bm + PO_SR)) & SR_HALTED))
        return 0;
    return (int)((s_next - inb((uint16_t)(s_bm + PO_CIV))) % DESCRIPTORS);
}

static void ac97_submit(void)
{
    outb((uint16_t)(s_bm + PO_LVI), (uint8_t)s_next);
    s_next = (s_next + 1u) % DESCRIPTORS;
    if (!s_started) {
        s_started = 1;
        outb((uint16_t)(s_bm + PO_CR), CR_RUN);
    }
}

static const sound_card_t s_card = {
    .name = "AC'97", .ahead = 3,
    .buffer = ac97_buffer, .submit = ac97_submit, .queued = ac97_queued,
};

static int ac97_probe(pci_device_t *d)
{
    /* Other makers' controllers in this class have other registers. */
    if (d->vendor_id != 0x8086 || sound_card())
        return -1;
    if (d->device_id >= 0x24C5) {   /* ICH4 on: port access is off by default */
        uint32_t cfg = pci_read32(d->bus, d->dev, d->func, 0x40);
        pci_write32(d->bus, d->dev, d->func, 0x40, cfg | 0x100u);
    }
    pci_enable_bus_master(d);
    s_nam = (uint16_t)pci_bar_io(d, 0);
    s_bm  = (uint16_t)pci_bar_io(d, 1);
    if (!s_nam || !s_bm)
        return -1;

    outl((uint16_t)(s_bm + GLOB_CNT), CNT_COLD);
    int wait = 100;
    while (!(inl((uint16_t)(s_bm + GLOB_STA)) & STA_READY) && --wait)
        ksleep(1);
    if (!wait) {
        Serial_WriteString("ac97: codec does not answer\n");
        return -1;
    }
    outw((uint16_t)(s_nam + NAM_RESET), 0);
    outw((uint16_t)(s_nam + NAM_MASTER), 0);
    outw((uint16_t)(s_nam + NAM_PCM_OUT), VOL_0DB);

    outb((uint16_t)(s_bm + PO_CR), CR_RESET);
    wait = 100;
    while ((inb((uint16_t)(s_bm + PO_CR)) & CR_RESET) && --wait)
        ksleep(1);
    for (uint32_t i = 0; i < DESCRIPTORS; i++) {
        s_ring[i].addr = (uint32_t)kvirt_to_phys(s_buf[i % BUFFERS]);
        s_ring[i].samples = SOUND_BLOCK * 2;
        s_ring[i].flags = 0;
    }
    outl((uint16_t)(s_bm + PO_BDBAR), (uint32_t)kvirt_to_phys(s_ring));
    outw((uint16_t)(s_bm + PO_SR), SR_CLEAR);

    sound_set_card(&s_card);
    timer_register_tick_hook(sound_tick);
    return 0;
}

static const pci_driver_t s_driver = {
    .name = "ac97", .class_code = 0x04, .subclass = 0x01, .match_class = 1,
    .probe = ac97_probe,
};

void ac97_register(void) { pci_register_driver(&s_driver); }
