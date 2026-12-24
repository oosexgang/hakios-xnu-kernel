/*
 * darwin-audiod: the sound of the phone Darwin runs on as a process of Linux (gsi), played and recorded through
 * Android (osfmk/gsi/gsi_audio.h).
 *
 * darwin-launcher starts it before the kernel, with its end of their socket on GSI_AUDIO_AUDIOD_FD, and it says at once
 * what it can do
 * (GSI_AUDIO_HELLO): play and listen, through AAudio -- Android's sound server and the vendor's audio HAL under it,
 * whatever their version, so any phone's speakers, headphones and microphones, routed as Android routes them. Nothing
 * is opened until it is needed:
 *
 *   playing    the first GSI_AUDIO_PLAY opens an output stream (48 kHz, 16-bit stereo, low latency) and starts it; what the
 *              kernel sends goes into a ring at Darwin's volume (GSI_AUDIO_VOLUME: so many dB under the loudest, or
 *              muted), and AAudio's callback takes it from there, kept 40 ms behind what has come -- enough for the
 *              kernel's writes, which come in bursts of 10 to 20 ms by the clock of Darwin's audio server, not by the
 *              speakers'. Where more than 200 ms is waiting (the two clocks drift apart, or the stream was late to
 *              start) the oldest is skipped down to 40 ms; where it runs dry, silence until 40 ms have come again.
 *              Three seconds without sound and the stream is closed, so that Android may let its audio path sleep.
 *   listening  GSI_AUDIO_LISTEN opens an input stream (48 kHz, 16-bit mono, the preset for voice recognition: the vendor's
 *              light processing, not a call's); its callback sends what it hears to the kernel as it comes
 *              (GSI_AUDIO_HEARD, 20 ms at most a message). GSI_AUDIO_DEAF closes it.
 *
 * A stream Android takes away (a device unplugged, the audio server restarted) is opened again by the next sound. When
 * darwin-launcher's end of the socket goes, the streams are closed and it ends.
 *
 * Android's volumes, where its framework does not run (the GSI): AudioService gives the audio server's policy each
 * stream's range of indexes as it starts (AudioSystem::initStreamVolume), then their indexes. Without it every range
 * is -1 to -1, the policy's curves answer NaN for any index (VolumeCurve::volIndexToDb: "in order to let AudioService
 * initialize the min and max, convention is to use -1"), the track's volume is NaN and the vendor's HAL refuses it --
 * the Pixel 7 (20.12): "Can not set a stream output volume {nan, nan} outside [0,1]", the MMAP output's "HAL volume:
 * 0.000000", the stream running and nothing heard. So before each output stream, where no AudioService ("audio") is
 * registered: the music's range 0 to 100 and its index 100 on the default device, the curves' top -- 0 dB, as Android's
 * loudest; Darwin's own volume is in the samples. Through the platform's AudioSystem (libaudiobase from Android 17,
 * libaudioclient before; its C++ names), as root: the policy's MODIFY_AUDIO_SETTINGS check lets root through.
 *
 *   darwin-audiod                      (darwin-launcher's)
 *   darwin-audiod -t [SECONDS]         (by hand, as root: both streams opened and run for SECONDS (3), silence played;
 *                                       what they are, how they ran and how loud the microphone was, said)
 *   darwin-audiod -t -T [SECONDS]      (the same with a quiet tone, -30 dB of full scale at 440 Hz: it is heard)
 *
 * DARWIN_AUDIOD_QUIET=1 in its environment: everything as always, but what is played is silence -- for a test on a
 * phone whose speakers are not to sound; the log still says how much came and how loud it was.
 */
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "gsi_audio.h"

#define say(...)                fprintf(stderr, "darwin-audiod: " __VA_ARGS__)

#define RING_FRAMES             32768           /* 683 ms of stereo; a power of two */
#define KEEP_FRAMES             1920            /* 40 ms: how far behind what has come the callback is kept */
#define MOST_FRAMES             9600            /* 200 ms: more than this waiting, and the oldest is skipped */
#define IDLE_MS                 3000            /* no sound for this long: the output stream closed */

static int sock = GSI_AUDIO_AUDIOD_FD;

/* --- playing ----------------------------------------------------------------------------------------------------- */

