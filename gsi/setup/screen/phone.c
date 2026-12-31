/*
 * What the phone is, for the screen that says so (phone.h): its own properties and what its kernel shows. Nothing is guessed: what
 * the phone does not say has no row.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/utsname.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "phone.h"

/* the first line of ROOT's file PATH, without what is blank at its end; false: there is none */
static bool
line_of(const char *root, const char *path, char *to, size_t size)
{
	char name[512];

	to[0] = 0;
	snprintf(name, sizeof(name), "%s%s", root, path);
	FILE *const f = fopen(name, "re");
	if (f == NULL) {
		return false;
	}
	if (fgets(to, (int)size, f) == NULL) {
		to[0] = 0;
	}
	fclose(f);
	for (size_t n = strlen(to); n > 0 && isspace((unsigned char)to[n - 1]); n--) {
		to[n - 1] = 0;
	}
	return to[0] != 0;
}

/* a property of the phone's (of its vendor partition: the system's own are this GSI's); elsewhere a file, for the tests */
static bool
property(const char *root, const char *name, char *to, size_t size)
{
#ifdef __ANDROID__
	char value[PROP_VALUE_MAX] = "";

	(void)root;
	(void)__system_property_get(name, value);
	snprintf(to, size, "%s", value);
	return to[0] != 0;
#else
	char path[128];

	snprintf(path, sizeof(path), "/prop/%s", name);
	return line_of(root, path, to, size);
#endif
}

/* what fits of A and B with a space between; B alone where it begins with A already */
static void
both(char *to, size_t size, const char *a, const char *b)
{
	const size_t n = strlen(a);

	if (n == 0 || strncasecmp(a, b, n) == 0) {
		snprintf(to, size, "%s", b);
	} else {
		snprintf(to, size, "%s %s", a, b);
	}
}

void
phone_gpu_name(const char *said, char *to, size_t size)
{
	size_t n = 0;

	/* (kgsl's "Adreno642Lv1", Mali's "Mali-G57 2 cores r0p1 0x9093") */
	if (strncasecmp(said, "adreno", 6) == 0) {
		const char *model = said + 6;

		while (*model != 0 && !isdigit((unsigned char)*model)) {
			model++;
		}
		while (isalnum((unsigned char)model[n]) && !(model[n] == 'v' && isdigit((unsigned char)model[n + 1]))) {
			n++;
		}
		snprintf(to, size, n > 0 ? "Adreno %.*s" : "Adreno", (int)n, model);
	} else {
		n = strcspn(said, " ");
		snprintf(to, size, "%.*s", (int)n, said);
	}
}

int
phone_memory_gb(unsigned long kb)
{
	static const int sold[] = { 1, 2, 3, 4, 6, 8, 10, 12, 16, 18, 24, 32 };

	/* (the kernel counts less than there is: what the firmware keeps is missing) */
	for (size_t i = 0; i < sizeof(sold) / sizeof(sold[0]); i++) {
		if (kb <= (unsigned long)sold[i] * 1024 * 1024) {
			return sold[i];
		}
	}
	return (int)(kb / (1024 * 1024));
}

void
phone_battery(struct ui *u, const char *root)
{
	char path[512], text[64];
	struct dirent *e;

	u->battery = -1;
	u->charging = 0;
	snprintf(path, sizeof(path), "%s/sys/class/power_supply", root);
	DIR *const d = opendir(path);
	while (d != NULL && u->battery < 0 && (e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.') {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/power_supply/%.128s/type", e->d_name);
		if (!line_of(root, path, text, sizeof(text)) || strcmp(text, "Battery") != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/power_supply/%.128s/scope", e->d_name);
		if (line_of(root, path, text, sizeof(text)) && strcmp(text, "Device") == 0) {
			continue;                       /* (a pen's or an earphone's) */
		}
		snprintf(path, sizeof(path), "/sys/class/power_supply/%.128s/capacity", e->d_name);
		if (!line_of(root, path, text, sizeof(text)) || !isdigit((unsigned char)text[0]) || atoi(text) > 100) {
			continue;
		}
		u->battery = atoi(text);
		snprintf(path, sizeof(path), "/sys/class/power_supply/%.128s/status", e->d_name);
		u->charging = line_of(root, path, text, sizeof(text)) && (strcmp(text, "Charging") == 0 || strcmp(text, "Full") == 0);
	}
	if (d != NULL) {
		closedir(d);
	}
	u->phone[UI_PHONE_BATTERY].value[0] = 0;
	if (u->battery >= 0) {
		snprintf(u->phone[UI_PHONE_BATTERY].value, sizeof(u->phone[0].value), "%d%%", u->battery);
	}
	u->phone[UI_PHONE_BATTERY].state = u->charging ? UI_GOOD : u->battery >= 0 && u->battery < 30 ? UI_POOR : UI_PLAIN;
}

void
phone_read(struct ui *u, const char *root)
{
	const size_t size = sizeof(u->phone[0].value);
	char a[96], b[96];
	unsigned long kb = 0;
	struct utsname system;

	memset(u->phone, 0, sizeof(u->phone));
	if (property(root, "ro.product.vendor.marketname", b, sizeof(b)) || property(root, "ro.product.vendor.model", b, sizeof(b))) {
		(void)property(root, "ro.product.vendor.brand", a, sizeof(a));
		a[0] = (char)toupper((unsigned char)a[0]);
		both(u->phone[UI_PHONE_MODEL].value, size, a, b);
	} else if (line_of(root, "/proc/device-tree/model", b, sizeof(b))) {
		snprintf(u->phone[UI_PHONE_MODEL].value, size, "%s", b);
	}
	if (property(root, "ro.soc.model", b, sizeof(b)) || property(root, "ro.board.platform", b, sizeof(b))) {
		/* (Qualcomm's own name for itself is QTI) */
		(void)property(root, "ro.soc.manufacturer", a, sizeof(a));
		both(u->phone[UI_PHONE_CHIP].value, size, strcmp(a, "QTI") == 0 ? "Qualcomm" : a, b);
	}
	if (line_of(root, "/sys/class/kgsl/kgsl-3d0/gpu_model", b, sizeof(b)) ||
	    line_of(root, "/sys/class/misc/mali0/device/gpuinfo", b, sizeof(b)) ||
	    property(root, "ro.hardware.egl", b, sizeof(b))) {
		phone_gpu_name(b, u->phone[UI_PHONE_GPU].value, size);
	}
	if (line_of(root, "/proc/meminfo", b, sizeof(b)) && sscanf(b, "MemTotal: %lu", &kb) == 1 && kb > 0) {
		snprintf(u->phone[UI_PHONE_MEMORY].value, size, u->lang == UI_LANG_EN ? "%d GB" : "%d ГБ", phone_memory_gb(kb));
	}
	snprintf(u->phone[UI_PHONE_SCREEN].value, size, "%d × %d", u->w, u->h);
	if (uname(&system) == 0) {
		snprintf(u->phone[UI_PHONE_LINUX].value, size, "%.40s", system.release);
	}
	phone_battery(u, root);
}
