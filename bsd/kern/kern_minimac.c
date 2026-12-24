/*
 * Stand-ins for the two closed security policies user space cannot do
 * without: AMFI and the Sandbox. On a device they are kexts that register
 * MAC policies of those names; system software talks to them through
 * __mac_syscall() and relies on what they decide.
 *
 * Neither stand-in is a security mechanism. This kernel runs whatever it is
 * given (see libkern/amfi/miniamfi.c); these only give the answers the Darwin
 * user space needs in order to run at all:
 *
 *   AMFI     The binaries of the operating system carry ad hoc signatures
 *            (no certificate chain); on a device AMFI finds their hashes
 *            in the trust cache and flags them as platform binaries.
 *            launchd panics if a system daemon is not one. There is no
 *            trust cache here, so every ad hoc signed binary is taken for
 *            a platform binary. Unsigned programs (our own) are not.
 *
 *   Sandbox  Every query (may this process look up that service?) is
 *            answered "allowed", and every request to apply a profile
 *            succeeds without applying anything. The questions with
 *            answers of their own are which container a process is in,
 *            and whether Messages' BlastDoor is sandboxed (yes).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/kpi_socket.h>
#include <sys/priv.h>
#include <sys/proc_internal.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>
#include <libkern/libkern.h>
#include <kern/startup.h>
#include <os/atomic_private.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>  /* xnu-12377 internal VM API split */
#include <security/mac_framework.h>
#include <security/mac_policy.h>
#include "sandbox_blastdoor.h"

void minimac_policy_init(void);

static int
miniamfi_vnode_check_signature(__unused struct vnode *vp, __unused struct label *label, __unused cpu_type_t cpu_type,
    struct cs_blob *cs_blob, unsigned int *cs_flags, __unused unsigned int *signer_type, __unused int flags,
    __unused unsigned int platform, __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	if (cs_blob == NULL) {
		return 0;
	}
	/*
	 * Accepting a signature is what marks the process as signed; the
	 * kernel consults the signature of a process only when that is set.
	 */
	*cs_flags |= CS_SIGNED;
	if (*cs_flags & CS_ADHOC) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	return 0;
}

/*
 * dyld asks AMFI what it may do for the process it is starting (request 0x5a, "check dyld
 * policy"): the argument is { flags in, pointer to flags out }. Everything is allowed --
 * @paths, the DYLD_* variables, inserted libraries and interposing -- which is what lets
 * our own library be loaded into stock daemons (DYLD_INSERT_LIBRARIES).
 */
#define AMFI_SYSCALL_CHECK_DYLD_POLICY  0x5a
/*
 * (Bit 8 since Darwin 17 or so: the development variables. libsystem_trace honours OS_ACTIVITY_DT_MODE,
 * ACTIVITY_LOG_STDERR and the like -- os_log on standard error -- only when it is set:
 * _os_trace_allow_development_env_vars.)
 */
#define AMFI_DYLD_OUTPUT_ALLOW_ALL      0x1ffULL

/*
 * Request 0x60, "query boot-arg state" (amfi_interface_query_bootarg_state() in libamfi): the
 * argument points to 64 bits of flags, one for each boot-arg that switches a part of AMFI off
 * (amfi_get_out_of_my_way and its kin). ExtensionKit asks, and unless one of the bits 0x86 is set
 * it wants the signature of the system's table of extension points
 * (/System/Library/xpc/extensions.plist.sig) verified by AMFI's IOKit service. There is no such
 * service here ("Unable to find AMFI"); the table is then not read and LaunchServices knows no
 * extension point: every application extension is refused when the applications are registered
 * ("does not correspond to a known extension point"), pkd cannot make a record for any extension
 * point, and Shortcuts dies on a nil one. Nothing is enforced by this kernel, so that is what it
 * says. (Which of the three bits stands for which boot-arg is not known; ExtensionKit takes any
 * of them.)
 */
#define AMFI_SYSCALL_QUERY_BOOTARG_STATE 0x60

