/*
 * libdarwin.dylib: code of ours inside stock Darwin programs.
 *
 * launchd starts the jobs named in INJECT (see build.sh / mkjobs.py) with
 * DYLD_INSERT_LIBRARIES pointing here; dyld honours that because the kernel's AMFI stand-in
 * says so. What is done depends on the program:
 *
 *   backboardd   the window server (CoreAnimation in QuartzCore). There is no GPU, so the
 *                render server must use CoreAnimation's own software rasterizer, and we want to
 *                see why a frame is or is not drawn. The C++ objects are reached by replacing
 *                entries of their virtual tables.
 *                It is also where input enters the system: backboardd is the HID event server,
 *                and without Apple's multitouch driver it has no touch screen. We give it one:
 *                a "virtual" HID service that turns the samples of /dev/darwin-touch into the
 *                events that driver would have sent.
 *
 *                And it does not wait five seconds for an ambient light sensor.
 *
 *   containermanagerd (both of them)
 *                They ask the user manager for the "personas" of the user, of which this
 *                system has none, twenty times a second apart before they give up -- and
 *                everything that needs a container (the window server, for one) waits with
 *                them. Told that personas are not supported, they do not ask.
 *
 * Addresses of things inside the dyld shared cache are those of Darwin 16.5 (20F66) for iPhone10,3;
 * every one is checked against what is expected to be there before it is touched.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "board/gl.h"
#include "board/uapi/hid.h"
#include "board/uapi/input.h"
#include "board/uapi/motion.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#include "coremotion_fix.h"
#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */
#define DARWIN_GL "/darwin/lib/libdarwin-gl.dylib"

static uintptr_t slide;

/*
 * Where the lines go: stderr, which a launchd job has as the console; in an application it is /dev/null
 * (waitstack_app=Preferences said nothing at all), and there the console itself, as the Metal plug-in does
 */
static int
say_out(void)
{
	static int fd = -1;

	if (fd < 0) {
		struct stat err, null;

		fd = 2;
		if (fstat(2, &err) == 0 && stat("/dev/null", &null) == 0 && S_ISCHR(err.st_mode) && err.st_rdev == null.st_rdev) {
			int console = open("/dev/console", O_WRONLY | O_NOCTTY);

			if (console >= 0) {
				fd = console;
			}
		}
	}
	return fd;
}

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(say_out(), line, (size_t)n);
}

/* Replace one entry of a virtual table (unslid address `slot`) that must now hold `expected`. */
static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("darwin: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	/* the tables are in read-only memory shared by every process: get a private writable copy of the page */
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("darwin: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

/* ---- backboardd: CA::WindowServer ------------------------------------------------------------ */

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL   /* vtable for CA::WindowServer::AppleCLCDDisplay */
#define VT_EAGL_SERVER          0x1d5b45c58UL   /* vtable for CA::WindowServer::EAGLServer */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))

#define DISPLAY_FLAGS(display)  (*(uint64_t *)((char *)(display) + 0x9f2))
#define DISPLAY_B233(display)   (*(uint8_t *)((char *)(display) + 0x233))

static int (*orig_is_ready)(void *display);
static int (*orig_ignore_update_p)(void *display, void *update);
static uintptr_t (*orig_begin_update)(void *display, void *update);
static uintptr_t (*orig_finish_update)(void *display, void *update, unsigned flags);
static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);

static unsigned calls_ready, calls_ignore, calls_begin, calls_finish, calls_render;
static int last_ready = -1, last_ignore = -1;

static int
my_is_ready(void *display)
{
	int ready = orig_is_ready(display);

	if (ready != last_ready || calls_ready < 3) {
		say("darwin: is_ready -> %d (call %u, flags %#llx, b233 %#x)\n", ready, calls_ready,
		    (unsigned long long)DISPLAY_FLAGS(display), DISPLAY_B233(display));
		last_ready = ready;
	}
	calls_ready++;
	return ready;
}

static int
my_ignore_update_p(void *display, void *update)
{
	int ignore = orig_ignore_update_p(display, update) & 1;

	if (ignore != last_ignore || calls_ignore < 3) {
		uint64_t *q = (uint64_t *)((char *)display + 0x220);

		say("darwin: ignore_update_p -> %d (call %u, flags %#llx, update flags %#x)\n", ignore, calls_ignore,
		    (unsigned long long)DISPLAY_FLAGS(display), *(uint32_t *)((char *)update + 0xf0));
		say("darwin:   display +0x220: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)q[0],
		    (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
		    (unsigned long long)q[5]);
		last_ignore = ignore;
	}
	calls_ignore++;
	return ignore;
}

static uintptr_t
my_begin_update(void *display, void *update)
{
	uintptr_t r = orig_begin_update(display, update);

	if (calls_begin++ < 6) {
		say("darwin: begin_update -> %#lx (flags %#llx)\n", r, (unsigned long long)DISPLAY_FLAGS(display));
	}
	return r;
}

static uintptr_t
my_finish_update(void *display, void *update, unsigned flags)
{
	uintptr_t r = orig_finish_update(display, update, flags);

	if (calls_finish++ < 6) {
		say("darwin: finish_update(%#x) -> %#lx\n", flags, r);
	}
	return r;
}

/*
 * Every frame the server asks for its renderer, and while there is none it tries again to make a
 * Metal and then an OpenGL ES context, which costs a lot and cannot succeed here. One try is enough:
 * without a renderer the server draws with CA::WindowServer::Server::sw_renderer().
 */
static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("darwin: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("darwin: the server has an accelerated renderer (%p)\n", renderer);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	uintptr_t r = orig_render_update(server, update, flags);

	if (calls_render++ < 6) {
		say("darwin: render_update -> %#lx (flags %#x)\n", r, flags ? *flags : 0);
	}
	return r;
}

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each: an
 * image as it is, an image through a colour matrix, a blur of so many samples, ...), and asks
 * its renderer which of them it has. Its OpenGL ES renderer has not half of them (the Metal one
 * has all). Which ones are asked for and missing is worth knowing: said once each.
 * (The last of the ninety, "cst", is not asked about: the OpenGL ES renderer draws it with no
 * program at all. The lock screen's wallpaper goes that way; see plain_draw_begin() in eagl.c.)
 */
#define VT_GLES_CONTEXT         0x1d5b3b540UL   /* vtable for CA::OGL::GLESContext */

static int gl_loaded;                           /* CoreAnimation draws with OpenGL ES (opengl_es() below) */
static void (*gl_function_refused)(unsigned function);  /* our OpenGL ES library keeps count (eagl.c, the census) */
static int (*orig_function_supported)(void *context);

/*
 * Boot-arg glyes=N[,N...]: the renderer is made to answer that it has those functions after all.
 * It has no shader for them, so CoreAnimation draws them with no program -- which is the way the
 * functions it never asks about are drawn, and which our OpenGL ES library stands in for
 * (eagl.c, plain_draw_begin()); without this, what needs such a function is not drawn at all.
 * For finding out what a missing function is for: with it the draw is made, its numbers arrive
 * (function_uniform below), and the picture says whether the thing was that function's.
 */
/*
 * Saying yes to a function the renderer has no shader for is not enough and not safe. Told yes for
 * "sb3" (40) -- the four samples of a shadow's blur, which our OpenGL ES library has a stand-in for
 * (eagl.c, blur4_fragment) -- CoreAnimation takes the way of one it has a shader for, finds none,
 * and the window server dies; it came back every half a minute, with SpringBoard after it, and the
 * stand-in was never reached: a function it asks about and is told yes to is not one it draws with
 * no program. What is needed is to hand it a program where it looks for one, which is another
 * entry of the same table. Until then it is told the truth, and what needs that function is not
 * drawn -- the shadow under a card of the switcher of running applications.
 */
/*
 * Where the window server died. Its crash reports never arrive here -- the kernel says "Failed to
 * send exception EXC_CORPSE_NOTIFY" and that is the end of it -- so a SIGSEGV in CoreAnimation has
 * been a silent restart every half a minute with nothing to go on. This turns one into a line: the
 * address it touched and where it was, both as they would be in the shared cache as built, which
 * "ipsw dyld a2s" turns into a name. Then the signal is let through to kill the process as before.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0;

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(context->uc_mcontext->__ss);
		lr = (uintptr_t)__darwin_arm_thread_state64_get_lr(context->uc_mcontext->__ss);
	}
	/*
	 * And who called, by walking the frame pointers: on arm64 each frame holds the previous one
	 * at [fp] and its return address at [fp + 8]. The crash itself is usually in a library
	 * function -- strdup of a null name, say -- and the frame that matters is two or three up.
	 */
	char frames[8 * 20 + 1] = "";
	size_t used = 0;
	uintptr_t fp = context != NULL && context->uc_mcontext != NULL ? (uintptr_t)__darwin_arm_thread_state64_get_fp(context->uc_mcontext->__ss) : 0;

	for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
		fp = next > fp ? next : 0;      /* the chain only ever goes up the stack */
	}
	say("darwin: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n", signal_number,
	    info != NULL ? info->si_addr : NULL, pc - slide, lr - slide, frames);
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

static void
watch_for_faults(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	/* An Objective-C exception that nobody catches ends in abort(), not in a fault, and a program
	   that dies that way says nothing at all here -- a run that restarted a daemon 31 times was
	   silent until these three were watched as well. */
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
}

/*
 * CoreAnimation's OpenGL ES renderer keeps the source of one fragment shader per function in a
 * table of its own -- unslid 0x1d5b54790, indexed by the function's number -- and the functions it
 * has no shader for are null entries there. That is the whole of "the renderer has no function
 * 40": GLContext::create_shader takes the source from that table, and function_supported answers
 * from the same place. Made to answer yes without the entry, create_shader hands the null to
 * strdup and the window server dies in strlen, which is what glyes=40 did for a whole afternoon.
 *
 * So the way to give the renderer a function is to give it a source. "sb3" (40) is the single
 * pass of a blur -- GaussianBlurFilter::render -> Context::blur_surface ->
 * BlurState::single_pass_blur -- the one that lays the shadow under a card of the switcher of
 * running applications. It is given the same four places as "ds4" (26) and has no weights of its
 * own, so this is ds4's own shader with the weights taken out, in the dialect the others are
 * written in (sampler2DRect, varying, gl_FragData -- the preamble is added by the renderer).
 *
 * Where this stands. With the entry filled the window server no longer dies: thirty-odd crashes a
 * run become none, with glyes=40 as well, and the function really is drawn -- the renderer rewrites
 * our source into its own dialect (sampler2DRect becomes sampler2D) and compiles it, and the
 * picture changes by a level or two across the whole screen where before it did not change at all.
 *
 * What it does not do is bring back a shadow, and the reason is that none was missing. This
 * function was taken up because a note here said the shadow under a card of the switcher was not
 * drawn; that note was reasoning from "the function is refused", not an observation. Against the
 * same frame drawn by CoreAnimation's software renderer -- which draws everything correctly, only
 * slowly -- the edge of a card is the same to the level: 18, 17, 17, then the card. There is no
 * soft falloff there in either, so there is nothing of that kind to restore.
 *
 * Its effect is nil for a second reason worth writing down: the four places reach the shader as
 * varyings that a vertex shader computes from "uniform highp vec2 offset[4]", and the two groups
 * of four numbers function_uniform delivers for it are of the order of 5e-19 -- zero, for a
 * blur. CoreAnimation asks for the single-pass blur exactly when the radius is too small to need
 * the multi-pass one, so the four samples coincide and the pass copies what it was given.
 */
#define CA_SHADER_TABLE         0x1d5b54790UL

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		say("darwin: CoreAnimation's function %u has a shader of its own; left alone\n", function);
		return;
	}
	/* the table is read-only memory shared by every process: a private writable copy of the page */
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("darwin: CoreAnimation's function %u: cannot make the table of shaders writable\n", function);
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("darwin: CoreAnimation's function %u (\"sb3\") is given a shader of ours\n", function);
}

static uint8_t say_yes[90];
static int compile_shaders_said;                /* boot-arg glcompile=1: write down every shader source */

