/*
 * darwin-audiod (gsi/daemons/audiod/audiod.c), compiled as it is. The test is Android's AAudio under it (fakeaaudio/): streams
 * that have the channels and the format they like, whose callback runs before requestStart() is back, that are refused and
 * taken away; and the kernel at the other end of the socket.
 *
 *   audiod_test SCENARIO           one scenario a process
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <aaudio/AAudio.h>
#include "gsi_audio.h"

int audiod_main(int argc, char **argv);

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- AAudio ---- */

struct AAudioStreamBuilder {
	bool input;
	AAudioStream_dataCallback data;
	AAudioStream_errorCallback error;
	void *user;
};
struct AAudioStream {
	struct AAudioStreamBuilder of;
	int channels, format;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static AAudioStream *streams[2];                /* the ones that run: played, listened to */
static unsigned opened[2], asked[2], refuse[2]; /* how many of each were given, asked for, and are still to be refused */
static int channels[2] = { 2, 1 }, format[2] = { AAUDIO_FORMAT_PCM_I16, AAUDIO_FORMAT_PCM_I16 };

#define FRAMES  480
#define GUARD   0x5a
static union {
	uint8_t bytes[2][FRAMES * 8 * 4];
	int16_t s16[2][FRAMES * 8 * 2];
	float f32[2][FRAMES * 8];
} buffer;

/* the callback run once, as Android's thread runs it: every byte of its buffer is to be written, and none after it */
static void
pulls(AAudioStream *s)
{
	const size_t room = (size_t)FRAMES * (size_t)s->channels * (s->format == AAUDIO_FORMAT_PCM_FLOAT ? 4 : 2);
	uint8_t *at = buffer.bytes[s->of.input];
	size_t left = 0;

	if (!s->of.input) {
		memset(at, GUARD, sizeof(buffer.bytes[0]));
	}
	s->of.data(s, NULL, at, FRAMES);
	if (s->of.input) {
		return;
	}
	for (size_t i = 0; i < room; i += 2) {
		left += at[i] == GUARD && at[i + 1] == GUARD;
	}
	CHECK(left == 0, "%zu samples of %zu were not written: what was in the buffer is played", left, room / 2);
	for (size_t i = room; i < sizeof(buffer.bytes[0]); i++) {
		if (at[i] != GUARD) {
			CHECK(at[i] == GUARD, "written %zu bytes past the buffer's end", i - room);
			break;
		}
	}
}

/* the stream that runs, its callback run once; false: there is none */
static bool
runs(bool input)
{
	pthread_mutex_lock(&lock);
	AAudioStream *s = streams[input];
	if (s != NULL) {
		pulls(s);
	}
	pthread_mutex_unlock(&lock);
	return s != NULL;
}

static bool
taken_away(bool input)
{
	pthread_mutex_lock(&lock);
	AAudioStream *s = streams[input];
	if (s != NULL) {
		s->of.error(s, s->of.user, AAUDIO_ERROR_DISCONNECTED);
	}
	pthread_mutex_unlock(&lock);
	return s != NULL;
}

const char *AAudio_convertResultToText(aaudio_result_t r) { return r == AAUDIO_OK ? "OK" : "DISCONNECTED"; }
aaudio_result_t
AAudio_createStreamBuilder(AAudioStreamBuilder **b)
{
	*b = calloc(1, sizeof(**b));
	return AAUDIO_OK;
}
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *b, int32_t d) { b->input = d == AAUDIO_DIRECTION_INPUT; }
#define TAKES(name) void AAudioStreamBuilder_##name(AAudioStreamBuilder *b, int32_t v) { (void)b, (void)v; }
TAKES(setSampleRate) TAKES(setChannelCount) TAKES(setFormat) TAKES(setSharingMode) TAKES(setPerformanceMode)
TAKES(setInputPreset) TAKES(setUsage) TAKES(setContentType)
void
AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, AAudioStream_dataCallback callback, void *user)
{
	(void)user;
	b->data = callback;
}
void
AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, AAudioStream_errorCallback callback, void *user)
{
	b->error = callback;
	b->user = user;
}
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b) { free(b); return AAUDIO_OK; }
aaudio_result_t
AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **stream)
{
	aaudio_result_t r = AAUDIO_OK;

	pthread_mutex_lock(&lock);
	asked[b->input]++;
	if (refuse[b->input] > 0) {
		refuse[b->input]--;
		r = AAUDIO_ERROR_DISCONNECTED;
	} else {
		AAudioStream *s = calloc(1, sizeof(*s));

		s->of = *b;
		s->channels = channels[b->input];
		s->format = format[b->input];
		opened[b->input]++;
		*stream = s;
	}
	pthread_mutex_unlock(&lock);
	return r;
}
aaudio_result_t
AAudioStream_requestStart(AAudioStream *s)
{
	pthread_mutex_lock(&lock);
	streams[s->of.input] = s;
	pulls(s);                       /* (the callback's thread is quicker than this one) */
	pthread_mutex_unlock(&lock);
	return AAUDIO_OK;
}
aaudio_result_t AAudioStream_requestStop(AAudioStream *s) { (void)s; return AAUDIO_OK; }
aaudio_result_t
AAudioStream_close(AAudioStream *s)
{
	pthread_mutex_lock(&lock);
	if (streams[s->of.input] == s) {
		streams[s->of.input] = NULL;
	}
	pthread_mutex_unlock(&lock);
	free(s);
	return AAUDIO_OK;
}
int32_t AAudioStream_getSampleRate(AAudioStream *s) { (void)s; return GSI_AUDIO_RATE; }
int32_t AAudioStream_getChannelCount(AAudioStream *s) { return s->channels; }
int32_t AAudioStream_getFormat(AAudioStream *s) { return s->format; }
int32_t AAudioStream_getFramesPerBurst(AAudioStream *s) { (void)s; return FRAMES; }
int32_t AAudioStream_getBufferSizeInFrames(AAudioStream *s) { (void)s; return FRAMES * 2; }
int32_t AAudioStream_getPerformanceMode(AAudioStream *s) { (void)s; return AAUDIO_PERFORMANCE_MODE_LOW_LATENCY; }
int32_t AAudioStream_getSharingMode(AAudioStream *s) { (void)s; return AAUDIO_SHARING_MODE_SHARED; }
int32_t AAudioStream_getXRunCount(AAudioStream *s) { (void)s; return 0; }