/*
 * Request 0x66, "does this process meet this constraint" (amfi_launch_constraint_matches_process()
 * in libamfi; libxpc asks it for every peer requirement, e.g. "has this entitlement"): the argument
 * is { audit token (32 bytes), constraint, its size, result, the result's size } and the result a
 * 32-bit code, 0 for a match, then text. Nothing is enforced here, so every constraint is met.
 * Unanswered, libamfi said "no match" while the result it left behind said 0, and libxpc asserts
 * that the two agree: backboardd died of it at its first peer requirement (LaunchServices').
 */
#define AMFI_SYSCALL_CONSTRAINT_MATCH   0x66
#define AMFI_BOOTARG_STATE_NOT_ENFORCING 0x86ULL

static int
miniamfi_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	struct {
		uint64_t input_flags;
		user_addr_t output_flags;
	} args;
	uint64_t flags = AMFI_DYLD_OUTPUT_ALLOW_ALL;
	uint64_t state = AMFI_BOOTARG_STATE_NOT_ENFORCING;
	int error;

	if (call == AMFI_SYSCALL_QUERY_BOOTARG_STATE) {
		return copyout(&state, arg, sizeof(state));
	}
	if (call == AMFI_SYSCALL_CONSTRAINT_MATCH) {
		struct {
			uint8_t     token[32];
			user_addr_t constraint;
			uint32_t    constraint_size;
			uint32_t    pad;
			user_addr_t result;
			uint32_t    result_size;
		} match;
		uint32_t matched = 0;

		error = copyin(arg, &match, sizeof(match));
		if (error == 0 && match.result != 0 && match.result_size >= sizeof(matched)) {
			error = copyout(&matched, match.result, sizeof(matched));
		}
		return error;
	}
	if (call != AMFI_SYSCALL_CHECK_DYLD_POLICY) {
		return ENOPOLICY;               /* what user space got before there was a handler */
	}
	/*
	 * boot-arg inject_strict=1: backboardd may not go on without an inserted library (bit 0x20, "failed
	 * insertions allowed", cleared): dyld halts with its reason instead of dropping the library silently
	 * (and kern_exit.c logs the reason).
	 */
	{
		uint32_t strict = 0;

		if (PE_parse_boot_argn("inject_strict", &strict, sizeof(strict)) && strict && p != NULL &&
		    strcmp(proc_best_name(p), "backboardd") == 0) {
			flags &= ~0x20ULL;
		}
	}
	error = copyin(arg, &args, sizeof(args));
	if (error == 0) {
		error = copyout(&flags, args.output_flags, sizeof(flags));
	}
	return error;
}

static const struct mac_policy_ops miniamfi_ops = {
	.mpo_vnode_check_signature = miniamfi_vnode_check_signature,
	.mpo_policy_syscall = miniamfi_policy_syscall,
};

SECURITY_READ_ONLY_LATE(static struct mac_policy_conf) miniamfi_conf = {
	.mpc_name = "AMFI",
	.mpc_fullname = "Apple Mobile File Integrity (stand-in)",
	.mpc_ops = &miniamfi_ops,
};
SECURITY_READ_ONLY_LATE(static mac_policy_handle_t) miniamfi_handle;

/*
 * Request 4, "container path of a process": sandbox_container_path_for_pid() and
 * sandbox_container_path_for_audit_token() of libsystem_sandbox. The argument is
 * { pid, version of the pid, buffer, its size, whether the version is to be compared }.
 *
 * On a device the Sandbox learns the container when the program is executed (it asks
 * containermanagerd) and confines the process to it. Nothing is confined here, but the question
 * is still asked and the answer matters: an application extension hosted by PlugInKit does not
 * run without a container. It gives the buffer a "?" to start with and wants a longer string
 * back, else "plugin has invalid sandbox or container" (-[PKService checkEnvironment:]) -- the
 * end of every Intents extension while this request "succeeded" without writing anything.
 *
 * Whoever starts a program that lives in a container -- RunningBoard an application, pkd an
 * extension -- has had the path from containermanagerd and passes it in the environment as
 * CFFIXED_USER_HOME, which is where Foundation takes the home directory from. So that is the
 * answer: it is looked up among the strings exec left at the top of the stack of the process.
 * A process without the variable has no container, and is told so: ENOENT, as the Sandbox fails the
 * request for a process it has not put in one. It used to get success and an untouched buffer,
 * which the caller took for a path: SafariBookmarksSyncAgent (container-required
 * com.apple.mobilesafari, started by launchd, which passes no container) made an NSString of what
 * its stack held there, got nil and aborted in -[NSURL initFileURLWithPath:] at every start --
 * where a failure sends it to LaunchServices for MobileSafari's data container, the same one.
 * Unless it is an application extension (its executable inside a ".appex/"), which PlugInKit
 * checks the answer of at its start and aborts without one, whoever started it: the document
 * picker's own extension, for one, so that an application's "open a file" failed with "Couldn't
 * communicate with a helper application". Such a process is answered with its HOME, or with
 * mobile's home when it has none. After the OnePlus Nord 2 port of iOS (frxncyyy/ios-denniz, the
 * idea of its piece 0730), which found the picker dying so.
 */