static void
functions_said_yes(const char *arguments)
{
	static const char names[] = DARWIN_CA_FUNCTIONS;
	const char *argument = strstr(arguments, "glno=");

	/* glno=N[,N...]: and the other way about, for seeing what a function of ours stands in for */
	for (argument = argument != NULL ? argument + 5 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 0;
			say("darwin: the renderer will not answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
	argument = strstr(arguments, "glyes=");
	for (argument = argument != NULL ? argument + 6 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 1;
			say("darwin: the renderer will answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
}

/*
 * CA::OGL::Context::compile_shader(const char *) -- slot 0x060 of the same table. The OpenGL ES
 * renderer does not carry its shaders ready-made: it assembles the text of each from a preamble
 * (GLESContext::shader_preamble, slot 0x400) and pieces chosen by what the draw needs, and
 * compiles it here. That makes this the place where it looks for a program, and therefore the
 * place where one can be handed to it for a function it has no pieces for ("sb3", 40: the four
 * samples of a shadow's blur, missing under the cards of the switcher). This writes down what it
 * is asked to compile, so that a run with glyes=40 says whether a source is assembled at all
 * before the window server dies, and what it looks like if so.
 */
static uintptr_t (*orig_compile_shader)(void *context, const char *source);

static uintptr_t
my_compile_shader(void *context, const char *source)
{
	static unsigned told, seen;

	/* that it is called at all is worth one line, because a renderer that compiles nothing here
	   would mean the text is assembled and compiled somewhere this table does not reach */
	if (seen++ == 0) {
		say("darwin: CoreAnimation compiles its shaders through the table (the first of them, %zu characters)\n",
		    source != NULL ? strlen(source) : 0);
	}
	if (compile_shaders_said && told < 24) {
		told++;
		say("darwin: CoreAnimation compiles a shader, %zu characters:\n", source != NULL ? strlen(source) : 0);
		for (size_t at = 0, length = source != NULL ? strlen(source) : 0; at < length; at += 700) {
			say("darwin:  %.700s\n", source + at);
		}
	}
	return orig_compile_shader(context, source);
}

static int
my_function_supported(void *context)
{
	static const char names[] = DARWIN_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && function < 90 && say_yes[function] && gl_loaded) {
		if (!said[function]) {
			said[function] = 1;
			say("darwin: CoreAnimation's function %u (\"%.3s\"): the renderer is made to say it has it\n",
			    function, names + 4 * function);
		}
		return 1;
	}
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("darwin: CoreAnimation's OpenGL ES renderer has no function %u (\"%.3s\"): what needs it is not drawn\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

/*
 * A function that takes numbers besides its textures (a colour matrix, say) is given them through
 * GLContext::function_uniform(), which hands them to the function's shader. The functions the
 * OpenGL ES renderer has no shader for are drawn all the same, with no program, and their numbers
 * go nowhere. Our OpenGL ES library draws some of those with programs of its own (eagl.c,
 * plain_draw_begin()): it is told the numbers here, and with them the context, in which it
 * finds which function a draw is.
 */
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	/*
	 * Who is calling. Told yes for a function it has no shader for (glyes=40), CoreAnimation gets
	 * this far -- it hands the function its numbers -- and then dies in whatever comes next, which
	 * is where it takes the program for the function out of a table of its own. These addresses,
	 * unslid, name that caller for "ipsw dyld a2s", and it is the only thread to pull: nothing is
	 * ever compiled for the function (no shader arrives at our library), and the compiler is not
	 * reached through the renderer's table either.
	 */
	if (say_yes[function < 90 ? function : 0]) {
		static uint8_t told[90];

		if (function < 90 && !told[function]) {
			told[function] = 1;
			say("darwin: function %u takes its numbers from %#lx %#lx %#lx\n", function,
			    (uintptr_t)__builtin_return_address(0) - slide,
			    (uintptr_t)__builtin_return_address(1) - slide,
			    (uintptr_t)__builtin_return_address(2) - slide);
		}
	}
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

/* ---- backboardd: the window server stays on OpenGL ES ------------------------------------------ */

/*
 * With the Metal properties on the accelerator service (boot-arg metal=1) MTLCreateSystemDefaultDevice()
 * answers in every process, and the window server is the first to ask. Its road to Metal has no fork
 * in it: CA::WindowServer::EAGLServer's constructor (0x1883d1544) calls renderer() (0x1882e2548) with a
 * direct branch -- past the virtual table, so my_renderer() above never sees that first call -- and
 * renderer() calls CAMetalContextCreate() (0x18837b718), which is nothing but a dispatch_once around
 * MTLCreateSystemDefaultDevice(). A device that is not nil goes straight into
 * CA::OGL::new_metal_context() (0x18847efcc), where the renderer asks for its shaders:
 *
 *	quartzcore_bundle = [NSBundle bundleWithIdentifier:@"com.apple.QuartzCore"];
 *	assert(quartzcore_bundle != nil);				ogl-metal.mm:3305
 *	metallib_url = [quartzcore_bundle URLForResource:@"default" withExtension:@"metallib"];
 *	assert(metallib_url != nil);					ogl-metal.mm:3308 -- here
 *
 * The bundle is found; the resource is not, because QuartzCore.framework/default.metallib is not in
 * this image (darwin165/select-system.py drops every .metallib under the framework directories). That is
 * fourteen aborts in one boot with launchd restarting the server after each -- logs/135751-run.log --
 * and the window server is the one process that must not crash-loop: nothing is drawn at all while it
 * is down. The road that works here is the other one: renderer() falls back to
 * [EAGLContext initWithAPI:3] and CA::OGL::GLESContext when the device is nil, and behind EAGLContext
 * is our own OpenGL ES (userland/src/eagl.c, Mesa off-screen).
 *
 * So the device is taken out of this process before CoreAnimation can ask for it. Metal keeps every
 * device it has made in one static NSMutableArray, and MTLCreateSystemDefaultDevice() is no more than
 * "if that array holds exactly one object, return it" (its block, 0x181a3442c): an empty array answers
 * nil without a single instruction of Metal's being touched. The array is built on first use, so it
 * has to be asked for first -- and that creates the device object, which is exactly what
 * CoreAnimation's next instruction would have done anyway, so it costs this process nothing it was not
 * already paying. The device is retained and never released on purpose: what our driver's -dealloc
 * would do to a GPU this same process is drawing on through Mesa is not measured.
 *
 * Boot-arg camtl=1 leaves the device where it is, for the boot that means to put CoreAnimation on the
 * Metal road deliberately -- which needs QuartzCore's default.metallib in the image first, or this
 * same assertion comes back.
 */
#define MTL_DEVICE_ARRAY        0x1e1efe9a0UL   /* Metal's static NSMutableArray *_deviceArray */
#define CA_DETECT_DISPLAYS      0x1884da264UL   /* -[CAWindowServer _detectDisplays] */

extern id objc_retain(id object);

static void (*orig_detect_displays)(id server, SEL selector);

static void
keep_metal_from_core_animation(void)
{
	unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	void (*tell)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id *slot = (id *)(MTL_DEVICE_ARRAY + slide);
	id device, array;
	unsigned long held;

	if (create == NULL) {
		say("darwin: metal: this process has no MTLCreateSystemDefaultDevice; nothing to keep\n");
		return;
	}
	if ((device = create()) == NULL) {
		say("darwin: metal: no device in this process; CoreAnimation keeps OpenGL ES by itself\n");
		return;
	}
	if ((array = *slot) == NULL) {
		say("darwin: metal: a device, but nothing at %#lx; the device list is NOT emptied\n",
		    MTL_DEVICE_ARRAY);
		return;
	}
	if (!((BOOL (*)(id, SEL, Class))objc_msgSend)(array, sel_registerName("isKindOfClass:"),
	    objc_getClass("NSMutableArray"))) {
		say("darwin: metal: %#lx holds a %s, not Metal's device array; left alone\n", MTL_DEVICE_ARRAY,
		    object_getClassName(array));
		return;
	}
	held = ask(array, sel_registerName("count"));
	objc_retain(device);
	tell(array, sel_registerName("removeAllObjects"));
	say("darwin: metal: %s taken out of the window server (%lu in the list, %lu now); "
	    "MTLCreateSystemDefaultDevice() = %s\n", object_getClassName(device), held,
	    ask(array, sel_registerName("count")), create() != NULL ? "A DEVICE STILL" : "nil");
}

/*
 * -[CAWindowServer _detectDisplays] is the caller of CA::WindowServer::AppleDisplay::new_server(),
 * which builds the EAGLServer whose constructor asks for the device: the last Objective-C method on
 * the way in, and the only hook on this path that does not mean writing to Apple's code.
 */
static void
my_detect_displays(id server, SEL selector)
{
	static int once;

	if (!once) {
		once = 1;
		keep_metal_from_core_animation();
	}
	orig_detect_displays(server, selector);
}

/* (method is -[CAWindowServer _detectDisplays], already found where 16.5 has it: window_server_fixes) */
static void
window_server_keeps_opengl_es(Method method)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "camtl=1") != NULL) {
		say("darwin: camtl=1: CoreAnimation may have the Metal device (it needs "
		    "QuartzCore.framework/default.metallib in the image)\n");
		return;
	}
	orig_detect_displays = (void (*)(id, SEL))method_getImplementation(method);
	method_setImplementation(method, (IMP)my_detect_displays);
}

/*
 * libEDR's server, which tells CoreAnimation how far over SDR white the display can go (its headroom) and when that
 * changes. On an iPhone CoreBrightness starts it inside the window server (DisplayCreateWithCapabilitiesAndID:
 * CBEDRServerStartServer, CBEDRServerAddMainDisplay) once it has a display of its own; here it has none, so nothing
 * served com.apple.libEDR.Notification. Its absence was not quiet: each frame with EDR content CoreAnimation
 * (IOMFBServer::set_edr_enabled -> register_libedr_callbacks -> CA::EDRClient::client) asks libEDR for a client with a
 * timeout of 0, which libEDR answers at once only from a server in the same process; otherwise the client is 0 and the
 * next frame asks again -- 44 times a second in the wallpaper gallery ("cannot register libEDR callback"), a thread of
 * CoreAnimation's queue in libEDR's XPC a third of the time. (A server in a process of its own answers, but after a
 * timeout of 0 has run out.) Started here, before CoreAnimation's first question, with the server's own state for the
 * display: headroom 1, as this panel has (the same calls CoreBrightness makes, without its brightness, which the
 * kernel's backlight driver keeps). The job keeps the service's name (root26-ios.sh), or the listener would have no
 * port to check in.
 */
static void
edr_server_start(void)
{
	void *edr = dlopen("/System/Library/PrivateFrameworks/libEDR.framework/libEDR", RTLD_NOW);
	void (*start)(void) = edr != NULL ? (void (*)(void))dlsym(edr, "EDRServerStartService") : NULL;
	void (*add_main)(uint32_t) = edr != NULL ? (void (*)(uint32_t))dlsym(edr, "EDRServerAddMainDisplay") : NULL;

	if (start == NULL || add_main == NULL) {
		say("darwin: no libEDR server to start (%s)\n", edr == NULL ? dlerror() : "its functions are missing");
		return;
	}
	start();
	add_main(1);            /* (CoreAnimation's client asks for display 1: "EDRCreateClientForDisplayWithTimeout: cid=0 did=1") */
	say("darwin: libEDR's server started for display 1\n");
}

static void
window_server_fixes(void)
{
	Class cls = objc_getClass("CAWindowServer");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("_detectDisplays")) : NULL;
	IMP detect = method ? method_getImplementation(method) : NULL;

	/*
	 * Every address of QuartzCore's in this part is 16.5's (20F66), the tables' as well as the code's,
	 * and this library also goes unchanged into the backboardd of Darwin 26 and 27, where they are
	 * something else or not mapped at all. Even reading a table to compare its entry is not safe
	 * there, so one method is looked at first, and nothing of QuartzCore's is read or written
	 * unless that method is where 16.5 has it.
	 */
	if (detect == NULL || (uintptr_t)detect != CA_DETECT_DISPLAYS + slide) {
		say("darwin: -[CAWindowServer _detectDisplays]: found %#lx, not 16.5's; the window server is left alone, "
		    "and CoreAnimation may take the Metal road\n", detect ? (uintptr_t)detect - slide : 0);
		return;
	}
	window_server_keeps_opengl_es(method);
	orig_is_ready = replace_virtual("is_ready", VSLOT(VT_APPLE_CLCD_DISPLAY, 0xb0), 0x1882f0908UL, my_is_ready);
	orig_ignore_update_p = replace_virtual("ignore_update_p", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x138), 0x1882e0c90UL,
	    my_ignore_update_p);
	orig_begin_update = replace_virtual("begin_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x170), 0x1882ddda4UL,
	    my_begin_update);
	orig_finish_update = replace_virtual("finish_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x178), 0x1882c8568UL,
	    my_finish_update);
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL,
	    my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		/* always, because the boot-args are read in another place than this and the order of the
		   two is not ours to rely on; the hook writes nothing unless glcompile=1 */
		orig_compile_shader = (uintptr_t (*)(void *, const char *))replace_virtual("compile_shader",
		    VSLOT(VT_GLES_CONTEXT, 0x060), 0x1883fc808UL, my_compile_shader);
		say("darwin: the shader compiler of CoreAnimation is %s\n", orig_compile_shader ? "watched" : "NOT watched");
		watch_for_faults();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			/* (only into the table of the renderer whose function_supported was found where 16.5 has it) */
			if (orig_function_supported != NULL && sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
			    strstr(arguments, "glsb3=1") != NULL) {
				give_the_renderer_a_shader(40, shadow_blur_source);
			}
		}
	}
	say("darwin: window server hooks %s\n", orig_is_ready && orig_ignore_update_p && orig_begin_update &&
	    orig_finish_update && orig_renderer && orig_render_update ? "installed" : "INCOMPLETE");
}

/* ---- backboardd: no ambient light sensor ------------------------------------------------------------ */

/*
 * CoreBrightness (-[BLControl waitForALSArrival], called while the window server starts) waits
 * five seconds for the ambient light sensor to turn up among the HID services. There is none
 * and none will come: do not wait for that.
 *
 * Wait for something else instead, at this convenient point: our own touch screen service.
 * backboardd takes for its touch screen a service that is there when its touch processing
 * starts, a moment later; one that turns up afterwards it does not notice. (For as long as
 * the five seconds were waited here, ours was always in time by accident.)
 */
static dispatch_semaphore_t input_services_made;