/* ---- the kernel ---- */

static int launcher;
static struct {
	struct gsi_audio_msg m;
	int16_t samples[GSI_AUDIO_PLAY_MOST * 2];
} msg;

static void
sends(uint32_t op, uint32_t a0, uint32_t a1)
{
	const struct gsi_audio_msg m = { .magic = GSI_AUDIO_MAGIC, .op = op, .a = { a0, a1 } };

	send(launcher, &m, sizeof(m), 0);
}

/* COUNT frames of sound, as loud as said, left and right */
static void
plays(uint32_t count, int16_t left, int16_t right)
{
	msg.m = (struct gsi_audio_msg){ .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_PLAY, .a = { count } };
	for (uint32_t i = 0; i < count; i++) {
		msg.samples[2 * i] = left;
		msg.samples[2 * i + 1] = right;
	}
	send(launcher, &msg, sizeof(msg.m) + count * 4, 0);
	usleep(2000);
}

/* the next message of KIND within a second */
static bool
says(uint32_t kind)
{
	for (int i = 0; i < 1000; i++) {
		while (recv(launcher, &msg, sizeof(msg), MSG_DONTWAIT) > 0) {
			if (msg.m.op == kind) {
				return true;
			}
		}
		usleep(1000);
	}
	return false;
}

/* whether WHAT comes to be at least TO within MS */
static bool
comes(const unsigned *what, unsigned to, unsigned ms)
{
	unsigned now = 0;

	for (unsigned i = 0; i <= ms / 5 && now < to; i++) {
		pthread_mutex_lock(&lock);
		now = *what;
		pthread_mutex_unlock(&lock);
		usleep(5000);
	}
	return now >= to;
}

/* ---- scenarios ---- */

/* Darwin's sound at Darwin's volume, 40 ms behind; and what is no message is none */
static void
sound(void)
{
	sends(GSI_AUDIO_VOLUME, 48, 0);                         /* 6 dB down */
	send(launcher, "nonsense", 8, 0);
	msg.m = (struct gsi_audio_msg){ .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_PLAY, .a = { GSI_AUDIO_PLAY_MOST + 1 } };
	send(launcher, &msg, sizeof(msg), 0);
	for (int i = 0; i < 3; i++) {
		plays(480, 10000, -10000);
	}
	CHECK(comes(&opened[0], 1, 1000) && runs(false) && buffer.s16[0][0] == 0, "nothing before 40 ms have come");
	plays(480, 10000, -10000);
	CHECK(runs(false) && abs(buffer.s16[0][0] - 5012) < 3 && abs(buffer.s16[0][1] + 5012) < 3, "6 dB down: %d and %d",
	    buffer.s16[0][0], buffer.s16[0][1]);
	sends(GSI_AUDIO_VOLUME, 0, 1);
	for (int i = 0; i < 25; i++) {
		plays(480, 10000, 10000);
	}
	CHECK(runs(false) && buffer.s16[0][0] == 0, "muted, and what waited too long is skipped: %d", buffer.s16[0][0]);
}

