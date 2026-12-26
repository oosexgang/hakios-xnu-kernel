/*
 * Darwin GSI: the phone's touch screen and keys for the kernel (bsd/dev/gsi/gsi_input.c reads them). Found among
 * Linux's input devices by what they can report, as Android's own InputReader classifies them: a touch screen has
 * multi-touch positions (or one contact's, with BTN_TOUCH) and is a direct input device, not a touch pad; keys are a
 * device with the power key or a volume key. Each is taken from everybody else (EVIOCGRAB): the system is Darwin's now.
 * Of several that report positions (a fingerprint sensor under the panel does too), the one most like the panel's.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "input.h"
#include "say.h"

#define BITS(n)         (((n) + 63) / 64)
#define HAS(bits, n)    (((bits)[(n) / 64] >> ((n) % 64)) & 1)

static int
abs_range(int fd, unsigned code, int32_t *lo, int32_t *hi)
{
	struct input_absinfo a;

	if (ioctl(fd, EVIOCGABS(code), &a) != 0 || a.maximum <= a.minimum) {
		return -1;
	}
	*lo = a.minimum;
	*hi = a.maximum;
	return 0;
}

/* a word of a name's, lower-case, standing alone ("fp" in "vivo_fp", not in "gfpx") */
static int
has_word(const char *s, const char *w)
{
	const size_t n = strlen(w);

	for (const char *p = s; (p = strstr(p, w)) != NULL; p++) {
		if ((p == s || !isalnum((unsigned char)p[-1])) && !isalnum((unsigned char)p[n])) {
			return 1;
		}
	}
	return 0;
}

/*
 * How much a device that reports positions looks like the panel's touch screen: a direct input device, of several
 * contacts, its positions of the panel's shape -- not a fingerprint sensor's (one under the panel reports where the
 * finger is, of a square of its own), nor a pen's.
 */
static int
touch_score(const char *name, int direct, int mt, int slots, int32_t w, int32_t h, uint32_t pw, uint32_t ph)
{
	char low[64];
	size_t i;
	int score = (direct ? 8 : 0) + (mt ? 4 : 0) + (slots ? 2 : 0);

	for (i = 0; name[i] != 0 && i < sizeof(low) - 1; i++) {
		low[i] = (char)tolower((unsigned char)name[i]);
	}
	low[i] = 0;
	if (pw != 0 && ph != 0 && w > 0 && h > 0) {
		const double shape = ((double)w / h) / ((double)pw / ph), turned = ((double)w / h) * ((double)pw / ph);
		score += shape > 0.9 && shape < 1.1 ? 6 : turned > 0.9 && turned < 1.1 ? 3 : 0;
	}
	if (strstr(low, "finger") != NULL || has_word(low, "fp") || has_word(low, "fod") || has_word(low, "pen") ||
	    strstr(low, "stylus") != NULL) {
		score -= 12;
	}
	if (strstr(low, "touch") != NULL || has_word(low, "ts") || has_word(low, "tp") || strstr(low, "tpd") != NULL) {
		score += 2;
	}
	return score;
}

/*
 * The device on, where Android had it off: Samsung's kernels have an input device's "enabled" (Linux 5.13 on,
 * "inhibited"), which system_server's input manager clears as the screen goes off -- a framework stopped with the screen
 * off leaves the touch screen reporting nothing (a Galaxy M21's, with zygote stopped). Said where it was.
 */
static void
enable(const char *path, const char *name)
{
	static const struct {
		const char *file, *off, *on;
	} knobs[] = { { "enabled", "0", "1" }, { "inhibited", "1", "0" } };
	const char *ev = strrchr(path, '/');

	for (unsigned i = 0; ev != NULL && i < sizeof(knobs) / sizeof(knobs[0]); i++) {
		char sys[128], now[8] = "";

		snprintf(sys, sizeof(sys), "/sys/class/input/%s/device/%s", ev + 1, knobs[i].file);
		int fd = open(sys, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			continue;
		}
		if (read(fd, now, sizeof(now) - 1) > 0 && now[0] == knobs[i].off[0]) {
			const int ok = pwrite(fd, knobs[i].on, 1, 0) == 1;
			say("darwin-launcher: input: %s (%s) was off (%s %s): %s\n", path, name, knobs[i].file, knobs[i].off,
			    ok ? "on now" : strerror(errno));
		}
		close(fd);
	}
}

/* the device taken from Android, out of the way of the descriptors the kernel is given by number (gsi_boot.h GSI_FD_*) */
static int
take(int fd, const char *path, const char *name)
{
	enable(path, name);
	if (ioctl(fd, EVIOCGRAB, 1) != 0) {
		say("darwin-launcher: input: %s (%s): not taken from Android (%s): it sees it too\n", path, name, strerror(errno));
	}
	const int to = fcntl(fd, F_DUPFD_CLOEXEC, 64);
	close(fd);
	return to;
}