#define SANDBOX_SYSCALL_CONTAINER_PATH  4
#define SANDBOX_CONTAINER_VARIABLE      "CFFIXED_USER_HOME="
#define SANDBOX_EXECUTABLE_VARIABLE     "executable_path="      /* the first string exec leaves (exec_save_path) */
#define SANDBOX_HOME_VARIABLE           "HOME="
#define SANDBOX_HOME_DEFAULT            "/private/var/mobile"

/*
 * The container P was started in: its CFFIXED_USER_HOME, looked up among the strings exec left at the top of its stack.
 * 0 and the path in BUF (BUFSIZE bytes) when it has one; ENOENT when it has none; ESRCH when it is going. P is held.
 * APPEX_HOME: an application extension without one is answered with its HOME (or mobile's), see above.
 */
static int
minisandbox_container_of(proc_t p, char *buf, size_t bufsize, bool appex_home)
{
	const size_t prefix_len = sizeof(SANDBOX_CONTAINER_VARIABLE) - 1;
	task_t task;
	vm_map_t map;
	vm_map_copy_t copy = NULL;
	vm_offset_t strings = 0;
	vm_size_t strings_size;
	user_addr_t user_stack;
	size_t argslen, len, home_len = 0;
	const char *s, *end, *home = NULL;
	int error;
	bool appex = false;

	user_stack = p->user_stack;
	argslen = p->p_argslen;
	task = proc_task(p);
	if (user_stack == 0 || argslen == 0 || task == TASK_NULL) {
		return ENOENT;
	}
	/* the same way as sysctl_procargsx(): a reference on the map, the copy made from it */
	map = get_task_map_reference(task);
	if (map == VM_MAP_NULL) {
		return ESRCH;
	}
	strings_size = vm_map_round_page(argslen, vm_map_page_mask(map));
	if (kmem_alloc(kernel_map, &strings, strings_size, KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_BSD) != KERN_SUCCESS) {
		vm_map_deallocate(map);
		return ENOMEM;
	}
	if (vm_map_copyin(map, (vm_map_address_t)(user_stack - strings_size), strings_size, FALSE, &copy) != KERN_SUCCESS) {
		copy = NULL;
	}
	vm_map_deallocate(map);
	if (copy == NULL || vm_map_copy_overwrite(kernel_map, strings, copy, strings_size, FALSE) != KERN_SUCCESS) {
		if (copy != NULL) {
			vm_map_copy_discard(copy);
		}
		kmem_free(kernel_map, strings, strings_size);
		return ESRCH;                   /* the process is on its way out, or has unmapped its own stack */
	}

	end = (const char *)(strings + strings_size);
	error = ENOENT;                         /* (unless the variable is there) */
	for (s = end - argslen; s < end; s += len + 1) {
		len = strnlen(s, end - s);
		if (len > prefix_len && s + len < end && strncmp(s, SANDBOX_CONTAINER_VARIABLE, prefix_len) == 0) {
			s += prefix_len;
			len -= prefix_len;
			if (len < bufsize) {
				memcpy(buf, s, len);
				buf[len] = 0;
				error = 0;
			} else {
				error = ENAMETOOLONG;
			}
			appex = false;  /* (answered) */
			break;
		}
		if (s == end - argslen && strncmp(s, SANDBOX_EXECUTABLE_VARIABLE, sizeof(SANDBOX_EXECUTABLE_VARIABLE) - 1) == 0) {
			appex = appex_home && strnstr(s, ".appex/", len) != NULL;
		} else if (home == NULL && len > sizeof(SANDBOX_HOME_VARIABLE) && s + len < end &&
		    strncmp(s, SANDBOX_HOME_VARIABLE "/", sizeof(SANDBOX_HOME_VARIABLE)) == 0) {
			home = s + sizeof(SANDBOX_HOME_VARIABLE) - 1;       /* (a path of more than "/": PlugInKit wants that) */
			home_len = len - (sizeof(SANDBOX_HOME_VARIABLE) - 1);
		}
	}
	if (appex) {
		if (home == NULL) {
			home = SANDBOX_HOME_DEFAULT;
			home_len = sizeof(SANDBOX_HOME_DEFAULT) - 1;
		}
		if (home_len < bufsize) {
			memcpy(buf, home, home_len);
			buf[home_len] = 0;
			error = 0;
		} else {
			error = ENAMETOOLONG;
		}
	}
	kmem_free(kernel_map, strings, strings_size);
	return error;
}