static void
wait_for_als_arrival(__unused id self, __unused SEL selector)
{
	if (input_services_made != NULL &&
	    dispatch_semaphore_wait(input_services_made, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
		say("darwin: input: no touch screen service after five seconds; going on without\n");
	}
}

__attribute__((unused)) static void
brightness_fixes(void)
{
	Class cls = objc_getClass("BLControl");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("waitForALSArrival")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1af043734UL + slide) {
		say("darwin: -[BLControl waitForALSArrival]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)wait_for_als_arrival);
}

/* ---- backboardd: the touch screen and the buttons ---------------------------------------------- */

/* IOKit's HID event system, the part that has no public header on Darwin (prototypes checked against 20F66) */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, Boolean range, Boolean touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3       /* what IOHIDEventSystemClientCreate() makes */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30    /* the lock button */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS     10

/*
 * A finger that lands this close to an edge of the screen (a fraction of the width or the height)
 * is said to have come in over that edge. Apple's touch controller tells that from the shape of
 * the contact and marks the finger's events; UIKit's screen edge recognizers (the swipe up that
 * leaves an application, the swipe back in a navigation stack, the pull down from the top) take
 * no touch that is not so marked, whatever its path. All we have is where the finger landed.
 */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

static struct {
	bool touching, edge;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* A service of ours (the callbacks' refcon): what it says of itself, and whether the event server has taken it. */
struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;
	volatile long long report_interval;     /* the "ReportInterval" a client last set (microseconds; -1: none yet) */
	volatile int asked;             /* how many times a client has set it: a new one wants the current state */
	IOHIDEventRef last;             /* the last event sent (the orientation's, the light's, the proximity's), for copyEvent */
	volatile int detection_mode;    /* the proximity sensor's "DetectionMode" (0 off; 1..5 on), -1 before any */
	volatile int modes;             /* how many times it was set */
};

/* The properties of a service of ours; the event server asks for them one at a time. */
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("darwin: input: the event server asks for property \"%s\", which we do not have\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; TOUCH_MODE_WAKE while the display is off and a tap is to wake it
 * -- which Apple's multitouch controller then does on its own; TOUCH_MODE_OFF = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
#define TOUCH_MODE_WAKE         0xfe
#define TOUCH_MODE_OFF          0xff
static volatile int touch_mode;

/* What the event server tells a service of ours: said once per name, to learn what there is. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	static CFMutableSetRef told;
	char name[96] = "?", text[160] = "?";
	CFStringRef description;

	/* the last thing the event server does when it opens a service; see make_service() */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		((struct service *)refcon)->opened = true;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		((struct service *)refcon)->detection_mode = mode;
		((struct service *)refcon)->modes++;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("ReportInterval")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int interval = 0;

		CFNumberGetValue(value, kCFNumberIntType, &interval);
		((struct service *)refcon)->report_interval = interval;
		((struct service *)refcon)->asked++;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("darwin: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	/* how often a client (locationd) wants a sensor's samples: hid_motion.h */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("ReportInterval")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		long long interval = -1;

		CFNumberGetValue(value, kCFNumberSInt64Type, &interval);
		((struct service *)refcon)->report_interval = interval;
	}
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = value ? CFCopyDescription(value) : NULL;
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("darwin: input: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

/* The last event of a service of ours that keeps one (the orientation's: a client that starts asks for it). */
static IOHIDEventRef
service_copy_event(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, __unused uint32_t type,
    __unused IOHIDEventRef matching, __unused uint32_t options)
{
	IOHIDEventRef last = ((struct service *)refcon)->last;

	return last != NULL ? (IOHIDEventRef)CFRetain(last) : NULL;
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property, .copyEvent = service_copy_event,
};

/*
 * A HID service of ours inside the event server: built in, with one usage.
 *
 * The event server is this very program, and it is still starting. A client that reaches it at
 * the wrong moment of that (backboardd's "HID system open ... start": the connection is made
 * and then replaced, "IOHIDEventSystemServer died. Reestablishing connection.") is left with a
 * service the server cannot talk to and never opens -- and a touch screen that backboardd waits
 * for in vain ("still waiting for a main screen digitizer"). When that moment comes depends on
 * how fast the machine is and on how many processors it has, so no fixed delay avoids it:
 * the service is made again until the server has opened it.
 *
 * KEPT, if not NULL, is given the service's own state, for a caller that reads what clients set on it.
 */
static IOHIDServiceClientRef
make_service_ours(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display, CFDictionaryRef extra,
    struct service **kept)
{
	struct service *made = calloc(1, sizeof(*made));
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("Darwin"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
	}
	if (extra != NULL) {
		CFIndex n = CFDictionaryGetCount(extra);
		const void **keys = calloc((size_t)n, sizeof(void *)), **values = calloc((size_t)n, sizeof(void *));

		CFDictionaryGetKeysAndValues(extra, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			CFDictionarySetValue(properties, keys[i], values[i]);
		}
		free(keys);
		free(values);
	}
	made->detection_mode = -1;
	/* (the dictionary holds what it was given: these references are let go) */
	CFRelease(name);
	CFRelease(page_number);
	CFRelease(usage_number);
	CFRelease(zero);
	CFRelease(pairs);
	CFRelease(pair);
	/* the dictionary stays: it is what service_copy_property() answers from */
	made->properties = properties;
	made->report_interval = -1;
	if (kept != NULL) {
		*kept = made;
	}
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("darwin: input: the event server has not opened \"%s\" (attempt %d): making it again\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	if (kept != NULL) {
		*kept = made;
	}
	return service;
}

/* (the services of hid_orientation.h, hid_motion.h and hid_gyro.h: no properties of their own beyond the usage) */
static IOHIDServiceClientRef
make_service_kept(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display,
    struct service **kept)
{
	return make_service_ours(client, product, page, usage, display, NULL, kept);
}

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display)
{
	return make_service_ours(client, product, page, usage, display, NULL, NULL);
}

/* ---- backboardd: the motion sensors, and the device's orientation from them ------------------------- */

/*
 * The kernel has the phone's accelerometer, gyroscope and magnetometer from its sensor hub (bsd/dev/board/sensors/ssc.c,
 * boot-arg sensors=1): their latest samples in sysctl kern.darwin.motion, in Android's frame and units, as float
 * bits (userland/include/board/uapi/motion.h). They become HID services of ours here, where an iPhone's sensor processor has them:
 *   - the device's orientation, {0x20, 0x8a} built in, which locationd's CLOrientationNotifier opens (an iPhone 11's
 *     comes from its sensor processor) and from which CoreMotion gives backboardd the orientation the interface
 *     turns with: event 10 (device orientation) with usage 0x64 + n (1 portrait, 2 upside down, 3 landscape left,
 *     4 landscape right, 5 face up, 6 face down), and under it a vendor event {0xff15, 2} holding the time as 8
 *     bytes, which locationd takes as the sample's time (without it every event is "stale" to it);
 *   - the raw sensors, {0xff00, 3} accelerometer (event 13, g), {0xff00, 9} gyroscope (20, rad/s), {0xff00, 0xa}
 *     magnetometer (21, microtesla), each only while a client has asked for reports ("ReportInterval").
 * Apple's frame is Android's (x right, y up the screen, z out of it); its acceleration is the opposite of
 * Android's and in g: flat on its back an iPhone reads z = -1 where Android reads +9.8.
 */
extern IOHIDEventRef IOHIDEventCreateDeviceOrientationEventWithUsage(CFAllocatorRef allocator, uint64_t time, uint32_t usage,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateVendorDefinedEvent(CFAllocatorRef allocator, uint64_t time, uint32_t page, uint32_t usage,
    uint32_t version, const uint8_t *data, CFIndex length, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateAccelerometerEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateGyroEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateCompassEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateAmbientLightSensorEvent(CFAllocatorRef allocator, uint64_t time, uint32_t level, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateProximtyEvent(CFAllocatorRef allocator, uint64_t time, uint32_t mask, uint32_t options);   /* (sic) */

#define HID_PAGE_SENSOR                 0x20
#define HID_USAGE_DEVICE_ORIENTATION    0x8a
#define HID_PAGE_APPLE_MOTION           0xff00
#define HID_USAGE_ACCELEROMETER         0x03
#define HID_USAGE_GYROSCOPE             0x09
#define HID_USAGE_COMPASS               0x0a
#define HID_USAGE_ALS                   0x04
#define HID_USAGE_PROXIMITY             0x08
#define HID_PAGE_APPLE_SPU              0xff0c
#define HID_USAGE_WAKE_GESTURE          0x03
#define PROXIMITY_NEAR                  0x440   /* an object at the top of the display: the receiver's bit (0x40, what an active
						   detection takes: a call) and the crude one (0x400, what a passive one takes: a pocket) */
#define ORIENTATION_USAGE_BASE          0x64
#define STANDARD_GRAVITY                9.80665

static struct {
	IOHIDServiceClientRef orientation, sensor[3], light, proximity, wake;
	struct service *orientation_ours, *sensor_ours[3], *light_ours, *proximity_ours, *wake_ours;
	uint32_t pickup_seen;           /* the kernel's pick-up count last taken */
	int woke;                       /* a raise was said (Detected) and not yet put down (Dismissed) */
	uint64_t flat_since;            /* when the phone came to lie flat since (ms; 0: it does not) */
	uint64_t pickup_pending;        /* a pick-up with no fresh orientation to tell a lift from a turn over: when (ms; 0 none) */
	uint64_t accel_at;              /* when the accelerometer's last sample was looked at (ms) */
	uint64_t second_at;             /* when what is said once a second was last said (ms) */
	bool second;                    /* this look says it */
	bool lit_only;                  /* the kernel streams the accelerometer only with the display lit, asked (motion_wait is there) */
	uint32_t light_seen, proximity_seen;    /* the kernel's counts last taken */
	int near;                       /* the proximity last sent: 1 near, 0 far, -1 none yet */
	int modes_seen;                 /* the proximity service's "modes" when it was last answered */
	uint32_t lux;                   /* the last light, in lux */
	uint32_t seen[3];               /* the kernel's counts last sent */
	int current;                    /* the orientation said last (1..6; 0: none yet) */
	int asked_seen;                 /* the orientation service's "asked" when it was last answered */
	int forced;                     /* boot-arg motion_force=N (1..6): that orientation, whatever the sensors say (a test) */
	int intervals[4];               /* the services' ReportInterval when last said (orientation, then the sensors) */
	uint32_t changes, sent[3], ticks;
	int wanted;                     /* what kern.darwin.sensors_wanted was last set to (-1: not yet) */
} motion = { .wanted = -1, .near = -1 };

/* the time since the start, in ms (the bridge's clock: a raise's second flat, what is said once a second) */
static uint64_t
motion_ms(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
}

static float
float_of(uint32_t bits)
{
	float f;

	memcpy(&f, &bits, sizeof(f));
	return f;
}

/*
 * The orientation from the acceleration (Apple's, in g): the axis gravity is most along, held until another is
 * clearly more so -- so that a phone tilted half way does not flap between two.
 */
static int
orientation_of(double x, double y, double z, int was)
{
	double ax = fabs(x), ay = fabs(y), az = fabs(z);

	if (az > 0.85) {
		return z < 0 ? 5 : 6;
	}
	if (ay > 0.55 && ay > 1.3 * ax) {
		return y < 0 ? 1 : 2;
	}
	if (ax > 0.55 && ax > 1.3 * ay) {
		return x < 0 ? 3 : 4;
	}
	return was;
}

static void
send_orientation(int orientation)
{
	uint64_t now = mach_absolute_time();
	IOHIDEventRef event = IOHIDEventCreateDeviceOrientationEventWithUsage(NULL, now, ORIENTATION_USAGE_BASE + (uint32_t)orientation, 0);
	IOHIDEventRef stamp = IOHIDEventCreateVendorDefinedEvent(NULL, now, 0xff15, 2, 0, (const uint8_t *)&now, sizeof(now), 0);

	if (event == NULL) {
		return;
	}
	if (stamp != NULL) {
		IOHIDEventAppendEvent(event, stamp, 0);
		CFRelease(stamp);
	}
	IOHIDVirtualServiceClientDispatchEvent(motion.orientation, event);
	if (motion.orientation_ours->last != NULL) {
		CFRelease(motion.orientation_ours->last);
	}
	motion.orientation_ours->last = event;
}

/* A service's last event, kept for copyEvent (and given back by the one before it). */
static void
keep_last(struct service *ours, IOHIDEventRef event)
{
	if (ours->last != NULL) {
		CFRelease(ours->last);
	}
	ours->last = event;
}

/* The light: each new reading, and again once a second while a client asks for reports. */
static void
motion_light(const struct darwin_motion_ring *r)
{
	uint32_t count = r->count[3];
	IOHIDEventRef event;

	if (motion.light == NULL || (count == motion.light_seen && (!motion.second || motion.light_ours->report_interval <= 0))) {
		return;
	}
	if (count != motion.light_seen) {
		float lux = float_of(r->sample[3][(count - 1) % DARWIN_MOTION_RING].v[0]);

		motion.light_seen = count;
		motion.lux = lux < 0 ? 0 : (uint32_t)(lux + 0.5f);
		if (count <= 3) {
			say("darwin: motion: light %u lux\n", motion.lux);
		}
	}
	if (count == 0) {
		return;
	}
	event = IOHIDEventCreateAmbientLightSensorEvent(NULL, mach_absolute_time(), motion.lux, 0);
	if (event != NULL) {
		IOHIDVirtualServiceClientDispatchEvent(motion.light, event);
		keep_last(motion.light_ours, event);
	}
}

/* The proximity: near or far when it changes, and when a client switches detection (it wants the state at once). */
static void
motion_proximity(const struct darwin_motion_ring *r)
{
	uint32_t count = r->count[4];
	int near = motion.near, modes = motion.proximity_ours != NULL ? motion.proximity_ours->modes : 0;
	IOHIDEventRef event;

	if (motion.proximity == NULL) {
		return;
	}
	if (modes != motion.modes_seen) {
		motion.modes_seen = modes;
		say("darwin: motion: a client sets the proximity's detection mode to %d\n", motion.proximity_ours->detection_mode);
		if (motion.proximity_ours->detection_mode <= 0) {
			return;
		}
		near = near < 0 ? 0 : near;
		motion.near = -2;               /* (sent again below, whatever it was) */
	}
	if (count != motion.proximity_seen) {
		motion.proximity_seen = count;
		near = r->sample[4][(count - 1) % DARWIN_MOTION_RING].v[0] != 0;
	}
	if (near < 0 || near == motion.near || motion.proximity_ours->detection_mode <= 0) {
		return;
	}
	if (motion.changes++ < 80) {
		say("darwin: motion: the proximity sensor: %s\n", near ? "near" : "far");
	}
	motion.near = near;
	event = IOHIDEventCreateProximtyEvent(NULL, mach_absolute_time(), near ? PROXIMITY_NEAR : 0, 0);
	if (event != NULL) {
		IOHIDVirtualServiceClientDispatchEvent(motion.proximity, event);
		keep_last(motion.proximity_ours, event);
	}
}

/*
 * Raise to Wake. An iPhone's sensor processor tells it: CoreMotion inside SpringBoard (CLGestureService, the wake gesture
 * manager SBLiftToWakeController listens to) reads vendor events of the processor's service {0xff0c, 3}, each a packet
 * of type 6, 26 bytes: 6, the notification (1 detected, 2 dismissed), the start pose, the view pose (1 nominal), the
 * mode (1 normal), the host awake, the orientation (1 portrait .. 4 landscape right), three bytes of configuration,
 * two times in microseconds. Here the phone's sensor hub has the gesture (its pick-up detector, the kernel's sample
 * 6): when it fires, "detected" -- SpringBoard lights the screen and shows the lock screen -- and when the phone has
 * lain flat again for a second after it, "dismissed" -- SpringBoard puts the screen out again if nobody touched it.
 */
static void
send_wake(int notification)
{
	static mach_timebase_info_data_t base;
	uint8_t packet[26] = { 6, (uint8_t)notification, 0, 1, 1, 1, 1 };
	uint64_t now = mach_absolute_time(), us;
	IOHIDEventRef event;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	us = now * base.numer / base.denom / 1000;

	if (motion.wake == NULL) {
		return;
	}
	packet[6] = motion.current >= 1 && motion.current <= 4 ? (uint8_t)motion.current : 1;
	memcpy(packet + 10, &us, 8);
	memcpy(packet + 18, &us, 8);
	event = IOHIDEventCreateVendorDefinedEvent(NULL, now, HID_PAGE_APPLE_SPU, HID_USAGE_WAKE_GESTURE, 0, packet, sizeof(packet), 0);
	if (event != NULL) {
		IOHIDVirtualServiceClientDispatchEvent(motion.wake, event);
		CFRelease(event);
	}
	if (motion.changes++ < 80) {
		say("darwin: motion: raise to wake: %s\n", notification == 1 ? "detected" : "dismissed");
	}
}

/* (a lift, not the phone turned over on the table: it is not face down now) */
static void
motion_raised(int orientation)
{
	if (orientation != 6) {
		motion.woke = 1;
		motion.flat_since = 0;
		send_wake(1);
	}
}

static void
motion_wake(const struct darwin_motion_ring *r, uint64_t ms)
{
	uint32_t count = r->count[6];

	if (count != motion.pickup_seen) {
		bool first = motion.pickup_seen == 0 && motion.ticks < 5;

		motion.pickup_seen = count;
		if (first) {
			return;
		}
		if (ms - motion.accel_at > 500) {
			/* the accelerometer stopped with the display (DARWIN_MOTION_LIT_ONLY): which way up the phone is once it runs again */
			motion.pickup_pending = ms;
			return;
		}
		motion_raised(motion.current);
		return;
	}
	if (motion.woke) {
		if (motion.current != 5 && motion.current != 6) {
			motion.flat_since = 0;
		} else if (motion.flat_since == 0) {
			motion.flat_since = ms;
		} else if (ms - motion.flat_since >= 1000) {
			motion.woke = 0;
			send_wake(2);
		}
	}
}

/* What the kernel is to stream (kern.darwin.sensors_wanted), told when it changes. */
static void
motion_want(void)
{
	/*
	 * What the kernel streams: the accelerometer (the orientation) and the light sensor (the brightness), the step
	 * counter and the pick-up gesture always (counted all day, as an iPhone's sensor processor counts them), the
	 * gyroscope and the magnetometer while a client of theirs has asked for reports.
	 */
	int want = 1 << 0 | 1 << 3 | 1 << 5 | 1 << 6;

	for (int s = 1; s < 3; s++) {
		if (motion.sensor_ours[s] != NULL && motion.sensor_ours[s]->report_interval > 0) {
			want |= 1 << s;
		}
	}
	/*
	 * The accelerometer for the orientation alone, and the light for the brightness: only while the display is lit,
	 * where the kernel can be told so. A client of the accelerometer's samples, a raise not put down yet and a
	 * pick-up that waits for the orientation want it in any case.
	 */
	if (motion.lit_only && (motion.sensor_ours[0] == NULL || motion.sensor_ours[0]->report_interval <= 0) && !motion.woke &&
	    motion.pickup_pending == 0) {
		want |= 1 << DARWIN_MOTION_LIT_ONLY;
	}
	if (motion.proximity_ours != NULL && motion.proximity_ours->detection_mode > 0) {
		want |= 1 << 4;         /* (the proximity sensor's light is on only while somebody detects) */
	}
	if (want != motion.wanted && sysctlbyname("kern.darwin.sensors_wanted", NULL, NULL, &want, sizeof(want)) == 0) {
		motion.wanted = want;
	}
}

/*
 * One look at the ring R: every sample the kernel has had since the last, to whoever asked for it; the orientation when
 * it changes. True when a sensor that streams at a rate had samples.
 */
static bool
motion_look(const struct darwin_motion_ring *r)
{
	static const char *const names[] = { "portrait", "upside down", "landscape left", "landscape right", "face up", "face down" };
	const uint64_t ms = motion_ms();
	double a[3] = { 0, 0, 0 };
	bool have_accel = false, rated = false;
	int now;

	motion.second = ms - motion.second_at >= 1000;
	if (motion.second) {
		motion.second_at = ms;
	}
	for (int i = 0; i < 4; i++) {
		struct service *ours = i == 0 ? motion.orientation_ours : motion.sensor_ours[i - 1];

		if (ours != NULL && ours->report_interval != motion.intervals[i]) {
			motion.intervals[i] = ours->report_interval;
			say("darwin: motion: a client sets the %s's report interval to %d\n", i == 0 ? "orientation" : i == 1 ? "accelerometer" :
			    i == 2 ? "gyroscope" : "compass", ours->report_interval);
		}
	}
	motion.ticks++;
	for (int s = 0; s < 3; s++) {
		uint32_t count = r->count[s];

		if (count - motion.seen[s] > DARWIN_MOTION_RING) {
			motion.seen[s] = count - DARWIN_MOTION_RING;
		}
		for (uint32_t c = motion.seen[s] + 1; c <= count && count != motion.seen[s]; c++) {
			const uint32_t *v = r->sample[s][(c - 1) % DARWIN_MOTION_RING].v;
			uint64_t time = r->sample[s][(c - 1) % DARWIN_MOTION_RING].time;
			double x = float_of(v[0]), y = float_of(v[1]), z = float_of(v[2]);
			IOHIDEventRef event;

			rated = true;
			if (s == 0) {
				motion.accel_at = ms;
				x = -x / STANDARD_GRAVITY;
				y = -y / STANDARD_GRAVITY;
				z = -z / STANDARD_GRAVITY;
				a[0] = x;
				a[1] = y;
				a[2] = z;
				have_accel = true;
			}
			if (motion.sensor[s] == NULL || motion.sensor_ours[s]->report_interval <= 0) {
				continue;
			}
			event = s == 0 ? IOHIDEventCreateAccelerometerEvent(NULL, time, x, y, z, 0) :
			    s == 1 ? IOHIDEventCreateGyroEvent(NULL, time, x, y, z, 0) : IOHIDEventCreateCompassEvent(NULL, time, x, y, z, 0);
			if (event != NULL) {
				IOHIDVirtualServiceClientDispatchEvent(motion.sensor[s], event);
				CFRelease(event);
				if (motion.sent[s]++ == 0) {
					say("darwin: motion: the first %s event to a client (every %d us)\n", s == 0 ? "accelerometer" : s == 1 ?
					    "gyroscope" : "compass", motion.sensor_ours[s]->report_interval);
				}
			}
		}
		motion.seen[s] = count;
	}
	motion_light(r);
	motion_proximity(r);
	motion_wake(r, ms);
	if (motion.pickup_pending != 0 && (have_accel || ms - motion.pickup_pending > 2000)) {
		/* (no sample in two seconds: no accelerometer to tell by, and no raise said) */
		motion.pickup_pending = 0;
		if (have_accel) {
			motion_raised(orientation_of(a[0], a[1], a[2], motion.current));
		}
	}
	motion_want();          /* (after the pick-up and the raise: the accelerometer at once for them) */
	if (motion.orientation == NULL || (!have_accel && motion.forced == 0 && !motion.second)) {
		return rated;
	}
	now = motion.forced != 0 ? motion.forced : have_accel ? orientation_of(a[0], a[1], a[2], motion.current) : motion.current;
	/*
	 * Sent when it changes, and again once a second: a client that comes later -- CoreMotion inside this very program,
	 * whose orientation code asks an iPhone's sensor processor for the last orientation ("No reply for
	 * LastOrientation" here, where there is none) and otherwise waits for the next event -- has it within a second,
	 * as it would have had the processor's answer.
	 */
	if (now != 0 && (now != motion.current || motion.orientation_ours->asked != motion.asked_seen || motion.second)) {
		if (now != motion.current && motion.changes++ < 40) {
			say("darwin: motion: the device is %s (acceleration %.2f %.2f %.2f g)\n", names[now - 1], a[0], a[1], a[2]);
		}
		motion.current = now;
		motion.asked_seen = motion.orientation_ours->asked;
		send_orientation(now);
	}
	return rated;
}

/* The services, when the kernel has the sensors (the sysctl is there with sensors=1, and answers in any case). */
/* (the motion timer's handler, 50 times a second: a kernel without kern.darwin.motion_wait) */
static void
motion_tick_f(__unused void *context)
{
	static struct darwin_motion_ring r;
	size_t size = sizeof(r);

	if (sysctlbyname("kern.darwin.motion_ring", &r, &size, NULL, 0) == 0 && size == sizeof(r) && r.version == 3) {
		motion_look(&r);
	}
}

/*
 * The bridge where the kernel has kern.darwin.motion_wait: it sleeps until a sensor it reads has a sample it has not
 * seen, or for a second (what is said once a second), and looks at most fifty times a second while a client takes a
 * rate sensor's samples, ten times while the orientation alone takes the accelerometer's. With the display dark and
 * nothing asked of the sensors it wakes once a second, where the timer had woken it fifty times.
 */
static void *
motion_loop(void *mib_name)
{
	static struct darwin_motion_ring r;
	const int *mib = mib_name;
	uint32_t seen[DARWIN_MOTION_SENSORS] = { 0 };

	pthread_setname_np("darwin.motion");
	for (;;) {
		struct darwin_motion_wait w = { 3, (1u << DARWIN_MOTION_SENSORS) - 1 - (1u << 5) /* (not the steps: locationd's) */, 1000, { 0 } };
		size_t size = sizeof(r);
		uint64_t began, least = 0, spent;

		memcpy(w.count, seen, sizeof(w.count));
		if (sysctl((int *)mib, (unsigned int)mib[CTL_MAXNAME], &r, &size, &w, sizeof(w)) != 0 || size != sizeof(r) || r.version != 3) {
			if (errno != EINTR) {
				sleep(1);       /* (whatever it is, not a loop that spins on it) */
			}
			continue;
		}
		memcpy(seen, r.count, sizeof(seen));
		began = motion_ms();
		if (motion_look(&r)) {
			least = 100;
			for (int s = 0; s < 3; s++) {
				if (motion.sensor_ours[s] != NULL && motion.sensor_ours[s]->report_interval > 0) {
					least = 20;
				}
			}
		}
		spent = motion_ms() - began;
		if (spent < least) {
			usleep((useconds_t)(least - spent) * 1000);
		}
	}
	return NULL;
}

static void
ssc_motion_start(IOHIDEventSystemClientRef client)
{
	static const char *const products[] = { "Darwin accelerometer", "Darwin gyroscope", "Darwin compass" };
	static const int usages[] = { HID_USAGE_ACCELEROMETER, HID_USAGE_GYROSCOPE, HID_USAGE_COMPASS };
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	dispatch_source_t timer;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || strstr(arguments, "sensors=1") == NULL) {
		return;
	}
	if (strstr(arguments, "motion_force=") != NULL) {
		motion.forced = atoi(strstr(arguments, "motion_force=") + strlen("motion_force="));
		motion.forced = motion.forced >= 1 && motion.forced <= 6 ? motion.forced : 0;
	}
	for (int s = 0; s < 3; s++) {
		motion.sensor[s] = make_service_ours(client, products[s], HID_PAGE_APPLE_MOTION, usages[s], false, NULL, &motion.sensor_ours[s]);
	}
	/*
	 * The orientation after the sensors it is worked out from, and before the light and proximity sensors. CoreMotion's
	 * CLOrientationNotifier (in SpringBoard, backboardd and locationd alike) starts when a client wants the orientation --
	 * backboardd's own as soon as the orientation service shows, SpringBoard's pocket detection as soon as the proximity
	 * sensor does -- and finding then either no orientation service or no accelerometer, takes the sensor processor for
	 * the one that works the orientation out and sends it its configuration through a driver interface ours have not: a
	 * NULL called (CLOrientationNotifier::sendConfiguration), the three processes dead at once, in about one boot of two
	 * (27.11: hometl1, hometl2 with the orientation first; fixA1 with it last). An iPhone's all come at once.
	 */
	motion.orientation = make_service_ours(client, "Darwin device orientation", HID_PAGE_SENSOR, HID_USAGE_DEVICE_ORIENTATION, false,
	    NULL, &motion.orientation_ours);
	{
		/*
		 * The light sensor, {0xff00, 4}: CoreBrightness's ALS manager and locationd read it (the panel's automatic
		 * brightness itself is the kernel's, which has every reading: bsd/dev/board/video/backlight.c); a sensor of no colour
		 * channels (ALSSensorType 0). The proximity sensor, {0xff00, 8}: backboardd takes the one at the top of the
		 * display (Placement 1) and switches it with "DetectionMode", 0 off.
		 */
		const void *als_keys[] = { CFSTR("ALSSensorType") }, *prox_keys[] = { CFSTR("Placement") };
		const void *als_values[] = { number(0) }, *prox_values[] = { number(1) };
		CFDictionaryRef als_extra = CFDictionaryCreate(NULL, als_keys, als_values, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		CFDictionaryRef prox_extra = CFDictionaryCreate(NULL, prox_keys, prox_values, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		motion.light = make_service_ours(client, "Darwin ambient light sensor", HID_PAGE_APPLE_MOTION, HID_USAGE_ALS, false,
		    als_extra, &motion.light_ours);
		motion.proximity = make_service_ours(client, "Darwin proximity sensor", HID_PAGE_APPLE_MOTION, HID_USAGE_PROXIMITY, false,
		    prox_extra, &motion.proximity_ours);
		say("darwin: motion: light sensor service %p, proximity %p\n", (void *)motion.light, (void *)motion.proximity);
	}
	motion.wake = make_service_ours(client, "Darwin wake gesture", HID_PAGE_APPLE_SPU, HID_USAGE_WAKE_GESTURE, false, NULL,
	    &motion.wake_ours);
#if __BLOCKS__   /* (always, built for Darwin; a host's compiler that has no blocks leaves the diagnostics out) */
	{
		/* diagnostics: the Darwin notification com.darwin.wake.test says a raise, and three seconds later its end */
		int token;

		notify_register_dispatch("com.darwin.wake.test", &token, dispatch_get_main_queue(), ^(__unused int t) {
			send_wake(1);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ send_wake(2); });
		});
	}
#endif
	say("darwin: motion: orientation service %p, accelerometer %p, gyroscope %p, compass %p\n", (void *)motion.orientation,
	    (void *)motion.sensor[0], (void *)motion.sensor[1], (void *)motion.sensor[2]);
	if (motion.orientation == NULL) {
		return;
	}
	{
		/* (the name's numbers, and after them how many: motion_loop's sysctl() without the name looked up each time) */
		static int mib[CTL_MAXNAME + 1];
		size_t length = CTL_MAXNAME;
		pthread_t thread;

		if (sysctlnametomib("kern.darwin.motion_wait", mib, &length) == 0) {
			mib[CTL_MAXNAME] = (int)length;
			motion.lit_only = true;
			if (pthread_create(&thread, NULL, motion_loop, mib) == 0) {
				pthread_detach(thread);
				say("darwin: motion: the sensors waited for (kern.darwin.motion_wait)\n");
				return;
			}
			motion.lit_only = false;
		}
	}
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_queue_create("darwin.motion", NULL));
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC / 50, NSEC_PER_MSEC);
	dispatch_source_set_event_handler_f(timer, motion_tick_f);
	dispatch_resume(timer);
}

/* (ssc_motion_start on a queue of its own: the touches wait for nothing) */
static void
ssc_motion_start_f(void *client)
{
	ssc_motion_start((IOHIDEventSystemClientRef)client);
}

/* One frame of the touch screen: the hand, and under it every finger that is down or has just lifted. */
static void
send_touch(IOHIDServiceClientRef screen, const struct darwin_touch *t)
{
	uint32_t change = t->type == DARWIN_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != DARWIN_TOUCH_DOWN && !fingers[f].touching)) {
		return;
	}
	fingers[f].touching = t->type != DARWIN_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == DARWIN_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].touching;
	}

	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, change & ~DIGITIZER_RANGE, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (!fingers[i].touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    fingers[i].touching ? 1.0 : 0.0, 0, fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
}

