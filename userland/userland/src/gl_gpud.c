/*
 * The OpenGL ES library behind src/eagl.c under the GSI, where darwin-gpud's GPU is the phone's own OpenGL ES
 * (gsi/kernel/gsi_gles.h): each gl* call is written down as a command in the context's span, which gpud maps into
 * this process, and the commands go to gpud in batches (IOConnectCallScalarMethod on the accelerator's client) --
 * when one wants an answer, when the span is full, at glFlush and glFinish. gpud carries them out on the phone's
 * driver (gsi/gpud/gles.cpp).
 *
 * Nothing the caller points at crosses as a pointer: the pixels of a texture, the vertices of a draw (client-side
 * arrays: CoreAnimation draws with no buffer objects), a shader's text are copied into the command. What a call
 * answers from the state the library keeps itself (the names bound, the viewport, the pixel store's settings, the
 * capabilities enabled) it answers without asking; the driver's limits are asked once. glGetError says the first
 * error gpud saw since it was last called.
 *
 * The objects' names are this library's: it hands them out (glGenTextures asks nothing), and gpud keeps which of the
 * driver's each stands for.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "board/gl.h"
#include "gsi_gles.h"

typedef unsigned int GLenum, GLbitfield, GLuint;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean, GLubyte;
typedef float GLfloat;
typedef char GLchar;
typedef uint64_t GLuint64;
typedef struct __GLsync *GLsync;

#define GL_NO_ERROR                     0
#define GL_INVALID_ENUM                 0x0500
#define GL_INVALID_VALUE                0x0501
#define GL_OUT_OF_MEMORY                0x0505
#define GL_FRAMEBUFFER                  0x8d40
#define GL_READ_FRAMEBUFFER             0x8ca8
#define GL_DRAW_FRAMEBUFFER             0x8ca9
#define GL_TEXTURE_2D                   0x0de1
#define GL_COLOR_ATTACHMENT0            0x8ce0
#define GL_TEXTURE0                     0x84c0
#define GL_UNSIGNED_BYTE                0x1401
#define GL_UNSIGNED_SHORT               0x1403
#define GL_UNSIGNED_INT                 0x1405
#define GL_FRAMEBUFFER_COMPLETE         0x8cd5
#define GL_ALREADY_SIGNALED             0x911a
#define GL_WAIT_FAILED                  0x911d

/* (to the console, as eagl.c's say()) */
static void
note(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	if (n > 0) {
		(void)write(2, line, (size_t)n);
	}
}

#define ARRAYS  16
#define UNITS   32

struct darwin_gl {
	io_connect_t    connection;
	uint64_t        id;
	uint8_t         *span;
	uint32_t        used;                   /* the commands' bytes, from the span's start */
	char            *strings[5];            /* vendor, renderer, version, shading language, extensions */
	char            library[160];
	uint32_t        next_texture, next_framebuffer, next_object, next_sync;
	GLenum          error;                  /* the first error gpud saw since glGetError */
	/* the state answered from here */
	GLenum          active_texture;
	GLuint          texture_2d[UNITS];
	GLuint          read_framebuffer, draw_framebuffer, program;
	GLint           unpack_alignment, unpack_row_length, unpack_skip_rows, unpack_skip_pixels;
	GLint           pack_alignment, pack_row_length, pack_skip_rows, pack_skip_pixels;
	GLint           viewport[4], scissor[4];
	GLfloat         clear_color[4];
	uint32_t        caps;                   /* the capabilities enabled, of those in cap_bit() */
	struct {
		bool            enabled;
		GLint           size;
		GLenum          type;
		GLboolean       normalized;
		GLsizei         stride;
		const void      *pointer;
	} arrays[ARRAYS];
	struct {
		GLenum          name;
		GLint           v[4];
	} limits[48];
	unsigned        nlimits;
	/* counts, for the log */
	uint64_t        runs, bytes, waits;
	uint64_t        run_ns;         /* (for the log) the batches' calls, from the call to its answer */
	unsigned        said;
	unsigned        held;           /* (surfaces the GPU holds, said) */
	/*
	 * The surfaces gpud has made buffers of for this context (SURFACE), each held here -- so that its number is not
	 * given to another surface while it is known -- and made a texture's again by a command, not a call (the window
	 * server attaches its frame's surface to a new texture every frame: a round trip to gpud a frame, 3.5 ms on the
	 * Galaxy M21). The oldest let go of for a new one.
	 */
#define HELD_SURFACES   8
	struct {
		uint32_t        surface;
		IOSurfaceRef    ref;
		uint64_t        used;
	} held_surfaces[HELD_SURFACES];
	uint64_t        held_uses;
	uint32_t        last_op;        /* the last command written */
	/*
	 * The colour attachment of the framebuffers, answered here: the caller asks what it draws into at every
	 * glBindFramebuffer. A table by name, with the names deleted taken out (CoreAnimation makes a framebuffer for every
	 * frame and deletes it; it keeps a few others for good). Kept of the last 64 names made, it had lost those few after
	 * 64 frames, and every bind of one was a round trip to gpud again: on the Galaxy M21 some 700 binds over 3 ms in
	 * 30 s of moving the home screen. A framebuffer not in it (a cube's face attached, the table full) is asked of gpud.
	 */
#define FRAMEBUFFERS    256             /* (a power of two) */
#define FB_GONE         UINT32_MAX      /* (a name deleted: the search goes on past it) */
	unsigned        fb_live, fb_gone;
	/* the uniforms' locations asked (a program's, once it is linked, do not change): a table by program and name */
#define LOCATIONS       512
	struct {
		GLuint  program;        /* (0: free) */
		GLint   location;
		uint32_t hash;
		char    name[52];
	} locations[LOCATIONS];
	struct {
		GLuint  framebuffer, texture;   /* (texture 0: none, or not a texture) */
	} attached[FRAMEBUFFERS];
	uint32_t        asked[128];     /* (for the log) answers waited for, by the command that asked */
};

static __thread struct darwin_gl *current;

/* the framebuffer's place in the table, or -1 */
static int
fb_find(const struct darwin_gl *g, GLuint fb)
{
	if (fb == 0 || fb == FB_GONE) {
		return -1;
	}
	for (unsigned i = 0, at = fb & (FRAMEBUFFERS - 1); i < FRAMEBUFFERS; i++, at = (at + 1) & (FRAMEBUFFERS - 1)) {
		if (g->attached[at].framebuffer == fb) {
			return (int)at;
		}
		if (g->attached[at].framebuffer == 0) {
			return -1;
		}
	}
	return -1;
}

static void
fb_forget(struct darwin_gl *g, GLuint fb)
{
	const int at = fb_find(g, fb);

	if (at >= 0) {
		g->attached[at].framebuffer = FB_GONE;
		g->fb_live--;
		g->fb_gone++;
	}
}

/* a name made: nothing attached to it */
static void
fb_add(struct darwin_gl *g, GLuint fb)
{
	if (fb == 0 || fb == FB_GONE) {
		return;
	}
	if (g->fb_live + g->fb_gone >= FRAMEBUFFERS * 3 / 4) {
		/* (the names deleted cleared away: those left put again) */
		__typeof__(g->attached) was;

		memcpy(was, g->attached, sizeof(was));
		memset(g->attached, 0, sizeof(g->attached));
		g->fb_live = g->fb_gone = 0;
		for (unsigned i = 0; i < FRAMEBUFFERS; i++) {
			if (was[i].framebuffer != 0 && was[i].framebuffer != FB_GONE) {
				unsigned at = was[i].framebuffer & (FRAMEBUFFERS - 1);

				while (g->attached[at].framebuffer != 0) {
					at = (at + 1) & (FRAMEBUFFERS - 1);
				}
				g->attached[at] = was[i];
				g->fb_live++;
			}
		}
		if (g->fb_live >= FRAMEBUFFERS * 3 / 4) {
			return;         /* (so many kept: this one is asked of gpud) */
		}
	}
	unsigned at = fb & (FRAMEBUFFERS - 1);

	while (g->attached[at].framebuffer != 0 && g->attached[at].framebuffer != FB_GONE) {
		at = (at + 1) & (FRAMEBUFFERS - 1);
	}
	g->fb_gone -= g->attached[at].framebuffer == FB_GONE;
	g->attached[at].framebuffer = fb;
	g->attached[at].texture = 0;
	g->fb_live++;
}