static int
minisandbox_container_path(user_addr_t arg)
{
	struct {
		int64_t     pid;
		uint64_t    pidversion;
		user_addr_t buffer;
		user_size_t size;
		uint64_t    check_pidversion;
	} args;
	char *container;
	proc_t p;
	int error;

	error = copyin(arg, &args, sizeof(args));
	if (error) {
		return error;
	}
	p = proc_find((int)args.pid);
	if (p == PROC_NULL) {
		return ESRCH;
	}
	if (args.check_pidversion && (uint64_t)proc_pidversion(p) != args.pidversion) {
		proc_rele(p);
		return ESRCH;
	}
	container = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	error = minisandbox_container_of(p, container, MAXPATHLEN, true);
	proc_rele(p);
	if (!error) {
		const size_t len = strlen(container);

		error = len < args.size ? copyout(container, args.buffer, len + 1) : ENAMETOOLONG;
	}
	kfree_data(container, MAXPATHLEN);
	return error;
}

/*
 * Request 2, "check": sandbox_check() and sandbox_check_by_audit_token() of libsystem_sandbox. The argument is
 * { where the answer goes, pid, operation, filter type, filter, flags, pid version (flag 0x40000000: compared) }.
 * Nothing is confined here, so every operation is allowed: nothing is written, and the answer stays 0. Asked with
 * no operation the question is another one -- is the process sandboxed at all -- and the answer is what the Sandbox
 * would say: yes for a program it gives a profile of its own, which on a device is every one whose signature names
 * one (seatbelt-profiles, com.apple.private.sandbox.profile[:embedded]) or asks for the app sandbox (and then, here,
 * only in the container it was started in, see below). BlastDoor's
 * services refuse to run unsandboxed (MessagesBlastDoorService, the sandbox every incoming message is parsed in:
 * "BlastDoor cannot run unsandboxed", a fatal error at each start, with an answer that was always no) -- and a process
 * named so is answered "sandboxed" whatever its signature says (sandbox_blastdoor.h).
 * Boot-arg sandbox_blastdoor=0: no process is told it is sandboxed, as before (BlastDoor then stops at its start, and
 * incoming messages are dropped).
 */
#define SANDBOX_SYSCALL_CHECK           2
static TUNABLE(uint32_t, minisandbox_blastdoor, "sandbox_blastdoor", 1);
#define SANDBOX_CHECK_BY_TOKEN          0x40000000ull

extern kern_return_t miniamfi_entitlement_present(struct proc *proc, const char *name);
extern kern_return_t miniamfi_entitlement_boolean(struct proc *proc, const char *name);

