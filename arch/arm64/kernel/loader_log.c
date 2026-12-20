/*
 * The log this kernel keeps for the loader that started it: every character of the console, from the first line of C
 * code to the last of a panic, in a buffer the loader finds through loader_live (loader_return.c) while the kernel runs
 * and is handed when the run ends.
 *
 * Three parts: the start of the boot as it is, a ring with the latest, and the lines worth keeping whatever the ring
 * loses. How the pieces are put together on the way out is loader_return()'s order: loader_log_linearize(), the kept
 * lines, the kernel's message buffer, a panic's text.
 */
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/board/loader.h>

#include "loader_log.h"

/*
 * The console log handed back to the loader. A long session writes more than fits, and both
 * ends matter: the start of the boot is kept as it is, and of everything after it the most
 * recent part (a ring); room is left for what is appended on the way out (the kernel message
 * buffer, a panic's text). loader_log_linearize() puts the pieces in order before returning.
 *
 * Also referenced from the early exception vector in start.s, which writes it back to RAM 64 bytes (a
 * cache line) at a time from its first byte, not from the start of that byte's line. Hence the alignment:
 * otherwise, whenever the log's last characters lay at the start of a line, that line was not written
 * back, and they were lost with the MMU switched off.
 */
char     loader_log[LOADER_LOG_SIZE] __attribute__((aligned(64)));
uint32_t loader_log_len;
uint32_t loader_log_ring_at;             /* where the next character goes in the ring */
bool     loader_log_wrapped;
static bool     loader_log_linear;       /* the pieces have been put in order: only appending from now on */
static char     loader_log_scratch[LOADER_LOG_RING];

/*
 * Characters come from every processor, and from interrupt handlers on top of whatever was
 * writing one. The lock is of the simplest kind, good from the first line of C code to the
 * last of a panic; whoever cannot have it for a long while (its holder is gone: a panic
 * inside this very function) goes ahead without it.
 *
 * It holds its holder's MPIDR affinity, plus one (0: free), read from the processor itself and
 * so there from the first instruction: a processor that finds it holds the lock already (a panic
 * while it was writing) goes ahead at once. And once somebody has waited the long while in vain,
 * nobody waits for it again: the processor that holds it is not coming back, and without that
 * every later character, of every processor, would wait as long -- hours for the rest of a log.
 */
static uint32_t loader_log_lock;
static bool     loader_log_lock_broken;

static void loader_log_put_locked(char c);

/* With interrupts off. true: taken, to be let go of; false: the log is written without it. */
static bool
loader_log_lock_take(void)
{
	uint32_t me = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") & 0xffffff) + 1, holder;
	uint32_t tries = os_atomic_load(&loader_log_lock_broken, relaxed) ? 1 : 10000000;

	if (os_atomic_load(&loader_log_lock, relaxed) == me) {
		return false;
	}
	for (uint32_t i = 0; i < tries; i++) {
		if (os_atomic_cmpxchg(&loader_log_lock, 0, me, acquire)) {
			return true;
		}
	}
	holder = os_atomic_load(&loader_log_lock, relaxed);
	if (!os_atomic_xchg(&loader_log_lock_broken, true, relaxed)) {
		char note[128];

		snprintf(note, sizeof(note), "\n[the log's lock was not let go of by MPIDR 0x%x: written without it from now on]\n",
		    holder != 0 ? holder - 1 : 0);
		for (const char *c = note; *c != 0; c++) {
			loader_log_put_locked(*c);
		}
	}
	return false;
}

/*
 * Lines worth keeping whatever the ring loses: a driver's or a library's of ours being brought up
 * ("dtouch: ", "dgpu: ", "darwin26: ", "exec: ") are copied here as they pass, and appended to the log on
 * the way out (the stock daemons' chatter can push them out of the ring in a minute).
 */
#define LOADER_KEEP_SIZE (96 * 1024)
static char     loader_keep[LOADER_KEEP_SIZE];
static uint32_t loader_keep_len;
static char     loader_keep_line[512];
static uint32_t loader_keep_line_len;
static volatile bool loader_keep_replaying;

