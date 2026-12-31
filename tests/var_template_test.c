/*
 * /private/var made from its template (bsd/dev/board/core/var_template.c), run as a host program: the files are not made,
 * what the template asks for is written down. What is tested: every kind of line, in the order they stand; a line that is
 * wrong is refused whole and the ones after it are still made; no path leads out of /private/var; the first failure is kept.
 *
 *   var_template_test SCENARIO      one scenario a process
 */
#include "fakekernel.h"

#define KERNEL 1
#include "board/var_template.c"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static char asked[4096];
static const char *refused;             /* the path whose making fails, with ENOSPC */

static int
write_down(const char *path, const char *line)
{
	if (refused != NULL && strcmp(path, refused) == 0) {
		return ENOSPC;
	}
	CHECK(strlen(asked) + strlen(line) < sizeof(asked));
	strcat(asked, line);
	return 0;
}

static int
directory(const char *path, uint32_t mode, uint32_t uid, uint32_t gid)
{
	char line[512];

	snprintf(line, sizeof(line), "d %o %u:%u %s\n", mode, uid, gid, path);
	return write_down(path, line);
}

static int
symlink_to(const char *target, const char *path)
{
	char line[512];

	snprintf(line, sizeof(line), "l %s -> %s\n", path, target);
	return write_down(path, line);
}

static int
file(const char *path, const char *source, uint32_t mode, uint32_t uid, uint32_t gid)
{
	char line[512];

	snprintf(line, sizeof(line), "f %o %u:%u %s from %s\n", mode, uid, gid, path, source);
	return write_down(path, line);
}

static struct var_made
make(const char *template)
{
	static const struct var_maker maker = { .directory = directory, .link = symlink_to, .file = file };
	struct var_made made;
	char *text = strdup(template);

	asked[0] = 0;
	memset(&made, 0xff, sizeof(made));
	darwin_var_make(text, &maker, &made);
	free(text);
	return made;
}

static void
every_kind_in_order(void)
{
	struct var_made made = make("# a comment\n"
	        "d\t755\t0\t0\t/private/var/db\n"
	        "\n"
	        "d\t1777\t501\t20\t/private/var/tmp\n"
	        "l\t/usr/share/zoneinfo\t/private/var/db/zoneinfo\n"
	        "f\t600\t272\t272\t/private/var/db/kept file\t/etc/empty");

	CHECK(strcmp(asked, "d 755 0:0 /private/var/db\n"
	    "d 1777 501:20 /private/var/tmp\n"
	    "l /private/var/db/zoneinfo -> /usr/share/zoneinfo\n"
	    "f 600 272:272 /private/var/db/kept file from /etc/empty\n") == 0);
	CHECK(made.directories == 2 && made.links == 1 && made.files == 1 && made.failed == 0 && made.error == 0);
	CHECK(made.first[0] == 0);
}

static void
nothing_in_it(void)
{
	struct var_made made = make("");

	CHECK(asked[0] == 0 && made.directories == 0 && made.links == 0 && made.files == 0 && made.failed == 0);
	made = make("\n\n# only a comment");
	CHECK(asked[0] == 0 && made.failed == 0);
}

