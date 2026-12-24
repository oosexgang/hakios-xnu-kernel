/*
 * Darwin arch/um: the sound of the phone the kernel runs on, which Android plays and records, and what the launcher,
 * the kernel and the sound's host say to each other.
 *
 * Darwin plays through its audio plug-in (components/audio/audio_plugin.c), which writes 48 kHz stereo to
 * /dev/darwin-audio (bsd/dev/board/audio.c), and listens through it to /dev/darwin-mic. On a phone of its own a sink
 * of the board's plays what is written and the codec's driver fills the microphone (bsd/dev/board/sound.c, mic.c);
 * here both are Android's, and what plays and listens is darwin-audiod (gsi/daemons/audiod), a process of Android's that
 * the launcher starts before the kernel. It plays and records through AAudio, which is Android's sound server
 * (audioserver) and the vendor's audio HAL under it, whatever their version: any phone's speakers, headphones and
 * microphones, routed as Android routes them.
 *
 * They talk on one SOCK_SEQPACKET socket pair: a message is one read, struct uma_msg and what follows it.
 * darwin-audiod has its end on UMA_AUDIOD_FD; its first message, UMA_HELLO, says what it can do. Where it can do
 * anything the launcher gives the kernel the other end (the device tree's /um-audio: "fd", "can"), and the kernel
 * (bsd/dev/um/um_audio.c) is then the sink of /dev/darwin-audio, sending what is written (UMA_PLAY) and Darwin's
 * volume (UMA_VOLUME), and makes /dev/darwin-mic, whose opening and last close start and stop the listening
 * (UMA_LISTEN, UMA_DEAF) and whose reads take what was heard (UMA_HEARD). Neither side ever waits on the other: a
 * message there is no room for is lost (and counted).
 *
 *   darwin-audiod                      (umk's)
 *   darwin-audiod -t [SECONDS]         (by hand, as root: an output stream and an input stream opened and run, silence
 *                                       played, what they are and how they ran said; -T: a quiet tone instead)
 */
#ifndef _UM_UM_AUDIO_H_
#define _UM_UM_AUDIO_H_

#include <stdint.h>

#define UMA_MAGIC               0x31414d55u             /* "UMA1" */
#define UMA_AUDIOD_FD           3                       /* (darwin-audiod's) its end of the socket */
#define UMA_RATE                48000                   /* both ways */
#define UMA_PLAY_MOST           1024                    /* frames in one UMA_PLAY (bsd/dev/board/audio.c's CHUNK_FRAMES) */
#define UMA_HEARD_MOST          960                     /* samples in one UMA_HEARD: 20 ms */

enum {
	/* darwin-audiod -> launcher: a[0] UMA_CAN_* (0: nothing, and it ends) */
	UMA_HELLO       = 1,
	/* kernel -> darwin-audiod: a[0] frames of 16-bit stereo follow (at most UMA_PLAY_MOST) */
	UMA_PLAY        = 2,
	/* kernel -> darwin-audiod: Darwin's volume: a[0] eighths of a dB under the loudest, a[1] muted */
	UMA_VOLUME      = 3,
	/* kernel -> darwin-audiod: /dev/darwin-mic opened: listen */
	UMA_LISTEN      = 4,
	/* kernel -> darwin-audiod: closed: stop */
	UMA_DEAF        = 5,
	/* darwin-audiod -> kernel: a[0] samples of 16-bit mono follow (at most UMA_HEARD_MOST) */
	UMA_HEARD       = 6,
};

#define UMA_CAN_PLAY            0x1
#define UMA_CAN_LISTEN          0x2

struct uma_msg {
	uint32_t        magic, op;
	uint32_t        a[4];
};

#endif /* _UM_UM_AUDIO_H_ */
