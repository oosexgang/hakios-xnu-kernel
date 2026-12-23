/*
 * Darwin GSI: /system/bin/secilc. init compiles the SELinux policy with it at boot, this image's and the vendor's
 * together (the vendor's precompiled policy is for its own system). A vendor's policy can name types its own system
 * declared and Android's does not -- a ROM's system_ext types: `(typepermissive graphicsengine)` -- and Android's
 * compiler then fails, and the boot with it. This runs Android's (secilc.aosp beside it, or $DARWIN_SECILC); for each
 * statement it cannot resolve ("Failed to resolve ... statement at FILE:LINE") it gives it a copy of FILE, in /dev (a
 * tmpfs at this stage of init), with that line made a comment, and compiles again: at most 256 times. What is left
 * out names something this system does not have. Each line left out is said in the kernel's log.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_ROUNDS      256
#define MAX_FILES       32
#define COPIES          "/dev/darwin-sepolicy"

struct input {
	char *orig;             /* the path the caller gave */
	char *copy;             /* our copy, once a line of it is left out */
	char *text;             /* its contents (the copy's) */
	size_t size;
};

static struct input inputs[MAX_FILES];
static int ninputs;

static void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	n = n < (int)sizeof(line) ? n : (int)sizeof(line) - 1;
	if (fd >= 0) {
		(void)!write(fd, line, (size_t)n);
		close(fd);
	}
	(void)!write(2, line, (size_t)n);
}

static char *
slurp(const char *path, size_t *size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0) {
		if (fd >= 0) {
			close(fd);
		}
		return NULL;
	}
	char *buf = malloc((size_t)st.st_size + 1);
	size_t got = 0;
	while (buf != NULL && got < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
		if (n <= 0) {
			break;
		}
		got += (size_t)n;
	}
	close(fd);
	if (buf != NULL) {
		buf[got] = 0;
		*size = got;
	}
	return buf;
}

/* line (1-based) of the input whose path is path made a comment; 0 if it could not be */
static int
leave_out(const char *path, long line)
{
	struct input *in = NULL;

	for (int i = 0; i < ninputs; i++) {
		if (strcmp(inputs[i].orig, path) == 0 || (inputs[i].copy && strcmp(inputs[i].copy, path) == 0)) {
			in = &inputs[i];
		}
	}
	if (in == NULL) {
		return 0;
	}
	if (in->text == NULL && (in->text = slurp(in->orig, &in->size)) == NULL) {
		return 0;
	}
	char *p = in->text;
	for (long l = 1; l < line && p != NULL; l++) {
		p = memchr(p, '\n', in->size - (size_t)(p - in->text));
		p = p ? p + 1 : NULL;
	}
	if (p == NULL) {
		return 0;
	}
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p != '(') {
		return 0;       /* (not a statement's start: a comment already, or a statement over several lines) */
	}
	char *end = memchr(p, '\n', in->size - (size_t)(p - in->text));
	say("secilc (Darwin): left out %s:%ld: %.*s\n", in->orig, line, (int)(end ? end - p : 120 < (long)strlen(p) ? 120 : (long)strlen(p)), p);
	*p = ';';
	if (in->copy == NULL) {
		char name[128];

		mkdir(COPIES, 0700);
		snprintf(name, sizeof(name), COPIES "/%d-%s", (int)(in - inputs), strrchr(in->orig, '/') ? strrchr(in->orig, '/') + 1 : in->orig);
		in->copy = strdup(name);
	}
	int fd = open(in->copy, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		return 0;
	}
	size_t put = 0;
	while (put < in->size) {
		ssize_t n = write(fd, in->text + put, in->size - put);
		if (n <= 0) {
			close(fd);
			return 0;
		}
		put += (size_t)n;
	}
	close(fd);
	return 1;
}

int
main(int argc, char **argv)
{
	const char *real = getenv("DARWIN_SECILC") ? getenv("DARWIN_SECILC") : "/system/bin/secilc.aosp";
	char **args = calloc((size_t)argc + 1, sizeof(*args));
	int arg_of[MAX_FILES];

	args[0] = (char *)real;
	for (int i = 1; i < argc; i++) {
		args[i] = argv[i];
		const size_t len = strlen(argv[i]);
		const int optarg_of_prev = i > 1 && argv[i - 1][0] == '-' && strchr("ocfPMt", argv[i - 1][1]) && argv[i - 1][2] == 0;
		if (!optarg_of_prev && len > 4 && strcmp(argv[i] + len - 4, ".cil") == 0 && ninputs < MAX_FILES) {
			arg_of[ninputs] = i;
			inputs[ninputs++].orig = argv[i];
		}
	}
	for (int round = 0;; round++) {
		int pipefd[2];

		if (pipe(pipefd) != 0) {
			execv(real, args);
			return 127;
		}
		pid_t pid = fork();
		if (pid == 0) {
			dup2(pipefd[1], 2);
			close(pipefd[0]);
			close(pipefd[1]);
			execv(real, args);
			_exit(127);
		}
		close(pipefd[1]);
		size_t cap = 1 << 16, len = 0;
		char *out = malloc(cap);
		for (;;) {
			if (len + 4096 > cap) {
				cap *= 2;
				out = realloc(out, cap);
			}
			ssize_t n = read(pipefd[0], out + len, cap - len - 1);
			if (n <= 0) {
				break;
			}
			len += (size_t)n;
		}
		close(pipefd[0]);
		out[len] = 0;
		int status = 0;
		waitpid(pid, &status, 0);
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
			if (round != 0) {
				say("secilc (Darwin): compiled, with %d statements left out\n", round);
			}
			return 0;
		}
		/* what it could not resolve: "... statement at FILE:LINE" */
		int changed = 0;
		for (char *p = out; (p = strstr(p, " statement at ")) != NULL;) {
			p += strlen(" statement at ");
			char *colon = NULL, *e = p;
			while (*e != 0 && *e != '\n') {
				if (*e == ':') {
					colon = e;
				}
				e++;
			}
			if (colon != NULL) {
				*colon = 0;
				changed |= leave_out(p, strtol(colon + 1, NULL, 10));
				*colon = ':';
			}
			p = e;
		}
		if (!changed || round == MAX_ROUNDS) {
			(void)!write(2, out, len);
			say("secilc (Darwin): the policy does not compile (%s)\n", changed ? "too many statements left out" : "not for want of a type");
			return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
		}
		free(out);
		for (int i = 0; i < ninputs; i++) {
			args[arg_of[i]] = inputs[i].copy ? inputs[i].copy : inputs[i].orig;
		}
	}
}