/* --- the commands -------------------------------------------------------------------------------------------- */

static void
run(struct darwin_gl *g)
{
	uint64_t in[2] = { g->id, g->used }, out[2] = { 0, 0 };
	uint32_t n = 2;

	if (g->used == 0) {
		return;
	}
	const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	kern_return_t r = IOConnectCallScalarMethod(g->connection, GSI_GPU_GLES_RUN, in, 2, out, &n);
	g->run_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
	if ((g->runs & (g->runs - 1)) == 0 && g->runs >= 1024) {
		note("darwin-gl: %llu batches, %llu us each from the call to gpud's answer\n", (unsigned long long)g->runs,
		    (unsigned long long)(g->run_ns / g->runs / 1000));
	}
	if (r != KERN_SUCCESS && g->said++ < 8) {
		note("darwin-gl: gpud did not take %u bytes of commands: %#x\n", g->used, r);
	}
	if (r == KERN_SUCCESS && out[0] != 0 && g->error == GL_NO_ERROR) {
		g->error = (GLenum)out[0];
	}
	g->runs++;
	g->bytes += g->used;
	g->used = 0;
}

/* room for a command of `bytes` (a multiple of 8) at the span's end of the commands: NULL where it can never fit */
static uint8_t *
room(struct darwin_gl *g, uint32_t op, size_t bytes)
{
	if (bytes > GSI_GPU_GLES_REPLY) {
		if (g->said++ < 8) {
			note("darwin-gl: a command of %zu bytes (%u) is more than a span takes\n", bytes, op);
		}
		g->error = GL_OUT_OF_MEMORY;
		return NULL;
	}
	if (g->used + bytes > GSI_GPU_GLES_REPLY) {
		run(g);
	}
	uint8_t *at = g->span + g->used;
	g->last_op = op;
	((struct gsi_gpu_gl_cmd *)at)->op = op;
	((struct gsi_gpu_gl_cmd *)at)->bytes = (uint32_t)bytes;
	g->used += (uint32_t)bytes;
	return at;
}

#define PAD8(n) (((n) + 7) & ~(size_t)7)

/* a command of `n` words and `extra` bytes after them; the bytes' place (or NULL) in *data */
static uint32_t *
command(struct darwin_gl *g, uint32_t op, unsigned n, size_t extra, uint8_t **data)
{
	uint8_t *at = room(g, op, PAD8(sizeof(struct gsi_gpu_gl_cmd) + 4 * (size_t)n + extra));

	if (at == NULL) {
		return NULL;
	}
	if (data != NULL) {
		*data = at + sizeof(struct gsi_gpu_gl_cmd) + 4 * (size_t)n;
	}
	return (uint32_t *)(at + sizeof(struct gsi_gpu_gl_cmd));
}

static void
words(struct darwin_gl *g, uint32_t op, unsigned n, ...)
{
	va_list ap;
	uint32_t *w = command(g, op, n, 0, NULL);

	if (w == NULL) {
		return;
	}
	va_start(ap, n);
	for (unsigned i = 0; i < n; i++) {
		w[i] = va_arg(ap, uint32_t);
	}
	va_end(ap);
}

static uint32_t
bits(GLfloat f)
{
	uint32_t w;

	memcpy(&w, &f, 4);
	return w;
}

/* the answer's place: the batch run, the answer at GSI_GPU_GLES_REPLY */
static const uint8_t *
answered(struct darwin_gl *g)
{
	g->asked[g->last_op & 127]++;
	run(g);
	g->waits++;
	if ((g->waits & (g->waits - 1)) == 0 && g->waits >= 1024) {
		/* (which calls wait for gpud, and how often: each a round trip) */
		char line[300];
		size_t used = 0;

		for (unsigned i = 0; i < 128; i++) {
			if (g->asked[i] != 0 && used < sizeof(line) - 24) {
				used += (size_t)snprintf(line + used, sizeof(line) - used, " %u:%u", i, g->asked[i]);
			}
		}
		note("darwin-gl: %llu answers waited for, %llu batches; by the command that asked (its number: how many):%s\n",
		    (unsigned long long)g->waits, (unsigned long long)g->runs, line);
	}
	return g->span + GSI_GPU_GLES_REPLY;
}

#define G       struct darwin_gl *g = current; if (g == NULL) return
#define GV(v)   struct darwin_gl *g = current; if (g == NULL) return (v)

/* --- the library's four (board/gl.h) ------------------------------------------------------------------------- */

struct darwin_gl *
darwin_gl_create(int version)
{
	io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
	io_connect_t connection = 0;
	uint64_t in[2] = { (uint64_t)version, GSI_GPU_GLES_VERSION }, out[3] = { 0, 0, 0 };
	uint32_t n = 3;
	kern_return_t r;

	if (service == 0) {
		note("darwin-gl: no IOAcceleratorES\n");
		return NULL;
	}
	r = IOServiceOpen(service, mach_task_self(), GSI_GPU_GLES_CLIENT, &connection);
	IOObjectRelease(service);
	if (r != KERN_SUCCESS) {
		note("darwin-gl: the accelerator gives no context of the phone's OpenGL ES: %#x\n", r);
		return NULL;
	}
	r = IOConnectCallScalarMethod(connection, GSI_GPU_GLES_CREATE, in, 2, out, &n);
	if (r != KERN_SUCCESS || n < 3 || out[1] == 0 || out[2] < GSI_GPU_GLES_SPAN) {
		note("darwin-gl: gpud made no context of OpenGL ES %d: %#x\n", version, r);
		IOServiceClose(connection);
		return NULL;
	}
	struct darwin_gl *g = calloc(1, sizeof(*g));
	if (g == NULL) {
		IOServiceClose(connection);
		return NULL;
	}
	g->connection = connection;
	g->id = out[0];
	g->span = (uint8_t *)(uintptr_t)out[1];
	const char *s = (const char *)g->span + GSI_GPU_GLES_REPLY;
	for (unsigned i = 0; i < 5; i++) {
		g->strings[i] = strdup(s);
		s += strlen(s) + 1;
	}
	snprintf(g->library, sizeof(g->library), "the phone's OpenGL ES through darwin-gpud (%s, %s)", g->strings[1],
	    g->strings[2]);
	g->active_texture = GL_TEXTURE0;
	g->unpack_alignment = g->pack_alignment = 4;
	g->caps = 1u << 0;              /* GL_DITHER */
	return g;
}

int
darwin_gl_make_current(struct darwin_gl *g)
{
	if (current != NULL && current != g) {
		run(current);
	}
	current = g;
	return 1;
}

void
darwin_gl_destroy(struct darwin_gl *g)
{
	uint64_t in[1] = { g->id };

	if (current == g) {
		current = NULL;
	}
	g->used = 0;
	note("darwin-gl: a context ends: %llu batches, %llu MB of commands, %llu answers waited for\n",
	    (unsigned long long)g->runs, (unsigned long long)(g->bytes >> 20), (unsigned long long)g->waits);
	(void)IOConnectCallScalarMethod(g->connection, GSI_GPU_GLES_DESTROY, in, 1, NULL, NULL);
	IOServiceClose(g->connection);
	for (unsigned i = 0; i < HELD_SURFACES; i++) {
		if (g->held_surfaces[i].ref != NULL) {
			CFRelease(g->held_surfaces[i].ref);
		}
	}
	for (unsigned i = 0; i < 5; i++) {
		free(g->strings[i]);
	}
	free(g);
}

const char *
darwin_gl_library(void)
{
	return current != NULL ? current->library : "the phone's OpenGL ES through darwin-gpud";
}