/* Whether LINE, whole and ended by a 0, has WORD in it. */
static bool
line_has(const char *line, const char *word)
{
	return strnstr(line, word, strlen(line)) != NULL;
}

/* keep_words="a,b": any line containing one of them (e.g. the wallpaper's: keep_words=oster,allpaper) */
static bool
line_has_kept_word(const char *line)
{
	static char words[128];
	static bool known;

	if (!known) {
		known = true;
		if (!PE_parse_boot_arg_str("keep_words", words, sizeof(words))) {
			words[0] = 0;
		}
	}
	for (const char *w = words; *w != 0;) {
		size_t n = 0;

		while (w[n] != 0 && w[n] != ',') {
			n++;
		}
		for (const char *l = line; n != 0 && *l != 0; l++) {
			if (strncmp(l, w, n) == 0) {
				return true;
			}
		}
		w += w[n] != 0 ? n + 1 : n;
	}
	return false;
}

static bool
loader_keep_wanted(const char *line)
{
	static const char *const beginnings[] = { "dtouch: ", "dgpu: ", "darwin26: ", "exec: ", "darwin: crash ", "darwin:   x0 ",
		"darwin:   frame " };
	/* what the window server or the home screen says when it gives up: an assertion, an exception, an abort, a watchdog, its end */
	static const char *const ends[] = { "ssert", "xception", "erminat", "atal", "bort", "atchdog", "8badf00d", "BUG IN", "rash",
		"exit reason", "exited " };
	static unsigned dyld_lines;

	if (line_has_kept_word(line)) {
		return true;
	}
	/* (launchd's line about one of the two going away is the respring the user sees as a log out) */
	if (line_has(line, "SpringB") || line_has(line, "backboa")) {
		for (unsigned i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
			if (line_has(line, ends[i])) {
				return true;
			}
		}
	}
	/* dyld's own lines (DYLD_PRINT_LIBRARIES, inject_print=1): the first few, and any about a library of ours */
	if (strncmp(line, "dyld[", 5) == 0) {
		return line_has(line, "/darwin/") || dyld_lines++ < 6;
	}
	for (unsigned i = 0; i < sizeof(beginnings) / sizeof(beginnings[0]); i++) {
		if (strncmp(line, beginnings[i], strlen(beginnings[i])) == 0) {
			return true;
		}
	}
	return false;
}

/* (under the log's lock) one more character of the line being written */
static void
loader_keep_char(char c)
{
	if (c != '\n') {
		if (loader_keep_line_len < sizeof(loader_keep_line) - 2) {
			loader_keep_line[loader_keep_line_len++] = c;
		}
		return;
	}
	loader_keep_line[loader_keep_line_len] = 0;
	if (loader_keep_wanted(loader_keep_line) && loader_keep_len + loader_keep_line_len + 1 < LOADER_KEEP_SIZE) {
		__builtin_memcpy(loader_keep + loader_keep_len, loader_keep_line, loader_keep_line_len);
		loader_keep_len += loader_keep_line_len;
		loader_keep[loader_keep_len++] = '\n';
	}
	loader_keep_line_len = 0;
}

