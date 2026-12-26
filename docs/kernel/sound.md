---
title: sound
parent: Kernel subsystems
grand_parent: Reference
---

# sound - /dev/dsp, the mixer, AC'97 and HD Audio

**Headers:** `kernel/include/kernel/sound.h`, `kernel/include/makar_sound.h` (shared with programs)
**Source:** `arch/i386/drivers/sound/` (`sound.c`, `ac97.c`, `hda.c`)

Programs play sound the way they do through OSS on Linux: open `/dev/dsp`, set the
format with `ioctl`, and `write` samples. The devices exist only when a sound card
was found at boot.

---

## /dev/dsp

Each `open` is a stream of its own, up to eight at once, and the kernel mixes them.
A stream starts as OSS has it: 8-bit unsigned, mono, 8000 samples a second.

| Call | Meaning |
|---|---|
| `SNDCTL_DSP_SETFMT` | `AFMT_U8` or `AFMT_S16_LE` |
| `SNDCTL_DSP_CHANNELS`, `SNDCTL_DSP_STEREO` | mono or stereo |
| `SNDCTL_DSP_SPEED` | 4000 to 48000 |
| `SNDCTL_DSP_SETFRAGMENT` | how much may wait to be played |
| `SNDCTL_DSP_GETOSPACE` | what can be written without waiting |
| `SNDCTL_DSP_GETODELAY` | what has been written and not heard yet |
| `SNDCTL_DSP_SYNC`, `SNDCTL_DSP_RESET` | wait for the end; drop the rest |

`write` waits while the stream is full (171 ms at most), or returns `EAGAIN` with
`O_NONBLOCK`. `poll` works. Closing does not cut off what was written.
Recording is not supported.

## /dev/mixer

`SOUND_MIXER_READ/WRITE_VOLUME` and `..._MUTE` act on everything. Makar adds
`SOUND_MIXER_GET_STREAM`, which lists the programs with sound open, and
`SOUND_MIXER_SET_STREAM`, which sets the volume of one of them. The desktop's
speaker icon and **Settings > Sound** use these. The volume and mute keys of a
keyboard are handled in the kernel, so they work in any program.

## How it plays

`write` converts to the card's format, 48 kHz 16-bit stereo, and fills the stream's
ring. On each timer tick `sound_tick()` adds the streams up in blocks of 512 frames
until enough blocks are queued on the card (`ahead`): three, 32 ms, for AC'97 and six
for HD Audio, which does not wait when it runs dry. With nothing to play no blocks
are queued; an AC'97 card then stops, and HD Audio plays silence.

## Drivers

A driver fills in a `sound_card_t`: how many blocks to keep queued, and three functions:
where the next block goes, play it, and how many blocks are still queued. It calls `sound_set_card()`, and
registers `sound_tick` with the timer. No interrupt handler is needed.

`ac97.c` drives Intel's ICH controllers, which QEMU (`-device AC97`) and VirtualBox
emulate and PCs of about 1999 to 2005 have.

`hda.c` drives Intel HD Audio (`-device intel-hda -device hda-output`), which PCs have
had since. The controller is the same everywhere, but the codec behind it is a graph of
converters, mixers, switches and pins that differs per machine. The driver follows each
line-out, speaker and headphone pin back to a converter and switches on what is on the
way. All outputs play at once: the speakers stay on with headphones plugged in. HDMI,
S/PDIF and recording are not supported, nor are laptops whose speakers need commands
of their own.

In QEMU, give `hda-output` the option `use-timer=off`, as `run.sh` does. Otherwise QEMU
drops 43 ms of sound each time it is held up, for example by drawing its window.

The first card that works is used. A graphics card's HD Audio has no analogue output, so
it is passed over.

## Testing

ktest `sound` runs the mixer against a card that records what it is given.
`shell-smoke` plays a tone with `play -t` through the AC'97 driver, or HD Audio with
`SOUND_CARD=hda ./run.sh iso test`. To listen to what
the card puts out, boot with `-audiodev wav,id=snd0,path=out.wav`.