/*
 * The texture bound made the picture of a surface the window server draws its frames for the display into: held by
 * the GPU, in a buffer of Android's the display's layer shows as it is (gsi_gles.h's SURFACE) -- the frame is neither
 * read back nor drawn again by the kernel. Any other surface the kernel refuses, nothing run: its memory is not the
 * driver's to use, and it is copied, eagl.c's other way.
 */
int
darwin_gl_surface_texture(struct darwin_gl *g, uint32_t surface)
{
	const unsigned unit = g->active_texture - GL_TEXTURE0;
	const GLuint texture = unit < UNITS ? g->texture_2d[unit] : 0;
	uint64_t in[4] = { g->id, g->used, texture, surface }, out[3] = { 0, 0, 0 };
	uint32_t n = 3;

	if (texture == 0 || surface == 0) {
		return 0;
	}
	for (unsigned i = 0; i < HELD_SURFACES; i++) {
		if (g->held_surfaces[i].ref != NULL && g->held_surfaces[i].surface == surface) {
			g->held_surfaces[i].used = ++g->held_uses;
			words(g, GSI_GPU_GL_SURFACE_TEXTURE, 2, texture, surface);
			return 1;
		}
	}
	kern_return_t r = IOConnectCallScalarMethod(g->connection, GSI_GPU_GLES_SURFACE, in, 4, out, &n);
	if (r != KERN_SUCCESS) {
		return 0;               /* (refused: a surface of another kind, or no layer to show the GPU's buffers) */
	}
	/* (the batch was run before) */
	if (out[0] != 0 && g->error == GL_NO_ERROR) {
		g->error = (GLenum)out[0];
	}
	g->runs++;
	g->bytes += g->used;
	g->used = 0;
	if (n < 3 || out[2] != 0) {
		if (g->said++ < 8) {
			note("darwin-gl: surface %u: gpud has no buffer of it the display could show: %#llx\n", surface,
			    (unsigned long long)out[2]);
		}
		return 0;
	}
	if (g->held++ < 8) {
		note("darwin-gl: surface %u is texture %u, a buffer of the GPU's that the display shows as it is\n", surface,
		    texture);
	}
	/* (kept, and the surface with it, for the next time: the oldest let go of) */
	IOSurfaceRef ref = IOSurfaceLookup(surface);
	if (ref != NULL) {
		unsigned slot = 0;
		for (unsigned i = 1; i < HELD_SURFACES; i++) {
			if (g->held_surfaces[i].used < g->held_surfaces[slot].used) {
				slot = i;
			}
		}
		if (g->held_surfaces[slot].ref != NULL) {
			CFRelease(g->held_surfaces[slot].ref);
		}
		g->held_surfaces[slot].surface = surface;
		g->held_surfaces[slot].ref = ref;
		g->held_surfaces[slot].used = ++g->held_uses;
	}
	return 1;
}

/* (the phone's driver draws into a buffer of Android's as into any texture) */
int
darwin_gl_targets_in_place(void)
{
	return 1;
}

/* (gpud has the phone's driver make a fence after each batch that draws: gsi/gpud/gles.cpp frame_fence()) */
int
darwin_gl_frames_fenced(void)
{
	return 1;
}

/* --- state kept here ----------------------------------------------------------------------------------------- */

static int
cap_bit(GLenum cap)
{
	switch (cap) {
	case 0x0bd0: return 0;          /* GL_DITHER */
	case 0x0be2: return 1;          /* GL_BLEND */
	case 0x0c11: return 2;          /* GL_SCISSOR_TEST */
	case 0x0b90: return 3;          /* GL_STENCIL_TEST */
	case 0x0b71: return 4;          /* GL_DEPTH_TEST */
	case 0x0b44: return 5;          /* GL_CULL_FACE */
	case 0x8037: return 6;          /* GL_POLYGON_OFFSET_FILL */
	case 0x809e: return 7;          /* GL_SAMPLE_ALPHA_TO_COVERAGE */
	case 0x80a0: return 8;          /* GL_SAMPLE_COVERAGE */
	case 0x8c89: return 9;          /* GL_RASTERIZER_DISCARD */
	case 0x8d69: return 10;         /* GL_PRIMITIVE_RESTART_FIXED_INDEX */
	default: return -1;
	}
}

void
glEnable(GLenum cap)
{
	G;
	int b = cap_bit(cap);
	if (b >= 0) {
		g->caps |= 1u << b;
	}
	words(g, GSI_GPU_GL_ENABLE, 1, cap);
}

void
glDisable(GLenum cap)
{
	G;
	int b = cap_bit(cap);
	if (b >= 0) {
		g->caps &= ~(1u << b);
	}
	words(g, GSI_GPU_GL_DISABLE, 1, cap);
}

GLboolean
glIsEnabled(GLenum cap)
{
	GV(0);
	int b = cap_bit(cap);
	if (b >= 0) {
		return (g->caps >> b) & 1;
	}
	words(g, GSI_GPU_GL_IS_ENABLED, 2, cap, GSI_GPU_GLES_REPLY);
	return *(const GLint *)answered(g) != 0;
}

void
glPixelStorei(GLenum pname, GLint param)
{
	G;
	switch (pname) {
	case 0x0cf5: g->unpack_alignment = param; break;
	case 0x0cf2: g->unpack_row_length = param; break;
	case 0x0cf3: g->unpack_skip_rows = param; break;
	case 0x0cf4: g->unpack_skip_pixels = param; break;
	case 0x0d05: g->pack_alignment = param; break;
	case 0x0d02: g->pack_row_length = param; break;
	case 0x0d03: g->pack_skip_rows = param; break;
	case 0x0d04: g->pack_skip_pixels = param; break;
	default:
		if (g->said++ < 8) {
			note("darwin-gl: glPixelStorei(%#x, %d) not kept\n", pname, param);
		}
		break;
	}
}

void
glActiveTexture(GLenum texture)
{
	G;
	g->active_texture = texture;
	words(g, GSI_GPU_GL_ACTIVE_TEXTURE, 1, texture);
}

void
glBindTexture(GLenum target, GLuint texture)
{
	G;
	const unsigned unit = g->active_texture - GL_TEXTURE0;
	if (target == GL_TEXTURE_2D && unit < UNITS) {
		g->texture_2d[unit] = texture;
	}
	words(g, GSI_GPU_GL_BIND_TEXTURE, 2, target, texture);
}

void
glBindFramebuffer(GLenum target, GLuint framebuffer)
{
	G;
	if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) {
		g->read_framebuffer = framebuffer;
	}
	if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) {
		g->draw_framebuffer = framebuffer;
	}
	words(g, GSI_GPU_GL_BIND_FRAMEBUFFER, 2, target, framebuffer);
}

void
glUseProgram(GLuint program)
{
	G;
	g->program = program;
	words(g, GSI_GPU_GL_USE_PROGRAM, 1, program);
}

void
glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
	G;
	g->viewport[0] = x;
	g->viewport[1] = y;
	g->viewport[2] = width;
	g->viewport[3] = height;
	words(g, GSI_GPU_GL_VIEWPORT, 4, x, y, width, height);
}

void
glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
	G;
	g->scissor[0] = x;
	g->scissor[1] = y;
	g->scissor[2] = width;
	g->scissor[3] = height;
	words(g, GSI_GPU_GL_SCISSOR, 4, x, y, width, height);
}

void
glClearColor(GLfloat r, GLfloat gr, GLfloat b, GLfloat a)
{
	G;
	g->clear_color[0] = r;
	g->clear_color[1] = gr;
	g->clear_color[2] = b;
	g->clear_color[3] = a;
	words(g, GSI_GPU_GL_CLEAR_COLOR, 4, bits(r), bits(gr), bits(b), bits(a));
}

/* how many values glGet* gives for pname */
static unsigned
values_of(GLenum pname)
{
	switch (pname) {
	case 0x0ba2: case 0x0c10: case 0x0c23: case 0x0c22: case 0x8005:        /* VIEWPORT, SCISSOR_BOX, COLOR_WRITEMASK, */
		return 4;                                                       /* COLOR_CLEAR_VALUE, BLEND_COLOR */
	case 0x0d3a: case 0x846e: case 0x846d: case 0x0b70:                     /* MAX_VIEWPORT_DIMS, the two ranges, */
		return 2;                                                       /* DEPTH_RANGE */
	default:
		return 1;
	}
}

