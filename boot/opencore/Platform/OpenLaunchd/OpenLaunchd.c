/*
 * HackiOS OpenCore's /sbin/launchd: what the kernel starts when the EFI carries no Darwin.
 *
 * It is HackiOS's own small shell (tools/qemu-init of the HackiOS kernel: ls, cd, cat, ps, mount, dmesg, ... `help`
 * lists them) with OpenCore's start in front of it, drawn as OpenCore's builtin text picker:
 *
 *   - OpenCore's builtin menu: "OpenCore Boot Menu", the entries numbered, the default marked *, "Choose the OS"
 *     with its timeout counted down, drawn whole every second; a number and Enter picks an entry, Enter alone or the
 *     timeout the default. The kernel's console_scale=2 (in OpenCore's boot-args) draws it, and all that follows,
 *     at twice the font's size: 16 x 32 pixels, as OpenCore's UIScale 2;
 *   - then a log as OpenCore's debug log: "SS:mmm SS:mmm OC: ...", the time since the start and since the last line;
 *   - the commands of /etc/opencore/startup (EFI/OC/Tools/startup.sh, or what `opencore shell` sends from a
 *     computer), each run and its output framed by lines the computer finds again in the log, with a thin progress
 *     bar at the bottom of the screen, outside the scrolling region;
 *   - then the shell on the console.
 *
 * What it reads (written by OpenCore from config.plist):
 *   /etc/opencore/picker    "SHOW TIMEOUT AUXILIARY": Misc > Boot > ShowPicker, Timeout, HideAuxiliary turned over
 *   /etc/opencore/version   OpenCore's version, for the title
 *   /etc/opencore/screen    "COLUMNS ROWS": the console in characters (XNU draws 8 x 16 pixel characters)
 *
 * The console understands VT100: colours 30-37 and 40-47, cursor position, save and restore, a scrolling region
 * (osfmk/console/video_console.c). Built by OpenCore with the HackiOS checkout's tools/qemu-init sources: this file
 * takes their main.c in whole and gives the program its own start.
 */
#define start_with_stack qemu_start_with_stack
#include "main.c"
#undef start_with_stack

#define SYS_open_       5
#define O_RDONLY_       0
#define SYS_reboot      55
#define SYS_poll_       230
#define RB_AUTOBOOT     0
#define RB_HALT         0x08

static unsigned columns = 80, rows = 25;
static unsigned bar_row;                /* the progress bar's line (1-based); 0: no bar */
static int64_t started_us, last_us;
static unsigned steps_done, steps_total = 1;

/* --- small helpers --------------------------------------------------------------------- */
static long read_file(const char *path, char *out, long size)
{
	long fd = syscall6(SYS_open_, (long)path, O_RDONLY_, 0, 0, 0, 0), got = 0;

	if (fd < 0) {
		return -1;
	}
	while (got < size - 1) {
		long n = syscall6(SYS_read, fd, (long)(out + got), size - 1 - got, 0, 0, 0);
		if (n <= 0) {
			break;
		}
		got += n;
	}
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	out[got] = '\0';
	return got;
}

static void at(unsigned row, unsigned column)
{
	char line[32];
	size_t n = 0;

	n = append(line, n, sizeof(line), "\033[");
	n = append_number(line, n, sizeof(line), row);
	n = append(line, n, sizeof(line), ";");
	n = append_number(line, n, sizeof(line), column);
	n = append(line, n, sizeof(line), "H");
	line[n] = '\0';
	say(line);
}

static void color(unsigned code)
{
	char line[16];
	size_t n = append(line, 0, sizeof(line), "\033[");

	n = append_number(line, n, sizeof(line), code);
	n = append(line, n, sizeof(line), "m");
	line[n] = '\0';
	say(line);
}

/* the shell's prompt: the console keeps the last bytes of a write until the next one, so a write that shows nothing
 * (the cursor saved and put back) follows it, and the prompt is seen at once */
static void prompt(void)
{
	say("# ");
	sleep_us(50000);
	say("\0337\0338");
}

static void spaces(unsigned n)
{
	while (n--) {
		say(" ");
	}
}

