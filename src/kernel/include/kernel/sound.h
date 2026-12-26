#ifndef _KERNEL_SOUND_H
#define _KERNEL_SOUND_H

#include <stdint.h>

struct fd_entry;

#define SOUND_RATE    48000u    /* what the hardware plays, 16-bit stereo */
#define SOUND_BLOCK   512u      /* frames mixed at a time, about 11 ms */

/* A sound card.  All of it is called with interrupts off. */
typedef struct {
    const char *name;
    int      ahead;             /* blocks to keep queued */
    int16_t *(*buffer)(void);   /* where the next SOUND_BLOCK frames go */
    void     (*submit)(void);   /* play them after what is queued */
    int      (*queued)(void);   /* blocks not finished yet */
} sound_card_t;

/* The card in use, NULL for none.  Returns the one before. */
const sound_card_t *sound_set_card(const sound_card_t *card);
const sound_card_t *sound_card(void);

/* Mix blocks until enough are queued; runs on every timer tick. */
void sound_tick(uint32_t tick);

/* /dev/dsp (one stream per open; all of them are mixed) and /dev/mixer.  Return
 * a negative errno on failure. */
int  sound_open(struct fd_entry *e, int mixer);
void sound_close(struct fd_entry *e);       /* what was written still plays */
long sound_write(struct fd_entry *e, const void *buf, uint32_t len);
long sound_ioctl(struct fd_entry *e, uint32_t req, uint32_t arg);
int  sound_poll(const struct fd_entry *e);

/* The keyboard's volume keys: change by `step` percent, 0 mutes or unmutes. */
void sound_volume_key(int step);

/* Registers the AC'97 driver (Intel ICH and what QEMU and VirtualBox emulate). */
void ac97_register(void);
/* And the one for Intel HD Audio, in PCs since about 2005. */
void hda_register(void);

#endif /* _KERNEL_SOUND_H */
