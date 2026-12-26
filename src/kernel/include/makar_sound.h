#ifndef _MAKAR_SOUND_H
#define _MAKAR_SOUND_H

/* /dev/dsp and /dev/mixer: the calls and numbers of Linux's OSS interface. */

#define SNDCTL_DSP_RESET        0x5000      /* drop what has not played yet */
#define SNDCTL_DSP_SYNC         0x5001      /* wait until all of it has */
#define SNDCTL_DSP_SPEED        0xC0045002  /* int: samples per second */
#define SNDCTL_DSP_STEREO       0xC0045003  /* int: 0 mono, 1 stereo */
#define SNDCTL_DSP_GETBLKSIZE   0xC0045004  /* int: a good size for writes */
#define SNDCTL_DSP_SETFMT       0xC0045005  /* int: AFMT_* */
#define SNDCTL_DSP_CHANNELS     0xC0045006  /* int: 1 or 2 */
#define SNDCTL_DSP_POST         0x5008      /* a pause follows: start now */
#define SNDCTL_DSP_SETFRAGMENT  0xC004500A  /* int: count << 16 | log2(bytes) */
#define SNDCTL_DSP_GETFMTS      0x8004500B  /* int: mask of AFMT_* */
#define SNDCTL_DSP_GETOSPACE    0x8010500C  /* audio_buf_info */
#define SNDCTL_DSP_NONBLOCK     0x500E
#define SNDCTL_DSP_GETCAPS      0x8004500F
#define SNDCTL_DSP_GETODELAY    0x80045017  /* int: bytes still to be heard */

#define AFMT_QUERY   0
#define AFMT_U8      0x08
#define AFMT_S16_LE  0x10

/* int: left | right << 8, each 0-100.  The volume of everything. */
#define SOUND_MIXER_READ_VOLUME   0x80044D00
#define SOUND_MIXER_WRITE_VOLUME  0xC0044D00

#define SOUND_MIXER_READ_MUTE     0x80044D1C  /* int: 1 = silent */
#define SOUND_MIXER_WRITE_MUTE    0xC0044D1C

/* Makar's own: the programs playing.  GET fills in the entry for `index`, with
 * pid 0 for a free one, and fails past the last.  SET sets the volume of every
 * stream the entry's pid has. */
#define SOUND_MIXER_GET_STREAM    0xC0206D00  /* sound_stream_t */
#define SOUND_MIXER_SET_STREAM    0xC0206D01

typedef struct {
    int  index;
    int  pid;
    int  volume;        /* 0-100 */
    int  playing;
    char name[16];
} sound_stream_t;

typedef struct {
    int fragments;      /* that can be written without waiting */
    int fragstotal;
    int fragsize;       /* bytes */
    int bytes;          /* that can be written without waiting */
} audio_buf_info;

#endif /* _MAKAR_SOUND_H */