/* each of them alone, before a line that is right */
static void
wrong_lines(void)
{
	static const char *const wrong[] = {
		"d", "d\t755\t0\t0", "d\t755\t0\t0\t/private/var/a\t/etc/b", "x\t755\t0\t0\t/private/var/a", "dd\t755\t0\t0\t/private/var/a",
		"d\t855\t0\t0\t/private/var/a", "d\t17777\t0\t0\t/private/var/a", "d\t\t0\t0\t/private/var/a", "d\t-1\t0\t0\t/private/var/a",
		"d\t755\t4294967296\t0\t/private/var/a", "d\t755\t2147483648\t0\t/private/var/a", "d\t755\t0\troot\t/private/var/a",
		"f\t644\t0\t0\t/private/var/a", "f\t644\t0\t0\t/private/var/a\t/etc/b\t/etc/c", "f\t644\t0\t0\t/private/var/a\t",
		"l\t/a", "l\t/a\t/private/var/b\t/c", "/private/var/a", "\t\t\t\t\t\t\t\t",
	};

	for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		char text[256];
		struct var_made made;

		snprintf(text, sizeof(text), "%s\nd\t700\t0\t0\t/private/var/after\n", wrong[i]);
		made = make(text);
		if (strcmp(asked, "d 700 0:0 /private/var/after\n") != 0 || made.failed != 1 || made.error != EINVAL || made.directories != 1) {
			failures++;
			fprintf(stderr, "FAIL line %u, \"%s\": %u failed (%d), asked for: %s\n", i, wrong[i], made.failed, made.error, asked);
		}
	}
}

static void
only_in_var(void)
{
	static const char *const paths[] = {
		"/private/etc/passwd", "/private/variable/a", "private/var/a", "/private/var", "", "/private/var/../etc/passwd",
		"/private/var/a/../../etc", "/private/var/a/..", "/var/a",
	};

	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		char text[512];
		struct var_made made;

		snprintf(text, sizeof(text), "d\t755\t0\t0\t%s\nl\t/a\t%s\nf\t644\t0\t0\t%s\t/etc/a\n", paths[i], paths[i], paths[i]);
		made = make(text);
		if (asked[0] != 0 || made.failed != 3) {
			failures++;
			fprintf(stderr, "FAIL \"%s\": %u failed, asked for: %s\n", paths[i], made.failed, asked);
		}
	}
	/* a file's content comes from the image, by a path that stays in it; names that only begin with dots are names */
	CHECK(make("f\t644\t0\t0\t/private/var/a\t/etc/../../b\n").failed == 1);
	CHECK(make("f\t644\t0\t0\t/private/var/a\tetc/b\n").failed == 1);
	CHECK(make("d\t755\t0\t0\t/private/var/..a\nd\t755\t0\t0\t/private/var/...\n").directories == 2);
}

static void
one_fails_the_rest_are_made(void)
{
	struct var_made made;

	refused = "/private/var/b";
	made = make("d\t755\t0\t0\t/private/var/a\nd\t755\t0\t0\t/private/var/b\nl\t/x\t/private/var/b\nd\t755\t0\t0\t/private/var/c\n");
	CHECK(strcmp(asked, "d 755 0:0 /private/var/a\nd 755 0:0 /private/var/c\n") == 0);
	CHECK(made.directories == 2 && made.links == 0 && made.failed == 2 && made.error == ENOSPC);
	CHECK(strcmp(made.first, "/private/var/b") == 0);
}

/* a path longer than there is room to say it in is made whole, and said cut */
static void
long_path(void)
{
	char path[300], text[400];
	struct var_made made;

	memset(path, 'a', sizeof(path) - 1);
	path[sizeof(path) - 1] = 0;
	memcpy(path, "/private/var/", 13);
	snprintf(text, sizeof(text), "d\t755\t0\t0\t%s\n", path);
	made = make(text);
	CHECK(made.directories == 1 && strstr(asked, path) != NULL);
	refused = path;
	made = make(text);
	CHECK(made.failed == 1 && strlen(made.first) == sizeof(made.first) - 1 && strncmp(made.first, path, sizeof(made.first) - 1) == 0);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char      *name;
		void            (*run)(void);
	} scenarios[] = {
		{ "every_kind_in_order", every_kind_in_order }, { "nothing_in_it", nothing_in_it }, { "wrong_lines", wrong_lines },
		{ "only_in_var", only_in_var }, { "one_fails_the_rest_are_made", one_fails_the_rest_are_made }, { "long_path", long_path },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	if (argc >= 2) {
		fprintf(stderr, "no scenario %s\n", argv[1]);
	}
	return argc < 2 ? 0 : 2;
}