/* the driver's numbers that do not change: asked once */
static bool
constant(GLenum pname)
{
	return (pname >= 0x0d30 && pname <= 0x0d3f) || (pname >= 0x0d50 && pname <= 0x0d57) || pname == 0x8872 ||
	    pname == 0x8869 || pname == 0x84e8 || pname == 0x8b4d || pname == 0x8b4c || pname == 0x8dfb ||
	    pname == 0x8dfd || pname == 0x8dfc || pname == 0x8d57 || pname == 0x8cdf || pname == 0x8824 ||
	    pname == 0x821d || pname == 0x821b || pname == 0x821c || pname == 0x8b9a || pname == 0x8b9b ||
	    pname == 0x846e || pname == 0x846d || pname == 0x86a2 || pname == 0x84ff || pname == 0x8073 ||
	    pname == 0x88ff || pname == 0x8a2f || pname == 0x8a2d || pname == 0x8a2b || pname == 0x8a31 ||
	    pname == 0x9125 || pname == 0x9122 || pname == 0x8b49 || pname == 0x8b4a;
}

static bool
kept(struct darwin_gl *g, GLenum pname, GLint *v)
{
	const unsigned unit = g->active_texture - GL_TEXTURE0;

	switch (pname) {
	case 0x8069: v[0] = (GLint)(unit < UNITS ? g->texture_2d[unit] : 0); return true;  /* TEXTURE_BINDING_2D */
	case 0x84e0: v[0] = (GLint)g->active_texture; return true;                         /* ACTIVE_TEXTURE */
	case 0x8ca6: v[0] = (GLint)g->draw_framebuffer; return true;                       /* (DRAW_)FRAMEBUFFER_BINDING */
	case 0x8caa: v[0] = (GLint)g->read_framebuffer; return true;                       /* READ_FRAMEBUFFER_BINDING */
	case 0x8b8d: v[0] = (GLint)g->program; return true;                                /* CURRENT_PROGRAM */
	case 0x8894: case 0x8895: case 0x85b5: case 0x8ca7:     /* the buffers', the vertex array's, RENDERBUFFER_BINDING */
		v[0] = 0;
		return true;
	case 0x0cf5: v[0] = g->unpack_alignment; return true;
	case 0x0cf2: v[0] = g->unpack_row_length; return true;
	case 0x0cf3: v[0] = g->unpack_skip_rows; return true;
	case 0x0cf4: v[0] = g->unpack_skip_pixels; return true;
	case 0x0d05: v[0] = g->pack_alignment; return true;
	case 0x0d02: v[0] = g->pack_row_length; return true;
	case 0x0d03: v[0] = g->pack_skip_rows; return true;
	case 0x0d04: v[0] = g->pack_skip_pixels; return true;
	case 0x0ba2: memcpy(v, g->viewport, 16); return true;
	case 0x0c10: memcpy(v, g->scissor, 16); return true;
	default:
		break;
	}
	for (unsigned i = 0; i < g->nlimits; i++) {
		if (g->limits[i].name == pname) {
			memcpy(v, g->limits[i].v, 4 * values_of(pname));
			return true;
		}
	}
	return false;
}

void
glGetIntegerv(GLenum pname, GLint *data)
{
	G;
	GLint v[16] = { 0 };

	if (!kept(g, pname, v)) {
		const int b = cap_bit(pname);
		if (b >= 0) {
			v[0] = (g->caps >> b) & 1;
		} else {
			words(g, GSI_GPU_GL_GET_INTEGERV, 2, pname, GSI_GPU_GLES_REPLY);
			memcpy(v, answered(g), 64);
			if (constant(pname) && g->nlimits < sizeof(g->limits) / sizeof(g->limits[0])) {
				g->limits[g->nlimits].name = pname;
				memcpy(g->limits[g->nlimits].v, v, 16);
				g->nlimits++;
			}
		}
	}
	memcpy(data, v, 4 * values_of(pname));
}

void
glGetFloatv(GLenum pname, GLfloat *data)
{
	G;
	GLfloat v[16] = { 0 };

	if (pname == 0x0c22) {          /* COLOR_CLEAR_VALUE */
		memcpy(v, g->clear_color, 16);
	} else {
		words(g, GSI_GPU_GL_GET_FLOATV, 2, pname, GSI_GPU_GLES_REPLY);
		memcpy(v, answered(g), 64);
	}
	memcpy(data, v, 4 * values_of(pname));
}

GLenum
glGetError(void)
{
	GV(GL_NO_ERROR);
	GLenum e = g->error;
	g->error = GL_NO_ERROR;
	return e;
}

const GLubyte *
glGetString(GLenum name)
{
	GV(NULL);
	switch (name) {
	case 0x1f00: return (const GLubyte *)g->strings[0];
	case 0x1f01: return (const GLubyte *)g->strings[1];
	case 0x1f02: return (const GLubyte *)g->strings[2];
	case 0x8b8c: return (const GLubyte *)g->strings[3];
	case 0x1f03: return (const GLubyte *)g->strings[4];
	default:
		g->error = GL_INVALID_ENUM;
		return NULL;
	}
}

/* --- straight through ---------------------------------------------------------------------------------------- */

void glBlendFunc(GLenum s, GLenum d) { G; words(g, GSI_GPU_GL_BLEND_FUNC, 2, s, d); }
void glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) { G; words(g, GSI_GPU_GL_BLEND_FUNC_SEPARATE, 4, a, b, c, d); }
void glBlendEquation(GLenum mode) { G; words(g, GSI_GPU_GL_BLEND_EQUATION, 1, mode); }
void glClear(GLbitfield mask) { G; words(g, GSI_GPU_GL_CLEAR, 1, mask); }
void glClearStencil(GLint s) { G; words(g, GSI_GPU_GL_CLEAR_STENCIL, 1, s); }
void glDisableVertexAttribArray(GLuint i)
{
	G;
	if (i < ARRAYS) {
		g->arrays[i].enabled = false;
	}
	words(g, GSI_GPU_GL_DISABLE_VERTEX_ATTRIB_ARRAY, 1, i);
}
void glEnableVertexAttribArray(GLuint i)
{
	G;
	if (i < ARRAYS) {
		g->arrays[i].enabled = true;
	}
	words(g, GSI_GPU_GL_ENABLE_VERTEX_ATTRIB_ARRAY, 1, i);
}
void glTexParameteri(GLenum t, GLenum p, GLint v) { G; words(g, GSI_GPU_GL_TEX_PARAMETER_I, 3, t, p, v); }
void glTexParameterf(GLenum t, GLenum p, GLfloat v) { G; words(g, GSI_GPU_GL_TEX_PARAMETER_F, 3, t, p, bits(v)); }
void glGenerateMipmap(GLenum t) { G; words(g, GSI_GPU_GL_GENERATE_MIPMAP, 1, t); }
void glCompileShader(GLuint s) { G; words(g, GSI_GPU_GL_COMPILE_SHADER, 1, s); }
void glAttachShader(GLuint p, GLuint s) { G; words(g, GSI_GPU_GL_ATTACH_SHADER, 2, p, s); }
/* (a program linked again or deleted: its uniforms' locations asked anew) */
static void
locations_forget(struct darwin_gl *g, GLuint program)
{
	for (unsigned i = 0; i < LOCATIONS; i++) {
		if (g->locations[i].program == program) {
			g->locations[i].program = 0;
		}
	}
}