/*
 * Whether the side button is held right now, for our code in SpringBoard (inject_sb.c,
 * lock_long_press()): kept as the state of a Darwin notification, 2 = held, 1 = released
 * (0, what a name nobody has set says, = not known), and set before the event is sent.
 */
static void
publish_lock_button(bool down)
{
	static int token = NOTIFY_TOKEN_INVALID;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.darwin.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return;
	}
	notify_set_state(token, down ? 2 : 1);
}

static uint32_t buttons_held;           /* one bit for each button (DARWIN_BUTTON_*) whose press was sent and not its release */

static void
send_button(IOHIDServiceClientRef buttons, const struct darwin_touch *t)
{
	uint32_t usage = t->finger == DARWIN_BUTTON_LOCK ? HID_USAGE_POWER : t->finger == DARWIN_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == DARWIN_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == DARWIN_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	if (t->finger == DARWIN_BUTTON_LOCK) {
		publish_lock_button(t->type == DARWIN_BUTTON_DOWN);
	}
	if (t->type == DARWIN_BUTTON_DOWN) {
		buttons_held |= 1u << t->finger;
	} else {
		buttons_held &= ~(1u << t->finger);
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == DARWIN_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

/*
 * Where the samples that would have lifted them may be lost (the device given up on and opened again):
 * every finger that is down lifted where it was last, and every button that is held let go -- or the
 * window server keeps a finger on the screen, or the side button held, for good. (Only the input thread
 * sends touches and buttons in this library, so fingers[] and buttons_held are its own.)
 */
static void
release_all(IOHIDServiceClientRef screen, IOHIDServiceClientRef buttons)
{
	struct darwin_touch t = { .time = mach_absolute_time() };
	uint32_t held = buttons_held;

	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (fingers[i].touching) {
			t.type = DARWIN_TOUCH_UP;
			t.finger = i;
			t.x = (uint32_t)(fingers[i].x * 65535 + 0.5);
			t.y = (uint32_t)(fingers[i].y * 65535 + 0.5);
			send_touch(screen, &t);
		}
	}
	t.type = DARWIN_BUTTON_UP;
	t.x = t.y = 0;
	for (uint32_t b = 0; buttons != NULL && b < 32; b++) {
		if (held & (1u << b)) {
			t.finger = b;
			send_button(buttons, &t);
		}
	}
}

/*
 * Boot-arg touch_lat=1: a line for every touch sample, "tl: i TYPE posted US read US sent US" -- when
 * the kernel stamped it, when this thread had it, when the event system had the event -- in
 * microseconds of mach_absolute_time, the kernel's own time (tools/latency.py).
 */
static bool touch_latency;
static mach_timebase_info_data_t timebase;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

/* the phone's orientation, as a service of its own beside the touch screen and the buttons */
#include "hid_orientation.h"
/* ... and the accelerometer's samples, for Darwin's motion stack, as another */
#include "hid_motion.h"
/* ... and the gyroscope's rates, for the same, as a third */
#include "hid_gyro.h"

/*
 * /dev/darwin-touch, opened for reading. One program may read it (bsd/dev/board/input/input.c): while another does -- a
 * backboardd of before that is still going away -- the open is EBUSY, and is tried again each second
 * rather than leaving this one without touches for good. -1: it cannot be read at all (said why).
 */
static int
open_touch_device(void)
{
	int device;
	bool said = false;

	while ((device = open(DARWIN_TOUCH_DEVICE, O_RDONLY)) < 0 && (errno == EBUSY || errno == EINTR)) {
		if (errno == EBUSY && !said) {
			say("darwin: input: %s: %s: waiting for the other reader to let it go\n", DARWIN_TOUCH_DEVICE, strerror(errno));
			said = true;
		}
		sleep(1);
	}
	if (device < 0) {
		say("darwin: input: %s: %s\n", DARWIN_TOUCH_DEVICE, strerror(errno));
	} else if (said) {
		say("darwin: input: %s: ours now\n", DARWIN_TOUCH_DEVICE);
	}
	return device;
}

/* ---- backboardd: the HID devices programs make (a Bluetooth keyboard or game controller) -------------- */

/*
 * bluetoothd makes a device for a Bluetooth keyboard, mouse or game controller through IOHIDUserDevice, which the
 * kernel's stand-in for IOHIDResource hands on to /dev/darwin-hid (iokit/Kernel/MiniIOHIDResource.cpp,
 * bsd/dev/board/input/hid.c): the device's properties (its report descriptor among them) and its input reports. Each
 * device becomes a HID service of ours here, with the usage of its first application collection, and each report
 * keyboard events: the keys of the keyboard page (7), the consumer page (0xc: volume, play) and the button page (9),
 * a key down when a usage appears in a report and up when it leaves -- what IOHIDFamily's event driver does for a
 * keyboard. (A game pad's sticks are not events yet: they are said in the log, for what the device sends.)
 */
#include "hid_parse.h"

extern CFTypeRef IOCFUnserialize(const char *buffer, CFAllocatorRef allocator, CFOptionFlags options, CFStringRef *error);

#define HID_KEYS_HELD           32
#define HID_DEVICES             8

struct hid_device {
	uint32_t id;
	IOHIDServiceClientRef service;
	struct hid_device_layout layout;
	uint32_t held[256][HID_KEYS_HELD];      /* by report ID: the usages held */
	uint8_t nheld[256];
	unsigned reports;
	char product[64];
};

static struct hid_device *hid_devices[HID_DEVICES];

static int
hid_number(CFDictionaryRef properties, CFStringRef key)
{
	CFNumberRef n = CFDictionaryGetValue(properties, key);
	int value = 0;

	if (n != NULL && CFGetTypeID(n) == CFNumberGetTypeID()) {
		CFNumberGetValue(n, kCFNumberIntType, &value);
	}
	return value;
}

static void
hid_add(IOHIDEventSystemClientRef client, uint32_t id, const char *xml)
{
	CFStringRef error = NULL;
	CFTypeRef parsed = IOCFUnserialize(xml, NULL, 0, &error);
	CFDictionaryRef properties = parsed != NULL && CFGetTypeID(parsed) == CFDictionaryGetTypeID() ? parsed : NULL;
	CFDataRef descriptor;
	CFStringRef name, transport;
	CFMutableDictionaryRef extra;
	struct hid_device *d;
	int page = 1, usage = 6;
	unsigned slot = 0;

	if (properties == NULL) {
		say("darwin: hid: device %u: its properties do not read\n", id);
		if (parsed != NULL) {
			CFRelease(parsed);
		}
		return;
	}
	while (slot < HID_DEVICES && hid_devices[slot] != NULL) {
		slot++;
	}
	if (slot == HID_DEVICES || (d = calloc(1, sizeof(*d))) == NULL) {
		CFRelease(parsed);
		return;
	}
	d->id = id;
	name = CFDictionaryGetValue(properties, CFSTR("Product"));
	if (name == NULL || CFGetTypeID(name) != CFStringGetTypeID() ||
	    !CFStringGetCString(name, d->product, sizeof(d->product), kCFStringEncodingUTF8)) {
		strlcpy(d->product, "HID device", sizeof(d->product));
	}
	descriptor = CFDictionaryGetValue(properties, CFSTR("ReportDescriptor"));
	if (descriptor == NULL || CFGetTypeID(descriptor) != CFDataGetTypeID() ||
	    !hid_parse(CFDataGetBytePtr(descriptor), (unsigned)CFDataGetLength(descriptor), &d->layout)) {
		say("darwin: hid: device %u \"%s\": its report descriptor does not read (%ld bytes): what was read is used\n", id,
		    d->product, descriptor != NULL && CFGetTypeID(descriptor) == CFDataGetTypeID() ? (long)CFDataGetLength(descriptor) : -1L);
	}
	/* what the device is: a keyboard if it has a keyboard's collection, else its first */
	for (unsigned i = 0; i < d->layout.napplications; i++) {
		if (i == 0 || (d->layout.application[i].page == 1 && d->layout.application[i].usage == 6)) {
			page = d->layout.application[i].page;
			usage = d->layout.application[i].usage;
		}
		if (page == 1 && usage == 6) {
			break;
		}
	}
	say("darwin: hid: device %u \"%s\" (vendor %#x product %#x): %u input fields in %u collections, the service {%#x, %#x}\n",
	    id, d->product, hid_number(properties, CFSTR("VendorID")), hid_number(properties, CFSTR("ProductID")),
	    d->layout.nfields, d->layout.napplications, page, usage);
	for (unsigned i = 0; i < d->layout.nfields && i < 24; i++) {
		const struct hid_field *f = &d->layout.field[i];

		say("darwin: hid:   report %u bit %u: %u x %u bits, page %#x, usages %#x-%#x (%u listed), %s%s, %d to %d\n", f->report,
		    f->bit, f->count, f->size, f->page, f->usage_min, f->usage_max, f->nusages, f->constant ? "padding" :
		    f->array ? "array" : "variables", f->relative ? " relative" : "", f->logical_min, f->logical_max);
	}
	extra = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(extra, CFSTR("Built-In"), kCFBooleanFalse);
	transport = CFDictionaryGetValue(properties, CFSTR("Transport"));
	CFDictionarySetValue(extra, CFSTR("Transport"), transport != NULL ? transport : CFSTR("Bluetooth"));
	for (unsigned i = 0; i < 3; i++) {
		static const CFStringRef keys[3] = { CFSTR("VendorID"), CFSTR("ProductID"), CFSTR("CountryCode") };
		CFTypeRef value = CFDictionaryGetValue(properties, keys[i]);

		if (value != NULL) {
			CFDictionarySetValue(extra, keys[i], value);
		}
	}
	{
		CFTypeRef value = CFDictionaryGetValue(properties, CFSTR("Manufacturer"));

		CFDictionarySetValue(extra, CFSTR("Manufacturer"), value != NULL ? value : CFSTR(""));
	}
	d->service = make_service_ours(client, d->product, page, usage, false, extra, NULL);
	CFRelease(extra);
	CFRelease(parsed);
	if (d->service == NULL) {
		say("darwin: hid: device %u \"%s\": the event server did not take its service\n", id, d->product);
	}
	hid_devices[slot] = d;
}

static struct hid_device *
hid_find(uint32_t id, unsigned *slot)
{
	for (unsigned i = 0; i < HID_DEVICES; i++) {
		if (hid_devices[i] != NULL && hid_devices[i]->id == id) {
			if (slot != NULL) {
				*slot = i;
			}
			return hid_devices[i];
		}
	}
	return NULL;
}

static void
hid_key(struct hid_device *d, uint64_t time, uint32_t usage, bool down)
{
	IOHIDEventRef event;

	if (d->reports <= 40) {
		say("darwin: hid: device %u: %#x/%#x %s\n", d->id, usage >> 16, usage & 0xffff, down ? "down" : "up");
	}
	if (d->service == NULL) {
		return;
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, time, usage >> 16, usage & 0xffff, down, 0);
	if (event != NULL) {
		IOHIDVirtualServiceClientDispatchEvent(d->service, event);
		CFRelease(event);
	}
}

static void
hid_report(struct hid_device *d, uint64_t time, const uint8_t *report, unsigned length)
{
	uint32_t keys[HID_KEYS_HELD];
	int n = hid_keys(&d->layout, report, length, keys, HID_KEYS_HELD);
	uint8_t id = d->layout.has_ids && length != 0 ? report[0] : 0;
	uint32_t *held = d->held[id];

	if (d->reports++ < 12) {
		char hex[3 * 16 + 1] = "";

		for (unsigned i = 0; i < length && i < 16; i++) {
			snprintf(hex + 3 * i, sizeof(hex) - 3 * i, "%02x ", report[i]);
		}
		say("darwin: hid: device %u: report of %u bytes: %s(%d keys)\n", d->id, length, hex, n);
	}
	if (n < 0) {
		return;
	}
	/* up: what was held and is not now; down: what is now and was not */
	for (unsigned i = 0; i < d->nheld[id]; i++) {
		bool still = false;

		for (int k = 0; k < n && !still; k++) {
			still = keys[k] == held[i];
		}
		if (!still) {
			hid_key(d, time, held[i], false);
		}
	}
	for (int k = 0; k < n; k++) {
		bool was = false;

		for (unsigned i = 0; i < d->nheld[id] && !was; i++) {
			was = keys[k] == held[i];
		}
		if (!was) {
			hid_key(d, time, keys[k], true);
		}
	}
	memcpy(held, keys, (size_t)n * sizeof(keys[0]));
	d->nheld[id] = (uint8_t)n;
}

static void
hid_remove(uint32_t id)
{
	unsigned slot;
	struct hid_device *d = hid_find(id, &slot);

	if (d == NULL) {
		return;
	}
	/* (the keys still held let go first) */
	for (unsigned r = 0; r < 256; r++) {
		for (unsigned i = 0; i < d->nheld[r]; i++) {
			hid_key(d, mach_absolute_time(), d->held[r][i], false);
		}
	}
	say("darwin: hid: device %u \"%s\" gone after %u reports\n", id, d->product, d->reports);
	if (d->service != NULL) {
		IOHIDVirtualServiceClientRemove(d->service);
		CFRelease(d->service);
	}
	hid_devices[slot] = NULL;
	free(d);
}

static void *
hid_thread(void *arg)
{
	IOHIDEventSystemClientRef client = arg;
	static uint8_t buffer[96 * 1024];
	int device;
	ssize_t n;

	pthread_setname_np("darwin hid");
	device = open(DARWIN_HID_DEVICE, O_RDONLY);
	if (device < 0) {
		say("darwin: hid: %s: %s\n", DARWIN_HID_DEVICE, strerror(errno));
		return NULL;
	}
	while ((n = read(device, buffer, sizeof(buffer))) > 0) {
		for (size_t at = 0; at + sizeof(struct darwin_hid_record) <= (size_t)n;) {
			const struct darwin_hid_record *r = (const void *)(buffer + at);
			const uint8_t *bytes = buffer + at + sizeof(*r);
			struct hid_device *d;

			if (at + sizeof(*r) + r->length > (size_t)n) {
				break;
			}
			switch (r->type) {
			case DARWIN_HID_ADD:
				if (r->length != 0 && bytes[r->length - 1] == 0) {
					hid_add(client, r->device, (const char *)bytes);
				}
				break;
			case DARWIN_HID_REPORT:
				if ((d = hid_find(r->device, NULL)) != NULL) {
					hid_report(d, r->time, bytes, r->length);
				}
				break;
			case DARWIN_HID_REMOVE:
				hid_remove(r->device);
				break;
			default:
				break;
			}
			at += sizeof(*r) + ((r->length + 7u) & ~7u);
		}
	}
	say("darwin: hid: %s: %s\n", DARWIN_HID_DEVICE, n < 0 ? strerror(errno) : "closed");
	close(device);
	return NULL;
}

static void
hid_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;

	if (pthread_create(&thread, NULL, hid_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
}

static unsigned skipped_moves;          /* (input_thread: moves a later one of the same finger made stale) */

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	struct darwin_touch t;
	unsigned count = 0, waking = 0;         /* waking: the fingers whose touch went into waking the display */
	int device;

	pthread_setname_np("darwin input");
	/*
	 * Above the window server's own work: a touch that waits behind its drawing is a finger the screen follows late.
	 * At the default priority, starting to pull an app up from the bottom, this thread's dispatch to the event server
	 * took 116 and 187 ms and the samples behind it waited up to 292 ms (28.11, touch_lat=1).
	 */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	{
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			touch_latency = strstr(arguments, "touch_lat=1") != NULL;
		}
		mach_timebase_info(&timebase);
	}
	device = open_touch_device();
	if (device < 0) {
		return NULL;
	}
	sleep(3);                       /* let backboardd get as far as starting its event server */
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		/* this waits until the server (this very program) answers */
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("darwin: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("darwin.input",
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)));
		screen = make_service(client, "Darwin touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true);
		if (screen == NULL) {
			say("darwin: input: a HID client of type %d may not create services\n", types[i]);
		}
	}
	if (screen != NULL) {
		buttons = make_service(client, "Darwin buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false);
		orientation_start(client);      /* (the phone's orientation, when the kernel follows it: hid_orientation.h) */
		motion_start(client);           /* (the accelerometer's samples, when the kernel gives them: hid_motion.h) */
		gyro_start(client);             /* (the gyroscope's rates, when the kernel gives them: hid_gyro.h) */
		/* (boot-arg sensors=1 with a sensor hub: the motion sensors and the orientation from it, sys/board/motion.h;
		 * beside the touches, which wait for nothing) */
		dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), client, ssc_motion_start_f);
		hid_start(client);              /* (a Bluetooth keyboard's or game controller's HID devices, from bluetoothd) */
	}
	say("darwin: input: touch screen service %p, buttons %p\n", (void *)screen, (void *)buttons);
	dispatch_semaphore_signal(input_services_made); /* see wait_for_als_arrival() */
	if (screen == NULL) {
		return NULL;
	}

	/*
	 * Every sample waiting is read at once, and of a finger's moves only the last before its next sample is sent: the
	 * screen goes where the finger is now, not through each place it was while this thread waited. One at a time, a
	 * wait of 187 ms left some 35 samples queued, sent one by one at 1 to 8 ms each while new ones kept coming, and the
	 * screen trailed the finger for 0.3 s after it (28.11). Touches, lifts and buttons are all sent, in order.
	 */
	static struct darwin_touch batch[64];

	for (;;) {
		ssize_t got = read(device, batch, sizeof(batch));
		uint64_t read_at = mach_absolute_time();

		if (got < (ssize_t)sizeof(t) || got % (ssize_t)sizeof(t) != 0) {
			/*
			 * A signal (EINTR) took nothing: read again. Anything else may have taken samples with it: what is
			 * held is let go, and the device opened again -- the thread that ended here left the phone with no
			 * touch screen and no buttons until backboardd was started again, and with a finger held, if one was.
			 */
			if (got < 0 && errno == EINTR) {
				continue;
			}
			say("darwin: input: %s: %s: opening it again\n", DARWIN_TOUCH_DEVICE, got < 0 ? strerror(errno) :
			    "not whole samples");
			release_all(screen, buttons);
			waking = 0;
			close(device);
			sleep(1);
			if ((device = open_touch_device()) < 0) {
				return NULL;
			}
			continue;
		}

		const unsigned n = (unsigned)((size_t)got / sizeof(t));

		for (unsigned k = 0; k < n; k++) {
			bool later = false;

			t = batch[k];
			if (t.type == DARWIN_TOUCH_MOVE) {
				/* the finger's next sample in the batch: another move makes this one stale */
				for (unsigned j = k + 1; j < n && !later; j++) {
					if (batch[j].type <= DARWIN_TOUCH_UP && batch[j].finger == t.finger) {
						later = batch[j].type == DARWIN_TOUCH_MOVE;
						break;
					}
				}
				if (later) {
					skipped_moves++;
					continue;
				}
			}
			if (count++ < 4) {
				say("darwin: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
			}
			if (t.type > DARWIN_TOUCH_UP) {
				if (buttons != NULL) {
					send_button(buttons, &t);
				}
			} else if (t.type == DARWIN_TOUCH_DOWN && (touch_mode & 0xff) == TOUCH_MODE_WAKE && buttons != NULL) {
				/*
				 * The display is off and a tap is to wake it. The lock button is what wakes it here:
				 * press it for the finger, and keep the rest of this touch to ourselves.
				 */
				struct darwin_touch press = { .time = t.time, .type = DARWIN_BUTTON_DOWN, .finger = DARWIN_BUTTON_LOCK };

				send_button(buttons, &press);
				press.type = DARWIN_BUTTON_UP;
				send_button(buttons, &press);
				waking |= 1u << (t.finger & 31);
			} else if (waking & (1u << (t.finger & 31))) {
				if (t.type == DARWIN_TOUCH_UP) {
					waking &= ~(1u << (t.finger & 31));
				}
			} else {
				send_touch(screen, &t);
				if (touch_latency) {
					say("tl: i %u posted %llu read %llu sent %llu (%u of %u read, %u moves skipped so far)\n", t.type,
					    micros(t.time), micros(read_at), micros(mach_absolute_time()), k + 1, n, skipped_moves);
				}
			}
		}
	}
}