/* --- the progress bar ------------------------------------------------------------------ */
/* a thin bar across the middle third of the screen, as a Mac's at its start: white as it fills */
static void progress(void)
{
	if (!bar_row) {
		return;
	}
	unsigned width = columns / 3 > 10 ? columns / 3 : 10;
	unsigned filled = steps_total ? (unsigned)((uint64_t)width * steps_done / steps_total) : width;

	say("\0337");                           /* the cursor kept: the scrolling text goes on where it was */
	at(bar_row, 1 + (columns - width) / 2);
	color(47);
	spaces(filled);
	color(0);
	color(37);
	for (unsigned i = filled; i < width; i++) {
		say("-");
	}
	color(0);
	say("\0338");
}

static void advance(void)
{
	if (steps_done < steps_total) {
		steps_done++;
	}
	progress();
}

/* --- OpenCore's log ------------------------------------------------------------------------ */
static void two_parts(char *line, size_t *n, size_t size, int64_t us)
{
	uint64_t ms = us > 0 ? (uint64_t)us / 1000 : 0;
	uint64_t s = ms / 1000 % 100, rest = ms % 1000;

	if (s < 10) {
		*n = append(line, *n, size, "0");
	}
	*n = append_number(line, *n, size, s);
	*n = append(line, *n, size, ":");
	if (rest < 100) {
		*n = append(line, *n, size, rest < 10 ? "00" : "0");
	}
	*n = append_number(line, *n, size, rest);
}

/* "SS:mmm SS:mmm OC: TEXT", said in one write */
static void oc_log(const char *text, const char *more)
{
	char line[320];
	size_t n = 0;
	int64_t now = now_us();

	two_parts(line, &n, sizeof(line), now - started_us);
	n = append(line, n, sizeof(line), " ");
	two_parts(line, &n, sizeof(line), now - last_us);
	n = append(line, n, sizeof(line), " OC: ");
	n = append(line, n, sizeof(line), text);
	if (more) {
		n = append(line, n, sizeof(line), more);
	}
	n = append(line, n, sizeof(line), "\n");
	last_us = now;
	syscall6(SYS_write, console, (long)line, (long)n, 0, 0, 0);
}

/* "OC: Date YYYY-MM-DD HH:MM:SS UTC", when the kernel was given the time (OpenDuet's clock, or epoch=) */
static void oc_date(void)
{
	int64_t seconds = now_us() / 1000000, days = seconds / 86400, of_day = seconds % 86400;
	int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153, day = doy - (153 * mp + 2) / 5 + 1, month = mp < 10 ? mp + 3 : mp - 9;
	int64_t year = yoe + era * 400 + (month <= 2);
	const int64_t parts[] = { year, month, day, of_day / 3600, of_day / 60 % 60, of_day % 60 };
	const char *const after[] = { "-", "-", " ", ":", ":", " UTC" };
	char text[40];
	size_t n = 0;

	if (year < 2024) {                      /* (no time given: the kernel's count from its start) */
		return;
	}
	for (int i = 0; i < 6; i++) {
		if (i > 0 && parts[i] < 10) {
			n = append(text, n, sizeof(text), "0");
		}
		n = append_number(text, n, sizeof(text), (uint64_t)parts[i]);
		n = append(text, n, sizeof(text), after[i]);
	}
	text[n] = '\0';
	oc_log("Date ", text);
}

/* --- the picker ------------------------------------------------------------------------ */
enum { BOOT_HAKIOS, BOOT_SHELL, BOOT_RESTART, BOOT_SHUTDOWN };
static const char *entry_names[] = {         /* (as the log says them) */
	"HackiOS (RAM disk)", "HackiOS Shell (no startup commands)", "Restart", "Shut Down",
};
static unsigned show_picker = 1, timeout = 5, auxiliary = 1;
static char version[32] = "0.0.0";
static char board_name[96];

static void read_settings(void)
{
	char text[128];
	char *w[WORDS + 1];

	if (read_file("/etc/opencore/picker", text, sizeof(text)) > 0) {
		for (char *p = text; *p; p++) {
			if (*p == '\n' || *p == '\r' || *p == '\t') {
				*p = ' ';
			}
		}
		if (split(text, w) >= 3) {
			show_picker = parse_number(w[0]) != 0;
			timeout = parse_number(w[1]);
			auxiliary = parse_number(w[2]) != 0;
		}
	}
	if (read_file("/etc/opencore/version", version, sizeof(version)) > 0) {
		for (char *p = version; *p; p++) {
			if (*p == '\n' || *p == '\r') {
				*p = '\0';
				break;
			}
		}
	}
}