void glLinkProgram(GLuint p) { G; locations_forget(g, p); words(g, GSI_GPU_GL_LINK_PROGRAM, 1, p); }
void glDeleteProgram(GLuint p) { G; if (p != 0) { locations_forget(g, p); words(g, GSI_GPU_GL_DELETE_PROGRAM, 1, p); } }
void glDeleteShader(GLuint s) { G; if (s != 0) words(g, GSI_GPU_GL_DELETE_SHADER, 1, s); }
void glUniform1f(GLint l, GLfloat a) { G; words(g, GSI_GPU_GL_UNIFORM_1F, 2, l, bits(a)); }
void glUniform2f(GLint l, GLfloat a, GLfloat b) { G; words(g, GSI_GPU_GL_UNIFORM_2F, 3, l, bits(a), bits(b)); }
void glUniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d)
{
	G;
	words(g, GSI_GPU_GL_UNIFORM_4F, 5, l, bits(a), bits(b), bits(c), bits(d));
}
void glUniform1i(GLint l, GLint a) { G; words(g, GSI_GPU_GL_UNIFORM_1I, 2, l, a); }
void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint level)
{
	G;
	const GLuint fb = t == GL_READ_FRAMEBUFFER ? g->read_framebuffer : g->draw_framebuffer;
	const int at = a == GL_COLOR_ATTACHMENT0 ? fb_find(g, fb) : -1;
	if (at >= 0) {
		g->attached[at].texture = tt == GL_TEXTURE_2D ? tex : 0;
		if (tt != GL_TEXTURE_2D && tex != 0) {
			fb_forget(g, fb);   /* (a cube's face: asked of gpud) */
		}
	}
	words(g, GSI_GPU_GL_FRAMEBUFFER_TEXTURE_2D, 5, t, a, tt, tex, level);
}
void glCopyTexSubImage2D(GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h)
{
	G;
	words(g, GSI_GPU_GL_COPY_TEX_SUB_IMAGE_2D, 8, t, l, xo, yo, x, y, w, h);
}
void glBlitFramebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint gg, GLint h, GLbitfield mask,
    GLenum filter)
{
	G;
	words(g, GSI_GPU_GL_BLIT_FRAMEBUFFER, 10, a, b, c, d, e, f, gg, h, mask, filter);
}
void glColorMask(GLboolean r, GLboolean gr, GLboolean b, GLboolean a) { G; words(g, GSI_GPU_GL_COLOR_MASK, 4, r, gr, b, a); }
void glStencilFunc(GLenum f, GLint r, GLuint m) { G; words(g, GSI_GPU_GL_STENCIL_FUNC, 3, f, r, m); }
void glStencilOp(GLenum a, GLenum b, GLenum c) { G; words(g, GSI_GPU_GL_STENCIL_OP, 3, a, b, c); }
void glStencilMask(GLuint m) { G; words(g, GSI_GPU_GL_STENCIL_MASK, 1, m); }
void glDepthMask(GLboolean f) { G; words(g, GSI_GPU_GL_DEPTH_MASK, 1, f); }
void glDepthFunc(GLenum f) { G; words(g, GSI_GPU_GL_DEPTH_FUNC, 1, f); }
void glLineWidth(GLfloat w) { G; words(g, GSI_GPU_GL_LINE_WIDTH, 1, bits(w)); }
void glHint(GLenum t, GLenum m) { G; words(g, GSI_GPU_GL_HINT, 2, t, m); }

void
glInvalidateFramebuffer(GLenum target, GLsizei n, const GLenum *attachments)
{
	G;
	uint8_t *data;
	uint32_t *w;

	if (n <= 0 || n > 16 || (w = command(g, GSI_GPU_GL_INVALIDATE_FRAMEBUFFER, 2, 4 * (size_t)n, &data)) == NULL) {
		return;
	}
	w[0] = target;
	w[1] = (uint32_t)n;
	memcpy(data, attachments, 4 * (size_t)n);
}

void
glDiscardFramebufferEXT(GLenum target, GLsizei n, const GLenum *attachments)
{
	glInvalidateFramebuffer(target, n, attachments);
}

void
glFlush(void)
{
	G;
	words(g, GSI_GPU_GL_FLUSH, 0);
	run(g);
}

void
glFinish(void)
{
	G;
	words(g, GSI_GPU_GL_FINISH, 0);
	run(g);
}

/* --- names ----------------------------------------------------------------------------------------------------- */

void
glGenTextures(GLsizei n, GLuint *textures)
{
	G;
	for (GLsizei i = 0; i < n; i++) {
		textures[i] = ++g->next_texture;
	}
}

void
glGenFramebuffers(GLsizei n, GLuint *framebuffers)
{
	G;
	for (GLsizei i = 0; i < n; i++) {
		framebuffers[i] = ++g->next_framebuffer;
		fb_add(g, framebuffers[i]);
	}
}

static void
deletes(struct darwin_gl *g, uint32_t op, GLsizei n, const GLuint *names)
{
	while (n > 0) {
		const GLsizei k = n < 256 ? n : 256;
		uint32_t *w = command(g, op, 1 + (unsigned)k, 0, NULL);
		if (w == NULL) {
			return;
		}
		w[0] = (uint32_t)k;
		memcpy(&w[1], names, 4 * (size_t)k);
		names += k;
		n -= k;
	}
}

void
glDeleteTextures(GLsizei n, const GLuint *textures)
{
	G;
	for (GLsizei i = 0; i < n; i++) {
		for (unsigned u = 0; u < UNITS; u++) {
			if (g->texture_2d[u] == textures[i]) {
				g->texture_2d[u] = 0;
			}
		}
		/* (a texture deleted is let go of by the framebuffers bound, by the others not) */
		const GLuint bound[2] = { g->draw_framebuffer, g->read_framebuffer };
		for (unsigned b = 0; b < 2; b++) {
			const int at = fb_find(g, bound[b]);
			if (at >= 0 && g->attached[at].texture == textures[i]) {
				g->attached[at].texture = 0;
			}
		}
	}
	deletes(g, GSI_GPU_GL_DELETE_TEXTURES, n, textures);
}

void
glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
{
	G;
	for (GLsizei i = 0; i < n; i++) {
		fb_forget(g, framebuffers[i]);
		if (g->read_framebuffer == framebuffers[i]) {
			g->read_framebuffer = 0;
		}
		if (g->draw_framebuffer == framebuffers[i]) {
			g->draw_framebuffer = 0;
		}
	}
	deletes(g, GSI_GPU_GL_DELETE_FRAMEBUFFERS, n, framebuffers);
}

GLuint
glCreateShader(GLenum type)
{
	GV(0);
	const GLuint name = ++g->next_object;
	words(g, GSI_GPU_GL_CREATE_SHADER, 2, type, name);
	return name;
}

GLuint
glCreateProgram(void)
{
	GV(0);
	const GLuint name = ++g->next_object;
	words(g, GSI_GPU_GL_CREATE_PROGRAM, 1, name);
	return name;
}

GLsync
glFenceSync(GLenum condition, GLbitfield flags)
{
	GV(NULL);
	(void)condition;
	(void)flags;
	const uint32_t name = ++g->next_sync;
	words(g, GSI_GPU_GL_FENCE_SYNC, 1, name);
	return (GLsync)(uintptr_t)name;
}

void
glDeleteSync(GLsync sync)
{
	G;
	if (sync != NULL) {
		words(g, GSI_GPU_GL_DELETE_SYNC, 1, (uint32_t)(uintptr_t)sync);
	}
}

GLenum
glClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout)
{
	GV(GL_WAIT_FAILED);
	words(g, GSI_GPU_GL_CLIENT_WAIT_SYNC, 5, (uint32_t)(uintptr_t)sync, flags, (uint32_t)timeout, (uint32_t)(timeout >> 32),
	    GSI_GPU_GLES_REPLY);
	return *(const GLenum *)answered(g);
}

/* --- with bytes ------------------------------------------------------------------------------------------------ */

void
glShaderSource(GLuint shader, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
	G;
	size_t total = 0;
	uint8_t *data;
	uint32_t *w;

	for (GLsizei i = 0; i < count; i++) {
		total += lengths != NULL && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
	}
	if ((w = command(g, GSI_GPU_GL_SHADER_SOURCE, 2, total, &data)) == NULL) {
		return;
	}
	w[0] = shader;
	w[1] = (uint32_t)total;
	for (GLsizei i = 0; i < count; i++) {
		const size_t n = lengths != NULL && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
		memcpy(data, strings[i], n);
		data += n;
	}
}