int
input_probe(struct input_dev *devs, int max, uint32_t panel_width, uint32_t panel_height)
{
	DIR *dir = opendir("/dev/input");
	struct dirent *de;
	struct touch {
		int fd, score, mt;
		int32_t x_min, x_max, y_min, y_max;
		char path[64], name[64];
	} touch[8], *best = NULL;
	int n = 0, ntouch = 0;

	if (dir == NULL || max < 1) {
		say("darwin-launcher: input: /dev/input: %s\n", dir == NULL ? strerror(errno) : "no room");
		return 0;
	}
	while ((de = readdir(dir)) != NULL) {
		char path[64], name[64] = "?";
		uint64_t ev[BITS(EV_MAX + 1)] = { 0 }, abs[BITS(ABS_MAX + 1)] = { 0 }, key[BITS(KEY_MAX + 1)] = { 0 };
		uint64_t prop[BITS(INPUT_PROP_MAX + 1)] = { 0 };
		int32_t x_min, x_max, y_min, y_max;

		if (strncmp(de->d_name, "event", 5) != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) {
			continue;
		}
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
			strcpy(name, "?");
		}
		(void)ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev);
		(void)ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
		(void)ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
		(void)ioctl(fd, EVIOCGPROP(sizeof(prop)), prop);

		const int mt = HAS(abs, ABS_MT_POSITION_X) && HAS(abs, ABS_MT_POSITION_Y);
		const int single = HAS(abs, ABS_X) && HAS(abs, ABS_Y) && HAS(key, BTN_TOUCH);
		const int pad = HAS(prop, INPUT_PROP_POINTER) && !HAS(prop, INPUT_PROP_DIRECT);
		if (HAS(ev, EV_ABS) && (mt || single) && !pad && ntouch < (int)(sizeof(touch) / sizeof(touch[0])) &&
		    abs_range(fd, mt ? ABS_MT_POSITION_X : ABS_X, &x_min, &x_max) == 0 &&
		    abs_range(fd, mt ? ABS_MT_POSITION_Y : ABS_Y, &y_min, &y_max) == 0) {
			/* (chosen among, when all are seen) */
			struct touch *t = &touch[ntouch++];
			*t = (struct touch){ .fd = fd, .mt = mt, .x_min = x_min, .x_max = x_max, .y_min = y_min, .y_max = y_max };
			snprintf(t->path, sizeof(t->path), "%s", path);
			snprintf(t->name, sizeof(t->name), "%s", name);
			t->score = touch_score(name, HAS(prop, INPUT_PROP_DIRECT), mt, HAS(abs, ABS_MT_SLOT), x_max - x_min + 1,
			    y_max - y_min + 1, panel_width, panel_height);
			continue;
		}
		/* (the keys: room kept for the touch screen) */
		if (!HAS(ev, EV_KEY) || !(HAS(key, KEY_POWER) || HAS(key, KEY_VOLUMEUP) || HAS(key, KEY_VOLUMEDOWN)) ||
		    n >= max - 1) {
			close(fd);
			continue;
		}
		struct input_dev *d = &devs[n];
		memset(d, 0, sizeof(*d));
		d->kind = INPUT_KEYS;
		snprintf(d->name, sizeof(d->name), "%s", name);
		d->fd = take(fd, path, name);
		if (d->fd < 0) {
			continue;
		}
		say("darwin-launcher: input: %s \"%s\": keys%s%s%s\n", path, name, HAS(key, KEY_POWER) ? " power" : "",
		    HAS(key, KEY_VOLUMEUP) ? " volume-up" : "", HAS(key, KEY_VOLUMEDOWN) ? " volume-down" : "");
		n++;
	}
	closedir(dir);

	/* the touch screen: the one most like it (of equals, the first) */
	for (int i = 0; i < ntouch; i++) {
		if (best == NULL || touch[i].score > best->score) {
			best = &touch[i];
		}
	}
	for (int i = 0; i < ntouch && ntouch > 1; i++) {
		say("darwin-launcher: input: %s \"%s\": x %d..%d, y %d..%d%s: %d points as the touch screen%s\n", touch[i].path,
		    touch[i].name, touch[i].x_min, touch[i].x_max, touch[i].y_min, touch[i].y_max,
		    touch[i].mt ? "" : " (one contact)", touch[i].score, &touch[i] == best ? ", the most" : "");
	}
	for (int i = 0; i < ntouch; i++) {
		if (&touch[i] != best) {
			close(touch[i].fd);
		}
	}
	if (best == NULL) {
		say("darwin-launcher: input: no touch screen among Linux's input devices\n");
		return n;
	}
	struct input_dev *d = &devs[n];
	memset(d, 0, sizeof(*d));
	*d = (struct input_dev){ .kind = INPUT_TOUCH, .x_min = best->x_min, .x_max = best->x_max, .y_min = best->y_min,
	    .y_max = best->y_max };
	snprintf(d->name, sizeof(d->name), "%s", best->name);
	d->fd = take(best->fd, best->path, best->name);
	if (d->fd < 0) {
		return n;
	}
	say("darwin-launcher: input: %s \"%s\": the touch screen, x %d..%d, y %d..%d%s\n", best->path, best->name, d->x_min, d->x_max,
	    d->y_min, d->y_max, best->mt ? "" : " (one contact)");
	return n + 1;
}