static int
minisandbox_check(user_addr_t arg)
{
	struct {
		user_addr_t result;
		int64_t     pid;
		user_addr_t operation;
		uint64_t    filter_type;
		uint64_t    filter;
		uint64_t    flags;
		uint64_t    pidversion;
	} args;
	static const char *const profiles[] = {
		"seatbelt-profiles", "com.apple.private.sandbox.profile", "com.apple.private.sandbox.profile:embedded",
	};
	bool sandboxed = false;
	proc_t p;
	int error;

	error = copyin(arg, &args, sizeof(args));
	if (error || args.operation != 0 || !minisandbox_blastdoor) {
		return error;
	}
	p = proc_find((int)args.pid);
	if (p == PROC_NULL) {
		return ESRCH;
	}
	if ((args.flags & SANDBOX_CHECK_BY_TOKEN) && (uint32_t)proc_pidversion(p) != (uint32_t)args.pidversion) {
		proc_rele(p);
		return ESRCH;
	}
	{
		char name[2 * MAXCOMLEN + 1];
		const struct sandbox_check_args named = { (uint64_t)args.result, (uint64_t)args.pid, 0 };

		proc_name((int)args.pid, name, sizeof(name));
		sandboxed = sandbox_blastdoor_sandboxed(&named, name, minisandbox_blastdoor) != 0;
	}
	for (unsigned i = 0; i < sizeof(profiles) / sizeof(profiles[0]) && !sandboxed; i++) {
		sandboxed = miniamfi_entitlement_present(p, profiles[i]) == KERN_SUCCESS;
	}
	if (!sandboxed && miniamfi_entitlement_boolean(p, "com.apple.security.app-sandbox") == KERN_SUCCESS) {
		/*
		 * The app sandbox is a container's: on a device such a program always runs in one, and its code takes the two
		 * together. Started without one -- PosterBoard, an app-sandboxed launchd job here, which RunningBoard would
		 * have given its container -- "sandboxed" sent it after a container it has not got: its poster data store
		 * "could not be created for an unknown reason which evades explanation", and the wallpaper was black. So
		 * sandboxed only when it was given its container (CFFIXED_USER_HOME, as RunningBoard and pkd start an app or
		 * an extension in one).
		 */
		char *container = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO | Z_NOFAIL);

		sandboxed = minisandbox_container_of(p, container, MAXPATHLEN, false) == 0;
		kfree_data(container, MAXPATHLEN);
	}
	proc_rele(p);
	if (sandboxed) {
		const uint64_t one = 1;

		return copyout(&one, args.result, sizeof(one));
	}
	return 0;
}

/*
 * Request 5, "issue an extension": sandbox_extension_issue_file(), _mach(), _generic() and the rest -- a token that lets
 * another, sandboxed process at a file (or a service, a class of IOKit) it is not allowed by its profile. The argument is
 * { class, type, path or name, flags, the caller's buffer (16368 bytes: libsystem_sandbox's), pid, pid version }, and on
 * success libsystem_sandbox hands that buffer back as the token. It "succeeded" here without writing anything, and the
 * caller got its malloc'd buffer as it was: Foundation could not make a string of it when it archived a localized
 * string (an _NSStringLocalizationResource carries a token for its bundle), "Unable to create a string from the sandbox
 * extension token" -- and BackgroundShortcutRunner, indexing App Intents for Shortcuts, put the nil that came of it into
 * a dictionary and aborted, every run, the indexing never finished. Nothing is confined, so the token opens nothing: it
 * is written in the Sandbox's form (a hash, the version, the class and its length, the device and file numbers, the
 * path), which is what is carried, stored and handed back to request 6.
 *
 * Request 6, "consume one" (sandbox_extension_consume()): { token, its length with the NUL, where the handle goes }; a
 * new positive handle is written there, for any token that can be read (tccd hands an application one with the grant of
 * the camera or the microphone, and without a handle the grant fails: "Failed to issue Sandbox Extension for
 * kTCCServiceCamera", a black preview -- found by the OnePlus Nord 2 port of iOS, frxncyyy/ios-denniz, on iOS 16.7).
 */
#define SANDBOX_SYSCALL_EXTENSION_ISSUE 5
#define SANDBOX_SYSCALL_EXTENSION_CONSUME 6
#define SANDBOX_EXTENSION_TOKEN_SIZE    0x3ff0