void
glBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
{
	G;
	const size_t n = strlen(name);
	uint8_t *data;
	uint32_t *w = command(g, GSI_GPU_GL_BIND_ATTRIB_LOCATION, 3, n + 1, &data);

	if (w == NULL) {
		return;
	}
	w[0] = program;
	w[1] = index;
	w[2] = (uint32_t)n;
	memcpy(data, name, n + 1);
}

GLint
glGetUniformLocation(GLuint program, const GLchar *name)
{
	GV(-1);
	const size_t n = strlen(name);
	uint8_t *data;
	uint32_t hash = 2166136261u ^ program;

	for (size_t i = 0; i < n; i++) {
		hash = (hash ^ (uint8_t)name[i]) * 16777619u;
	}
	const unsigned slot = hash % LOCATIONS;
	const bool known = n < sizeof(g->locations[0].name) && program != 0;
	if (known && g->locations[slot].program == program && g->locations[slot].hash == hash &&
	    strcmp(g->locations[slot].name, name) == 0) {
		return g->locations[slot].location;
	}
	uint32_t *w = command(g, GSI_GPU_GL_GET_UNIFORM_LOCATION, 3, n + 1, &data);

	if (w == NULL) {
		return -1;
	}
	w[0] = program;
	w[1] = (uint32_t)n;
	w[2] = GSI_GPU_GLES_REPLY;
	memcpy(data, name, n + 1);
	const GLint location = *(const GLint *)answered(g);
	/* (a program not yet linked, or not linked well, answers nothing to be kept) */
	if (known && g->error == GL_NO_ERROR) {
		g->locations[slot].program = program;
		g->locations[slot].hash = hash;
		g->locations[slot].location = location;
		memcpy(g->locations[slot].name, name, n + 1);
	}
	return location;
}

static void
uniform_fv(struct darwin_gl *g, GLint location, unsigned k, GLsizei count, const GLfloat *v)
{
	uint8_t *data;
	uint32_t *w;

	if (count <= 0 || (w = command(g, GSI_GPU_GL_UNIFORM_FV, 3, 4 * (size_t)k * (size_t)count, &data)) == NULL) {
		return;
	}
	w[0] = (uint32_t)location;
	w[1] = k;
	w[2] = (uint32_t)count;
	memcpy(data, v, 4 * (size_t)k * (size_t)count);
}

void glUniform1fv(GLint l, GLsizei n, const GLfloat *v) { G; uniform_fv(g, l, 1, n, v); }
void glUniform2fv(GLint l, GLsizei n, const GLfloat *v) { G; uniform_fv(g, l, 2, n, v); }
void glUniform3fv(GLint l, GLsizei n, const GLfloat *v) { G; uniform_fv(g, l, 3, n, v); }
void glUniform4fv(GLint l, GLsizei n, const GLfloat *v) { G; uniform_fv(g, l, 4, n, v); }

void
glUniform1iv(GLint location, GLsizei count, const GLint *v)
{
	G;
	uint8_t *data;
	uint32_t *w;

	if (count <= 0 || (w = command(g, GSI_GPU_GL_UNIFORM_1IV, 2, 4 * (size_t)count, &data)) == NULL) {
		return;
	}
	w[0] = (uint32_t)location;
	w[1] = (uint32_t)count;
	memcpy(data, v, 4 * (size_t)count);
}

static void
uniform_matrix(struct darwin_gl *g, GLint location, unsigned k, GLsizei count, GLboolean transpose, const GLfloat *v)
{
	uint8_t *data;
	uint32_t *w;
	const size_t n = 4 * (size_t)k * k * (size_t)count;

	if (count <= 0 || (w = command(g, GSI_GPU_GL_UNIFORM_MATRIX_FV, 4, n, &data)) == NULL) {
		return;
	}
	w[0] = (uint32_t)location;
	w[1] = k;
	w[2] = (uint32_t)count;
	w[3] = transpose;
	memcpy(data, v, n);
}

void glUniformMatrix2fv(GLint l, GLsizei n, GLboolean t, const GLfloat *v) { G; uniform_matrix(g, l, 2, n, t, v); }
void glUniformMatrix3fv(GLint l, GLsizei n, GLboolean t, const GLfloat *v) { G; uniform_matrix(g, l, 3, n, t, v); }
void glUniformMatrix4fv(GLint l, GLsizei n, GLboolean t, const GLfloat *v) { G; uniform_matrix(g, l, 4, n, t, v); }

/* --- pixels ---------------------------------------------------------------------------------------------------- */

static unsigned
components(GLenum format)
{
	switch (format) {
	case 0x1908: case 0x80e1: case 0x8d99:  /* RGBA, BGRA, RGBA_INTEGER */
		return 4;
	case 0x1907: case 0x8d98:               /* RGB, RGB_INTEGER */
		return 3;
	case 0x8227: case 0x8228: case 0x190a:  /* RG, RG_INTEGER, LUMINANCE_ALPHA */
		return 2;
	default:                                /* RED, RED_INTEGER, ALPHA, LUMINANCE, DEPTH_COMPONENT, DEPTH_STENCIL */
		return 1;
	}
}

/* bytes a pixel; 0: a type not known */
static unsigned
pixel_bytes(GLenum format, GLenum type)
{
	switch (type) {
	case 0x1400: case 0x1401:               /* BYTE, UNSIGNED_BYTE */
		return components(format);
	case 0x8363: case 0x8033: case 0x8034:  /* the 16-bit packed */
		return 2;
	case 0x1402: case 0x1403: case 0x140b: case 0x8d61:     /* SHORT, UNSIGNED_SHORT, HALF_FLOAT(_OES) */
		return 2 * components(format);
	case 0x1404: case 0x1405: case 0x1406:  /* INT, UNSIGNED_INT, FLOAT */
		return 4 * components(format);
	case 0x8368: case 0x8c3b: case 0x8c3e: case 0x84fa: case 0x8367:        /* the 32-bit packed */
		return 4;
	case 0x8dad:                            /* FLOAT_32_UNSIGNED_INT_24_8_REV */
		return 8;
	default:
		return 0;
	}
}

/* the caller's rows: their stride, by the unpack (or pack) settings */
static size_t
row_stride(GLsizei width, unsigned bpp, GLint row_length, GLint alignment)
{
	const size_t row = (size_t)(row_length > 0 ? row_length : width) * bpp;
	const size_t a = alignment > 0 ? (size_t)alignment : 1;

	return (row + a - 1) / a * a;
}

/* rows y0 .. y0 + rows of the caller's pixels, packed, after a command of `n` words */
static bool
pixels_command(struct darwin_gl *g, uint32_t op, unsigned n, const uint32_t *w, const uint8_t *pixels, GLsizei width,
    GLsizei y0, GLsizei rows, unsigned bpp)
{
	const size_t packed = (size_t)width * bpp, stride = row_stride(width, bpp, g->unpack_row_length, g->unpack_alignment);
	uint8_t *data;
	uint32_t *cw = command(g, op, n, packed * (size_t)rows, &data);

	if (cw == NULL) {
		return false;
	}
	memcpy(cw, w, 4 * (size_t)n);
	const uint8_t *from = pixels + (size_t)(g->unpack_skip_rows + y0) * stride + (size_t)g->unpack_skip_pixels * bpp;
	if (stride == packed && g->unpack_skip_pixels == 0) {
		memcpy(data, from, packed * (size_t)rows);
	} else {
		for (GLsizei y = 0; y < rows; y++) {
			memcpy(data + (size_t)y * packed, from + (size_t)y * stride, packed);
		}
	}
	return true;
}

/* the most rows of `packed` bytes a command takes */
static GLsizei
rows_at_most(size_t packed)
{
	const size_t room_bytes = GSI_GPU_GLES_REPLY - 256;

	return packed == 0 ? 1 : (GLsizei)(room_bytes / packed);
}

