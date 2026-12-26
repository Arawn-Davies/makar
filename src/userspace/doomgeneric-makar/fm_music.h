#ifndef FM_MUSIC_H
#define FM_MUSIC_H

/* Plays Doom music (MUS or standard MIDI) on emulated AdLib-style FM voices, with
 * the instruments of the WAD's GENMIDI lump.  Uses no library or system calls. */

int  fm_init(const void *genmidi, int len, int rate);   /* 0, or -1: unusable lump */
int  fm_play(const void *song, int len, int loop);      /* 0, or -1: unknown format */
void fm_stop(void);
int  fm_playing(void);                                  /* or still fading out */
void fm_render(int *out, int frames);                   /* stereo, 16-bit range */

#endif