static int
minisandbox_extension_issue(user_addr_t arg)
{
	struct {
		user_addr_t ext_class;
		uint64_t    type;
		user_addr_t path;
		uint64_t    flags;
		user_addr_t buffer;
		int64_t     pid;
		uint64_t    pidversion;
	} args;
	char *ext_class, *path, *token;
	size_t len;
	int error, n;

	error = copyin(arg, &args, sizeof(args));
	if (error) {
		return error;
	}
	if (args.ext_class == 0 || args.buffer == 0) {
		return EINVAL;
	}
	ext_class = kalloc_data(256, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	token = kalloc_data(SANDBOX_EXTENSION_TOKEN_SIZE, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	error = copyinstr(args.ext_class, ext_class, 256, &len);
	if (!error && args.path != 0) {
		error = copyinstr(args.path, path, MAXPATHLEN, &len);
	}
	if (!error) {
		/* (the hash is the Sandbox's own secret's: zeros, as nothing checks it here) */
		n = snprintf(token, SANDBOX_EXTENSION_TOKEN_SIZE,
		    "0000000000000000000000000000000000000000000000000000000000000000;00;00000000;00000000;00000000;"
		    "%016lx;%s;01;00000000;0000000000000000;%02llx;%s", strlen(ext_class), ext_class, args.type & 0xff, path);
		error = (n > 0 && n < SANDBOX_EXTENSION_TOKEN_SIZE) ? copyout(token, args.buffer, (size_t)n + 1) : ENAMETOOLONG;
	}
	kfree_data(token, SANDBOX_EXTENSION_TOKEN_SIZE);
	kfree_data(path, MAXPATHLEN);
	kfree_data(ext_class, 256);
	return error;
}

static uint64_t minisandbox_extensions;         /* consumed, numbering the handles */

static int
minisandbox_extension_consume(user_addr_t arg)
{
	struct {
		user_addr_t token;
		uint64_t    length;
		user_addr_t handle;
	} args;
	char first;
	int64_t handle;

	if (copyin(arg, &args, sizeof(args)) != 0 || args.handle == 0 || args.length < 2 || args.length > SANDBOX_EXTENSION_TOKEN_SIZE ||
	    copyin(args.token, &first, 1) != 0) {
		return 0;
	}
	handle = (int64_t)os_atomic_inc(&minisandbox_extensions, relaxed);
	return copyout(&handle, args.handle, sizeof(handle));
}

/* Which request numbers have been seen: one log line each, to learn what user space asks for. */
static uint64_t minisandbox_seen;

static int
minisandbox_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call >= 0 && call < 64 && (minisandbox_seen & (1ULL << call)) == 0) {
		minisandbox_seen |= 1ULL << call;
		printf("minisandbox: request %d (first seen from %s[%d]): %s\n", call, p->p_comm, proc_getpid(p),
		    call == SANDBOX_SYSCALL_CONTAINER_PATH || call == SANDBOX_SYSCALL_EXTENSION_ISSUE ||
		    call == SANDBOX_SYSCALL_EXTENSION_CONSUME ? "answered" : "allowed");
	}
	if (call == SANDBOX_SYSCALL_CHECK) {
		return minisandbox_check(arg);
	}
	if (call == SANDBOX_SYSCALL_CONTAINER_PATH) {
		return minisandbox_container_path(arg);
	}
	if (call == SANDBOX_SYSCALL_EXTENSION_ISSUE) {
		return minisandbox_extension_issue(arg);
	}
	if (call == SANDBOX_SYSCALL_EXTENSION_CONSUME) {
		return minisandbox_extension_consume(arg);
	}
	return 0;
}

