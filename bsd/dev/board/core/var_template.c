/*
 * The template of /private/var: a line for each directory, link and file that a new data volume starts with
 * (userland/darwin/tools/mkvarskel.py takes the directories from Apple's own system volume). Fields between tabs:
 *
 *   d MODE UID GID PATH           a directory
 *   l TARGET PATH                 a symbolic link
 *   f MODE UID GID PATH SOURCE    a file, SOURCE its content, from the root of the image the template is in
 *
 * Only what the lines say is here; who makes the files is the caller's (early_boot.c, and tests/var_template_test.c).
 */
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/board/var_template.h>

#define FIELDS          6
#define OCTAL           8
#define DECIMAL         10

/* TEXT as a whole number in RADIX, no more than MOST */
static bool
number(const char *text, uint32_t radix, uint32_t most, uint32_t *value)
{
	uint32_t v = 0;

	if (*text == 0) {
		return false;
	}
	for (; *text != 0; text++) {
		const uint32_t digit = (uint32_t)*text - '0';

		if (digit >= radix || v > (most - digit) / radix) {
			return false;
		}
		v = v * radix + digit;
	}
	*value = v;
	return true;
}

/* an absolute path with no ".." in it, in /private/var where INSIDE */
static bool
path_ok(const char *path, bool inside)
{
	static const char var[] = "/private/var/";

	if (path[0] != '/' || (inside && strncmp(path, var, sizeof(var) - 1) != 0)) {
		return false;
	}
	for (const char *p = path; *p != 0; p++) {
		if (p[0] == '/' && p[1] == '.' && p[2] == '.' && (p[3] == '/' || p[3] == 0)) {
			return false;
		}
	}
	return true;
}

static int
make_entry(char **f, unsigned count, const struct var_maker *maker, struct var_made *made)
{
	uint32_t mode, uid, gid;
	int error;

	if (count == 3 && strcmp(f[0], "l") == 0) {
		if (!path_ok(f[2], true)) {
			return EINVAL;
		}
		error = maker->link(f[1], f[2]);
		made->links += error == 0;
		return error;
	}
	if ((count != 5 || strcmp(f[0], "d") != 0) && (count != 6 || strcmp(f[0], "f") != 0)) {
		return EINVAL;
	}
	if (!number(f[1], OCTAL, 07777, &mode) || !number(f[2], DECIMAL, INT32_MAX, &uid) ||
	    !number(f[3], DECIMAL, INT32_MAX, &gid) || !path_ok(f[4], true)) {
		return EINVAL;
	}
	if (count == 5) {
		error = maker->directory(f[4], mode, uid, gid);
		made->directories += error == 0;
		return error;
	}
	if (!path_ok(f[5], false)) {
		return EINVAL;
	}
	error = maker->file(f[4], f[5], mode, uid, gid);
	made->files += error == 0;
	return error;
}

void
darwin_var_make(char *text, const struct var_maker *maker, struct var_made *made)
{
	bzero(made, sizeof(*made));
	for (char *line = text; line != NULL && *line != 0;) {
		char *next = strchr(line, '\n'), *f[FIELDS], *at = line;
		const bool said = line[0] != '\n' && line[0] != '#';
		unsigned count = 0;
		int error;

		if (next != NULL) {
			*next++ = 0;
		}
		/* (a field too many makes the count wrong: the line is refused, not cut short) */
		for (; at != NULL && count < FIELDS; count++) {
			f[count] = at;
			at = strchr(at, '\t');
			if (at != NULL) {
				*at++ = 0;
			}
		}
		if (said) {
			error = at != NULL ? EINVAL : make_entry(f, count, maker, made);
			if (error != 0) {
				if (made->failed++ == 0) {
					made->error = error;
					strlcpy(made->first, count > 4 ? f[4] : line, sizeof(made->first));
				}
			}
		}
		line = next;
	}
}