static int16_t ring[RING_FRAMES * 2];
static _Atomic uint64_t ring_written, ring_read;
static uint64_t ring_full;                              /* frames that came with the ring full (the main thread's) */
static _Atomic uint64_t ring_skipped, ring_dry;         /* the callback's */
static bool ring_primed;                                /* (the callback's) */
static float gain = 1.0f;                               /* Darwin's volume (the main thread's) */
static bool quiet;                                      /* DARWIN_AUDIOD_QUIET: silence played */
static uint64_t came, came_sound;                       /* frames the kernel sent, and those not silence (since the open) */
static int came_peak;

static AAudioStream *out;
static _Atomic bool out_lost;                            /* AAudio took it away: closed and opened again by the next sound */
static int out_channels, out_format;
static uint64_t out_opened;                             /* streams opened, for the log */
static struct timespec last_sound;

static double
since(const struct timespec *t)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (double)(now.tv_sec - t->tv_sec) * 1e3 + (double)(now.tv_nsec - t->tv_nsec) / 1e6;
}

static aaudio_data_callback_result_t
play(AAudioStream *stream, void *user, void *data, int32_t frames)
{
	(void)stream;
	(void)user;
	const uint64_t written = atomic_load_explicit(&ring_written, memory_order_acquire);
	uint64_t read = atomic_load_explicit(&ring_read, memory_order_relaxed), avail = written - read;
	int32_t n = 0;

	if (avail > MOST_FRAMES) {
		atomic_fetch_add_explicit(&ring_skipped, avail - KEEP_FRAMES, memory_order_relaxed);
		read = written - KEEP_FRAMES;
		avail = KEEP_FRAMES;
	}
	if (ring_primed || avail >= KEEP_FRAMES) {
		n = avail < (uint64_t)frames ? (int32_t)avail : frames;
		ring_primed = n == frames;
		if (n < frames) {
			atomic_fetch_add_explicit(&ring_dry, 1, memory_order_relaxed);
		}
	}
	for (int32_t i = 0; i < frames; i++) {
		int16_t l = 0, r = 0;

		if (i < n) {
			l = ring[(read + (uint64_t)i) % RING_FRAMES * 2];
			r = ring[(read + (uint64_t)i) % RING_FRAMES * 2 + 1];
		}
		if (out_format == AAUDIO_FORMAT_PCM_FLOAT) {
			float *f = (float *)data + (size_t)i * (size_t)out_channels;

			if (out_channels == 1) {
				f[0] = ((float)l + (float)r) / 65536.0f;
			} else {
				f[0] = (float)l / 32768.0f;
				f[1] = (float)r / 32768.0f;
				for (int c = 2; c < out_channels; c++) {
					f[c] = 0.0f;
				}
			}
		} else {
			int16_t *s = (int16_t *)data + (size_t)i * (size_t)out_channels;

			if (out_channels == 1) {
				s[0] = (int16_t)(((int32_t)l + (int32_t)r) / 2);
			} else {
				s[0] = l;
				s[1] = r;
				for (int c = 2; c < out_channels; c++) {
					s[c] = 0;
				}
			}
		}
	}
	atomic_store_explicit(&ring_read, read + (uint64_t)n, memory_order_release);
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void
lost(AAudioStream *stream, void *user, aaudio_result_t error)
{
	(void)stream;
	(void)error;
	atomic_store((_Atomic bool *)user, true);
}

static AAudioStream *
open_stream(bool input, AAudioStream_dataCallback callback, _Atomic bool *gone, int *its_channels, int *its_format)
{
	AAudioStreamBuilder *b;
	AAudioStream *s = NULL;
	aaudio_result_t r;

	if ((r = AAudio_createStreamBuilder(&b)) != AAUDIO_OK) {
		say("AAudio_createStreamBuilder: %s\n", AAudio_convertResultToText(r));
		return NULL;
	}
	AAudioStreamBuilder_setDirection(b, input ? AAUDIO_DIRECTION_INPUT : AAUDIO_DIRECTION_OUTPUT);
	AAudioStreamBuilder_setSampleRate(b, GSI_AUDIO_RATE);
	AAudioStreamBuilder_setChannelCount(b, input ? 1 : 2);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
	AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	if (input) {
		AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
	} else {
		AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
		AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
	}
	AAudioStreamBuilder_setDataCallback(b, callback, NULL);
	AAudioStreamBuilder_setErrorCallback(b, lost, gone);
	atomic_store(gone, false);      /* (before there is a stream that can be lost) */
	r = AAudioStreamBuilder_openStream(b, &s);
	AAudioStreamBuilder_delete(b);
	if (r != AAUDIO_OK) {
		say("the %s stream: %s\n", input ? "input" : "output", AAudio_convertResultToText(r));
		return NULL;
	}
	const int rate = AAudioStream_getSampleRate(s), channels = AAudioStream_getChannelCount(s);
	const int format = AAudioStream_getFormat(s);
	if (rate != GSI_AUDIO_RATE || channels < 1 || (format != AAUDIO_FORMAT_PCM_I16 && format != AAUDIO_FORMAT_PCM_FLOAT)) {
		say("the %s stream is %d Hz, %d channels, format %d: not of use\n", input ? "input" : "output", rate, channels,
		    format);
		AAudioStream_close(s);
		return NULL;
	}
	/* (before the start: the callback, a thread of Android's, may run before requestStart() is back) */
	*its_channels = channels;
	*its_format = format;
	if ((r = AAudioStream_requestStart(s)) != AAUDIO_OK) {
		say("the %s stream's start: %s\n", input ? "input" : "output", AAudio_convertResultToText(r));
		AAudioStream_close(s);
		return NULL;
	}
	say("the %s stream: %d Hz, %d channel%s of %s, bursts of %d frames, %d buffered, %s, %s\n",
	    input ? "input" : "output", rate, channels, channels == 1 ? "" : "s",
	    format == AAUDIO_FORMAT_PCM_I16 ? "16-bit" : "float", AAudioStream_getFramesPerBurst(s),
	    AAudioStream_getBufferSizeInFrames(s),
	    AAudioStream_getPerformanceMode(s) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "low latency" : "not low latency",
	    AAudioStream_getSharingMode(s) == AAUDIO_SHARING_MODE_EXCLUSIVE ? "exclusive" : "shared");
	return s;
}

/* Android's volumes, without AudioService (above) */

#define AUDIO_STREAM_MUSIC              3
#define AUDIO_DEVICE_OUT_DEFAULT        0x40000000u     /* (the index of every device that has none of its own) */
#define VOLUME_INDEX_MOST               100             /* (the curves' scale: 100 is their 0 dB) */

static void
volumes_set(void)
{
	static bool said;
	static int (*init_volume)(int, int, int);                       /* AudioSystem::initStreamVolume */
	static int (*set_index_muted)(int, int, bool, uint32_t);        /* AudioSystem::setStreamVolumeIndex (16 on) */
	static int (*set_index)(int, int, uint32_t);                    /* (and before) */
	static void *(*check_service)(const char *);
	static void (*decref)(void *);
	static bool looked;

	if (!looked) {
		void *binder = dlopen("libbinder_ndk.so", RTLD_NOW);

		looked = true;
		if (binder != NULL) {
			*(void **)&check_service = dlsym(binder, "AServiceManager_checkService");
			*(void **)&decref = dlsym(binder, "AIBinder_decStrong");
		}
		for (int i = 0; i < 2 && init_volume == NULL; i++) {
			void *lib = dlopen(i == 0 ? "libaudiobase.so" : "libaudioclient.so", RTLD_NOW);

			if (lib == NULL) {
				continue;
			}
			*(void **)&init_volume = dlsym(lib, "_ZN7android11AudioSystem16initStreamVolumeE19audio_stream_type_tii");
			*(void **)&set_index_muted = dlsym(lib,
			    "_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_tib15audio_devices_t");
			*(void **)&set_index = dlsym(lib,
			    "_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_ti15audio_devices_t");
		}
	}
	if (check_service == NULL || decref == NULL) {
		return;
	}
	void *audio = check_service("audio");
	if (audio != NULL) {
		decref(audio);          /* (Android's framework runs: its volumes are its own) */
		return;
	}
	if (init_volume == NULL || (set_index_muted == NULL && set_index == NULL)) {
		if (!said) {
			say("no AudioService, and no AudioSystem to set Android's volumes by: they stay NaN, nothing is heard\n");
			said = true;
		}
		return;
	}
	const int r = init_volume(AUDIO_STREAM_MUSIC, 0, VOLUME_INDEX_MOST);
	const int s = set_index_muted != NULL ?
	    set_index_muted(AUDIO_STREAM_MUSIC, VOLUME_INDEX_MOST, false, AUDIO_DEVICE_OUT_DEFAULT) :
	    set_index(AUDIO_STREAM_MUSIC, VOLUME_INDEX_MOST, AUDIO_DEVICE_OUT_DEFAULT);
	if (r != 0 || s != 0 || !said) {
		say("no AudioService: the music's volume set by hand, its indexes 0 to %d (%d), at %d (%d)\n",
		    VOLUME_INDEX_MOST, r, VOLUME_INDEX_MOST, s);
		said = r == 0 && s == 0;
	}
}

static void
out_close(const char *why)
{
	if (out == NULL) {
		return;
	}
	say("the output stream closed (%s): %llu.%02llu s came, %llu.%02llu s of it sound, peak %d of 32768%s; %d underruns "
	    "of Android's; %llu ms skipped, %llu callbacks short, %llu ms lost to a full ring\n", why,
	    (unsigned long long)(came / GSI_AUDIO_RATE), (unsigned long long)(came % GSI_AUDIO_RATE * 100 / GSI_AUDIO_RATE),
	    (unsigned long long)(came_sound / GSI_AUDIO_RATE), (unsigned long long)(came_sound % GSI_AUDIO_RATE * 100 / GSI_AUDIO_RATE),
	    came_peak, quiet ? " (played as silence)" : "", AAudioStream_getXRunCount(out),
	    (unsigned long long)(atomic_load(&ring_skipped) * 1000 / GSI_AUDIO_RATE), (unsigned long long)atomic_load(&ring_dry),
	    (unsigned long long)(ring_full * 1000 / GSI_AUDIO_RATE));
	AAudioStream_requestStop(out);
	AAudioStream_close(out);
	out = NULL;
	atomic_store(&ring_skipped, 0);
	atomic_store(&ring_dry, 0);
	ring_full = 0;
	came = came_sound = 0;
	came_peak = 0;
}

static bool
out_open(void)
{
	/* (what came while there was no stream is dropped: the callback starts KEEP_FRAMES behind what comes next) */
	atomic_store(&ring_read, atomic_load(&ring_written));
	ring_primed = false;
	volumes_set();
	out = open_stream(false, play, &out_lost, &out_channels, &out_format);
	if (out == NULL) {
		return false;
	}
	out_opened++;
	return true;
}

/*
 * A stream Android would not give is asked for again after a while, not at the kernel's every 10 ms of sound: a
 * device with no output Android lets this process have (AAUDIO_ERROR_DISCONNECTED as it starts, on a Galaxy M21 with
 * no audio policy for it) filled the console with thousands of the same line. The wait doubles from 1 s to a minute
 * after each failure and is 0 again once a stream opens.
 */
struct retry {
	struct timespec next;
	int             wait_s;
};
static struct retry out_again;

static bool
retry_due(const struct retry *r)
{
	return since(&r->next) >= 0;
}

/* what came of asking: OPENED, or how long until it is asked again */
static void
retry_said(struct retry *r, bool opened, const char *which)
{
	if (opened) {
		r->wait_s = 0;
		return;
	}
	r->wait_s = r->wait_s == 0 ? 1 : r->wait_s >= 32 ? 60 : r->wait_s * 2;
	clock_gettime(CLOCK_MONOTONIC, &r->next);
	r->next.tv_sec += r->wait_s;
	say("no %s stream: asked again in %d s\n", which, r->wait_s);
}

static bool
out_retry(void)
{
	if (!retry_due(&out_again)) {
		return false;
	}
	retry_said(&out_again, out_open(), "output");
	return out != NULL;
}

/* the kernel's sound into the ring, at Darwin's volume */
static void
put(const int16_t *frames, uint32_t count)
{
	const uint64_t written = atomic_load_explicit(&ring_written, memory_order_relaxed);
	const uint64_t room = RING_FRAMES - (written - atomic_load_explicit(&ring_read, memory_order_acquire));

	int peak = 0;

	for (uint32_t i = 0; i < count * 2; i++) {
		peak = abs(frames[i]) > peak ? abs(frames[i]) : peak;
	}
	came += count;
	came_sound += peak > 8 ? count : 0;
	came_peak = peak > came_peak ? peak : came_peak;
	if (count > room) {
		ring_full += count - room;
		count = (uint32_t)room;
	}
	for (uint32_t i = 0; i < count * 2; i++) {
		float v = quiet ? 0.0f : (float)frames[i] * gain;

		ring[(written * 2 + i) % (RING_FRAMES * 2)] = (int16_t)(v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v);
	}
	atomic_store_explicit(&ring_written, written + count, memory_order_release);
}

/* --- listening --------------------------------------------------------------------------------------------------- */

static AAudioStream *in;
static _Atomic bool in_lost;
static bool listening;                                  /* the kernel listens, whether there is a stream or not (yet) */
static struct retry in_again;
static int in_channels, in_format;
static _Atomic uint64_t heard, heard_lost;
static _Atomic int heard_peak;

static aaudio_data_callback_result_t
hear(AAudioStream *stream, void *user, void *data, int32_t frames)
{
	(void)stream;
	(void)user;
	struct {
		struct gsi_audio_msg m;
		int16_t samples[GSI_AUDIO_HEARD_MOST];
	} msg;
	int peak = atomic_load_explicit(&heard_peak, memory_order_relaxed);

	for (int32_t done = 0; done < frames;) {
		const int32_t n = frames - done < GSI_AUDIO_HEARD_MOST ? frames - done : GSI_AUDIO_HEARD_MOST;

		for (int32_t i = 0; i < n; i++) {
			int32_t v = 0;

			for (int c = 0; c < in_channels; c++) {
				const size_t at = (size_t)(done + i) * (size_t)in_channels + (size_t)c;

				v += in_format == AAUDIO_FORMAT_PCM_FLOAT ? (int32_t)(((const float *)data)[at] * 32767.0f) :
				    ((const int16_t *)data)[at];
			}
			v /= in_channels;
			v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
			msg.samples[i] = (int16_t)v;
			peak = abs(v) > peak ? abs(v) : peak;
		}
		msg.m = (struct gsi_audio_msg){ .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_HEARD, .a = { (uint32_t)n, 0, 0, 0 } };
		if (sock >= 0 && send(sock, &msg, sizeof(msg.m) + (size_t)n * 2, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
			atomic_fetch_add_explicit(&heard_lost, (uint64_t)n, memory_order_relaxed);
		}
		atomic_fetch_add_explicit(&heard, (uint64_t)n, memory_order_relaxed);
		done += n;
	}
	atomic_store_explicit(&heard_peak, peak, memory_order_relaxed);
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void
in_close(const char *why)
{
	if (in == NULL) {
		return;
	}
	say("the input stream closed (%s): %llu.%02llu s heard, peak %d of 32768, %llu ms not taken by the kernel, %d "
	    "overruns of Android's\n", why, (unsigned long long)(atomic_load(&heard) / GSI_AUDIO_RATE),
	    (unsigned long long)(atomic_load(&heard) % GSI_AUDIO_RATE * 100 / GSI_AUDIO_RATE), atomic_load(&heard_peak),
	    (unsigned long long)(atomic_load(&heard_lost) * 1000 / GSI_AUDIO_RATE), AAudioStream_getXRunCount(in));
	AAudioStream_requestStop(in);
	AAudioStream_close(in);
	in = NULL;
}

static void
in_open(void)
{
	atomic_store(&heard, 0);
	atomic_store(&heard_lost, 0);
	atomic_store(&heard_peak, 0);
	in = open_stream(true, hear, &in_lost, &in_channels, &in_format);
}

/* the kernel listens and there is no stream: Android would not give one, or took it away (its audio server ended) */
static void
in_retry(void)
{
	if (listening && in == NULL && retry_due(&in_again)) {
		in_open();
		retry_said(&in_again, in != NULL, "input");
	}
}

/* --- by hand ----------------------------------------------------------------------------------------------------- */

static int
test(int seconds, bool tone)
{
	int16_t burst[480 * 2];
	double phase = 0.0;

	sock = -1;
	say("a test of %d s: %s played, the microphone listened to\n", seconds, tone ? "a quiet tone (-30 dB, 440 Hz)" :
	    "silence");
	if (!out_open()) {
		return 1;
	}
	in_open();
	/* (10 ms at a time, as the kernel writes) */
	for (int i = 0; i < seconds * 100; i++) {
		for (int f = 0; f < 480; f++) {
			const int16_t v = tone ? (int16_t)(1036.0 * sin(phase)) : 0;

			phase += 2.0 * M_PI * 440.0 / GSI_AUDIO_RATE;
			burst[f * 2] = burst[f * 2 + 1] = v;
		}
		put(burst, 480);
		usleep(10000);
	}
	const bool out_ok = !atomic_load(&out_lost), in_ok = in != NULL && !atomic_load(&in_lost);
	out_close("the test's end");
	in_close("the test's end");
	say("%s\n", out_ok && in_ok ? "both streams ran" : !out_ok ? "the output stream was lost" :
	    in == NULL ? "no input stream" : "the input stream was lost");
	return out_ok && in_ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
	struct {
		struct gsi_audio_msg m;
		int16_t samples[GSI_AUDIO_PLAY_MOST * 2];
	} msg;

	signal(SIGPIPE, SIG_IGN);
	quiet = getenv("DARWIN_AUDIOD_QUIET") != NULL && strcmp(getenv("DARWIN_AUDIOD_QUIET"), "0") != 0;
	if (quiet) {
		say("DARWIN_AUDIOD_QUIET: what Darwin plays is played as silence\n");
	}
	if (argc >= 2 && strcmp(argv[1], "-t") == 0) {
		const bool tone = argc >= 3 && strcmp(argv[2], "-T") == 0;
		const int seconds = argc > 2 + tone ? atoi(argv[2 + tone]) : 3;

		return test(seconds > 0 ? seconds : 3, tone);
	}
	if (argc != 1) {
		fprintf(stderr, "usage: darwin-audiod (darwin-launcher's) | darwin-audiod -t [-T] [SECONDS]\n");
		return 2;
	}
	struct gsi_audio_msg hello = { .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_HELLO, .a = { GSI_AUDIO_CAN_PLAY | GSI_AUDIO_CAN_LISTEN, 0, 0, 0 } };
	if (send(sock, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t)sizeof(hello)) {
		say("no darwin-launcher: %s\n", strerror(errno));
		return 1;
	}
	for (;;) {
		struct pollfd pfd = { .fd = sock, .events = POLLIN };
		/* (a stream that is lost wakes nobody who waits for the kernel: looked at twice a second while there is one) */
		const int ready = poll(&pfd, 1, out != NULL || listening ? 500 : -1);

		if (atomic_load(&out_lost)) {
			out_close("Android took it away");
		}
		if (in != NULL && atomic_load(&in_lost)) {
			in_close("Android took it away");
		}
		in_retry();
		if (out != NULL && since(&last_sound) > IDLE_MS) {
			out_close("no sound for 3 s");
		}
		if (ready < 0 && errno == EINTR) {
			continue;
		}
		if (ready <= 0) {
			continue;
		}
		const ssize_t got = recv(sock, &msg, sizeof(msg), 0);
		if (got <= 0) {
			break;
		}
		if ((size_t)got < sizeof(msg.m) || msg.m.magic != GSI_AUDIO_MAGIC) {
			continue;
		}
		switch (msg.m.op) {
		case GSI_AUDIO_PLAY:
			if (msg.m.a[0] > GSI_AUDIO_PLAY_MOST || (size_t)got != sizeof(msg.m) + (size_t)msg.m.a[0] * 4) {
				break;
			}
			clock_gettime(CLOCK_MONOTONIC, &last_sound);
			if (out == NULL && !out_retry()) {
				break;
			}
			put(msg.samples, msg.m.a[0]);
			break;
		case GSI_AUDIO_VOLUME:
			gain = msg.m.a[1] ? 0.0f : powf(10.0f, -(float)msg.m.a[0] / 160.0f);
			break;
		case GSI_AUDIO_LISTEN:
			listening = true;
			in_again = (struct retry){ 0 };
			in_retry();
			break;
		case GSI_AUDIO_DEAF:
			listening = false;
			in_close("Darwin stopped listening");
			break;
		}
	}
	out_close("darwin-launcher is gone");
	in_close("darwin-launcher is gone");
	say("darwin-launcher is gone: %llu output streams were opened\n", (unsigned long long)out_opened);
	return 0;
}