/*
 * Privileges for processes that are not root. On a device the sandbox hands them out by
 * entitlement: a privilege is granted to a process whose code signature has the entitlement
 * that goes with it. The table is the same pairing: the names are the entitlements Darwin's own
 * programs carry for them (dasd "vm-pressure-level", symptomsd and aggregated
 * com.apple.private.network.statistics, mediaserverd and mDNSResponder
 * com.apple.private.network.socket-delegate -- without which NECP said "does not hold the
 * necessary entitlement to delegate network traffic" -- and so on).
 *
 * That NECP line is worth knowing for what it is NOT: it costs nothing. The macro that prints it
 * (bsd/net/necp.c, NECP_VERIFY_DELEGATION_ENTITLEMENT) only breaks out of the parameter it was
 * reading, so the delegation is dropped and the policy is matched against the caller itself; no
 * error is returned and no connection is refused. A session where trustd prints it four hundred
 * times is a session where trustd's own connections all go through. A stock iPhone prints it too.
 * It is noise, not a wall -- do not go looking for a daemon's missing network behind it.
 *
 *   PRIV_WORK_INTERVAL    is granted to every process, entitlement or not: telling the scheduler
 *                         about the work of drawing a frame. UIKit does it as soon as anything
 *                         scrolls, and takes a refusal for a programming error ("Failed to create
 *                         work interval"): SpringBoard died of it on the first swipe between
 *                         pages of the home screen.
 *
 * Whatever is refused is said once, to learn what there is. Boot-arg privs=0: only
 * PRIV_WORK_INTERVAL, as before.
 */
extern kern_return_t miniamfi_entitlement_boolean(struct proc *proc, const char *name);

static const struct {
	int priv;
	const char *entitlement;
} minisandbox_privileges[] = {
	{ PRIV_PROC_UUID_POLICY, "com.apple.private.kernel.uuid-policy" },
	{ PRIV_GLOBAL_PROC_INFO, "com.apple.private.kernel.global-proc-info" },
	{ PRIV_SYSTEM_OVERRIDE, "com.apple.private.kernel.system-override" },
	{ PRIV_HW_DEBUG_DATA, "com.apple.private.kernel.hw-debug-data" },
	{ PRIV_SELECTIVE_FORCED_IDLE, "com.apple.private.kernel.selective-forced-idle" },
	{ PRIV_DARKBOOT, "com.apple.private.kernel.darkboot" },
	{ PRIV_AUDIO_LATENCY, "com.apple.private.kernel.audio_latency" },
	{ PRIV_KTRACE_BACKGROUND, "com.apple.private.kernel.ktrace-background" },
	{ PRIV_SETPRIORITY_DARWIN_ROLE, "com.apple.private.kernel.setpriority-darwin-role" },
	{ PRIV_PACKAGE_EXTENSIONS, "com.apple.private.kernel.set-package-extensions" },
	{ PRIV_TRIM_ACTIVE_FILE, "com.apple.private.apfs.trim-active-file" },
	{ PRIV_PROC_CPUMON_OVERRIDE, "com.apple.private.kernel.override-cpumon" },
	{ PRIV_VM_PRESSURE, "vm-pressure-level" },
	{ PRIV_VM_JETSAM, "com.apple.private.kernel.jetsam" },
	{ PRIV_NET_PRIVILEGED_TRAFFIC_CLASS, "com.apple.private.network.privileged-traffic-class" },
	{ PRIV_NET_PRIVILEGED_SOCKET_DELEGATE, "com.apple.private.network.socket-delegate" },
	{ PRIV_NET_INTERFACE_CONTROL, "com.apple.private.network.interface-control" },
	{ PRIV_NET_PRIVILEGED_NETWORK_STATISTICS, "com.apple.private.network.statistics" },
	{ PRIV_NET_PRIVILEGED_NECP_POLICIES, "com.apple.private.necp.policies" },
	{ PRIV_NET_RESTRICTED_AWDL, "com.apple.private.network.awdl.restricted" },
	{ PRIV_NET_QOSMARKING_POLICY_OVERRIDE, "com.apple.private.network.qos-marking-policy-override" },
	{ PRIV_NET_RESTRICTED_MULTIPATH_EXTENDED, "com.apple.developer.networking.multipath_extended" },
	{ PRIV_NET_RESTRICTED_ROUTE_NC_READ, "com.apple.developer.networking.route_nc_read" },
	{ PRIV_NET_VALIDATED_RESOLVER, "com.apple.private.validated-resolver" },
	{ PRIV_NET_CUSTOM_PROTOCOL, "com.apple.developer.networking.custom-protocol" },
	{ PRIV_NET_PRIVILEGED_NECP_DROP_ALL_BYPASS, "com.apple.private.necp.drop_all_bypass" },
	{ PRIV_NET_PRIVILEGED_IPSEC_WAKE_PACKET, "com.apple.private.network.ipsec-wake-packet" },
	{ PRIV_NETINET_RESERVEDPORT, "com.apple.private.network.reserved-port" },
	{ PRIV_NETINET_TCP_KA_OFFLOAD, "com.apple.developer.networking.tcp_ka_offload" },
	{ PRIV_SKYWALK_REGISTER_USER_PIPE, "com.apple.private.skywalk.register-user-pipe" },
	{ PRIV_SKYWALK_REGISTER_KERNEL_PIPE, "com.apple.private.skywalk.register-kernel-pipe" },
	{ PRIV_SKYWALK_REGISTER_NET_IF, "com.apple.private.skywalk.register-net-if" },
	{ PRIV_SKYWALK_REGISTER_FLOW_SWITCH, "com.apple.private.skywalk.register-flow-switch" },
	{ PRIV_SKYWALK_OBSERVE_ALL, "com.apple.private.skywalk.observe-all" },
	{ PRIV_SKYWALK_OBSERVE_STATS, "com.apple.private.skywalk.observe-stats" },
	{ PRIV_VFS_OPEN_BY_ID, "com.apple.private.vfs.open-by-id" },
	{ PRIV_VFS_MOVE_DATA_EXTENTS, "com.apple.private.vfs.move-data-extents" },
	{ PRIV_VFS_SNAPSHOT, "com.apple.private.vfs.snapshot" },
	{ PRIV_VFS_DATALESS_RESOLVER, "com.apple.private.vfs.dataless-resolver" },
	{ PRIV_VFS_SETSIZE, "com.apple.private.vfs.setsize" },
};
static TUNABLE(uint32_t, minisandbox_by_entitlement, "privs", 1);