static void
input_start(void)
{
	pthread_t thread;

	input_services_made = dispatch_semaphore_create(0);
	if (pthread_create(&thread, NULL, input_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

/* ---- containermanagerd ---------------------------------------------------------------------------- */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {
		say("darwin: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	say("darwin: container manager: no personas\n");
}

/* ---------------------------------------------------------------------------------------------- */

/*
 * An OpenGL ES implementation for CoreAnimation (src/eagl.c, Mesa behind it): loaded, it puts
 * itself behind EAGLContext, and the renderer the server then gets is the OpenGL ES one. That
 * is worth it where a GPU does the drawing, and only there: on the phone, when the kernel has
 * started the GPU and keeps it (boot-arg gpu=1), which the service DarwinGPU says (it is there
 * before the first program runs, or not at all). Everywhere else -- QEMU, a run without the
 * boot-arg, a phone without the GPU's firmware in the image, a GPU that did not start --
 * nothing is loaded, and CoreAnimation draws with its own software renderer as in an image
 * without the library.
 * Boot-arg gl=0: not even with a GPU; gl=1: also without one, by Mesa's software driver (slow;
 * for working on eagl.c in QEMU).
 */
static void
opengl_es(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1, told = 0;

	/* (beside this library, wherever the small image is mounted: /darwin/lib) */
	char gl_path[256] = DARWIN_GL;
	Dl_info self;

	if (dladdr((const void *)opengl_es, &self) != 0 && self.dli_fname != NULL && strrchr(self.dli_fname, '/') != NULL) {
		snprintf(gl_path, sizeof(gl_path), "%.*s/libdarwin-gl.dylib",
		    (int)(strrchr(self.dli_fname, '/') - self.dli_fname), self.dli_fname);
	}
	if (access(gl_path, R_OK) != 0) {
		return;                                 /* (an image built without it) */
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		functions_said_yes(arguments);
		compile_shaders_said = strstr(arguments, "glcompile=1") != NULL;
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				wanted = argument[3] != '0';
				told = 1;
			}
		}
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("DarwinGPU"));
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	/*
	 * the GSI: the accelerator says DarwinGLES where darwin-gpud's GPU is the phone's own OpenGL ES (a Mali whose
	 * Vulkan is below Metal's needs): the library behind EAGLContext then sends its calls there (gl_gpud.c), and
	 * Metal has no plug-in, so CoreAnimation takes its OpenGL ES renderer.
	 */
	if (!told) {
		io_service_t accelerator = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));

		if (accelerator != 0) {
			CFTypeRef gles = IORegistryEntryCreateCFProperty(accelerator, CFSTR("DarwinGLES"), kCFAllocatorDefault, 0);

			if (gles != NULL) {
				wanted = 1;
				CFRelease(gles);
				say("darwin: the phone's OpenGL ES through darwin-gpud: CoreAnimation draws with OpenGL ES\n");
			}
			IOObjectRelease(accelerator);
		}
	}
	if (!wanted) {
		say("darwin: %s: CoreAnimation keeps its software renderer\n", told ? "gl=0" : "no GPU to draw with");
		return;
	}
	if ((library = dlopen(gl_path, RTLD_NOW)) == NULL) {
		say("darwin: %s: %s\n", gl_path, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "darwin_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "darwin_gl_function_refused");
}

/* ---- boot-arg dyldcount=1: who asks dyld which image an address is in -------------------------------------------
 *
 * The window server spent about half of its processor time in dyld's search for the image that holds an address
 * (APIs::findImageMappedAt: forEachImageTextSegment, forEachRegion and strncmp, a walk over the shared cache's images
 * for every question; darwin_prof=backboardd), and none of it inside the Metal plug-in's draw
 * calls (metal_fps=sample). These four are the ways in; each call is counted by the address it
 * returns to, and every five seconds the call sites that asked most are said, unslid for `ipsw dyld a2s` when they are
 * in the shared cache. Interposed for the life of the process (dyld applies an inserted library's __interpose to every
 * image); counted only with the boot-arg, a load and a branch otherwise.
 */
#include <ptrauth.h>
#include <stdatomic.h>
#include <stdbool.h>

extern bool _dyld_is_memory_immutable(const void *addr, size_t length);
extern const struct mach_header *dyld_image_header_containing_address(const void *addr);
extern const char *dyld_image_path_containing_address(const void *addr);

#define DC_SLOTS 512
static const char *const dc_api[] = { "dladdr", "_dyld_is_memory_immutable", "dyld_image_header_containing_address",
	"dyld_image_path_containing_address", "syslog", "vsyslog" };
static struct {
	_Atomic uintptr_t caller;
	_Atomic uint32_t count;
	uint32_t api;
} dc_seen[DC_SLOTS];
static int dc_on;
static _Atomic uint32_t dc_lost;

static void
dc_count(void *returns_to, uint32_t api)
{
	uintptr_t caller = (uintptr_t)ptrauth_strip(returns_to, ptrauth_key_return_address);

	if (!dc_on || caller == 0) {
		return;
	}
	for (unsigned i = (unsigned)(((caller >> 2) * 2654435761u) % DC_SLOTS), n = 0; n < DC_SLOTS; i = (i + 1) % DC_SLOTS, n++) {
		uintptr_t held = atomic_load_explicit(&dc_seen[i].caller, memory_order_relaxed);

		if (held == 0) {
			uintptr_t empty = 0;

			if (atomic_compare_exchange_strong(&dc_seen[i].caller, &empty, caller)) {
				dc_seen[i].api = api;
				held = caller;
			} else {
				held = empty;
			}
		}
		if (held == caller) {
			atomic_fetch_add_explicit(&dc_seen[i].count, 1, memory_order_relaxed);
			return;
		}
	}
	atomic_fetch_add_explicit(&dc_lost, 1, memory_order_relaxed);
}

static int
dc_dladdr(const void *addr, Dl_info *info)
{
	dc_count(__builtin_return_address(0), 0);
	return dladdr(addr, info);
}
static bool
dc_immutable(const void *addr, size_t length)
{
	dc_count(__builtin_return_address(0), 1);
	return _dyld_is_memory_immutable(addr, length);
}
static const struct mach_header *
dc_header(const void *addr)
{
	dc_count(__builtin_return_address(0), 2);
	return dyld_image_header_containing_address(addr);
}
static const char *
dc_path(const void *addr)
{
	dc_count(__builtin_return_address(0), 3);
	return dyld_image_path_containing_address(addr);
}

/* (and syslog: the sampler below found dyld working for syslog's os_log shim, called by something deeper) */
#include <syslog.h>
static void
dc_syslog(int priority, const char *format, ...)
{
	va_list ap;

	dc_count(__builtin_return_address(0), 4);
	va_start(ap, format);
	vsyslog(priority, format, ap);
	va_end(ap);
}
static void
dc_vsyslog(int priority, const char *format, va_list ap)
{
	dc_count(__builtin_return_address(0), 5);
	vsyslog(priority, format, ap);
}

#define DC_INTERPOSE(replacement, replacee)                                                                         \
	__attribute__((used)) static const struct {                                                                   \
		const void *with;                                                                                       \
		const void *what;                                                                                       \
	} dc_interpose_##replacee __attribute__((section("__DATA,__interpose"))) = { (const void *)&replacement,      \
		(const void *)&replacee }
DC_INTERPOSE(dc_dladdr, dladdr);
DC_INTERPOSE(dc_immutable, _dyld_is_memory_immutable);
DC_INTERPOSE(dc_header, dyld_image_header_containing_address);
DC_INTERPOSE(dc_path, dyld_image_path_containing_address);
DC_INTERPOSE(dc_syslog, syslog);
DC_INTERPOSE(dc_vsyslog, vsyslog);

static void *
dc_report(void *unused)
{
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);

	(void)unused;
	for (;;) {
		uint32_t total = 0, lost;

		sleep(5);
		lost = atomic_exchange(&dc_lost, 0);
		/* the eight call sites asked most, each taken out of the running as it is said */
		uint32_t counts[DC_SLOTS];

		for (unsigned i = 0; i < DC_SLOTS; i++) {
			counts[i] = atomic_exchange(&dc_seen[i].count, 0);
			total += counts[i];
		}
		say("darwin: dyldcount: %u questions in 5 s (%u from call sites past the %u counted)\n", total + lost, lost,
		    DC_SLOTS);
		for (unsigned k = 0; k < 8 && total != 0; k++) {
			unsigned best = DC_SLOTS;

			for (unsigned i = 0; i < DC_SLOTS; i++) {
				if (counts[i] != 0 && (best == DC_SLOTS || counts[i] > counts[best])) {
					best = i;
				}
			}
			if (best == DC_SLOTS) {
				break;
			}
			uintptr_t caller = atomic_load(&dc_seen[best].caller);
			Dl_info info = { 0 };
			const char *image = dladdr((const void *)caller, &info) && info.dli_fname != NULL ? info.dli_fname : "?";
			const char *base = strrchr(image, '/');

			say("darwin: dyldcount: %u %s from %#lx (%s %#lx)\n", counts[best], dc_api[dc_seen[best].api % 6],
			    (unsigned long)caller, base != NULL ? base + 1 : image,
			    (unsigned long)(caller >= cache && caller < cache + cache_length ? caller - slide
			    : caller - (uintptr_t)info.dli_fbase));
			counts[best] = 0;
		}
	}
	return NULL;
}

/*
 * The same question from the other end, because calls from the shared cache's own images to those four are not
 * interposed (the first boot with dyldcount=1 counted only the Metal plug-in's few): every millisecond each other
 * thread of the process is stopped, and when it stands inside dyld its frame chain is walked to the first return
 * address outside dyld and libdyld -- the code that asked. The walk reads through vm_read_overwrite, which a
 * frame pointer gone wrong cannot fault.
 */
#include <mach-o/dyld_images.h>
#include <os/log.h>
#include <mach-o/loader.h>

#define DS_SLOTS 256
static struct {
	uintptr_t caller, caller2;
	uint32_t count;
} ds_seen[DS_SLOTS];
static uint32_t ds_samples, ds_in_dyld, ds_lost;

