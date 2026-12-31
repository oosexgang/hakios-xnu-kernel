/*
 * Darwin GSI: what a compiler expects of a user program's runtime and the kernel built as one does not
 * bring: the kernel is linked whole and alone (makedefs/link-gsi.sh), with no libc.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "gsi_linux.h"
#include "gsi_boot.h"

/* C++'s static destructors would be registered here; the kernel never exits */
void *__dso_handle;
int atexit(void (*fn)(void));
int
atexit(void (*fn)(void))
{
	(void)fn;
	return 0;
}

/* lz4: the compiler's own idiom for a 16-byte pattern */
void memset_pattern16(void *b, const void *pattern16, size_t len);
void
memset_pattern16(void *b, const void *pattern16, size_t len)
{
	uint8_t *d = b;
	const uint8_t *p = pattern16;

	for (size_t i = 0; i < len; i++) {
		d[i] = p[i & 15];
	}
}

/*
 * The C++ ABI's type information: XNU's C++ uses its own metaclasses, never typeid or dynamic_cast, but a
 * compile without -fapple-kext still emits the classes' type_info, whose vtables are these.
 */
void *_ZTVN10__cxxabiv117__class_type_infoE[4];
void *_ZTVN10__cxxabiv120__si_class_type_infoE[4];
void *_ZTVN10__cxxabiv121__vmi_class_type_infoE[4];

/* profile-guided optimisation's runtime (CONFIG pgo): none */
uint64_t __llvm_profile_get_size_for_buffer_internal(void);
uint64_t
__llvm_profile_get_size_for_buffer_internal(void)
{
	return 0;
}
int __llvm_profile_write_buffer_internal(void);
int
__llvm_profile_write_buffer_internal(void)
{
	return -1;
}

/* the "-restore" boot (arm_init.c's TUNABLE): never */
bool restore_boot = false;

/*
 * The Darwin loader's hooks (osfmk/arm64/loader_return.c on a phone): there the kernel keeps its log for the
 * loader and can go back to it. Here the log is the launcher's console already, and there is no loader to go to.
 */
void loader_checkpoint(uint64_t n);
void
loader_checkpoint(uint64_t n)
{
	(void)n;
}

void loader_log_putc(char c);
void
loader_log_putc(char c)
{
	(void)c;
}

/*
 * The frames above here, as far as their chain goes up the stack it started in (through a signal's frame too:
 * Linux makes one, of the interrupted fp and lr). The addresses only: the symbols are the image's, outside.
 */
void gsi_print_frames(uint64_t fp0);
void
gsi_print_frames(uint64_t fp0)
{
	const uint64_t *fp = (const uint64_t *)fp0;

	for (int i = 0; i < 48 && fp != NULL && ((uintptr_t)fp & 7) == 0; i++) {
		const uint64_t *next = (const uint64_t *)fp[0];
		gsi_early_hex("   ", fp[1]);
		if (next <= fp || (uintptr_t)next - (uintptr_t)fp > (64u << 10)) {
			break;
		}
		fp = next;
	}
}

static void
gsi_backtrace(void)
{
	gsi_early_puts("gsi: the frames:\n");
	gsi_print_frames((uint64_t)__builtin_frame_address(0));
}

/* (the lines the kernel tells the loader -- a panic's reason, say -- go to the launcher's console as they are) */
void loader_log_line(const char *line);
void
loader_log_line(const char *line)
{
	static bool told;

	gsi_early_puts(line);
	if (!told && line[0] == '\n' && line[1] == '=' && line[3] == ' ' && line[4] == 'P') {
		told = true;    /* (a panic's first line: where it came from, once) */
		gsi_backtrace();
	}
}

/* (locore.s's, on a machine without the PPL: nothing to leave before the debugger's) */
void ml_panic_trap_to_debugger(void);
void
ml_panic_trap_to_debugger(void)
{
}

void loader_screen_shown(uint64_t phys);
void
loader_screen_shown(uint64_t phys)
{
	(void)phys;
}

void loader_screen_shown_frame(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride);
void
loader_screen_shown_frame(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride)
{
	(void)phys; (void)width; (void)height; (void)stride;
}

/*
 * The machine off (halt_all_cpus()): the launcher's end, after the console's last lines -- 0 for a halt,
 * GSI_EXIT_RESET for a restart, which whatever started the launcher answers with another run.
 */
void gsi_power_off(bool reboot) __attribute__((noreturn));
void
gsi_power_off(bool reboot)
{
	extern void gsi_console_drain(void);

	gsi_console_drain();
	gsi_early_puts(reboot ? "gsi: the machine restarts\n" : "gsi: the machine is off\n");
	gsi_sys1(LNX_exit_group, reboot ? GSI_EXIT_RESET : 0);
	__builtin_unreachable();
}

void loader_return(void) __attribute__((noreturn));
void
loader_return(void)
{
	/* (who ended the run: a halt, a reboot, a panic's last step) */
	extern void gsi_console_drain(void);
	gsi_console_drain();
	gsi_backtrace();
	gsi_die("loader_return: there is no loader to go back to");
}


/* the phone's slow cores, kept apart for the display's work (psci_smp.c): the host's scheduler has them */
unsigned darwin_slow_cores(void);
unsigned
darwin_slow_cores(void)
{
	return 0;
}

int darwin_bind_slow_core(unsigned n);
int
darwin_bind_slow_core(unsigned n)
{
	(void)n;
	return -1;
}

void
gsi_unimplemented(const char *name)
{
	gsi_early_puts("gsi: not yet in the GSI: ");
	gsi_early_puts(name);
	gsi_early_puts("\n");
	gsi_sys1(LNX_exit_group, 71);
	__builtin_unreachable();
}
