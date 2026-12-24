/*
 * Darwin GSI: the sound of the phone the kernel runs on, which Android plays and records, and what the launcher,
 * the kernel and the sound's host say to each other.
 *
 * Darwin plays through its audio plug-in (userland/components/audio/audio_plugin.c), which writes 48 kHz stereo to
 * /dev/darwin-audio (bsd/dev/board/audio.c), and listens through it to /dev/darwin-mic. On a phone of its own a sink
 * of the board's plays what is written and the codec's driver fills the microphone (bsd/dev/board/sound.c, mic.c);
 * here both are Android's, and what plays and listens is darwin-audiod (gsi/daemons/audiod), a process of Android's that
 * the launcher starts before the kernel. It plays and records through AAudio, which is Android's sound server
 * (audioserver) and the vendor's audio HAL under it, whatever their version: any phone's speakers, headphones and
 * microphones, routed as Android routes them.
 *
 * They talk on one SOCK_SEQPACKET socket pair: a message is one read, struct gsi_audio_msg and what follows it.
 * darwin-audiod has its end on GSI_AUDIO_AUDIOD_FD; its first message, GSI_AUDIO_HELLO, says what it can do. Where it
 * can do anything the launcher gives the kernel the other end (the device tree's /gsi-audio: "fd", "can"), and the
 * kernel
 * (bsd/dev/gsi/gsi_audio.c) is then the sink of /dev/darwin-audio, sending what is written (GSI_AUDIO_PLAY) and
 * Darwin's volume (GSI_AUDIO_VOLUME), and makes /dev/darwin-mic, whose opening and last close start and stop the
 * listening
 * (GSI_AUDIO_LISTEN, GSI_AUDIO_DEAF) and whose reads take what was heard (GSI_AUDIO_HEARD). Neither side ever waits on
 * the other: a message there is no room for is lost (and counted).
 *
 *   darwin-audiod                      (darwin-launcher's)
 *   darwin-audiod -t [SECONDS]         (by hand, as root: an output stream and an input stream opened and run, silence
 *                                       played, what they are and how they ran said; -T: a quiet tone instead)
 */
#ifndef _GSI_AUDIO_H_
#define _GSI_AUDIO_H_

#include <stdint.h>

#define GSI_AUDIO_MAGIC         0x31415347u             /* "GSA1" */
#define GSI_AUDIO_AUDIOD_FD     3                       /* (darwin-audiod's) its end of the socket */
#define GSI_AUDIO_RATE          48000                   /* both ways */
#define GSI_AUDIO_PLAY_MOST     1024                    /* frames in one GSI_AUDIO_PLAY (bsd/dev/board/audio.c's CHUNK_FRAMES) */
#define GSI_AUDIO_HEARD_MOST    960                     /* samples in one GSI_AUDIO_HEARD: 20 ms */

enum {
	/* darwin-audiod -> launcher: a[0] GSI_AUDIO_CAN_* (0: nothing, and it ends) */
	GSI_AUDIO_HELLO = 1,
	/* kernel -> darwin-audiod: a[0] frames of 16-bit stereo follow (at most GSI_AUDIO_PLAY_MOST) */
	GSI_AUDIO_PLAY  = 2,
	/* kernel -> darwin-audiod: Darwin's volume: a[0] eighths of a dB under the loudest, a[1] muted */
	GSI_AUDIO_VOLUME = 3,
	/* kernel -> darwin-audiod: /dev/darwin-mic opened: listen */
	GSI_AUDIO_LISTEN = 4,
	/* kernel -> darwin-audiod: closed: stop */
	GSI_AUDIO_DEAF  = 5,
	/* darwin-audiod -> kernel: a[0] samples of 16-bit mono follow (at most GSI_AUDIO_HEARD_MOST) */
	GSI_AUDIO_HEARD = 6,
};

#define GSI_AUDIO_CAN_PLAY      0x1
#define GSI_AUDIO_CAN_LISTEN    0x2

struct gsi_audio_msg {
	uint32_t        magic, op;
	uint32_t        a[4];
};

#endif /* _GSI_AUDIO_H_ */