/* --- the menu ------------------------------------------------------------------------- */
/*
 * OpenCore's builtin menu: its title, the entries numbered with the default marked *, and "Choose the OS". Drawn
 * whole every second, so that a line the kernel writes meanwhile is gone at the next, and the timeout's count is new.
 */
static void menu_lines(unsigned count, int left, void (*line)(unsigned, const char *))
{
	char text[128];
	size_t n;

	n = append(text, 0, sizeof(text), "OpenCore Boot Menu (HackiOS OpenCore ");
	n = append(text, n, sizeof(text), version);
	n = append(text, n, sizeof(text), ")");
	text[n] = '\0';
	line(0, text);
	for (unsigned i = 0; i < count; i++) {
		n = append(text, 0, sizeof(text), i == BOOT_HAKIOS ? "* " : "  ");
		n = append_number(text, n, sizeof(text), i + 1);
		n = append(text, n, sizeof(text), ". ");
		n = append(text, n, sizeof(text), entry_names[i]);
		text[n] = '\0';
		line(2 + i, text);
	}
	n = append(text, 0, sizeof(text), "Choose the OS (default 1");
	if (left >= 0) {
		n = append(text, n, sizeof(text), ", timeout ");
		n = append_number(text, n, sizeof(text), (uint64_t)left);
	}
	n = append(text, n, sizeof(text), "): ");
	text[n] = '\0';
	line(3 + count, text);
}

static void console_line(unsigned row, const char *text)
{
	at(row + 1, 1);
	say(text);
}

static void draw_menu(unsigned count, int left)
{
	say("\033[H\033[2J");
	menu_lines(count, left, console_line);
}

/* waits up to a second for a line on the console; the entry it names (1-based), 0 for Enter alone, -1 for none */
static int typed_entry(int64_t us)
{
	struct { int32_t fd; int16_t events, revents; } watched = { console, 1, 0 };
	char text[64];
	int64_t until = now_us() + us;

	if (syscall6(SYS_poll_, (long)&watched, 1, (long)(us / 1000), 0, 0, 0) <= 0 || !(watched.revents & 1)) {
		if (now_us() < until) {
			sleep_us(until - now_us());     /* (a console that cannot be polled: the second waited out) */
		}
		return -1;
	}
	long got = syscall6(SYS_read, console, (long)text, sizeof(text) - 1, 0, 0, 0);
	if (got <= 0) {                         /* (a console with no keyboard says it is readable, and is empty) */
		if (now_us() < until) {
			sleep_us(until - now_us());
		}
		return -1;
	}
	text[got] = '\0';
	for (long i = 0; i < got; i++) {
		if (text[i] == '\n' || text[i] == '\r' || text[i] == ' ') {
			text[i] = '\0';
		}
	}
	if (text[0] == '\0') {
		return 0;
	}
	for (char *p = text; *p; p++) {         /* (not a number: nothing chosen, the count goes on) */
		if (*p < '0' || *p > '9') {
			return -1;
		}
	}
	return (int)parse_number(text);
}

/* OpenCore's builtin picker: the entries, the default first; the one chosen comes back */
static unsigned picker(void)
{
	unsigned count = auxiliary ? 4 : 2, chosen = BOOT_HAKIOS;

	say("\033[r");
	for (int left = timeout ? (int)timeout : -1; ; ) {
		draw_menu(count, left);
		int typed = typed_entry(1000000);
		if (typed == 0) {
			break;                          /* Enter: the default */
		}
		if (typed > 0 && typed <= (int)count) {
			chosen = (unsigned)typed - 1;
			break;
		}
		if (left > 0 && --left == 0) {
			break;                          /* the timeout: the default */
		}
	}
	say("\n");
	return chosen;
}

/* --- the start ------------------------------------------------------------------------- */
static char script[16384];

static unsigned count_commands(char *text)
{
	unsigned n = 0;

	for (char *line = text; *line; ) {
		char *end = line;
		while (*end && *end != '\n') {
			end++;
		}
		char *p = line;
		while (p < end && (*p == ' ' || *p == '\t')) {
			p++;
		}
		if (p < end && *p != '#') {
			n++;
		}
		line = *end ? end + 1 : end;
	}
	return n;
}