/* where an image's __TEXT lies, from its mach header in memory */
static void
text_range(const struct mach_header_64 *mh, uintptr_t *lo, uintptr_t *hi)
{
	const struct load_command *lc = (const struct load_command *)(mh + 1);

	*lo = *hi = 0;
	for (uint32_t i = 0; mh != NULL && i < mh->ncmds; i++) {
		if (lc->cmd == LC_SEGMENT_64 && strcmp(((const struct segment_command_64 *)lc)->segname, "__TEXT") == 0) {
			*lo = (uintptr_t)mh;
			*hi = *lo + (uintptr_t)((const struct segment_command_64 *)lc)->vmsize;
			return;
		}
		lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
	}
}

static void *
ds_sampler(void *unused)
{
	struct task_dyld_info di;
	mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
	uintptr_t dlo = 0, dhi = 0, llo = 0, lhi = 0, tlo = 0, thi = 0, alo = 0, ahi = 0;
	Dl_info me = { 0 }, trace = { 0 }, asl = { 0 };
	unsigned ticks = 0;

	(void)unused;
	if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&di, &n) == KERN_SUCCESS) {
		const struct dyld_all_image_infos *all = (const struct dyld_all_image_infos *)(uintptr_t)di.all_image_info_addr;

		text_range((const struct mach_header_64 *)all->dyldImageLoadAddress, &dlo, &dhi);
	}
	if (dladdr((const void *)(uintptr_t)ptrauth_strip((void *)&dladdr, ptrauth_key_function_pointer), &me) && me.dli_fbase != NULL) {
		text_range((const struct mach_header_64 *)me.dli_fbase, &llo, &lhi);
	}
	/* (libsystem_trace and libsystem_asl as well: dyld was found working for syslog's os_log shim, and the code that
	 * asks is the caller of syslog, two libraries further out) */
	if (dladdr((const void *)(uintptr_t)ptrauth_strip((void *)&os_log_type_enabled, ptrauth_key_function_pointer), &trace) &&
	    trace.dli_fbase != NULL) {
		text_range((const struct mach_header_64 *)trace.dli_fbase, &tlo, &thi);
	}
	if (dladdr((const void *)(uintptr_t)ptrauth_strip((void *)&vsyslog, ptrauth_key_function_pointer), &asl) && asl.dli_fbase != NULL) {
		text_range((const struct mach_header_64 *)asl.dli_fbase, &alo, &ahi);
	}
	say("darwin: dyldcount: dyld's text %#lx-%#lx, libdyld's %#lx-%#lx, %s's %#lx-%#lx, %s's %#lx-%#lx\n", (unsigned long)dlo,
	    (unsigned long)dhi, (unsigned long)llo, (unsigned long)lhi, trace.dli_fname ? trace.dli_fname : "?", (unsigned long)tlo,
	    (unsigned long)thi, asl.dli_fname ? asl.dli_fname : "?", (unsigned long)alo, (unsigned long)ahi);
	if (dlo == 0) {
		return NULL;
	}
	for (;;) {
		thread_act_array_t threads;
		mach_msg_type_number_t count = 0;
		const thread_t self = mach_thread_self();

		usleep(1000);
		if (task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
			for (mach_msg_type_number_t t = 0; t < count; t++) {
				arm_thread_state64_t st;
				mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;

				if (threads[t] == self || thread_suspend(threads[t]) != KERN_SUCCESS) {
					mach_port_deallocate(mach_task_self(), threads[t]);
					continue;
				}
				if (thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
					const uintptr_t pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(st);

					ds_samples++;
					if (pc >= dlo && pc < dhi) {
						uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st), found[2] = { 0, 0 };
						unsigned got = 0;
						uintptr_t lr = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st),
						    ptrauth_key_return_address);

						ds_in_dyld++;
						if (!((lr >= dlo && lr < dhi) || (lr >= llo && lr < lhi) || (lr >= tlo && lr < thi) || (lr >= alo && lr < ahi))) {
							found[got++] = lr;
						}
						for (int d = 0; d < 40 && got < 2 && fp != 0 && (fp & 7) == 0; d++) {
							uint64_t frame[2];
							vm_size_t read = 0;

							if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)(uintptr_t)frame,
							    &read) != KERN_SUCCESS || read != sizeof(frame)) {
								break;
							}
							const uintptr_t ret = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1],
							    ptrauth_key_return_address);

							if (ret != 0 && !((ret >= dlo && ret < dhi) || (ret >= llo && ret < lhi) || (ret >= tlo && ret < thi) ||
							    (ret >= alo && ret < ahi))) {
								found[got++] = ret;
							}
							fp = (uintptr_t)frame[0];
						}
						if (got != 0) {
							unsigned i = (unsigned)(((found[0] >> 2) * 2654435761u) % DS_SLOTS), k = 0;

							while (k < DS_SLOTS && ds_seen[i].caller != 0 && ds_seen[i].caller != found[0]) {
								i = (i + 1) % DS_SLOTS;
								k++;
							}
							if (k == DS_SLOTS) {
								ds_lost++;
							} else {
								ds_seen[i].caller = found[0];
								ds_seen[i].caller2 = found[1];
								ds_seen[i].count++;
							}
						}
					}
				}
				thread_resume(threads[t]);
				mach_port_deallocate(mach_task_self(), threads[t]);
			}
			vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads, count * sizeof(thread_t));
		}
		mach_port_deallocate(mach_task_self(), self);
		if (++ticks % 5000 != 0) {
			continue;
		}
		/* every five thousand looks (some five seconds and more): the callers dyld was found working for */
		say("darwin: dyldcount: %u threads seen running or waiting, %u of them inside dyld (%u callers past %u)\n",
		    ds_samples, ds_in_dyld, ds_lost, DS_SLOTS);
		for (unsigned k = 0; k < 10; k++) {
			unsigned best = DS_SLOTS;

			for (unsigned i = 0; i < DS_SLOTS; i++) {
				if (ds_seen[i].count != 0 && (best == DS_SLOTS || ds_seen[i].count > ds_seen[best].count)) {
					best = i;
				}
			}
			if (best == DS_SLOTS) {
				break;
			}
			Dl_info a = { 0 }, b = { 0 };
			const uintptr_t c1 = ds_seen[best].caller, c2 = ds_seen[best].caller2;
			const bool n1 = dladdr((const void *)c1, &a) != 0, n2 = c2 != 0 && dladdr((const void *)c2, &b) != 0;
			const char *i1 = n1 && a.dli_fname != NULL && strrchr(a.dli_fname, '/') ? strrchr(a.dli_fname, '/') + 1 : "?";
			const char *i2 = n2 && b.dli_fname != NULL && strrchr(b.dli_fname, '/') ? strrchr(b.dli_fname, '/') + 1 : "?";

			say("darwin: dyldcount: %u from %s %#lx (%s) <- %s %#lx (%s)\n", ds_seen[best].count, i1,
			    (unsigned long)(c1 - slide), n1 && a.dli_sname ? a.dli_sname : "?", i2, (unsigned long)(c2 - slide),
			    n2 && b.dli_sname ? b.dli_sname : "?");
			ds_seen[best].count = 0;
		}
		memset(ds_seen, 0, sizeof(ds_seen));
		ds_samples = ds_in_dyld = ds_lost = 0;
	}
	return NULL;
}

static void
dyld_count_start(const char *arguments)
{
	pthread_t thread;

	if (strstr(arguments, "dyldcount=1") == NULL) {
		return;
	}
	dc_on = 1;
	if (pthread_create(&thread, NULL, dc_report, NULL) == 0) {
		pthread_detach(thread);
	}
	if (pthread_create(&thread, NULL, ds_sampler, NULL) == 0) {
		pthread_detach(thread);
	}
	say("darwin: dyldcount=1: dyld's address-to-image questions counted by call site, and dyld's callers sampled\n");
}

/*
 * Boot-arg waitstack=1: where the window server's busy threads stand, running or waiting. Every two milliseconds each
 * other thread that has had processor time in the last 50 ms (one waiting for ever is left out) is stopped and its
 * program counter and first frames taken; every five seconds the stacks seen most often are said, each frame an
 * unslid address of the shared cache (ipsw dyld a2s on the host names it) or IMAGE+OFFSET for one outside it. What a
 * thread that draws a frame waits on between frames is then a stack among the first. CoreAnimation's own threads
 * (com.apple.coreanimation.*), whose stacks run deeper than the frames kept: waiting, the ten innermost frames, "|",
 * then the outermost; running, "run |" and the outermost alone -- which of the run loop's callouts it is in. (iOS 27.2:
 * the frame is drawn by IOMFBServer::thread_body's run loop on display_timer_callback; a frame_info thread beside it;
 * the render thread found waiting on the Metal plug-in's surface lock inside MetalContext::get_surface.)
 */
#define WS_SLOTS 512
#define WS_DEPTH 20
#define WS_THREADS 96
static struct {
	uint64_t key;
	uint32_t count;
	char name[20];
	uintptr_t frames[WS_DEPTH];
} ws_seen[WS_SLOTS];
static struct {
	mach_port_name_t port;
	uint64_t cpu;
	unsigned changed, seen;         /* (seen: the last look that found it; a thread gone is let go, its slot reused) */
} ws_threads[WS_THREADS];

static void
ws_frame(char *out, size_t size, uintptr_t address, uintptr_t cache, size_t cache_length)
{
	Dl_info info = { 0 };

	if (address >= cache && address < cache + cache_length) {
		snprintf(out, size, " %lx", (unsigned long)(address - slide));
	} else if (dladdr((const void *)address, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');

		snprintf(out, size, " %s+%lx", base != NULL ? base + 1 : info.dli_fname,
		    (unsigned long)(address - (uintptr_t)info.dli_fbase));
	} else {
		snprintf(out, size, " ?%lx", (unsigned long)address);
	}
}

static mach_port_t ws_main;            /* the process's main thread: its outer frames kept, as CoreAnimation's are */

/*
 * Boot-arg ca_log=TEXT: what the window server says in the system's own log, where TEXT is in it, on the console, each
 * different line once (the system's log is written nowhere here). ca_log=detach: which surfaces it gave to the display
 * as layers of their own, and of the others why not ("detach result: kCADetachReasonCodeUnderBackdrop").
 */
#define CA_LOG_LINES    512
typedef struct os_log_message_s *os_log_message;
static char ca_log_text[32];
static char *(*ca_log_string)(os_log_message);
static _Atomic uint64_t ca_log_said[CA_LOG_LINES];

static void
ca_log_line(os_log_message message)
{
	char *line = ca_log_string(message);
	uint64_t is = 14695981039346656037ull;          /* (FNV-1a) */

	if (line == NULL || strstr(line, ca_log_text) == NULL) {
		free(line);
		return;
	}
	for (const char *c = line; *c != 0; c++) {
		is = (is ^ (uint8_t)*c) * 1099511628211ull;
	}
	is |= 1;                                        /* (0 is an empty place) */
	for (unsigned i = 0; i < CA_LOG_LINES; i++) {
		uint64_t held = 0;

		if (atomic_compare_exchange_strong(&ca_log_said[(is + i) % CA_LOG_LINES], &held, is)) {
			say("darwin: ca_log: %s\n", line);
			break;
		}
		if (held == is) {
			break;
		}
	}
	free(line);
}

static void
ca_log_start(const char *arguments)
{
	const char *asked = strstr(arguments, "ca_log=");
	void (*set)(os_log_type_t, void (^)(os_log_type_t, os_log_message)) = (__typeof__(set))dlsym(RTLD_DEFAULT, "os_log_set_hook");

	ca_log_string = (__typeof__(ca_log_string))dlsym(RTLD_DEFAULT, "os_log_copy_message_string");
	if (asked == NULL || (asked != arguments && asked[-1] != ' ') || set == NULL || ca_log_string == NULL) {
		return;
	}
	asked += strlen("ca_log=");
	snprintf(ca_log_text, sizeof(ca_log_text), "%.*s", (int)strcspn(asked, " "), asked);
	set(OS_LOG_TYPE_INFO, ^(__unused os_log_type_t type, os_log_message message) {
		ca_log_line(message);
	});
	say("darwin: ca_log: the window server's log with \"%s\" in it goes here (its informative lines %s)\n", ca_log_text,
	    os_log_type_enabled(OS_LOG_DEFAULT, OS_LOG_TYPE_INFO) ? "too" : "are off");
}

/*
 * waitstack=sb: SpringBoard's main thread through each turn of its run loop that lasts over WS_TURN_MS -- what a tap
 * on an icon is followed by before the animation's first frame (some 200 ms on the phone). Every sample's whole stack
 * is counted, each return address once a sample; when the turn ends, "darwin: sbturn:" lines say how many samples it
 * had, the path the samples share (every address in half of them or more, from the outermost in: DEPTH:ADDRESS:COUNT)
 * and the addresses most often below it and the innermost frames -- where the time goes, as a call tree's hot path.
 */
#define WS_TURN_MS 30                   /* (boot-arg waitstack_ms=N instead) */
static uint64_t ws_turn_ms = WS_TURN_MS;
#define WS_TURN_SLOTS 2048
static bool ws_turn_on;                         /* waitstack=sb */
static uintptr_t ws_main_lo, ws_main_hi;        /* the main thread's stack */
static volatile uint64_t ws_turn_woke;          /* mach time the main run loop woke; 0 while it waits */
static volatile uint32_t ws_turns;              /* turns ended */
static struct {
	uintptr_t pc;
	uint32_t count, depth;
} ws_turn_pc[WS_TURN_SLOTS], ws_turn_leaf[WS_TURN_SLOTS], ws_turn_other[WS_TURN_SLOTS];
/* (the other threads busy while a long turn lasts, their six innermost frames: a main thread that waits -- for an
 * image RenderBox renders, a reply -- waits on one of these; "darwin: sbturn others:") */
static uint32_t ws_turn_other_samples;
static uint32_t ws_turn_samples, ws_turn_of;    /* samples of the turn being profiled; ws_turns + 1 at its start */
static uint64_t ws_turn_from;
/* the main thread's processor time (us) and the time (mach) at the turn's first and last samples: busy, or waiting
 * for a core, or for something else */
static uint64_t ws_turn_cpu[2], ws_turn_at[2];
/* waitstack=sbfull: every sample's whole stack of a long turn kept as well, and said after the aggregates
 * ("darwin: sbstack TURN SAMPLE PART: innermost first ..."), for a call tree to be made of it on the host */
#define WS_FULL_SAMPLES 96
#define WS_FULL_DEPTH 160
static bool ws_full_on;
static uintptr_t ws_full[WS_FULL_SAMPLES][WS_FULL_DEPTH];
static uint8_t ws_full_n[WS_FULL_SAMPLES];
static unsigned ws_full_count, ws_full_turn;

static void
ws_turn_observer(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, __unused void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		ws_turn_woke = mach_absolute_time();
	} else if (activity == kCFRunLoopBeforeWaiting) {
		ws_turn_woke = 0;
		ws_turns++;
	}
}

static void
ws_turn_count_in(__typeof__(ws_turn_pc[0]) *table, uintptr_t pc, uint32_t depth)
{
	unsigned i = (unsigned)((pc >> 2) * 2654435761u % WS_TURN_SLOTS);

	for (unsigned k = 0; k < WS_TURN_SLOTS; k++, i = (i + 1) % WS_TURN_SLOTS) {
		if (table[i].count == 0 || table[i].pc == pc) {
			table[i].pc = pc;
			table[i].count++;
			if (table[i].count == 1 || depth < table[i].depth) table[i].depth = depth;
			return;
		}
	}
}

static void
ws_turn_count(uintptr_t pc, uint32_t depth, bool leaf)
{
	ws_turn_count_in(leaf ? ws_turn_leaf : ws_turn_pc, pc, depth);
}

/*
 * snprintf answers what it would have written, not what it did: a frame named by a long library name can take a
 * line past its end, and the next append's size (sizeof(line) - used) would then wrap around to a huge one.
 */
static size_t
ws_clamp(size_t used, size_t size)
{
	return used < size - 1 ? used : size - 1;
}