static int
minisandbox_priv_grant(kauth_cred_t cred, int priv)
{
	static int seen[32];
	static unsigned seen_count;
	proc_t proc = current_proc();

	if (priv == PRIV_WORK_INTERVAL) {
		return 0;
	}
	/* (the entitlements are the current process's: only for a question about its own credential) */
	for (unsigned i = 0; minisandbox_by_entitlement && cred == kauth_cred_get() &&
	    i < sizeof(minisandbox_privileges) / sizeof(minisandbox_privileges[0]); i++) {
		if (minisandbox_privileges[i].priv == priv) {
			if (miniamfi_entitlement_boolean(proc, minisandbox_privileges[i].entitlement) == KERN_SUCCESS) {
				return 0;
			}
			break;
		}
	}
	for (unsigned i = 0; i < seen_count; i++) {
		if (seen[i] == priv) {
			return EPERM;
		}
	}
	if (seen_count < sizeof(seen) / sizeof(seen[0])) {
		seen[seen_count++] = priv;
		printf("minisandbox: privilege %d refused to %s[%d] (first time)\n", priv, proc->p_comm,
		    proc_getpid(proc));
	}
	return EPERM;
}

static const struct mac_policy_ops minisandbox_ops = {
	.mpo_policy_syscall = minisandbox_policy_syscall,
	.mpo_priv_grant = minisandbox_priv_grant,
};

SECURITY_READ_ONLY_LATE(static struct mac_policy_conf) minisandbox_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "Seatbelt sandbox policy (stand-in)",
	.mpc_ops = &minisandbox_ops,
};
SECURITY_READ_ONLY_LATE(static mac_policy_handle_t) minisandbox_handle;

/* Called from kernel_bootstrap_thread() once the MAC framework is up. */
void
minimac_policy_init(void)
{
	mac_policy_register(&miniamfi_conf, &miniamfi_handle, NULL);
	mac_policy_register(&minisandbox_conf, &minisandbox_handle, NULL);
}