static void run_script(char *text)
{
	char line[256];

	say("--- opencore: begin ---\n");
	for (char *p = text; *p; ) {
		size_t n = 0;
		while (*p && *p != '\n' && n < sizeof(line) - 1) {
			line[n++] = *p++;
		}
		line[n] = '\0';
		while (*p && *p != '\n') {
			p++;
		}
		if (*p == '\n') {
			p++;
		}
		char *start = line;
		while (*start == ' ' || *start == '\t') {
			start++;
		}
		if (*start == '\0' || *start == '#') {
			continue;
		}
		say("--- $ ");
		say(start);
		say("\n");
		run(start);
		advance();
	}
	say("--- opencore: end ---\n");
}

void start_with_stack(long *stack);

void start_with_stack(long *stack)
{
	char text[256];
	long fd = syscall6(SYS_open, (long)"/dev/console", O_RDWR | O_NOCTTY, 0, 0, 0, 0);

	if (fd >= 0) {
		console = (int)fd;
	}
	/* run as a command (not the first process): HackiOS's own behaviour */
	if (syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0) != 1 && (int)stack[0] > 1) {
		qemu_start_with_stack(stack);
		return;
	}
	started_us = last_us = now_us();
	if (read_file("/etc/opencore/screen", text, sizeof(text)) > 0) {
		char *w[WORDS + 1];
		for (char *p = text; *p; p++) {
			if (*p == '\n' || *p == '\r' || *p == '\t') {
				*p = ' ';
			}
		}
		if (split(text, w) >= 2 && parse_number(w[0]) >= 20 && parse_number(w[1]) >= 10) {
			columns = parse_number(w[0]);
			rows = parse_number(w[1]);
		}
	}
	read_settings();
	sysctl_string("hw.board.description", board_name, sizeof(board_name));
	if (fd < 0) {
		for (;;) {
			syscall6(SYS_sigsuspend, 0, 0, 0, 0, 0, 0);
		}
	}
	unsigned chosen = show_picker ? picker() : BOOT_HAKIOS;
	if (chosen == BOOT_RESTART || chosen == BOOT_SHUTDOWN) {
		oc_log(chosen == BOOT_RESTART ? "Restarting" : "Shutting Down", 0);
		sleep_us(500000);
		syscall6(SYS_reboot, chosen == BOOT_RESTART ? RB_AUTOBOOT : RB_HALT, 0, 0, 0, 0, 0);
		for (;;) {
			syscall6(SYS_sigsuspend, 0, 0, 0, 0, 0, 0);
		}
	}
	long scripted = chosen == BOOT_HAKIOS ? read_file("/etc/opencore/startup", script, sizeof(script)) : 0;
	unsigned commands_in_script = scripted > 0 ? count_commands(script) : 0;
	steps_total = 2 + commands_in_script;

	say("\033[r\033[H\033[2J");               /* the whole screen, emptied, as when OpenCore hands over */
	bar_row = rows - 2;
	if (bar_row > 12) {                      /* the text scrolls above the bar; the bar stays */
		char region[32];
		size_t n = append(region, 0, sizeof(region), "\033[1;");
		n = append_number(region, n, sizeof(region), bar_row - 2);
		n = append(region, n, sizeof(region), "r");
		region[n] = '\0';
		say(region);
		at(1, 1);
	} else {
		bar_row = 0;
	}
	progress();
	oc_log("OpenCore HackiOS ", version);
	oc_log("Booting ", entry_names[chosen]);
	if (board_name[0]) {
		oc_log("Board ", board_name);
	}
	oc_date();
	about();
	advance();
	if (scripted >= (long)sizeof(script) - 1) {
		oc_log("OC/Tools/startup.sh is over 16 KiB: its end is left out", 0);
	}
	if (commands_in_script) {
		oc_log("Running OC/Tools/startup.sh", 0);
		run_script(script);
	}
	steps_done = steps_total - 1;
	advance();
	oc_log("Handing over to the shell", 0);
	say("a shell on the console: help lists what it can do\n");
	prompt();
	for (;;) {
		long got = syscall6(SYS_read, console, (long)text, sizeof(text) - 1, 0, 0, 0);
		if (got <= 0) {
			sleep_us(200000);           /* (no keyboard: the prompt is not said again and again) */
			continue;
		}
		text[got] = '\0';
		for (long i = 0; i < got; i++) {
			if (text[i] == '\n' || text[i] == '\r') {
				text[i] = '\0';
			}
		}
		run(text);
		prompt();
	}
}
