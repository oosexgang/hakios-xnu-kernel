/*
 * Sound inside the kernel: the sinks /dev/darwin-audio's frames go to, the phone's speakers and what guards them, the audio DSP's
 * messages, the microphones. What a program sees of it: sys/board/uapi/audio.h.
 */
#ifndef _SYS_BOARD_AUDIO_H_
#define _SYS_BOARD_AUDIO_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/board/uapi/audio.h>

/*
 * For drivers. A sink is offered frames as they are written and says how many it took (the
 * rest are lost); it is called from the writer's thread and must not wait.
 */
typedef uint32_t (*darwin_audio_sink_t)(const int16_t *frames, uint32_t count);

void darwin_audio_set_sink(const char *name, darwin_audio_sink_t sink);
/* The volume Darwin has set last (DARWIN_AUDIO_SET_VOLUME): false if it has set none; *generation counts the settings. */
bool darwin_audio_volume(uint32_t *below, bool *muted, uint32_t *generation);
void darwin_haptic_pretend(uint32_t peak); /* a test's stand-in for Darwin's waveform: as if a write of this loudness came */

/*
 * The phone's speakers (bsd/dev/board/sound/speaker.c): its two Awinic amplifiers, set up as
 * Android's driver sets them up, from Android's own configuration file (see there).
 */
bool darwin_speaker_prepare(const uint8_t *acf, uint64_t size);       /* found, reset, configured: powered down, muted */
bool darwin_speaker_start(void);       /* powered up and unmuted at the lowest volume: only while the I2S clock runs */
bool darwin_speaker_volume(uint32_t below, uint32_t step_ms); /* below Android's level, in eighths of a dB; 6 dB a step */
bool darwin_speaker_healthy(void);     /* no fault reported; on one, both are powered down at once */
void darwin_speaker_stop(void);        /* faded out, muted, powered down, in Android's order; after a power-down at once
                                         * that did not read back, that tried again */
void darwin_speaker_quiesce(void);     /* powered down at once, without sleeping: on a panic's way out */
/* the amplifiers' own temperature and battery voltage read (every second while they play): the reduction they call for */
uint32_t darwin_speaker_monitor(bool tell);

/*
 * The speakers' guard (bsd/dev/board/sound/guard.c): what the samples go through in the feeder on their
 * way to the amplifiers, for want of the DSP's speaker protection. Levels in eighths of a dB.
 */
#define DARWIN_GUARD_SILENT    0xffffffffu     /* nothing reaches the speakers (the amplifiers off, or given up on and
                                                 * sent silence): nothing is held back */
struct darwin_guard_report {
	uint32_t blocks, rms_blocks, fast_blocks, slow_blocks;  /* blocks done, and in how many each average held the level down */
	uint32_t limited_frames;        /* frames in which the peak limiter turned the level down */
	uint32_t peak_in, peak_out;     /* the largest sample that came in and that went out */
	uint32_t least_peak_gain;       /* the peak limiter's least gain, in 1/65536 */
	uint64_t least_gain, gain;      /* the power guard's (with the monitor's) least gain and the latest, Q30 */
	uint64_t rms, fast, slow;       /* the averages now, the louder speaker's: Q30 of a full-scale square wave at Android's level */
};
#define DARWIN_GUARD_MAX_GAIN  (12 * 8)        /* the most gain before the guard: 12 dB */
void darwin_guard_configure(bool hpf, uint32_t gain);         /* the high-pass filter; `gain' before everything */
void darwin_guard_attenuation(uint32_t below);                 /* the amplifiers' level under Android's (or DARWIN_GUARD_SILENT):
                                                                 * what the limits are reckoned from */
void darwin_guard_monitor(uint32_t below);                     /* a reduction asked for by darwin_speaker_monitor() */
void darwin_guard_process(int16_t *frames, uint32_t count);    /* stereo frames, in place */
void darwin_guard_take_report(struct darwin_guard_report *report);   /* what happened since the last call */
int darwin_guard_decibels(uint64_t ratio);                     /* 10 log10 of a Q30 ratio, in tenths of a dB */
/* boot-arg rec_sound_fed=1: the recording (rec_sound=N) has what the guard let through instead of what Darwin wrote */
bool darwin_audio_recording_fed(void);
void darwin_audio_record_fed(const int16_t *frames, uint32_t count);

/*
 * The audio DSP's services, for the sound's path (bsd/dev/board/soc/adsp.c, bsd/dev/board/sound/sound.c).
 * darwin_adsp_apr() sends one APR packet to a service of the DSP (AFE 4, ASM 7, ADM 8) with the
 * given port and token (0: one of its own) and, with wait_ms, waits for the packet that carries
 * that token back. What is not waited for goes to the handler of events, if there is one and it
 * takes it (returns true). The handler is called on the link's thread and must not wait.
 */
struct darwin_apr_answer {
	uint32_t opcode, token, length;         /* length: of the payload, in bytes */
	uint32_t words[64];
};
typedef bool (*darwin_apr_events_t)(uint8_t service, uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload,
    uint32_t length);

bool darwin_adsp_apr(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t wait_ms, struct darwin_apr_answer *answer);

/* what the status of the DSP's basic answer (APR_BASIC_RSP_RESULT's second word) means: Qualcomm's ADSP_E*, 0 done */
static inline const char *
darwin_apr_status_name(uint32_t status)
{
	static const char *const names[] = { "ok", "failed", "bad parameter", "unsupported", "version", "unexpected", "panic",
		                             "no resource", "bad handle", "already", "not ready", "pending", "busy", "aborted",
		                             "preempted", "continue", "immediate", "not implemented", "need more", "no memory",
		                             "not there" };

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "an error this does not know";
}
void darwin_adsp_apr_events(darwin_apr_events_t handler);

void darwin_sound_dsp_up(void);        /* the DSP's audio services are up (adsp=1): boot-arg sound=N begins */
void darwin_sound_dsp_down(void);      /* before the DSP is shut down at the run's end: everything of the sound's stopped */
void darwin_sound_quiesce(void);       /* on a panic's way out: the amplifiers off, without sleeping */
/* the microphones' part of the memory the DSP sees (bsd/dev/board/sound/sound.c): false if it cannot be had; given back with _put() */
bool darwin_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes);
void darwin_audio_dsp_memory_put(void);
/* a second handler of the DSP's events (the microphones'), asked when the first does not take one */
void darwin_adsp_apr_events_second(darwin_apr_events_t handler);
/* boot-arg rec_sound_mic=1: the recording (rec_sound=N) has what the microphone hears (given with darwin_audio_record_fed()),
 * unless rec_sound_fed=1 is given too: that one comes first */
bool darwin_audio_recording_mic(void);
void darwin_mic_dsp_up(void);          /* the DSP's audio services are up (adsp=1): boot-arg mic=N begins */
void darwin_mic_dsp_down(void);        /* before the DSP is shut down at the run's end: what the microphones' path asked for given back */

#endif /* _SYS_BOARD_AUDIO_H_ */