void
loader_log_putc(char c)
{
	uint64_t daif;
	bool locked;

	if (c == '\r') {
		return;
	}
	daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	locked = loader_log_lock_take();
	loader_log_put_locked(c);
	if (locked) {
		os_atomic_store(&loader_log_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

/*
 * A whole line at once, under the lock: lines written from several processors at the same time
 * (tools/latency.py's "tl:" lines, a frame's on one and a touch's on another) are not mixed up.
 */
void
loader_log_line(const char *line)
{
	uint64_t daif;
	bool locked;

	daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	locked = loader_log_lock_take();
	for (; *line != 0; line++) {
		if (*line != '\r') {
			loader_log_put_locked(*line);
		}
	}
	if (locked) {
		os_atomic_store(&loader_log_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

static void
loader_log_put_locked(char c)
{
	if (!loader_log_linear && !loader_keep_replaying) {
		loader_keep_char(c);
	}
	if (loader_log_linear || loader_log_len < LOADER_LOG_HEAD) {
		if (loader_log_len < LOADER_LOG_SIZE) {
			loader_log[loader_log_len++] = c;
		}
	} else {
		loader_log[LOADER_LOG_HEAD + loader_log_ring_at] = c;
		if (++loader_log_ring_at == LOADER_LOG_RING) {
			loader_log_ring_at = 0;
			loader_log_wrapped = true;
		}
		if (!loader_log_wrapped) {
			loader_log_len = LOADER_LOG_HEAD + loader_log_ring_at;
		}
	}
}

/* Oldest first: the head, a note about what was dropped, then the ring from its oldest character. */
void
loader_log_linearize(void)
{
	static const char note[] = "\n\n[... the log between the first 256 KB and the last 1 MB was dropped ...]\n\n";
	uint32_t older = LOADER_LOG_RING - loader_log_ring_at, n = LOADER_LOG_HEAD;

	if (loader_log_linear) {
		return;
	}
	loader_log_linear = true;
	if (!loader_log_wrapped) {
		return;
	}
	__builtin_memcpy(loader_log_scratch, loader_log + LOADER_LOG_HEAD + loader_log_ring_at, older);
	__builtin_memcpy(loader_log_scratch + older, loader_log + LOADER_LOG_HEAD, loader_log_ring_at);
	/* the note takes the place of the oldest characters of the ring */
	__builtin_memcpy(loader_log + n, note, sizeof(note) - 1);
	n += sizeof(note) - 1;
	__builtin_memcpy(loader_log + n, loader_log_scratch + sizeof(note) - 1, LOADER_LOG_RING - (sizeof(note) - 1));
	loader_log_len = LOADER_LOG_HEAD + LOADER_LOG_RING;
}

/* bsd/sys/msgbuf.h (not includable from osfmk) */
struct msgbuf {
	int   msg_magic;
	int   msg_size;
	int   msg_bufx;         /* write pointer */
	int   msg_bufr;         /* read pointer */
	char *msg_bufc;         /* buffer */
};
extern struct msgbuf *msgbufp;

void
loader_log_puts(const char *s)
{
	for (; *s; s++) {
		loader_log_putc(*s);
	}
}

/* The kept lines, after all of the log: on the way out. */
void
loader_log_append_kept(void)
{
	if (loader_keep_len == 0) {
		return;
	}
	loader_log_puts("\n--- kept lines (dtouch, darwin26, exec) ---\n");
	for (uint32_t i = 0; i < loader_keep_len; i++) {
		loader_log_putc(loader_keep[i]);
	}
}

/*
 * The kept lines once more, into the ring this time: the host fetches the log only while the
 * kernel runs, so what is appended on the way out never reaches it; 10 s before the end it does.
 */
void
loader_log_replay_kept(void)
{
	char line[200];
	uint32_t at = 0, end = loader_keep_len;

	loader_keep_replaying = true;
	loader_log_line("\n--- kept lines (dtouch, darwin26, exec), again ---\n");
	while (at < end) {
		uint32_t n = 0;

		while (at < end && loader_keep[at] != '\n' && n < sizeof(line) - 2) {
			line[n++] = loader_keep[at++];
		}
		at++;
		line[n++] = '\n';
		line[n] = 0;
		loader_log_line(line);
	}
	loader_log_line("--- end of kept lines ---\n");
	loader_keep_replaying = false;
}

/*
 * Everything printf()/IOLog()/os_log wrote ends up in the kernel message
 * buffer (what dmesg shows), whether or not a console displayed it.
 */
void
loader_log_append_msgbuf(void)
{
	struct msgbuf *mb = msgbufp;

	if (mb == NULL || mb->msg_bufc == NULL || mb->msg_size <= 0 || mb->msg_bufx < 0 || mb->msg_bufx > mb->msg_size) {
		return;
	}
	loader_log_puts("\n--- kernel message buffer ---\n");
	/* oldest data first: [bufx, size) is only meaningful once the buffer has wrapped */
	for (int pass = 0; pass < 2; pass++) {
		int from = pass == 0 ? mb->msg_bufx : 0;
		int to = pass == 0 ? mb->msg_size : mb->msg_bufx;
		for (int i = from; i < to; i++) {
			if (mb->msg_bufc[i] != 0) {
				loader_log_putc(mb->msg_bufc[i]);
			}
		}
	}
}