static void
ws_turn_say(uintptr_t cache, size_t cache_length)
{
	static mach_timebase_info_data_t tb;
	char line[960];
	size_t used;
	unsigned said = 0;

	if (tb.denom == 0) mach_timebase_info(&tb);
	say("darwin: sbturn: %u samples of the main thread, the turn %llu ms or more; from its first sample to its last %llu ms, "
	    "the thread on a core %llu ms of them\n", ws_turn_samples,
	    (unsigned long long)((mach_absolute_time() - ws_turn_from) * tb.numer / tb.denom / 1000000),
	    (unsigned long long)((ws_turn_at[1] - ws_turn_at[0]) * tb.numer / tb.denom / 1000000),
	    (unsigned long long)((ws_turn_cpu[1] - ws_turn_cpu[0]) / 1000));
	/* the shared path, from the outermost in */
	used = (size_t)snprintf(line, sizeof(line), "darwin: sbturn path:");
	for (uint32_t d = 0; d < 64; d++) {
		for (unsigned i = 0; i < WS_TURN_SLOTS; i++) {
			if (ws_turn_pc[i].count == 0 || ws_turn_pc[i].depth != d || ws_turn_pc[i].count * 2 < ws_turn_samples) continue;
			if (used > sizeof(line) - 48) {
				snprintf(line + used, sizeof(line) - used, "\n");
				write(say_out(), line, strlen(line));
				used = (size_t)snprintf(line, sizeof(line), "darwin: sbturn path:");
			}
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, " %u:", d), sizeof(line));
			ws_frame(line + used, sizeof(line) - used, ws_turn_pc[i].pc, cache, cache_length);
			used += strlen(line + used);
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, ":%u", ws_turn_pc[i].count),
			    sizeof(line));
			ws_turn_pc[i].count = 0;   /* (said) */
		}
	}
	snprintf(line + used, sizeof(line) - used, "\n");
	write(say_out(), line, strlen(line));
	/* below it: the addresses seen most often, then the innermost frames, then the other threads' (DEPTH counted from
	 * the innermost there, of ws_turn_other_samples) */
	for (int leaf = 0; leaf < 3; leaf++) {
		__typeof__(ws_turn_pc[0]) *table = leaf == 2 ? ws_turn_other : leaf ? ws_turn_leaf : ws_turn_pc;
		const uint32_t of = leaf == 2 ? ws_turn_other_samples : ws_turn_samples;

		if (leaf == 2 && of == 0) break;
		if (leaf == 2) {
			used = (size_t)snprintf(line, sizeof(line), "darwin: sbturn others (%u samples):", of);
		} else {
			used = (size_t)snprintf(line, sizeof(line), "darwin: sbturn %s:", leaf ? "innermost" : "below");
		}
		for (said = 0; said < 24; said++) {
			unsigned best = WS_TURN_SLOTS;

			for (unsigned i = 0; i < WS_TURN_SLOTS; i++) {
				if (table[i].count != 0 && (best == WS_TURN_SLOTS || table[i].count > table[best].count)) best = i;
			}
			if (best == WS_TURN_SLOTS || table[best].count * 20 < of || used > sizeof(line) - 48) break;
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, " %u:", table[best].depth),
			    sizeof(line));
			ws_frame(line + used, sizeof(line) - used, table[best].pc, cache, cache_length);
			used += strlen(line + used);
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, ":%u", table[best].count),
			    sizeof(line));
			table[best].count = 0;
		}
		snprintf(line + used, sizeof(line) - used, "\n");
		write(say_out(), line, strlen(line));
	}
	/* (waitstack=sbfull: each sample's stack, in parts of 60 frames: the console cuts a line at 1022 characters) */
	ws_full_turn++;
	for (unsigned k = 0; k < ws_full_count; k++) {
		for (unsigned from = 0, part = 0; from < ws_full_n[k]; from += 60, part++) {
			used = (size_t)snprintf(line, sizeof(line), "darwin: sbstack %u %u %u:", ws_full_turn, k, part);
			for (unsigned i = from; i < ws_full_n[k] && i < from + 60 && used < sizeof(line) - 40; i++) {
				ws_frame(line + used, sizeof(line) - used, ws_full[k][i], cache, cache_length);
				used += strlen(line + used);
			}
			snprintf(line + used, sizeof(line) - used, "\n");
			write(say_out(), line, strlen(line));
		}
	}
	ws_full_count = 0;
	memset(ws_turn_pc, 0, sizeof(ws_turn_pc));
	memset(ws_turn_leaf, 0, sizeof(ws_turn_leaf));
	memset(ws_turn_other, 0, sizeof(ws_turn_other));
	ws_turn_samples = 0;
	ws_turn_other_samples = 0;
}

static void *
ws_sampler(void *unused)
{
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);
	unsigned ticks = 0, samples = 0, lost = 0;
	bool say_turn_after = false;

	(void)unused;
	pthread_setname_np("darwin.waitstack");
	for (;;) {
		thread_act_array_t threads;
		mach_msg_type_number_t count = 0;
		const thread_t self = mach_thread_self();

		usleep(2000);
		ticks++;
		if (task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
			for (mach_msg_type_number_t t = 0; t < count; t++) {
				thread_basic_info_data_t basic;
				thread_extended_info_data_t ext;
				mach_msg_type_number_t bn = THREAD_BASIC_INFO_COUNT, en = THREAD_EXTENDED_INFO_COUNT;
				arm_thread_state64_t st;
				mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;
				uint64_t cpu;
				unsigned slot;
				bool active;

				if (threads[t] == self || thread_info(threads[t], THREAD_BASIC_INFO, (thread_info_t)&basic, &bn) != KERN_SUCCESS) {
					mach_port_deallocate(mach_task_self(), threads[t]);
					continue;
				}
				cpu = (uint64_t)basic.user_time.seconds * 1000000 + basic.user_time.microseconds +
				    (uint64_t)basic.system_time.seconds * 1000000 + basic.system_time.microseconds;
				for (slot = 0; slot < WS_THREADS && ws_threads[slot].port != threads[t]; slot++) {
				}
				if (slot == WS_THREADS) {
					for (slot = 0; slot < WS_THREADS && ws_threads[slot].port != 0 && ws_threads[slot].seen + 1 >= ticks; slot++) {
					}
					if (slot == WS_THREADS) {
						mach_port_deallocate(mach_task_self(), threads[t]);
						continue;
					}
					ws_threads[slot].port = 0;
				}
				ws_threads[slot].seen = ticks;
				if (ws_threads[slot].port != threads[t]) {
					ws_threads[slot].port = threads[t];
					ws_threads[slot].cpu = cpu;
					ws_threads[slot].changed = 0;
				} else if (ws_threads[slot].cpu != cpu) {
					ws_threads[slot].cpu = cpu;
					ws_threads[slot].changed = ticks;
				}
				active = ws_threads[slot].changed != 0 && ticks - ws_threads[slot].changed <= 25;
				/* (and the main thread in a long turn though it is not on a core: waiting for a reply is where a turn
				 * that does not end stands, and a thread that waits uses no time -- it was never looked at) */
				if (!active && threads[t] == ws_main && ws_turn_on && ws_turn_woke != 0) {
					static mach_timebase_info_data_t wtb;

					if (wtb.denom == 0) mach_timebase_info(&wtb);
					active = (mach_absolute_time() - ws_turn_woke) * wtb.numer / wtb.denom > ws_turn_ms * 1000000ull;
				}
				if (!active || thread_suspend(threads[t]) != KERN_SUCCESS) {
					mach_port_deallocate(mach_task_self(), threads[t]);
					continue;
				}
				if (thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
					uintptr_t frames[WS_DEPTH] = { 0 }, all[160], fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st);
					unsigned got = 0, n = 0;
					uint64_t key = 1469598103934665603ull;
					/* (the main thread's stack in waitstack=sb read where it lies, inside its bounds, and deeper: SpringBoard's
					 * run past 64 frames, and a read through the kernel for each frame kept it stopped the longer) */
					const bool direct = threads[t] == ws_main && ws_turn_on && ws_main_hi > ws_main_lo;
					const unsigned most = direct ? 160 : 64;

					all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_pc(st), ptrauth_key_function_pointer);
					all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st), ptrauth_key_return_address);
					for (int d = 0; d < 200 && n < most && fp != 0 && (fp & 7) == 0; d++) {
						uint64_t frame[2];
						vm_size_t read = 0;

						if (direct) {
							if (fp < ws_main_lo || fp + sizeof(frame) > ws_main_hi) break;
							memcpy(frame, (const void *)fp, sizeof(frame));
						} else if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)(uintptr_t)frame,
						    &read) != KERN_SUCCESS || read != sizeof(frame)) {
							break;
						}
						const uintptr_t ret = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1], ptrauth_key_return_address);

						if (ret != 0 && ret != all[n - 1]) {
							all[n++] = ret;
						}
						fp = (uintptr_t)frame[0];
					}
					/* (waitstack=sb: the main thread's whole stack in a long turn, ws_turn_say) */
					if (threads[t] == ws_main && ws_turn_on) {
						static mach_timebase_info_data_t tb;
						const uint64_t woke = ws_turn_woke, now = mach_absolute_time();

						if (tb.denom == 0) mach_timebase_info(&tb);
						bool long_turn = woke != 0 && (now - woke) * tb.numer / tb.denom > ws_turn_ms * 1000000ull;

						if (long_turn && ws_turn_of != ws_turns + 1 && ws_turn_samples != 0) {
							/*
							 * (the last turn is said once the main thread runs again, not while it is stopped: it may be
							 * stopped holding dyld's lock or malloc's, which saying it takes -- and this sample waits
							 * for the next look)
							 */
							say_turn_after = true;
							long_turn = false;
						}
						if (long_turn) {
							if (ws_turn_of != ws_turns + 1) {
								ws_turn_of = ws_turns + 1;
								ws_turn_from = woke;
								ws_turn_cpu[0] = cpu;
								ws_turn_at[0] = now;
							}
							ws_turn_cpu[1] = cpu;
							ws_turn_at[1] = now;
							ws_turn_samples++;
							for (unsigned i = 0; i < n; i++) {
								bool again = false;

								for (unsigned j = 0; j < i && !again; j++) again = all[j] == all[i];
								if (!again) ws_turn_count(all[i], n - 1 - i, false);
							}
							ws_turn_count(all[0], 0, true);
							if (ws_full_on && ws_full_count < WS_FULL_SAMPLES) {
								memcpy(ws_full[ws_full_count], all, n * sizeof(all[0]));
								ws_full_n[ws_full_count++] = (uint8_t)n;
							}
						}
					}
					/* (another thread, busy while the main thread's long turn lasts: its innermost frames) */
					if (threads[t] != ws_main && ws_turn_on && ws_turn_woke != 0 && ws_turn_of == ws_turns + 1 &&
					    ws_turn_samples != 0) {
						ws_turn_other_samples++;
						for (unsigned i = 0; i < n && i < 6; i++) {
							bool again = false;

							for (unsigned j = 0; j < i && !again; j++) again = all[j] == all[i];
							if (!again) ws_turn_count_in(ws_turn_other, all[i], i);
						}
					}
					ext.pth_name[0] = 0;
					thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &en);
					/* CoreAnimation's threads (waitstack=1): the two innermost frames, a 0, and the outermost ones -- which
					 * of the run loop's callouts it is in; every other thread its innermost frames */
					if ((strncmp(ext.pth_name, "com.apple.coreanim", 18) == 0 || threads[t] == ws_main) && n > WS_DEPTH) {
						uint32_t before = 0;
						vm_size_t read = 0;
						/* in a system call (the instruction before the pc an svc): where it waits; running: anywhere, 2 */
						const bool waiting = vm_read_overwrite(mach_task_self(), (vm_address_t)(all[0] - 4), 4,
						    (vm_address_t)(uintptr_t)&before, &read) == KERN_SUCCESS && read == 4 && before == 0xd4001001u;

						/* waiting: its ten innermost frames (who asked for the lock or the message), then the
						 * outermost nine; running: only where in the run loop */
						const unsigned inner = waiting ? 10 : 0;

						if (!waiting) {
							frames[got++] = 2;
						}
						for (unsigned i = 0; i < inner && i < n; i++) {
							frames[got++] = all[i];
						}
						frames[got++] = 1;
						for (unsigned i = n > WS_DEPTH - got ? n - (WS_DEPTH - got) : 0; i < n && got < WS_DEPTH; i++) {
							frames[got++] = all[i];
						}
					} else {
						for (unsigned i = 0; i < n && got < WS_DEPTH; i++) {
							frames[got++] = all[i];
						}
					}
					for (unsigned i = 0; i < WS_DEPTH; i++) {
						key = (key ^ frames[i]) * 1099511628211ull;
					}
					for (const char *c = ext.pth_name; *c != 0 && c < ext.pth_name + 19; c++) {
						key = (key ^ (uint8_t)*c) * 1099511628211ull;
					}
					samples++;
					{
						unsigned i = (unsigned)(key % WS_SLOTS), k = 0;

						while (k < WS_SLOTS && ws_seen[i].count != 0 && ws_seen[i].key != key) {
							i = (i + 1) % WS_SLOTS;
							k++;
						}
						if (k == WS_SLOTS) {
							lost++;
						} else {
							if (ws_seen[i].count == 0) {
								ws_seen[i].key = key;
								memcpy(ws_seen[i].frames, frames, sizeof(frames));
								strlcpy(ws_seen[i].name, ext.pth_name, sizeof(ws_seen[i].name));
							}
							ws_seen[i].count++;
						}
					}
				}
				thread_resume(threads[t]);
				if (say_turn_after) {
					say_turn_after = false;
					ws_turn_say(cache, cache_length);       /* (the main thread running again: see above) */
				}
				mach_port_deallocate(mach_task_self(), threads[t]);
			}
			vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads, count * sizeof(thread_t));
		}
		mach_port_deallocate(mach_task_self(), self);
		if (ws_turn_samples != 0 && ws_turn_of != ws_turns + 1) {
			ws_turn_say(cache, cache_length);   /* (the long turn is over) */
		} else if (ws_turn_samples >= 500) {
			/* (a turn that goes on: what it has been doing said every 500 samples, a second or so, and counted again --
			 * a turn that never ends was never said. The main thread is running again here, as for the end's) */
			say("darwin: sbturn: (still in the same turn)\n");
			ws_turn_say(cache, cache_length);
		}
		if (ticks % 2500 != 0) {
			continue;
		}
		say("darwin: waitstack: %u samples of busy threads in 5 s (%u stacks past %u)\n", samples, lost, WS_SLOTS);
		for (unsigned k = 0; k < 24; k++) {
			unsigned best = WS_SLOTS;
			char line[900];
			size_t used;

			for (unsigned i = 0; i < WS_SLOTS; i++) {
				if (ws_seen[i].count != 0 && (best == WS_SLOTS || ws_seen[i].count > ws_seen[best].count)) {
					best = i;
				}
			}
			if (best == WS_SLOTS || ws_seen[best].count < 5) {
				break;
			}
			used = (size_t)snprintf(line, sizeof(line), "darwin: waitstack: %u [%s]", ws_seen[best].count,
			    ws_seen[best].name[0] != 0 ? ws_seen[best].name : "-");
			for (unsigned i = 0; i < WS_DEPTH && ws_seen[best].frames[i] != 0 && used < sizeof(line) - 40; i++) {
				if (ws_seen[best].frames[i] == 1 || ws_seen[best].frames[i] == 2) {
					used += (size_t)snprintf(line + used, sizeof(line) - used, ws_seen[best].frames[i] == 1 ? " |" : " run");
					continue;
				}
				ws_frame(line + used, sizeof(line) - used, ws_seen[best].frames[i], cache, cache_length);
				used += strlen(line + used);
			}
			snprintf(line + used, sizeof(line) - used, "\n");
			write(say_out(), line, strlen(line));
			ws_seen[best].count = 0;
		}
		memset(ws_seen, 0, sizeof(ws_seen));
		samples = lost = 0;
	}
	return NULL;
}

/*
 * waitstack=frames: the thread that draws the window server's frames, looked at every millisecond or two while it draws, in the
 * order of time -- what it did, and what it waited for, from one frame to the next beside the kernel's own lines of them
 * (touch_lat=1, gpu_log=1). "darwin: fl US" and then a word for each look: its state (r on a core or ready for one, w not),
 * how many of its outermost frames are those of the look before, ":" and the ones below, the outermost first: FL_DEPTH in all,
 * and of one that waits FL_WAITS, down to the call it waits in (where there are more, the middle ones are left out).
 */
#define FL_DEPTH        16
#define FL_WAITS        32
static void *
frame_looks(void *unused)
{
	size_t cache_length = 0, used = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);
	uintptr_t before[FL_WAITS] = { 0 }, low = 0, high = 0;  /* (LOW to HIGH: the thread's stack) */
	unsigned known = 0, still = 0;
	thread_act_t drawing = MACH_PORT_NULL;
	uint64_t chosen = 0;
	mach_timebase_info_data_t tb;
	char line[960];

	(void)unused;
	mach_timebase_info(&tb);
	pthread_setname_np("darwin.framelooks");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	for (;; usleep(still > 200 ? 20000 : 1400)) {
		const uint64_t now = mach_absolute_time() * tb.numer / tb.denom / 1000;
		thread_basic_info_data_t basic;
		mach_msg_type_number_t bn = THREAD_BASIC_INFO_COUNT, sn = ARM_THREAD_STATE64_COUNT;
		arm_thread_state64_t st;
		uintptr_t all[96];
		unsigned n = 0, same = 0;

		if (drawing == MACH_PORT_NULL || now - chosen > 5000000) {
			/* the one of CoreAnimation's threads that has had the most of a processor */
			thread_act_array_t threads;
			mach_msg_type_number_t count = 0;
			uint64_t most = 0;

			chosen = now;
			if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
				continue;
			}
			for (mach_msg_type_number_t t = 0; t < count; t++) {
				thread_extended_info_data_t ext;
				mach_msg_type_number_t en = THREAD_EXTENDED_INFO_COUNT;

				if (thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &en) == KERN_SUCCESS &&
				    strncmp(ext.pth_name, "com.apple.coreanim", 18) == 0 && ext.pth_user_time + ext.pth_system_time > most) {
					most = ext.pth_user_time + ext.pth_system_time;
					drawing = threads[t];
				}
			}
			for (mach_msg_type_number_t t = 0; t < count; t++) {
				if (threads[t] != drawing) {
					mach_port_deallocate(mach_task_self(), threads[t]);
				}
			}
			vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(threads[0]));
			if (drawing != MACH_PORT_NULL) {
				const pthread_t it = pthread_from_mach_thread_np(drawing);

				high = it != NULL ? (uintptr_t)pthread_get_stackaddr_np(it) : 0;
				low = high - (it != NULL ? pthread_get_stacksize_np(it) : 0);
			}
			continue;
		}
		if (thread_info(drawing, THREAD_BASIC_INFO, (thread_info_t)&basic, &bn) != KERN_SUCCESS || thread_suspend(drawing) != KERN_SUCCESS) {
			drawing = MACH_PORT_NULL;
			continue;
		}
		if (thread_get_state(drawing, ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
			uint64_t fp = __darwin_arm_thread_state64_get_fp(st);

			all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_pc(st), ptrauth_key_function_pointer);
			/* (read where it lies: a read through the kernel for each frame kept the thread stopped, now and then with a lock
			 * that the recording thread was after, and a third of the frames were lost to being looked at) */
			while (n < 96 && (fp & 7) == 0 && fp >= low && fp + 16 <= high) {
				uint64_t frame[2];

				memcpy(frame, (const void *)fp, sizeof(frame));
				if (frame[1] != 0) {
					all[n++] = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1], ptrauth_key_return_address);
				}
				fp = frame[0];
			}
		}
		thread_resume(drawing);
		const unsigned most = basic.run_state == TH_STATE_RUNNING ? FL_DEPTH : FL_WAITS;
		const unsigned depth = n < most ? n : most;

		if (depth == FL_WAITS && n > depth) {
			/* (CoreAnimation goes a pair of functions deeper with each layer: the outermost ten, and the innermost) */
			memmove(&all[depth - 10], &all[n - 10], 10 * sizeof(all[0]));
			n = depth;
		}
		while (same < depth && same < known && before[same] == all[n - 1 - same]) {
			same++;
		}
		still = same == depth && depth == known && basic.run_state != TH_STATE_RUNNING ? still + 1 : 0;
		if (still > 200) {
			if (used != 0) {
				line[used++] = '\n';
				write(say_out(), line, used);
				used = 0;
			}
			continue;
		}
		if (used == 0) {
			used = (size_t)snprintf(line, sizeof(line), "darwin: fl %llu", (unsigned long long)now);
		}
		used += (size_t)snprintf(line + used, sizeof(line) - used, " %c%u", basic.run_state == TH_STATE_RUNNING ? 'r' : 'w', same);
		for (unsigned i = same; i < depth; i++) {
			const uintptr_t at = before[i] = all[n - 1 - i];

			used += (size_t)snprintf(line + used, sizeof(line) - used, ":%lx",
			    (unsigned long)(at >= cache && at < cache + cache_length ? at - slide : at & 0xffffff));
		}
		known = depth;
		if (used > sizeof(line) - 16 - FL_WAITS * 12) {
			line[used++] = '\n';
			write(say_out(), line, used);
			used = 0;
		}
	}
	return NULL;
}