/* a stream of one channel, of floats, after one of two: the callback is not told of the one before */
static void
other_stream(void)
{
	plays(480, 1000, 1000);
	CHECK(comes(&opened[0], 1, 1000), "played");
	pthread_mutex_lock(&lock);
	channels[0] = 1;
	pthread_mutex_unlock(&lock);
	CHECK(taken_away(false), "the headphones are pulled out");
	for (int i = 0; i < 300 && !comes(&opened[0], 2, 0); i++) {
		plays(480, 1000, 3000);
	}
	for (int i = 0; i < 4; i++) {
		plays(480, 1000, 3000);
	}
	CHECK(comes(&opened[0], 2, 0) && runs(false) && buffer.s16[0][0] == 2000, "both sides in one: %d", buffer.s16[0][0]);
}

/* a microphone of two channels of floats; the first samples come before the start is done */
static void
microphone(void)
{
	channels[1] = 2;
	format[1] = AAUDIO_FORMAT_PCM_FLOAT;
	for (unsigned i = 0; i < FRAMES; i++) {
		buffer.f32[1][2 * i] = 0.25f;
		buffer.f32[1][2 * i + 1] = 0.75f;
	}
	sends(GSI_AUDIO_LISTEN, 0, 0);
	CHECK(says(GSI_AUDIO_HEARD) && msg.m.a[0] == FRAMES && abs(msg.samples[0] - 16383) < 3 && abs(msg.samples[FRAMES - 1] - 16383) < 3,
	    "%d, and %d", msg.samples[0], msg.samples[FRAMES - 1]);
	sends(GSI_AUDIO_DEAF, 0, 0);
	usleep(100000);
	CHECK(!runs(true), "closed");
}

/* Android takes the microphone away while nothing is played, and will not give it back at once */
static void
microphone_lost(void)
{
	sends(GSI_AUDIO_LISTEN, 0, 0);
	CHECK(comes(&opened[1], 1, 1000), "listened to");
	pthread_mutex_lock(&lock);
	refuse[1] = 1;
	pthread_mutex_unlock(&lock);
	usleep(50000);
	CHECK(taken_away(true), "taken away");
	CHECK(comes(&asked[1], 2, 2000), "asked for again, without a word of the kernel's");
	CHECK(comes(&opened[1], 2, 3000), "and again after it was refused");
	sends(GSI_AUDIO_DEAF, 0, 0);
	usleep(700000);
	CHECK(!runs(true) && !comes(&asked[1], 4, 0), "Darwin does not listen any more: it is left alone");
}

/* no microphone as Darwin begins to listen: it is asked for again, but not all the time */
static void
microphone_refused(void)
{
	refuse[1] = 1;
	sends(GSI_AUDIO_LISTEN, 0, 0);
	CHECK(comes(&asked[1], 1, 1000), "asked for");
	for (int i = 0; i < 100; i++) {
		sends(GSI_AUDIO_VOLUME, 0, 0);
	}
	usleep(300000);
	CHECK(!comes(&asked[1], 2, 0), "not again at once");
	CHECK(comes(&opened[1], 1, 3000), "but a second or two later");
}

/* no output: asked for a second later, not at every sound */
static void
output_refused(void)
{
	refuse[0] = 1;
	for (int i = 0; i < 100; i++) {
		plays(480, 1000, 1000);
	}
	CHECK(comes(&asked[0], 1, 0) && asked[0] <= 2, "asked %u times", asked[0]);
	for (int i = 0; i < 400 && !comes(&opened[0], 1, 0); i++) {
		plays(480, 1000, 1000);
	}
	CHECK(comes(&opened[0], 1, 0), "given in the end");
}

static void *
daemon_runs(void *unused)
{
	static char name[] = "darwin-audiod", *argv[] = { name, NULL };

	(void)unused;
	audiod_main(1, argv);
	return NULL;
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "sound", sound }, { "other_stream", other_stream }, { "microphone", microphone },
		{ "microphone_lost", microphone_lost }, { "microphone_refused", microphone_refused },
		{ "output_refused", output_refused },
	};
	int pair[2], room = 1 << 20;
	pthread_t thread;

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
			continue;
		}
		if (strcmp(argv[1], scenarios[i].name) != 0) {
			continue;
		}
		/* (the daemon's end is where darwin-launcher puts it, whatever the runner has open there; the test's anywhere above) */
		socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
		launcher = fcntl(pair[1], F_DUPFD, 10);
		if (pair[0] != GSI_AUDIO_AUDIOD_FD) {
			dup2(pair[0], GSI_AUDIO_AUDIOD_FD);
		}
		setsockopt(launcher, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
		setsockopt(GSI_AUDIO_AUDIOD_FD, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
		pthread_create(&thread, NULL, daemon_runs, NULL);
		CHECK(says(GSI_AUDIO_HELLO) && msg.m.a[0] == (GSI_AUDIO_CAN_PLAY | GSI_AUDIO_CAN_LISTEN), "it says what it can do");
		scenarios[i].run();
		fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
		_exit(failures != 0);
	}
	return argc < 2 ? 0 : 2;
}