void
glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,
    GLenum type, const void *pixels)
{
	G;
	const unsigned bpp = pixel_bytes(format, type);

	if (bpp == 0 || pixels == NULL || width <= 0 || height <= 0) {
		if (bpp == 0 && g->said++ < 16) {
			note("darwin-gl: glTexSubImage2D of format %#x, type %#x: not known\n", format, type);
		}
		return;
	}
	const GLsizei most = rows_at_most((size_t)width * bpp);
	for (GLsizei y0 = 0; y0 < height; y0 += most) {
		const GLsizei rows = height - y0 < most ? height - y0 : most;
		const uint32_t w[8] = { target, (uint32_t)level, (uint32_t)x, (uint32_t)(y + y0), (uint32_t)width,
			(uint32_t)rows, format, type };
		if (!pixels_command(g, GSI_GPU_GL_TEX_SUB_IMAGE_2D, 8, w, pixels, width, y0, rows, bpp)) {
			return;
		}
	}
}

void
glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border, GLenum format,
    GLenum type, const void *pixels)
{
	G;
	const unsigned bpp = pixel_bytes(format, type);
	const uint32_t w[9] = { target, (uint32_t)level, (uint32_t)internal, (uint32_t)width, (uint32_t)height,
		(uint32_t)border, format, type, pixels != NULL };

	if (pixels == NULL || bpp == 0 || width <= 0 || height <= 0 ||
	    (size_t)width * bpp * (size_t)height > (size_t)rows_at_most(1) - 64) {
		/* (no pixels, or more than a command takes: the texture made empty, then filled in bands) */
		uint32_t *cw = command(g, GSI_GPU_GL_TEX_IMAGE_2D, 9, 0, NULL);
		if (cw == NULL) {
			return;
		}
		memcpy(cw, w, sizeof(w));
		cw[8] = 0;
		if (pixels != NULL && bpp != 0) {
			glTexSubImage2D(target, level, 0, 0, width, height, format, type, pixels);
		} else if (pixels != NULL && g->said++ < 16) {
			note("darwin-gl: glTexImage2D of format %#x, type %#x: not known\n", format, type);
		}
		return;
	}
	(void)pixels_command(g, GSI_GPU_GL_TEX_IMAGE_2D, 9, w, pixels, width, 0, height, bpp);
}

void
glCompressedTexImage2D(GLenum target, GLint level, GLenum internal, GLsizei width, GLsizei height, GLint border,
    GLsizei size, const void *data)
{
	G;
	uint8_t *at;
	uint32_t *w;

	if (size < 0 || (w = command(g, GSI_GPU_GL_COMPRESSED_TEX_IMAGE_2D, 7, (size_t)size, &at)) == NULL) {
		return;
	}
	w[0] = target;
	w[1] = (uint32_t)level;
	w[2] = internal;
	w[3] = (uint32_t)width;
	w[4] = (uint32_t)height;
	w[5] = (uint32_t)border;
	w[6] = (uint32_t)size;
	if (size > 0) {
		memcpy(at, data, (size_t)size);
	}
}

void
glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels)
{
	G;
	const unsigned bpp = pixel_bytes(format, type);

	if (bpp == 0 || width <= 0 || height <= 0 || pixels == NULL) {
		return;
	}
	const size_t packed = (size_t)width * bpp, stride = row_stride(width, bpp, g->pack_row_length, g->pack_alignment);
	const GLsizei most = (GLsizei)((GSI_GPU_GLES_SPAN - GSI_GPU_GLES_REPLY) / packed);
	uint8_t *to = (uint8_t *)pixels + (size_t)g->pack_skip_rows * stride + (size_t)g->pack_skip_pixels * bpp;

	if (most == 0) {
		return;
	}
	for (GLsizei y0 = 0; y0 < height; y0 += most) {
		const GLsizei rows = height - y0 < most ? height - y0 : most;
		words(g, GSI_GPU_GL_READ_PIXELS, 7, x, y + y0, width, rows, format, type, GSI_GPU_GLES_REPLY);
		const uint8_t *from = answered(g);
		if (stride == packed) {
			memcpy(to + (size_t)y0 * stride, from, packed * (size_t)rows);
		} else {
			for (GLsizei r = 0; r < rows; r++) {
				memcpy(to + (size_t)(y0 + r) * stride, from + (size_t)r * packed, packed);
			}
		}
	}
}

/* --- vertices ------------------------------------------------------------------------------------------------- */

void
glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer)
{
	G;
	if (index >= ARRAYS) {
		return;
	}
	g->arrays[index].size = size;
	g->arrays[index].type = type;
	g->arrays[index].normalized = normalized;
	g->arrays[index].stride = stride;
	g->arrays[index].pointer = pointer;
}

static unsigned
element_bytes(GLint size, GLenum type)
{
	switch (type) {
	case 0x1400: case 0x1401: return (unsigned)size;               /* BYTE, UNSIGNED_BYTE */
	case 0x1402: case 0x1403: case 0x140b: case 0x8d61: return 2 * (unsigned)size;
	case 0x8368: case 0x8d9f: return 4;                             /* the 2_10_10_10 */
	default: return 4 * (unsigned)size;                             /* FLOAT, FIXED, INT */
	}
}

/*
 * A draw: the header's four words, the arrays, the indices (DrawElements), then each array's vertices from `low` to
 * `high`, packed, each on 4 bytes
 */
static void
draw(struct darwin_gl *g, uint32_t op, GLenum mode, GLsizei count, GLenum itype, const void *indices, unsigned isize,
    uint32_t low, uint32_t high, uint32_t first_word)
{
	unsigned n = 0, which[ARRAYS];
	size_t bytes = sizeof(struct gsi_gpu_gl_cmd) + 16, vertices = (size_t)high - low + 1;

	for (unsigned i = 0; i < ARRAYS; i++) {
		if (g->arrays[i].enabled && g->arrays[i].pointer != NULL) {
			which[n++] = i;
		}
	}
	bytes += n * sizeof(struct gsi_gpu_gl_array);
	const size_t index_at = bytes;
	if (indices != NULL) {
		bytes += ((size_t)count * isize + 3) & ~(size_t)3;
	}
	size_t at[ARRAYS];
	for (unsigned k = 0; k < n; k++) {
		at[k] = bytes;
		bytes += ((size_t)element_bytes(g->arrays[which[k]].size, g->arrays[which[k]].type) * vertices + 3) & ~(size_t)3;
	}
	uint8_t *cmd = room(g, op, PAD8(bytes));
	if (cmd == NULL) {
		return;
	}
	uint32_t *w = (uint32_t *)(cmd + sizeof(struct gsi_gpu_gl_cmd));
	w[0] = mode;
	w[1] = first_word;
	w[2] = (uint32_t)count;
	w[3] = n;
	if (op == GSI_GPU_GL_DRAW_ELEMENTS) {
		w[1] = (uint32_t)count;
		w[2] = itype;
	}
	struct gsi_gpu_gl_array *a = (struct gsi_gpu_gl_array *)(cmd + sizeof(struct gsi_gpu_gl_cmd) + 16);
	for (unsigned k = 0; k < n; k++) {
		const unsigned i = which[k], e = element_bytes(g->arrays[i].size, g->arrays[i].type);
		const size_t stride = g->arrays[i].stride > 0 ? (size_t)g->arrays[i].stride : e;
		const uint8_t *from = (const uint8_t *)g->arrays[i].pointer + (size_t)low * stride;
		uint8_t *to = cmd + at[k];

		a[k] = (struct gsi_gpu_gl_array){ i, (uint32_t)g->arrays[i].size, g->arrays[i].type, g->arrays[i].normalized,
			(uint32_t)at[k], 0 };
		if (stride == e) {
			memcpy(to, from, e * vertices);
		} else {
			for (size_t v = 0; v < vertices; v++) {
				memcpy(to + v * e, from + v * stride, e);
			}
		}
	}
	if (indices != NULL) {
		uint8_t *to = cmd + index_at;
		for (GLsizei i = 0; i < count; i++) {
			if (isize == 1) {
				to[i] = (uint8_t)(((const uint8_t *)indices)[i] - low);
			} else if (isize == 2) {
				((uint16_t *)to)[i] = (uint16_t)(((const uint16_t *)indices)[i] - low);
			} else {
				((uint32_t *)to)[i] = ((const uint32_t *)indices)[i] - low;
			}
		}
	}
}