static void
wait_stack_start(const char *arguments)
{
	pthread_t thread;

	if (strstr(arguments, "waitstack=frames") != NULL && pthread_create(&thread, NULL, frame_looks, NULL) == 0) {
		pthread_detach(thread);
		say("darwin: waitstack=frames: the drawing thread looked at every millisecond or two\n");
	}
	if (strstr(arguments, "waitstack=1") == NULL) {
		return;
	}
	ws_main = mach_thread_self();   /* (called from the constructor, on the main thread) */
	if (pthread_create(&thread, NULL, ws_sampler, NULL) == 0) {
		pthread_detach(thread);
	}
	say("darwin: waitstack=1: the stacks of the busy threads sampled every 2 ms, said every 5 s\n");
}

/*
 * The window server's shader warm-up off its main thread. CoreAnimation's renderer, made inside +[CAWindowServer
 * serverWithOptions:] (AccelServer::renderer()), warms its Metal pipelines up: CA::OGL::MetalContext::warmup_shaders
 * queues them on its pipeline queue and waits for them all (dispatch_barrier_sync), and only after that does
 * backboardd's StartWindowServer let other processes see the displays (-enableOutOfProcessDisplayObservation). On an
 * iPhone the pipelines come compiled and that is milliseconds. Here, on the first boot after the Metal plug-in's
 * compiler has changed (its stage cache holds nothing of this build), it translated CoreAnimation's two uber shaders,
 * 14 s each, and every process that asked +[CADisplay displays] meanwhile was answered 0xfb294002 ("not yet") for
 * five seconds and then aborted in query_displays ("Unable to query displays from server (-81182718)"): chronod,
 * contextstored, callservicesd and replicatord, on every such boot. The warm-up is a virtual function whose base
 * (CA::OGL::Context's) does nothing, and the pipelines it asks for are built on the pipeline queue as CoreAnimation
 * builds any other asynchronously: a thread of its own waits for them as well as the main thread did.
 */
#define VT27_METAL_CONTEXT      0x1e224df10UL   /* vtable for CA::OGL::MetalContext (iOS 27.2) */
#define VT27_WARMUP_SLOT        0xf0            /* its warmup_shaders(bool) */
#define CA27_WARMUP_SHADERS     0x1845d5db8UL   /* CA::OGL::MetalContext::warmup_shaders(bool) */
#define CA27_WARMUP_DIVERSITY   0x59b           /* the slot's signature: key IA, its address blended with this */

static void (*warmup_original)(void *context, bool flag);

static void
warmup_in_the_background(void *context, bool flag)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("darwin.ca-warmup",
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
	});
	say("darwin: CoreAnimation's shader warm-up goes on off the window server's main thread\n");
	dispatch_async(queue, ^{
		const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

		warmup_original(context, flag);
		say("darwin: CoreAnimation's shader warm-up done in %.2f s\n",
		    (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9);
	});
}

static void
warmup_off_the_main_thread(uintptr_t cache, size_t cache_length)
{
	uintptr_t *entry = (uintptr_t *)(VT27_METAL_CONTEXT + 0x10 + VT27_WARMUP_SLOT + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	uintptr_t found;

	if ((uintptr_t)entry < cache || (uintptr_t)entry + sizeof(*entry) > cache + cache_length) {
		say("darwin: CoreAnimation's warm-up: the table is not in this cache; left alone\n");
		return;
	}
	found = (uintptr_t)ptrauth_strip((void *)*entry, ptrauth_key_asia);
	if (found != CA27_WARMUP_SHADERS + slide) {
		say("darwin: CoreAnimation's warm-up: found %#lx, expected %#lx; left alone\n", found - slide, CA27_WARMUP_SHADERS);
		return;
	}
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("darwin: CoreAnimation's warm-up: the table cannot be made writable; left alone\n");
		return;
	}
	warmup_original = (void (*)(void *, bool))ptrauth_sign_unauthenticated((void *)found, ptrauth_key_function_pointer, 0);
	*entry = (uintptr_t)ptrauth_sign_unauthenticated(ptrauth_strip((void *)&warmup_in_the_background, ptrauth_key_function_pointer),
	    ptrauth_key_asia, ptrauth_blend_discriminator(entry, CA27_WARMUP_DIVERSITY));
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
}

/*
 * iOS 27's window server has no OpenGL ES road of its own. AccelServer::renderer() makes its context from
 * CAMetalContextCreate()'s device or not at all -- and then Server::sw_renderer() draws on the processor
 * (CA::OGL::SWContext) -- where 16.5's fell back to [EAGLContext initWithAPI:3] and CA::OGL::GLESContext. The
 * GLESContext is all still in QuartzCore (CARenderer's -_initWithEAGLContext:options: makes one, through
 * gles_new_context()). So where the library behind EAGLContext is the phone's OpenGL ES (gl_gpud.c, opengl_es()
 * above), the ten words of renderer() from the device's question to new_metal_context() are written over with a call
 * of ours that answers a GLESContext, and the rest of renderer() builds its CA::OGL::Renderer around that as it does
 * around a Metal one. The display's device is never stored, and stays nil: nothing else of the window server's (its
 * displays' contexts, its surfaces) takes Metal's road.
 */
#define CA27_RENDERER_DEVICE    0x184301bdcUL   /* AccelServer::renderer(): bl CAMetalContextCreate */
#define CA27_GLES_NEW_CONTEXT   0x18459745cUL   /* gles_new_context(void *, void *, unsigned) */
#define CA27_PUSH_SURFACE_FOUND 0x18434f8c0UL   /* Context::push_surface(): cbnz x8 (the surface is tracked) */

static void *
gles_context_for_the_window_server(void *server)
{
	static id eagl;
	struct { uint32_t api, pad; void *eagl; } description = { 3, 0, NULL };
	void *(*new_context)(void *, void *, unsigned) = (void *(*)(void *, void *, unsigned))ptrauth_sign_unauthenticated(
	    (void *)(CA27_GLES_NEW_CONTEXT + slide), ptrauth_key_function_pointer, 0);
	void *context;

	(void)server;
	if (eagl == nil) {
		id (*make)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
		id (*init)(id, SEL, unsigned long) = (id (*)(id, SEL, unsigned long))objc_msgSend;

		/* (kept for the life of the process: the renderer is) */
		eagl = init(make((id)objc_getClass("EAGLContext"), sel_registerName("alloc")), sel_registerName("initWithAPI:"), 3);
	}
	if (eagl == nil) {
		say("darwin: the window server's OpenGL ES: no EAGLContext; no renderer\n");
		return NULL;
	}
	description.eagl = (void *)eagl;
	context = new_context(&description, NULL, 0);
	say("darwin: the window server draws with OpenGL ES: CA::OGL::GLESContext %p\n", context);
	return context;
}

static void
gles_window_server27(uintptr_t cache, size_t cache_length)
{
	static const uint32_t was[10] = {
		0x940ee259,     /* bl CAMetalContextCreate */
		0xf900a680,     /* str x0, [x20, #0x148] */
		0xb4000a40,     /* cbz x0, no renderer */
		0xb02efb05,     /* adrp x5, ... */
		0x913880a5,     /* add x5, x5, ... ("com.apple.coreanimation.AccelServer") */
		0xd2800001,     /* mov x1, #0 */
		0x52800002,     /* mov w2, #0 */
		0x52800003,     /* mov w3, #0 */
		0x52800084,     /* mov w4, #4 */
		0x9405e491,     /* bl new_metal_context */
	};
	const uintptr_t at = CA27_RENDERER_DEVICE + slide, ours = (uintptr_t)ptrauth_strip(
	    (void *)&gles_context_for_the_window_server, ptrauth_key_function_pointer);
	const uint32_t now[10] = {
		0xaa1303e0,     /* mov x0, x19 (the server) */
		0x580000d0,     /* ldr x16, ours (six words on) */
		0xd63f0200,     /* blr x16 */
		0x14000007,     /* b to str x0, [x19, #0x628]: the context */
		0xd503201f, 0xd503201f, 0xd503201f,
		(uint32_t)ours, (uint32_t)(ours >> 32),
		0xd503201f,
	};
	const uint32_t *words = (const uint32_t *)at;
	vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t length = (vm_size_t)(((at + sizeof(now) + vm_page_size - 1) & ~(uintptr_t)(vm_page_size - 1)) - page);

	if (at < cache || at + sizeof(now) > cache + cache_length || (CA27_GLES_NEW_CONTEXT + slide) + 8 > cache + cache_length) {
		say("darwin: the window server's OpenGL ES: renderer() is not in this cache; left alone\n");
		return;
	}
	if (memcmp(words, was, sizeof(was)) != 0 || ((const uint32_t *)(CA27_GLES_NEW_CONTEXT + slide))[0] != 0xb9400008 ||
	    ((const uint32_t *)(CA27_GLES_NEW_CONTEXT + slide))[1] != 0x71000d1f) {
		say("darwin: the window server's OpenGL ES: renderer() is not 27.2's (%#x %#x %#x); left alone\n", words[0],
		    words[2], words[9]);
		return;
	}
	if (vm_protect(mach_task_self(), page, length, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("darwin: the window server's OpenGL ES: renderer()'s page cannot be written; left alone\n");
		return;
	}
	memcpy((void *)at, now, sizeof(now));
	vm_protect(mach_task_self(), page, length, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)at, sizeof(now));
	say("darwin: the window server's renderer is to be OpenGL ES's (AccelServer::renderer() rewritten)\n");
	/*
	 * 27's Context::push_surface() asserts that the surface it is given is one of the context's tracked ones
	 * ("context(%u) %s surface %p not found", then "found != slist->end ()"): every context of 27's tracks the
	 * surfaces it makes (Context::track_surface()) -- all but GLESContext's surface of a display buffer, which
	 * make_buffer_current() makes and keeps on a list of its own (and release_display_surface() frees without
	 * untracking it). The search is a check only: what push_surface() does after it does not use it. So the branch
	 * on its answer is made always "found".
	 */
	const uintptr_t check = CA27_PUSH_SURFACE_FOUND + slide;
	vm_address_t check_page = (vm_address_t)check & ~(vm_address_t)(vm_page_size - 1);
	const uint32_t found = 0x1400000f;      /* b to the push, as cbnz x8 does when found */

	if (check + 4 > cache + cache_length || *(const uint32_t *)check != 0xb50001e8) {
		say("darwin: the window server's OpenGL ES: push_surface() is not 27.2's (%#x); its check stays\n",
		    check + 4 > cache + cache_length ? 0 : *(const uint32_t *)check);
		return;
	}
	if (vm_protect(mach_task_self(), check_page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) !=
	    KERN_SUCCESS) {
		say("darwin: the window server's OpenGL ES: push_surface()'s page cannot be written; its check stays\n");
		return;
	}
	*(uint32_t *)check = found;
	vm_protect(mach_task_self(), check_page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)check, 4);
}

__attribute__((constructor))
static void
darwin_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	char ws_arguments[1024] = "";
	size_t ws_size = sizeof(ws_arguments) - 1;
	/* boot-arg waitstack_app=NAME: the same for the program of that name, an application (its image made with
	 * INJECT_MORE="/darwin/lib/libdarwin.dylib NAME"): Settings stopped answering after it opened, its main thread
	 * in one turn of its run loop that did not end */
	bool ws_app = false;
	if (sysctlbyname("kern.bootargs", ws_arguments, &ws_size, NULL, 0) == 0 && strstr(ws_arguments, "waitstack_app=") != NULL) {
		const char *want = strstr(ws_arguments, "waitstack_app=") + strlen("waitstack_app=");
		size_t want_length = strcspn(want, " ");

		ws_app = strlen(name) == want_length && strncmp(name, want, want_length) == 0;
	}
	if (strcmp(name, "SpringBoard") == 0 || ws_app) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		/* boot-arg waitstack=sb: the sampler in SpringBoard instead (its image made with WAITSTACK_SB=1, root26-darwin.sh),
		 * and its main thread's long run loop turns profiled (ws_turn_say) */
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && (strstr(arguments, "waitstack=sb") != NULL || ws_app)) {
			const pthread_t me = pthread_self();   /* (the constructor runs on the main thread) */

			ws_main_hi = (uintptr_t)pthread_get_stackaddr_np(me);
			ws_main_lo = ws_main_hi - pthread_get_stacksize_np(me);
			ws_turn_on = true;
			ws_full_on = strstr(arguments, "waitstack=sbfull") != NULL;
			if (strstr(arguments, "waitstack_ms=") != NULL) {
				ws_turn_ms = strtoull(strstr(arguments, "waitstack_ms=") + strlen("waitstack_ms="), NULL, 10);
			}
			CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
			    ws_turn_observer, NULL), kCFRunLoopCommonModes);
			CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, LONG_MAX,
			    ws_turn_observer, NULL), kCFRunLoopCommonModes);
			wait_stack_start("waitstack=1");
		}
		return;
	}
	if (strcmp(name, "backboardd") == 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		coremotion_orientation_fix(slide, say);

		/*
		 * Boot-arg ca_vbl=1: CoreAnimation's frame clock from the display driver's refresh
		 * notifications. QuartzCore takes them (IOMobileFramebufferEnableVSyncNotifications) only on
		 * the phones with an A7 to A10, or when CA_FORCE_TIMER is in the environment
		 * (CADeviceUseVBL()); on the iPhone X it runs a timer of its own instead (CADisplayTimer),
		 * whose phase it would set from the frame timings of a display driver this one is not.
		 */
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "ca_vbl=1") != NULL) {
			setenv("CA_FORCE_TIMER", "1", 1);
			say("darwin: ca_vbl=1: CoreAnimation is to take the display driver's refresh notifications\n");
		}
		dyld_count_start(arguments);
		wait_stack_start(arguments);
		edr_server_start();
		warmup_off_the_main_thread((uintptr_t)cache, length);
		/*
		 * No layer detached to the display: the window server hands an app's full-screen Metal layer (Maps' map) to the
		 * display as a plane of its own under its frame. The controller does blend them (seen on a POCO X5 Pro on 2026-12-25,
		 * over 200 frames), but Maps moved at 37 frames a second so and at 67 composited on the GPU, one run of each.
		 * The layer it was given stood still: the same surface and the same submission of the GPU in all of those frames,
		 * while the window server drew what moved, 17.5 ms of the GPU's a command buffer against 13. Why it draws more then,
		 * and why the map was never the layer, is not known. caenv=CA_DISABLE_DETACHED=0 detaches again.
		 */
		setenv("CA_DISABLE_DETACHED", "1", 0);
		/*
		 * Boot-arg caenv=NAME=VALUE (as many as wanted): into the window server's environment, for
		 * CoreAnimation's own switches (CA_LOG_TRIPLE_BUFFERING=1, CA_FORCE_DOUBLE_BUFFERING=1 ...).
		 */
		for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
			char setting[128];
			size_t length = strcspn(argument + 6, " ");
			char *equals;

			if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
				continue;
			}
			memcpy(setting, argument + 6, length);
			setting[length] = 0;
			if ((equals = strchr(setting, '=')) != NULL) {
				*equals = 0;
				setenv(setting, equals + 1, 1);
				say("darwin: caenv: %s=%s for the window server\n", setting, equals + 1);
			}
		}
		ca_log_start(arguments);
		opengl_es();
		if (gl_loaded) {
			gles_window_server27((uintptr_t)cache, length);
		}
		window_server_fixes();
		/*
		 * brightness_fixes() is not used for now: with it backboardd no longer took our touch
		 * screen service for its own ("still waiting for a main screen digitizer"), whether the
		 * service was made before or after the touch processing starts. (Most likely it only
		 * moved the start of the event server onto the moment make_service() now knows how to
		 * survive; not tried again since, and until it is, the five seconds stay.)
		 */
		input_start();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	}
}