void
glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
	G;
	if (count <= 0 || first < 0) {
		return;
	}
	draw(g, GSI_GPU_GL_DRAW_ARRAYS, mode, count, 0, NULL, 0, (uint32_t)first, (uint32_t)first + (uint32_t)count - 1,
	    (uint32_t)first);
}

void
glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
	G;
	const unsigned isize = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : 4;
	uint32_t low = UINT32_MAX, high = 0;

	if (count <= 0 || indices == NULL) {
		return;
	}
	for (GLsizei i = 0; i < count; i++) {
		const uint32_t v = isize == 1 ? ((const uint8_t *)indices)[i] : isize == 2 ? ((const uint16_t *)indices)[i] :
		    ((const uint32_t *)indices)[i];
		low = v < low ? v : low;
		high = v > high ? v : high;
	}
	draw(g, GSI_GPU_GL_DRAW_ELEMENTS, mode, count, type, indices, isize, low, high, 0);
}

/* --- asked of the driver ---------------------------------------------------------------------------------------- */

void
glGetShaderiv(GLuint shader, GLenum pname, GLint *v)
{
	G;
	words(g, GSI_GPU_GL_GET_SHADERIV, 3, shader, pname, GSI_GPU_GLES_REPLY);
	*v = *(const GLint *)answered(g);
}

void
glGetProgramiv(GLuint program, GLenum pname, GLint *v)
{
	G;
	words(g, GSI_GPU_GL_GET_PROGRAMIV, 3, program, pname, GSI_GPU_GLES_REPLY);
	*v = *(const GLint *)answered(g);
}

static void
info_log(struct darwin_gl *g, uint32_t op, GLuint object, GLsizei size, GLsizei *length, GLchar *text)
{
	if (size <= 0) {
		if (length != NULL) {
			*length = 0;
		}
		return;
	}
	if (size > 65536) {
		size = 65536;
	}
	words(g, op, 3, object, (uint32_t)size, GSI_GPU_GLES_REPLY);
	const uint8_t *a = answered(g);
	GLsizei n;
	memcpy(&n, a, 4);
	n = n < 0 ? 0 : n >= size ? size - 1 : n;
	memcpy(text, a + 4, (size_t)n);
	text[n] = 0;
	if (length != NULL) {
		*length = n;
	}
}

void glGetShaderInfoLog(GLuint s, GLsizei size, GLsizei *length, GLchar *text) { G; info_log(g, GSI_GPU_GL_GET_SHADER_INFO_LOG, s, size, length, text); }
void glGetProgramInfoLog(GLuint p, GLsizei size, GLsizei *length, GLchar *text) { G; info_log(g, GSI_GPU_GL_GET_PROGRAM_INFO_LOG, p, size, length, text); }

GLboolean
glIsProgram(GLuint program)
{
	GV(0);
	words(g, GSI_GPU_GL_IS_PROGRAM, 2, program, GSI_GPU_GLES_REPLY);
	return *(const GLint *)answered(g) != 0;
}

GLboolean
glIsTexture(GLuint texture)
{
	GV(0);
	words(g, GSI_GPU_GL_IS_TEXTURE, 2, texture, GSI_GPU_GLES_REPLY);
	return *(const GLint *)answered(g) != 0;
}

void
glGetTexParameteriv(GLenum target, GLenum pname, GLint *v)
{
	G;
	words(g, GSI_GPU_GL_GET_TEX_PARAMETER_IV, 3, target, pname, GSI_GPU_GLES_REPLY);
	*v = *(const GLint *)answered(g);
}

void
glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint *v)
{
	G;
	words(g, GSI_GPU_GL_GET_TEX_LEVEL_PARAMETER_IV, 4, target, level, pname, GSI_GPU_GLES_REPLY);
	*v = *(const GLint *)answered(g);
}

void
glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment, GLenum pname, GLint *v)
{
	G;
	const GLuint fb = target == GL_READ_FRAMEBUFFER ? g->read_framebuffer : g->draw_framebuffer;
	const int at = attachment == GL_COLOR_ATTACHMENT0 && (pname == 0x8cd0 || pname == 0x8cd1) ? fb_find(g, fb) : -1;
	if (at >= 0) {     /* OBJECT_TYPE, OBJECT_NAME */
		const GLuint texture = g->attached[at].texture;
		*v = pname == 0x8cd1 ? (GLint)texture : texture != 0 ? 0x1702 : 0;      /* GL_TEXTURE, GL_NONE */
		return;
	}
	words(g, GSI_GPU_GL_GET_FRAMEBUFFER_ATTACHMENT_PARAMETER_IV, 4, target, attachment, pname, GSI_GPU_GLES_REPLY);
	*v = *(const GLint *)answered(g);
}

void
glGetVertexAttribiv(GLuint index, GLenum pname, GLint *v)
{
	G;
	/*
	 * (whether an array is on: every glEnableVertexAttribArray and glDisableVertexAttribArray comes here, and there is
	 * no vertex array object to change it under us. eagl.c asks it of four arrays before each draw of some kinds -- each a
	 * round trip to gpud, about 1 ms on the Galaxy M21)
	 */
	if (pname == 0x8622 && index < ARRAYS) {        /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */
		*v = g->arrays[index].enabled;
		return;
	}
	words(g, GSI_GPU_GL_GET_VERTEX_ATTRIB_IV, 3, index, pname, GSI_GPU_GLES_REPLY);
	memcpy(v, answered(g), pname == 0x8626 ? 16 : 4);      /* CURRENT_VERTEX_ATTRIB: four */
}

void
glGetActiveUniform(GLuint program, GLuint index, GLsizei size, GLsizei *length, GLint *count, GLenum *type, GLchar *name)
{
	G;
	if (size <= 0 || size > 4096) {
		size = size <= 0 ? 1 : 4096;
	}
	words(g, GSI_GPU_GL_GET_ACTIVE_UNIFORM, 4, program, index, (uint32_t)size, GSI_GPU_GLES_REPLY);
	const uint8_t *a = answered(g);
	GLsizei n;
	memcpy(&n, a, 4);
	n = n < 0 ? 0 : n >= size ? size - 1 : n;
	if (length != NULL) {
		*length = n;
	}
	if (count != NULL) {
		memcpy(count, a + 4, 4);
	}
	if (type != NULL) {
		memcpy(type, a + 8, 4);
	}
	if (name != NULL) {
		memcpy(name, a + 12, (size_t)n);
		name[n] = 0;
	}
}

void
glGetAttachedShaders(GLuint program, GLsizei most, GLsizei *count, GLuint *shaders)
{
	G;
	if (most < 0) {
		most = 0;
	}
	words(g, GSI_GPU_GL_GET_ATTACHED_SHADERS, 3, program, (uint32_t)most, GSI_GPU_GLES_REPLY);
	const uint32_t *a = (const uint32_t *)answered(g);
	const GLsizei n = (GLsizei)a[0] < most ? (GLsizei)a[0] : most;
	if (count != NULL) {
		*count = n;
	}
	memcpy(shaders, &a[1], 4 * (size_t)n);
}

void
glGetUniformfv(GLuint program, GLint location, GLfloat *v)
{
	G;
	words(g, GSI_GPU_GL_GET_UNIFORM_FV, 3, program, location, GSI_GPU_GLES_REPLY);
	memcpy(v, answered(g), 4);      /* (the caller's size is not known: the first) */
}

void
glGetUniformiv(GLuint program, GLint location, GLint *v)
{
	G;
	words(g, GSI_GPU_GL_GET_UNIFORM_IV, 3, program, location, GSI_GPU_GLES_REPLY);
	memcpy(v, answered(g), 4);
}
