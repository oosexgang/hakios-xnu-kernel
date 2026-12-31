/*
 * Darwin GSI: darwin-gpud's OpenGL ES (gsi_gles.h, GSI_GPU_KIND_GLES): the window server's calls of OpenGL ES, written
 * down by its library as commands, carried out on the phone's own driver -- for a phone whose Vulkan driver is below
 * metal2vulkan's floor and whose kernel has no kgsl (a Samsung's Mali), where CoreAnimation otherwise draws on the
 * processors.
 *
 * Each context of the caller's is an EGL context of the driver's here, with no surface (it draws into textures), on a
 * thread of its own: the channel's thread that brings a call hands it to the context's thread and waits for it. The
 * caller's names of textures, framebuffers, shaders, programs and syncs stand for the driver's, made the first time
 * a name is seen (as binding a name makes a texture in OpenGL ES).
 *
 * The region is GSI_GPU_GLES_CONTEXTS spans of GSI_GPU_GLES_SPAN bytes, a memfd of gpud's; a context's span is mapped
 * into the calling task when it is made (the upcalls GSI_GPU_UP_RESERVE and GSI_GPU_UP_MAP, as reims-vgpu's contexts
 * have their windows), and the caller writes its commands there. Nothing is read from the machine's memory.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>

#include "gles_wire.h"
#include "gsi_gles.h"
#include "gsi_gpu.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif
extern "C" int memfd_create(const char *name, unsigned int flags);

namespace {

constexpr int32_t kSuccess = 0;
constexpr int32_t kNoMemory = (int32_t)0xe00002bd;
constexpr int32_t kBadArgument = (int32_t)0xe00002c2;
constexpr int32_t kNotReady = (int32_t)0xe00002d8;
constexpr int32_t kUnsupported = (int32_t)0xe00002c7;
constexpr int32_t kNotOpen = (int32_t)0xe00002cd;
constexpr int32_t kNoResources = (int32_t)0xe00002be;

void
say(const char *fmt, ...)
{
	char line[600];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		fprintf(stderr, "darwin-gpud: gles: %s", line);
	}
}

uint64_t
now_ns()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

EGLDisplay display = EGL_NO_DISPLAY;
EGLConfig config;
bool surfaceless;               /* EGL_KHR_surfaceless_context: no pbuffer needed */
uint8_t *region;                /* gpud's view of the spans */
int region_fd = -1;
std::mutex mu;                  /* the spans, the contexts */
char renderer[128];

struct Context;
Context *spans[GSI_GPU_GLES_CONTEXTS];

/* --- a context and its thread -------------------------------------------------------------------------------- */

struct Context {
	uint64_t client;                /* the kernel's client that made it */
	int pid;
	unsigned slot;                  /* its span */
	uint8_t *span;
	EGLContext egl = EGL_NO_CONTEXT;
	EGLSurface pbuffer = EGL_NO_SURFACE;
	pthread_t thread;
	std::mutex m;
	std::condition_variable cv;
	enum { IDLE, CREATE, RUN, STOP, SURFACE } job = IDLE;
	bool done;
	uint32_t bytes;                 /* RUN: the commands' */
	uint32_t surface[4];            /* SURFACE: the texture's name, the IOSurface's number, its width and height */
	bool holds;                     /* it has drawn, or may, into a surface the GPU holds (hold()) */
	uint32_t attributes;            /* the vertex arrays it has enabled, a bit each */
	bool drew;                      /* a draw, clear or blit since its last fence (frame_fence()) */
	int32_t ret;
	uint64_t out[4];
	/* the caller's names -> the driver's, and back */
	std::unordered_map<uint32_t, GLuint> textures, framebuffers, programs, shaders;
	std::unordered_map<GLuint, uint32_t> texture_of, framebuffer_of, shader_of;
	std::unordered_map<uint32_t, GLsync> syncs;
	/* counts, for the log */
	uint64_t runs, commands, draws, uploaded, read_back, run_ns;
	uint64_t fences, fence_ns;      /* (frame_fence()'s) */
	uint64_t calls, call_ns;        /* RUN and SURFACE, from the channel's receiving it to its answer */
	unsigned errors_said;
	unsigned version;
};

GLuint
texture(Context *c, uint32_t name)
{
	if (name == 0) {
		return 0;
	}
	auto it = c->textures.find(name);
	if (it != c->textures.end()) {
		return it->second;
	}
	GLuint t = 0;
	glGenTextures(1, &t);
	c->textures[name] = t;
	c->texture_of[t] = name;
	return t;
}

GLuint
framebuffer(Context *c, uint32_t name)
{
	if (name == 0) {
		return 0;
	}
	auto it = c->framebuffers.find(name);
	if (it != c->framebuffers.end()) {
		return it->second;
	}
	GLuint f = 0;
	glGenFramebuffers(1, &f);
	c->framebuffers[name] = f;
	c->framebuffer_of[f] = name;
	return f;
}

GLuint
program(Context *c, uint32_t name)
{
	auto it = c->programs.find(name);
	return it != c->programs.end() ? it->second : 0;
}

GLuint
shader(Context *c, uint32_t name)
{
	auto it = c->shaders.find(name);
	return it != c->shaders.end() ? it->second : 0;
}

float
as_float(uint32_t w)
{
	float f;
	memcpy(&f, &w, 4);
	return f;
}

/* the strings at GSI_GPU_GLES_REPLY, each with its 0 */
void
write_strings(Context *c)
{
	char *at = (char *)c->span + GSI_GPU_GLES_REPLY, *end = (char *)c->span + GSI_GPU_GLES_SPAN;
	const GLenum names[] = { GL_VENDOR, GL_RENDERER, GL_VERSION, GL_SHADING_LANGUAGE_VERSION, GL_EXTENSIONS };
	for (GLenum name : names) {
		const char *s = (const char *)glGetString(name);
		size_t n = s != nullptr ? strlen(s) : 0;
		if (at + n + 1 > end) {
			n = 0;
		}
		memcpy(at, s != nullptr ? s : "", n);
		at[n] = 0;
		at += n + 1;
	}
}

void unmake(Context *c);

bool
make(Context *c)
{
	const EGLint attributes[] = { EGL_CONTEXT_CLIENT_VERSION, (EGLint)c->version, EGL_NONE };
	c->egl = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
	if (c->egl == EGL_NO_CONTEXT) {
		say("context %u: eglCreateContext: %#x\n", c->slot, eglGetError());
		return false;
	}
	if (!surfaceless) {
		const EGLint pa[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
		c->pbuffer = eglCreatePbufferSurface(display, config, pa);
	}
	if (!eglMakeCurrent(display, c->pbuffer, c->pbuffer, c->egl)) {
		say("context %u: eglMakeCurrent: %#x\n", c->slot, eglGetError());
		unmake(c);
		return false;
	}
	/* the caller's rows come packed: no alignment, no row length, here or for what is read back */
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	write_strings(c);
	return true;
}

void
unmake(Context *c)
{
	for (auto &s : c->syncs) {
		glDeleteSync(s.second);
	}
	c->syncs.clear();
	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (c->pbuffer != EGL_NO_SURFACE) {
		eglDestroySurface(display, c->pbuffer);
	}
	if (c->egl != EGL_NO_CONTEXT) {
		eglDestroyContext(display, c->egl);
	}
	c->pbuffer = EGL_NO_SURFACE;
	c->egl = EGL_NO_CONTEXT;
}

/* the answer's place in the span, `bytes` of it: null where it is not inside */
uint8_t *
answer(Context *c, uint32_t at, size_t bytes)
{
	if (at < GSI_GPU_GLES_REPLY || at > GSI_GPU_GLES_SPAN || bytes > GSI_GPU_GLES_SPAN - at) {
		return nullptr;
	}
	return c->span + at;
}

bool held_texture(Context *c, uint32_t name, uint32_t surface);

const char *
op_name(uint32_t op)
{
	switch (op) {
	case GSI_GPU_GL_DRAW_ARRAYS: return "DrawArrays";
	case GSI_GPU_GL_DRAW_ELEMENTS: return "DrawElements";
	case GSI_GPU_GL_TEX_IMAGE_2D: return "TexImage2D";
	case GSI_GPU_GL_TEX_SUB_IMAGE_2D: return "TexSubImage2D";
	case GSI_GPU_GL_READ_PIXELS: return "ReadPixels";
	case GSI_GPU_GL_LINK_PROGRAM: return "LinkProgram";
	case GSI_GPU_GL_COMPILE_SHADER: return "CompileShader";
	case GSI_GPU_GL_BIND_FRAMEBUFFER: return "BindFramebuffer";
	case GSI_GPU_GL_FRAMEBUFFER_TEXTURE_2D: return "FramebufferTexture2D";
	default: return "";
	}
}

/*
 * A draw (gles_wire.h: what of it is not in the command is refused). An array that is enabled and that the draw has none for
 * -- the library leaves out one whose pointer is NULL -- would be read where a command before had its: it is off meanwhile.
 */
bool
draw(Context *c, const uint8_t *cmd, uint32_t bytes, bool elements)
{
	static thread_local gles_wire::draw d;
	if (!gles_wire::read_draw(cmd, bytes, elements, &d)) {
		return false;
	}
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	for (uint32_t i = 0; i < d.arrays; i++) {
		const gsi_gpu_gl_array &a = d.array[i];
		const uint8_t *at = cmd + a.offset;
		glVertexAttribPointer(a.index, (GLint)a.size, a.type, a.normalized ? GL_TRUE : GL_FALSE, 0, at);
		if (a.type == gles_wire::HALF_FLOAT_OES) {
			/* (an extension's type: a driver without it keeps the array it had) */
			void *kept = nullptr;
			glGetVertexAttribPointerv(a.index, GL_VERTEX_ATTRIB_ARRAY_POINTER, &kept);
			if (kept != at) {
				return false;
			}
		}
	}
	const uint32_t without = c->attributes & ~d.given;
	for (uint32_t i = 0; i < gles_wire::ARRAYS; i++) {
		if (without & 1u << i) {
			glDisableVertexAttribArray(i);
		}
	}
	if (elements) {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
		glDrawElements(d.mode, (GLsizei)d.count, d.type, d.indices.data());
	} else {
		glDrawArrays(d.mode, 0, (GLsizei)d.count);
	}
	for (uint32_t i = 0; i < gles_wire::ARRAYS; i++) {
		if (without & 1u << i) {
			glEnableVertexAttribArray(i);
		}
	}
	c->draws++;
	c->drew = true;
	return true;
}

/*
 * One command: false where it is malformed (the batch stops there). Its numbers, w, are a copy: the span is the process's to
 * write, and a number is not to be another one after it was looked at. What there may be many of is read where it is, `all`.
 */
bool
run_one(Context *c, uint32_t op, const uint8_t *cmd, uint32_t bytes)
{
	const uint32_t *all = (const uint32_t *)(cmd + sizeof(gsi_gpu_gl_cmd));
	const uint32_t nw = (bytes - (uint32_t)sizeof(gsi_gpu_gl_cmd)) / 4;
	uint32_t w[10] = {};
	memcpy(w, all, 4 * (size_t)(nw < 10 ? nw : 10));
#define NEED(n) do { if (nw < (uint64_t)(n)) return false; } while (0)
	switch (op) {
	case GSI_GPU_GL_ACTIVE_TEXTURE: NEED(1); glActiveTexture(w[0]); break;
	case GSI_GPU_GL_BIND_TEXTURE: NEED(2); glBindTexture(w[0], texture(c, w[1])); break;
	case GSI_GPU_GL_BLEND_FUNC: NEED(2); glBlendFunc(w[0], w[1]); break;
	case GSI_GPU_GL_BLEND_FUNC_SEPARATE: NEED(4); glBlendFuncSeparate(w[0], w[1], w[2], w[3]); break;
	case GSI_GPU_GL_BLEND_EQUATION: NEED(1); glBlendEquation(w[0]); break;
	case GSI_GPU_GL_CLEAR: NEED(1); glClear(w[0]); c->drew = true; break;
	case GSI_GPU_GL_CLEAR_COLOR: NEED(4); glClearColor(as_float(w[0]), as_float(w[1]), as_float(w[2]), as_float(w[3])); break;
	case GSI_GPU_GL_CLEAR_STENCIL: NEED(1); glClearStencil((GLint)w[0]); break;
	case GSI_GPU_GL_COPY_TEX_SUB_IMAGE_2D:
		NEED(8);
		glCopyTexSubImage2D(w[0], (GLint)w[1], (GLint)w[2], (GLint)w[3], (GLint)w[4], (GLint)w[5], (GLsizei)w[6],
		    (GLsizei)w[7]);
		break;
	case GSI_GPU_GL_DELETE_TEXTURES:
		NEED(1);
		NEED(1 + (uint64_t)w[0]);
		for (uint32_t i = 0; i < w[0]; i++) {
			auto it = c->textures.find(all[1 + i]);
			if (it != c->textures.end()) {
				glDeleteTextures(1, &it->second);
				c->texture_of.erase(it->second);
				c->textures.erase(it);
			}
		}
		break;
	case GSI_GPU_GL_DISABLE: NEED(1); glDisable(w[0]); break;
	case GSI_GPU_GL_ENABLE: NEED(1); glEnable(w[0]); break;
	case GSI_GPU_GL_DISABLE_VERTEX_ATTRIB_ARRAY:
	case GSI_GPU_GL_ENABLE_VERTEX_ATTRIB_ARRAY:
		NEED(1);
		if (w[0] >= gles_wire::ARRAYS) {
			return false;
		}
		if (op == GSI_GPU_GL_ENABLE_VERTEX_ATTRIB_ARRAY) {
			glEnableVertexAttribArray(w[0]);
			c->attributes |= 1u << w[0];
		} else {
			glDisableVertexAttribArray(w[0]);
			c->attributes &= ~(1u << w[0]);
		}
		break;
	case GSI_GPU_GL_DRAW_ARRAYS:
	case GSI_GPU_GL_DRAW_ELEMENTS:
		if (!draw(c, cmd, bytes, op == GSI_GPU_GL_DRAW_ELEMENTS)) {
			return false;
		}
		break;
	case GSI_GPU_GL_FINISH: glFinish(); break;
	case GSI_GPU_GL_FLUSH: glFlush(); break;
	case GSI_GPU_GL_GEN_TEXTURES:
		NEED(1);
		NEED(1 + (uint64_t)w[0]);
		for (uint32_t i = 0; i < w[0]; i++) {
			(void)texture(c, all[1 + i]);
		}
		break;
	case GSI_GPU_GL_SCISSOR: NEED(4); glScissor((GLint)w[0], (GLint)w[1], (GLsizei)w[2], (GLsizei)w[3]); break;
	case GSI_GPU_GL_TEX_IMAGE_2D: {
		NEED(9);
		const uint32_t at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 36;
		if (w[8] != 0 && gles_wire::picture_bytes(w[3], w[4], w[6], w[7]) > bytes - at) {
			return false;
		}
		glTexImage2D(w[0], (GLint)w[1], (GLint)w[2], (GLsizei)w[3], (GLsizei)w[4], (GLint)w[5], w[6], w[7],
		    w[8] != 0 ? cmd + at : nullptr);
		c->uploaded += bytes - at;
		break;
	}
	case GSI_GPU_GL_TEX_PARAMETER_I: NEED(3); glTexParameteri(w[0], w[1], (GLint)w[2]); break;
	case GSI_GPU_GL_TEX_PARAMETER_F: NEED(3); glTexParameterf(w[0], w[1], as_float(w[2])); break;
	case GSI_GPU_GL_TEX_SUB_IMAGE_2D: {
		NEED(8);
		const uint32_t at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 32;
		if (gles_wire::picture_bytes(w[4], w[5], w[6], w[7]) > bytes - at) {
			return false;
		}
		glTexSubImage2D(w[0], (GLint)w[1], (GLint)w[2], (GLint)w[3], (GLsizei)w[4], (GLsizei)w[5], w[6], w[7], cmd + at);
		c->uploaded += bytes - at;
		break;
	}
	case GSI_GPU_GL_VIEWPORT: NEED(4); glViewport((GLint)w[0], (GLint)w[1], (GLsizei)w[2], (GLsizei)w[3]); break;
	case GSI_GPU_GL_COMPRESSED_TEX_IMAGE_2D: {
		NEED(7);
		const uint32_t at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 28;
		if (at + (uint64_t)w[6] > bytes) {
			return false;
		}
		glCompressedTexImage2D(w[0], (GLint)w[1], w[2], (GLsizei)w[3], (GLsizei)w[4], (GLint)w[5], (GLsizei)w[6],
		    cmd + at);
		break;
	}
	case GSI_GPU_GL_CREATE_SHADER: {
		NEED(2);
		GLuint s = glCreateShader(w[0]);
		c->shaders[w[1]] = s;
		c->shader_of[s] = w[1];
		break;
	}
	case GSI_GPU_GL_SHADER_SOURCE: {
		NEED(2);
		const uint32_t at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 8;
		if (at + (uint64_t)w[1] > bytes) {
			return false;
		}
		const GLchar *text = (const GLchar *)(cmd + at);
		const GLint length = (GLint)w[1];
		glShaderSource(shader(c, w[0]), 1, &text, &length);
		break;
	}
	case GSI_GPU_GL_COMPILE_SHADER: NEED(1); glCompileShader(shader(c, w[0])); break;
	case GSI_GPU_GL_CREATE_PROGRAM: NEED(1); c->programs[w[0]] = glCreateProgram(); break;
	case GSI_GPU_GL_ATTACH_SHADER: NEED(2); glAttachShader(program(c, w[0]), shader(c, w[1])); break;
	case GSI_GPU_GL_LINK_PROGRAM: NEED(1); glLinkProgram(program(c, w[0])); break;
	case GSI_GPU_GL_USE_PROGRAM: NEED(1); glUseProgram(program(c, w[0])); break;
	case GSI_GPU_GL_DELETE_PROGRAM: {
		NEED(1);
		auto it = c->programs.find(w[0]);
		if (it != c->programs.end()) {
			glDeleteProgram(it->second);
			c->programs.erase(it);
		}
		break;
	}
	case GSI_GPU_GL_DELETE_SHADER: {
		NEED(1);
		auto it = c->shaders.find(w[0]);
		if (it != c->shaders.end()) {
			glDeleteShader(it->second);
			c->shader_of.erase(it->second);
			c->shaders.erase(it);
		}
		break;
	}
	case GSI_GPU_GL_UNIFORM_1F: NEED(2); glUniform1f((GLint)w[0], as_float(w[1])); break;
	case GSI_GPU_GL_UNIFORM_2F: NEED(3); glUniform2f((GLint)w[0], as_float(w[1]), as_float(w[2])); break;
	case GSI_GPU_GL_UNIFORM_4F:
		NEED(5);
		glUniform4f((GLint)w[0], as_float(w[1]), as_float(w[2]), as_float(w[3]), as_float(w[4]));
		break;
	case GSI_GPU_GL_UNIFORM_1I: NEED(2); glUniform1i((GLint)w[0], (GLint)w[1]); break;
	case GSI_GPU_GL_UNIFORM_FV: {
		NEED(3);
		const uint32_t k = w[1], n = w[2];
		if (k > 4) {
			return false;
		}
		NEED(3 + (uint64_t)k * n);
		const GLfloat *v = (const GLfloat *)&all[3];
		switch (k) {
		case 1: glUniform1fv((GLint)w[0], (GLsizei)n, v); break;
		case 2: glUniform2fv((GLint)w[0], (GLsizei)n, v); break;
		case 3: glUniform3fv((GLint)w[0], (GLsizei)n, v); break;
		case 4: glUniform4fv((GLint)w[0], (GLsizei)n, v); break;
		default: return false;
		}
		break;
	}
	case GSI_GPU_GL_UNIFORM_1IV: {
		NEED(2);
		NEED(2 + (uint64_t)w[1]);
		glUniform1iv((GLint)w[0], (GLsizei)w[1], (const GLint *)&all[2]);
		break;
	}
	case GSI_GPU_GL_UNIFORM_MATRIX_FV: {
		NEED(4);
		const uint32_t k = w[1], n = w[2];
		if (k > 4) {
			return false;
		}
		NEED(4 + (uint64_t)k * k * n);
		const GLfloat *v = (const GLfloat *)&all[4];
		switch (k) {
		case 2: glUniformMatrix2fv((GLint)w[0], (GLsizei)n, w[3] ? GL_TRUE : GL_FALSE, v); break;
		case 3: glUniformMatrix3fv((GLint)w[0], (GLsizei)n, w[3] ? GL_TRUE : GL_FALSE, v); break;
		case 4: glUniformMatrix4fv((GLint)w[0], (GLsizei)n, w[3] ? GL_TRUE : GL_FALSE, v); break;
		default: return false;
		}
		break;
	}
	case GSI_GPU_GL_BIND_ATTRIB_LOCATION: {
		NEED(3);
		const uint32_t at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 12;
		if (at + (uint64_t)w[2] + 1 > bytes || cmd[at + w[2]] != 0) {
			return false;
		}
		glBindAttribLocation(program(c, w[0]), w[1], (const GLchar *)(cmd + at));
		break;
	}
	case GSI_GPU_GL_BIND_FRAMEBUFFER: NEED(2); glBindFramebuffer(w[0], framebuffer(c, w[1])); break;
	case GSI_GPU_GL_DELETE_FRAMEBUFFERS:
		NEED(1);
		NEED(1 + (uint64_t)w[0]);
		for (uint32_t i = 0; i < w[0]; i++) {
			auto it = c->framebuffers.find(all[1 + i]);
			if (it != c->framebuffers.end()) {
				glDeleteFramebuffers(1, &it->second);
				c->framebuffer_of.erase(it->second);
				c->framebuffers.erase(it);
			}
		}
		break;
	case GSI_GPU_GL_GEN_FRAMEBUFFERS:
		NEED(1);
		NEED(1 + (uint64_t)w[0]);
		for (uint32_t i = 0; i < w[0]; i++) {
			(void)framebuffer(c, all[1 + i]);
		}
		break;
	case GSI_GPU_GL_FRAMEBUFFER_TEXTURE_2D:
		NEED(5);
		glFramebufferTexture2D(w[0], w[1], w[2], texture(c, w[3]), (GLint)w[4]);
		break;
	case GSI_GPU_GL_GENERATE_MIPMAP: NEED(1); glGenerateMipmap(w[0]); break;
	case GSI_GPU_GL_FENCE_SYNC: {
		NEED(1);
		auto it = c->syncs.find(w[0]);
		if (it != c->syncs.end()) {
			glDeleteSync(it->second);
		}
		c->syncs[w[0]] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		break;
	}
	case GSI_GPU_GL_DELETE_SYNC: {
		NEED(1);
		auto it = c->syncs.find(w[0]);
		if (it != c->syncs.end()) {
			glDeleteSync(it->second);
			c->syncs.erase(it);
		}
		break;
	}
	case GSI_GPU_GL_BLIT_FRAMEBUFFER:
		c->drew = true;
		NEED(10);
		glBlitFramebuffer((GLint)w[0], (GLint)w[1], (GLint)w[2], (GLint)w[3], (GLint)w[4], (GLint)w[5], (GLint)w[6],
		    (GLint)w[7], w[8], w[9]);
		break;
	case GSI_GPU_GL_COLOR_MASK: NEED(4); glColorMask(w[0] != 0, w[1] != 0, w[2] != 0, w[3] != 0); break;
	case GSI_GPU_GL_STENCIL_FUNC: NEED(3); glStencilFunc(w[0], (GLint)w[1], w[2]); break;
	case GSI_GPU_GL_STENCIL_OP: NEED(3); glStencilOp(w[0], w[1], w[2]); break;
	case GSI_GPU_GL_STENCIL_MASK: NEED(1); glStencilMask(w[0]); break;
	case GSI_GPU_GL_DEPTH_MASK: NEED(1); glDepthMask(w[0] != 0); break;
	case GSI_GPU_GL_DEPTH_FUNC: NEED(1); glDepthFunc(w[0]); break;
	case GSI_GPU_GL_LINE_WIDTH: NEED(1); glLineWidth(as_float(w[0])); break;
	case GSI_GPU_GL_HINT: NEED(2); glHint(w[0], w[1]); break;
	case GSI_GPU_GL_INVALIDATE_FRAMEBUFFER:
		NEED(2);
		NEED(2 + (uint64_t)w[1]);
		glInvalidateFramebuffer(w[0], (GLsizei)w[1], (const GLenum *)&all[2]);
		break;
	case GSI_GPU_GL_SURFACE_TEXTURE:
		NEED(2);
		(void)held_texture(c, w[0], w[1]);
		break;

	/* --- those that answer --- */
	case GSI_GPU_GL_GET_UNIFORM_LOCATION: {
		NEED(3);
		const uint32_t at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 12;
		GLint *out = (GLint *)answer(c, w[2], 4);
		if (out == nullptr || at + (uint64_t)w[1] + 1 > bytes || cmd[at + w[1]] != 0) {
			return false;
		}
		*out = glGetUniformLocation(program(c, w[0]), (const GLchar *)(cmd + at));
		break;
	}
	case GSI_GPU_GL_GET_INTEGERV: {
		NEED(2);
		GLint *out = (GLint *)answer(c, w[1], 64);
		if (out == nullptr) {
			return false;
		}
		/* (more than the answer's sixteen of some: the formats of compressed textures) */
		GLint all_of_it[1024] = {};
		glGetIntegerv(w[0], all_of_it);
		memcpy(out, all_of_it, 64);
		break;
	}
	case GSI_GPU_GL_GET_FLOATV: {
		NEED(2);
		GLfloat *out = (GLfloat *)answer(c, w[1], 64);
		if (out == nullptr) {
			return false;
		}
		GLfloat all_of_it[1024] = {};
		glGetFloatv(w[0], all_of_it);
		memcpy(out, all_of_it, 64);
		break;
	}
	case GSI_GPU_GL_GET_SHADERIV: {
		NEED(3);
		GLint *out = (GLint *)answer(c, w[2], 4);
		if (out == nullptr) {
			return false;
		}
		*out = 0;
		glGetShaderiv(shader(c, w[0]), w[1], out);
		break;
	}
	case GSI_GPU_GL_GET_PROGRAMIV: {
		NEED(3);
		GLint *out = (GLint *)answer(c, w[2], 4);
		if (out == nullptr) {
			return false;
		}
		*out = 0;
		glGetProgramiv(program(c, w[0]), w[1], out);
		break;
	}
	case GSI_GPU_GL_GET_SHADER_INFO_LOG:
	case GSI_GPU_GL_GET_PROGRAM_INFO_LOG: {
		NEED(3);
		uint8_t *out = answer(c, w[2], 4 + (size_t)w[1]);
		if (out == nullptr) {
			return false;
		}
		GLsizei length = 0;
		if (op == GSI_GPU_GL_GET_SHADER_INFO_LOG) {
			glGetShaderInfoLog(shader(c, w[0]), (GLsizei)w[1], &length, (GLchar *)(out + 4));
		} else {
			glGetProgramInfoLog(program(c, w[0]), (GLsizei)w[1], &length, (GLchar *)(out + 4));
		}
		memcpy(out, &length, 4);
		break;
	}
	case GSI_GPU_GL_READ_PIXELS: {
		NEED(7);
		const uint64_t want = gles_wire::picture_bytes(w[2], w[3], w[4], w[5]);
		uint8_t *out = want != gles_wire::UNKNOWN ? answer(c, w[6], (size_t)want) : nullptr;
		if (out == nullptr) {
			return false;
		}
		glReadPixels((GLint)w[0], (GLint)w[1], (GLsizei)w[2], (GLsizei)w[3], w[4], w[5], out);
		c->read_back += want;
		break;
	}
	case GSI_GPU_GL_CLIENT_WAIT_SYNC: {
		NEED(5);
		GLenum *out = (GLenum *)answer(c, w[4], 4);
		if (out == nullptr) {
			return false;
		}
		auto it = c->syncs.find(w[0]);
		*out = it == c->syncs.end() ? GL_ALREADY_SIGNALED :
		    glClientWaitSync(it->second, w[1], (GLuint64)w[2] | (GLuint64)w[3] << 32);
		break;
	}
	case GSI_GPU_GL_IS_ENABLED:
	case GSI_GPU_GL_IS_PROGRAM:
	case GSI_GPU_GL_IS_TEXTURE: {
		NEED(2);
		GLint *out = (GLint *)answer(c, w[1], 4);
		if (out == nullptr) {
			return false;
		}
		*out = op == GSI_GPU_GL_IS_ENABLED ? glIsEnabled(w[0]) :
		    op == GSI_GPU_GL_IS_PROGRAM ? (c->programs.count(w[0]) != 0 && glIsProgram(program(c, w[0]))) :
		    (c->textures.count(w[0]) != 0 && glIsTexture(texture(c, w[0])));
		break;
	}
	case GSI_GPU_GL_GET_TEX_PARAMETER_IV: {
		NEED(3);
		GLint *out = (GLint *)answer(c, w[2], 16);
		if (out == nullptr) {
			return false;
		}
		memset(out, 0, 16);
		glGetTexParameteriv(w[0], w[1], out);
		break;
	}
	case GSI_GPU_GL_GET_TEX_LEVEL_PARAMETER_IV: {
		NEED(4);
		GLint *out = (GLint *)answer(c, w[3], 4);
		if (out == nullptr) {
			return false;
		}
		*out = 0;
		glGetTexLevelParameteriv(w[0], (GLint)w[1], w[2], out);
		break;
	}
	case GSI_GPU_GL_GET_FRAMEBUFFER_ATTACHMENT_PARAMETER_IV: {
		NEED(4);
		GLint *out = (GLint *)answer(c, w[3], 4);
		if (out == nullptr) {
			return false;
		}
		*out = 0;
		glGetFramebufferAttachmentParameteriv(w[0], w[1], w[2], out);
		if (w[2] == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) {
			auto it = c->texture_of.find((GLuint)*out);
			*out = it != c->texture_of.end() ? (GLint)it->second : 0;
		}
		break;
	}
	case GSI_GPU_GL_GET_VERTEX_ATTRIB_IV: {
		NEED(3);
		GLint *out = (GLint *)answer(c, w[2], 16);
		if (out == nullptr) {
			return false;
		}
		memset(out, 0, 16);
		glGetVertexAttribiv(w[0], w[1], out);
		break;
	}
	case GSI_GPU_GL_GET_ACTIVE_UNIFORM: {
		NEED(4);
		uint8_t *out = answer(c, w[3], 12 + (size_t)w[2]);
		if (out == nullptr) {
			return false;
		}
		GLsizei length = 0;
		GLint size = 0;
		GLenum type = 0;
		glGetActiveUniform(program(c, w[0]), w[1], (GLsizei)w[2], &length, &size, &type, (GLchar *)(out + 12));
		memcpy(out, &length, 4);
		memcpy(out + 4, &size, 4);
		memcpy(out + 8, &type, 4);
		break;
	}
	case GSI_GPU_GL_GET_ATTACHED_SHADERS: {
		NEED(3);
		const uint32_t most = w[1] < 64 ? w[1] : 64;
		uint32_t *out = (uint32_t *)answer(c, w[2], 4 + 4 * (size_t)most);
		if (out == nullptr) {
			return false;
		}
		GLsizei count = 0;
		GLuint got[64];
		glGetAttachedShaders(program(c, w[0]), (GLsizei)most, &count, got);
		out[0] = (uint32_t)count;
		for (GLsizei i = 0; i < count; i++) {
			auto it = c->shader_of.find(got[i]);
			out[1 + i] = it != c->shader_of.end() ? it->second : 0;
		}
		break;
	}
	case GSI_GPU_GL_GET_UNIFORM_FV:
	case GSI_GPU_GL_GET_UNIFORM_IV: {
		NEED(3);
		uint8_t *out = answer(c, w[2], 64);
		if (out == nullptr) {
			return false;
		}
		memset(out, 0, 64);
		if (op == GSI_GPU_GL_GET_UNIFORM_FV) {
			glGetUniformfv(program(c, w[0]), (GLint)w[1], (GLfloat *)out);
		} else {
			glGetUniformiv(program(c, w[0]), (GLint)w[1], (GLint *)out);
		}
		break;
	}
	case GSI_GPU_GL_GET_ERROR: {
		NEED(1);
		GLenum *out = (GLenum *)answer(c, w[0], 4);
		if (out == nullptr) {
			return false;
		}
		*out = glGetError();
		break;
	}
	default:
		say("context %u: command %u unknown\n", c->slot, op);
		return false;
	}
#undef NEED
	return true;
}

/* the batch: the first error of the driver's meanwhile in out[0], the commands done in out[1] */
void
run(Context *c)
{
	const uint64_t t0 = now_ns();
	uint32_t at = 0, done = 0;
	GLenum first_error = GL_NO_ERROR;
	while (at + sizeof(gsi_gpu_gl_cmd) <= c->bytes) {
		gsi_gpu_gl_cmd h;
		memcpy(&h, c->span + at, sizeof(h));
		if (h.bytes < sizeof(gsi_gpu_gl_cmd) || h.bytes % 8 || h.bytes > c->bytes - at) {
			say("context %u: a command of %u bytes at %u of %u: the batch stops\n", c->slot, h.bytes, at, c->bytes);
			break;
		}
		if (!run_one(c, h.op, c->span + at, h.bytes)) {
			say("context %u: command %u (%s) of %u bytes malformed: the batch stops\n", c->slot, h.op, op_name(h.op),
			    h.bytes);
			break;
		}
		/* (the driver's errors only where they are looked for: each glGetError costs) */
		if (c->errors_said < 32 && (h.op == GSI_GPU_GL_LINK_PROGRAM || h.op == GSI_GPU_GL_TEX_IMAGE_2D ||
		    h.op == GSI_GPU_GL_DRAW_ELEMENTS || h.op == GSI_GPU_GL_DRAW_ARRAYS || h.op == GSI_GPU_GL_FRAMEBUFFER_TEXTURE_2D)) {
			const GLenum e = glGetError();
			if (e != GL_NO_ERROR) {
				c->errors_said++;
				say("context %u: error %#x after command %u (%s)\n", c->slot, e, h.op, op_name(h.op));
				if (first_error == GL_NO_ERROR) {
					first_error = e;
				}
			}
		}
		at += h.bytes;
		done++;
	}
	c->out[0] = first_error;
	c->out[1] = done;
	c->runs++;
	c->commands += done;
	c->run_ns += now_ns() - t0;
	if ((c->runs & (c->runs - 1)) == 0 && c->runs >= 64) {
		say("context %u: %llu runs, %llu commands, %llu draws, %llu MB uploaded, %llu MB read back; %llu us a run, "
		    "%llu fences of %llu us, a call %llu us from its coming to its answer\n",
		    c->slot, (unsigned long long)c->runs, (unsigned long long)c->commands, (unsigned long long)c->draws,
		    (unsigned long long)(c->uploaded >> 20), (unsigned long long)(c->read_back >> 20),
		    (unsigned long long)(c->run_ns / c->runs / 1000), (unsigned long long)c->fences,
		    (unsigned long long)(c->fences ? c->fence_ns / c->fences / 1000 : 0),
		    (unsigned long long)(c->calls ? c->call_ns / c->calls / 1000 : 0));
	}
}

/*
 * --- the window server's frames, held by the GPU (gsi_gles.h's SURFACE)
 * -----------------------------------------------
 *
 * A buffer of Android's for each (AHardwareBuffer: memory the GPU draws into and the display's composer reads as it
 * is), an EGLImage of it that a texture of any context is made of, and the buffer given darwin-sfshow -- the layer on
 * SurfaceFlinger, which is given it again for each frame of it the display shows.
 */
struct Held {
	uint32_t width, height;
	AHardwareBuffer *buffer;
	EGLImageKHR image;
	uint64_t client;                /* the kernel's client whose context made it (SURFACE_TEXTURE: its own only) */
	int pid;                        /* its process */
};
std::mutex held_mu;
std::unordered_map<uint32_t, Held> held;               /* by the IOSurface's number */
PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_native_client_buffer;
PFNEGLCREATEIMAGEKHRPROC create_image;
PFNEGLDESTROYIMAGEKHRPROC destroy_image;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture;
unsigned held_said;

/*
 * A process's last context has gone: the buffers made for its surfaces go too, a screen's picture each. (A texture made of
 * one, and darwin-sfshow, have holds of their own.)
 */
void
let_held_go(int pid)
{
	{
		std::lock_guard<std::mutex> g(mu);
		for (const Context *c : spans) {
			if (c != nullptr && c->pid == pid) {
				return;
			}
		}
	}
	std::lock_guard<std::mutex> g(held_mu);
	unsigned n = 0;
	for (auto it = held.begin(); it != held.end();) {
		if (it->second.pid != pid) {
			++it;
			continue;
		}
		if (destroy_image != nullptr) {
			destroy_image(display, it->second.image);
		}
		AHardwareBuffer_release(it->second.buffer);
		it = held.erase(it);
		n++;
	}
	if (n != 0) {
		say("the buffers of %u surfaces of process %d let go\n", n, pid);
	}
}

/* (the context's thread) the bound texture -- c->surface[0], the caller's name -- made the picture of the surface */
int32_t
hold(Context *c)
{
	const uint32_t name = c->surface[0], surface = c->surface[1], width = c->surface[2], height = c->surface[3];

	if (get_native_client_buffer == nullptr || create_image == nullptr || image_target_texture == nullptr ||
	    fcntl(GSI_GPU_GPUD_SFSHOW_FD, F_GETFD) < 0) {
		return kUnsupported;            /* (or no layer to give the buffers to) */
	}
	if (name == 0 || width == 0 || height == 0 || width > 16384 || height > 16384) {
		return kBadArgument;
	}
	Held h = {};
	bool made = false;
	{
		std::lock_guard<std::mutex> g(held_mu);
		auto it = held.find(surface);
		if (it != held.end() && it->second.width == width && it->second.height == height) {
			h = it->second;
		} else if (it != held.end()) {
			/* (a surface of that number again, another size: the old one gone) */
			if (it->second.image != EGL_NO_IMAGE_KHR) {
				destroy_image(display, it->second.image);
			}
			AHardwareBuffer_release(it->second.buffer);
			held.erase(it);
		}
	}
	if (h.buffer == nullptr) {
		AHardwareBuffer_Desc d = {};
		d.width = width;
		d.height = height;
		d.layers = 1;
		d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
		d.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
		    AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
		int r = AHardwareBuffer_allocate(&d, &h.buffer);
		if (r != 0) {
			say("surface %u: no buffer of %ux%u (AHardwareBuffer_allocate: %d)\n", surface, width, height, r);
			return kNoMemory;
		}
		const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
		h.image = create_image(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
		    get_native_client_buffer(h.buffer), attrs);
		if (h.image == EGL_NO_IMAGE_KHR) {
			say("surface %u: no EGLImage of its buffer: %#x\n", surface, eglGetError());
			AHardwareBuffer_release(h.buffer);
			return kNoResources;
		}
		h.width = width;
		h.height = height;
		h.client = c->client;
		h.pid = c->pid;
		made = true;
	}
	/* (an error of the batch's that was not looked for: the caller's, not this one's) */
	const GLenum before = glGetError();
	if (before != GL_NO_ERROR && c->out[0] == GL_NO_ERROR) {
		c->out[0] = before;
	}
	GLint bound = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glBindTexture(GL_TEXTURE_2D, texture(c, name));
	image_target_texture(GL_TEXTURE_2D, (GLeglImageOES)h.image);
	const GLenum e = glGetError();
	glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
	if (e != GL_NO_ERROR) {
		say("surface %u: a texture of its buffer: %#x\n", surface, e);
		if (made) {
			destroy_image(display, h.image);
			AHardwareBuffer_release(h.buffer);
		}
		return kNoResources;
	}
	if (made) {
		/* (the layer is given it before any frame of it: the window server has yet to draw one) */
		gsi_gpu_gles_buffer b = { GSI_GPU_GLES_CLIENT, surface, width, height };
		bool sent = false;
		if (send(GSI_GPU_GPUD_SFSHOW_FD, &b, sizeof(b), MSG_NOSIGNAL) == (ssize_t)sizeof(b)) {
			sent = AHardwareBuffer_sendHandleToUnixSocket(h.buffer, GSI_GPU_GPUD_SFSHOW_FD) == 0;
		}
		if (!sent) {
			say("surface %u: its buffer not given to darwin-sfshow: %s\n", surface, strerror(errno));
			destroy_image(display, h.image);
			AHardwareBuffer_release(h.buffer);
			return kNotReady;
		}
		std::lock_guard<std::mutex> g(held_mu);
		held[surface] = h;
		c->holds = true;
		if (held_said++ < 16) {
			say("surface %u (%ux%u) is held here, in a buffer of Android's the layer shows as it is\n", surface, width,
			    height);
		}
	}
	c->holds = true;
	return kSuccess;
}

/*
 * (the context's thread, after a batch) What it has drawn is to be on a buffer the layer shows only once the GPU has
 * done: a fence of the driver's after it (EGL_ANDROID_native_fence_sync), handed to darwin-sfshow -- a
 * gsi_gpu_gles_buffer of surface 0 with the fence's descriptor -- which has SurfaceFlinger wait for it before it shows
 * the buffer. The frame's batch is run before the window server hands the frame to the display, so the fence is there
 * before the frame; the last one is waited for (the GPU does a context's work in order).
 */
PFNEGLCREATESYNCKHRPROC create_sync;
PFNEGLDESTROYSYNCKHRPROC destroy_sync;
PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence;
unsigned fences_said, refused_said;

/*
 * (the context's thread: GSI_GPU_GL_SURFACE_TEXTURE) The texture made the buffer of a surface this client's context
 * made one of before (SURFACE). Another's, or none: nothing (the library asks only of those it has made, and keeps
 * them).
 */
bool
held_texture(Context *c, uint32_t name, uint32_t surface)
{
	Held h = {};
	{
		std::lock_guard<std::mutex> g(held_mu);
		auto it = held.find(surface);
		if (it != held.end() && it->second.client == c->client) {
			h = it->second;
		}
	}
	if (h.buffer == nullptr || name == 0 || image_target_texture == nullptr) {
		if (refused_said++ < 8) {
			say("context %u: texture %u is not made surface %u's buffer: not one of its client's\n", c->slot, name,
			    surface);
		}
		return false;
	}
	GLint bound = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glBindTexture(GL_TEXTURE_2D, texture(c, name));
	image_target_texture(GL_TEXTURE_2D, (GLeglImageOES)h.image);
	glBindTexture(GL_TEXTURE_2D, (GLuint)bound);
	c->holds = true;
	return true;
}

/* a word of surface 0 to darwin-sfshow: a fence (with its descriptor, or -1: none), or that one is coming (width) */
bool
fence_word(int fd, uint32_t width)
{
	gsi_gpu_gles_buffer b = { GSI_GPU_GLES_CLIENT, 0, width, 0 };
	struct iovec io = { &b, sizeof(b) };
	union {
		struct cmsghdr h;
		char room[CMSG_SPACE(sizeof(int))];
	} control = {};
	struct msghdr m = {};
	m.msg_iov = &io;
	m.msg_iovlen = 1;
	if (fd >= 0) {
		m.msg_control = control.room;
		m.msg_controllen = sizeof(control.room);
		struct cmsghdr *h = CMSG_FIRSTHDR(&m);
		h->cmsg_level = SOL_SOCKET;
		h->cmsg_type = SCM_RIGHTS;
		h->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(h), &fd, sizeof(int));
	}
	return sendmsg(GSI_GPU_GPUD_SFSHOW_FD, &m, MSG_NOSIGNAL) == (ssize_t)sizeof(b);
}

/*
 * (the context's thread, after a batch, before its answer) Whether the batch drew where a frame may be shown: then
 * darwin-sfshow is told a fence is coming (frame_fence(), after the answer), which a frame it shows waits for -- the
 * window server is not held up by the driver's making it (1.4 ms on the Galaxy M21's Mali, every other batch).
 */
bool
fence_coming(Context *c)
{
	if (!c->holds || !c->drew) {
		return false;
	}
	c->drew = false;
	if (!fence_word(-1, GSI_GPU_GLES_FENCE_COMING)) {
		glFinish();             /* (no darwin-sfshow to tell: done before the answer) */
		return false;
	}
	return true;
}

/* (after fence_coming()) the fence, to darwin-sfshow; where the driver makes none, the batch waited for and no fence */
void
frame_fence(Context *c)
{
	const uint64_t t0 = now_ns();
	int fd = -1;
	if (create_sync != nullptr && dup_fence != nullptr) {
		const EGLint attrs[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE };
		EGLSyncKHR sync = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
		if (sync != EGL_NO_SYNC_KHR) {
			glFlush();              /* (the fence is made at the flush) */
			fd = dup_fence(display, sync);
			destroy_sync(display, sync);
		}
	}
	if (fd < 0) {
		glFinish();             /* (no fence to be had: done before the frame goes on) */
	}
	if (!fence_word(fd, 0) && fences_said++ < 4) {
		say("a fence not given to darwin-sfshow: %s\n", strerror(errno));
	}
	if (fd >= 0) {
		close(fd);
	}
	c->fences++;
	c->fence_ns += now_ns() - t0;
}

void *
context_main(void *arg)
{
	Context *c = static_cast<Context *>(arg);
	std::unique_lock<std::mutex> g(c->m);
	for (;;) {
		c->cv.wait(g, [c] { return c->job != Context::IDLE && !c->done; });
		switch (c->job) {
		case Context::CREATE:
			c->ret = make(c) ? kSuccess : kNoResources;
			break;
		case Context::RUN: {
			run(c);
			const bool fence = fence_coming(c);
			c->ret = kSuccess;
			c->done = true;
			c->cv.notify_all();
			if (fence) {
				/* (after the answer: the window server goes on meanwhile; darwin-sfshow waits for it) */
				g.unlock();
				frame_fence(c);
				g.lock();
			}
			continue;
		}
		case Context::SURFACE:
			run(c);
			if (fence_coming(c)) {
				frame_fence(c);
			}
			c->out[2] = (uint64_t)(uint32_t)hold(c);
			c->ret = kSuccess;
			break;
		case Context::STOP:
			unmake(c);
			c->ret = kSuccess;
			c->done = true;
			c->cv.notify_all();
			return nullptr;
		default:
			break;
		}
		c->done = true;
		c->cv.notify_all();
	}
}

/* a job for the context's thread, waited for */
int32_t
ask(Context *c, int job)
{
	std::unique_lock<std::mutex> g(c->m);
	c->job = (decltype(c->job))job;
	c->done = false;
	c->cv.notify_all();
	c->cv.wait(g, [c] { return c->done; });
	c->job = Context::IDLE;
	const int32_t r = c->ret;
	c->done = false;
	return r;
}

/* --- the channels -------------------------------------------------------------------------------------------- */

int32_t
upcall(int fd, uint32_t kind, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
	gsi_gpu_msg m = {};
	m.magic = GSI_GPU_MAGIC;
	m.op = GSI_GPU_UPCALL;
	m.selector = kind;
	m.nscalars = (uint16_t)nin;
	memcpy(m.a, in, nin * sizeof(uint64_t));
	if (send(fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m)) {
		return kNotReady;
	}
	gsi_gpu_msg r;
	if (recv(fd, &r, sizeof(r), 0) != (ssize_t)sizeof(r) || r.magic != GSI_GPU_MAGIC || r.op != GSI_GPU_UPRET) {
		say("upcall %u: no answer from the kernel\n", kind);
		return kNotReady;
	}
	if (out != nullptr) {
		memcpy(out, r.a, nout * sizeof(uint64_t));
	}
	return r.ret;
}

struct Client {
	uint64_t id;
	int pid;
	char name[64];
	Context *context;               /* one a client: the library opens a client for each */
	/* a call at a time: the context's thread has one job, and a close waits for the call before it */
	std::mutex calls;
};
std::map<uint64_t, std::shared_ptr<Client>> clients;    /* (mu) */

/* a context that has no thread (any more) let go: its window out of the task, its span the next one's */
void
drop(Context *c, int fd)
{
	const uint64_t in[1] = { 0 };
	(void)upcall(fd, GSI_GPU_UP_RELEASE, in, 1, nullptr, 0);
	/* (the span's pages back to the memfd's hole: what the next context finds there is zeros) */
	madvise(c->span, GSI_GPU_GLES_SPAN, MADV_REMOVE);
	std::lock_guard<std::mutex> g(mu);
	spans[c->slot] = nullptr;
	delete c;
}

void
destroy(Client *cl, int fd)
{
	Context *c = cl->context;
	if (c == nullptr) {
		return;
	}
	cl->context = nullptr;
	(void)ask(c, Context::STOP);
	pthread_join(c->thread, nullptr);
	say("context %u of %s (%d) gone: %llu runs, %llu draws, %llu MB uploaded, %llu MB read back\n", c->slot, cl->name,
	    cl->pid, (unsigned long long)c->runs, (unsigned long long)c->draws, (unsigned long long)(c->uploaded >> 20),
	    (unsigned long long)(c->read_back >> 20));
	drop(c, fd);
	let_held_go(cl->pid);
}

int32_t
create(Client *cl, int fd, const gsi_gpu_msg &m, gsi_gpu_msg &out)
{
	if (cl->context != nullptr) {
		return kBadArgument;
	}
	if (m.nscalars < 2 || (m.a[0] != 2 && m.a[0] != 3) || m.a[1] != GSI_GPU_GLES_VERSION) {
		say("%s (%d): a context of OpenGL ES %llu, wire %llu: refused\n", cl->name, cl->pid,
		    (unsigned long long)m.a[0], (unsigned long long)m.a[1]);
		return kUnsupported;
	}
	Context *c = new Context();
	c->client = cl->id;
	c->pid = cl->pid;
	c->version = (unsigned)m.a[0];
	{
		std::lock_guard<std::mutex> g(mu);
		unsigned i = 0;
		while (i < GSI_GPU_GLES_CONTEXTS && spans[i] != nullptr) {
			i++;
		}
		if (i == GSI_GPU_GLES_CONTEXTS) {
			delete c;
			say("%s (%d): no span left for a context\n", cl->name, cl->pid);
			return kNoMemory;
		}
		spans[i] = c;
		c->slot = i;
	}
	c->span = region + (uint64_t)c->slot * GSI_GPU_GLES_SPAN;
	/* the span into the task: a window of its size, the span over it, writable */
	uint64_t va = 0;
	const uint64_t rin[2] = { GSI_GPU_GLES_SPAN, 0x4000 };
	int32_t r = upcall(fd, GSI_GPU_UP_RESERVE, rin, 2, &va, 1);
	if (r == kSuccess) {
		const uint64_t min[4] = { va, (uint64_t)c->slot * GSI_GPU_GLES_SPAN, GSI_GPU_GLES_SPAN, GSI_GPU_MAP_WRITE };
		r = upcall(fd, GSI_GPU_UP_MAP, min, 4, nullptr, 0);
	}
	if (r != kSuccess) {
		say("%s (%d): its span not mapped into it: %#x\n", cl->name, cl->pid, r);
		drop(c, fd);
		return r;
	}
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 1024 * 1024);
	const int e = pthread_create(&c->thread, &attr, context_main, c);
	pthread_attr_destroy(&attr);
	if (e != 0) {
		say("%s (%d): no thread for its context: %s\n", cl->name, cl->pid, strerror(e));
		drop(c, fd);
		return kNoResources;
	}
	r = ask(c, Context::CREATE);
	if (r != kSuccess) {
		(void)ask(c, Context::STOP);
		pthread_join(c->thread, nullptr);
		drop(c, fd);
		return r;
	}
	cl->context = c;
	out.nscalars = 3;
	out.a[0] = c->slot + 1;
	out.a[1] = va;
	out.a[2] = GSI_GPU_GLES_SPAN;
	say("context %u: OpenGL ES %u for %s (%d), its span at %#llx\n", c->slot, c->version, cl->name, cl->pid,
	    (unsigned long long)va);
	return kSuccess;
}

void *
channel_main(void *arg)
{
	const int fd = (int)(intptr_t)arg;
	static uint8_t dummy;
	(void)dummy;
	uint8_t buf[sizeof(gsi_gpu_msg) + 256];
	for (;;) {
		const ssize_t n = recv(fd, buf, sizeof(buf), MSG_TRUNC);
		if (n == 0 || (n < 0 && errno != EINTR)) {
			return nullptr;         /* (the launcher went) */
		}
		if (n < (ssize_t)sizeof(gsi_gpu_msg)) {
			continue;
		}
		gsi_gpu_msg m;
		memcpy(&m, buf, sizeof(m));
		if (m.magic != GSI_GPU_MAGIC || m.nscalars > GSI_GPU_SCALARS) {
			continue;
		}
		gsi_gpu_msg out = {};
		out.magic = GSI_GPU_MAGIC;
		out.op = GSI_GPU_RETURN;
		out.client = m.client;
		switch (m.op) {
		case GSI_GPU_OPEN: {
			if (m.selector != GSI_GPU_GLES_CLIENT) {
				out.ret = kUnsupported;
				break;
			}
			auto cl = std::make_shared<Client>();
			cl->id = m.client;
			cl->pid = m.pid;
			const size_t len = m.bytes < 63 ? m.bytes : 63;
			snprintf(cl->name, sizeof(cl->name), "%.*s", (int)len, (const char *)(buf + sizeof(gsi_gpu_msg)));
			std::lock_guard<std::mutex> g(mu);
			clients[cl->id] = cl;
			out.ret = kSuccess;
			break;
		}
		case GSI_GPU_CLOSE: {
			std::shared_ptr<Client> cl;
			{
				std::lock_guard<std::mutex> g(mu);
				auto it = clients.find(m.client);
				if (it != clients.end()) {
					cl = it->second;
					clients.erase(it);
				}
			}
			if (cl != nullptr) {
				/* (a call that has it already finds its context gone, and lets go of it last) */
				std::lock_guard<std::mutex> g(cl->calls);
				destroy(cl.get(), fd);
			}
			out.ret = kSuccess;
			break;
		}
		case GSI_GPU_CALL: {
			std::shared_ptr<Client> cl;
			{
				std::lock_guard<std::mutex> g(mu);
				auto it = clients.find(m.client);
				if (it != clients.end()) {
					cl = it->second;
				}
			}
			if (cl == nullptr) {
				out.ret = kNotOpen;
				break;
			}
			std::lock_guard<std::mutex> one(cl->calls);
			switch (m.selector) {
			case GSI_GPU_GLES_CREATE:
				out.ret = create(cl.get(), fd, m, out);
				break;
			case GSI_GPU_GLES_RUN: {
				Context *c = cl->context;
				if (c == nullptr || m.nscalars < 2 || m.a[0] != c->slot + 1 || m.a[1] > GSI_GPU_GLES_REPLY) {
					out.ret = kBadArgument;
					break;
				}
				c->bytes = (uint32_t)m.a[1];
				const uint64_t t0 = now_ns();
				out.ret = ask(c, Context::RUN);
				c->calls++;
				c->call_ns += now_ns() - t0;
				out.nscalars = 2;
				out.a[0] = c->out[0];
				out.a[1] = c->out[1];
				break;
			}
			case GSI_GPU_GLES_DESTROY:
				destroy(cl.get(), fd);
				out.ret = kSuccess;
				break;
			case GSI_GPU_GLES_SURFACE: {
				/* (a[4], a[5]: the surface's own size, which the kernel puts there) */
				Context *c = cl->context;
				if (c == nullptr || m.nscalars < 6 || m.a[0] != c->slot + 1 || m.a[1] > GSI_GPU_GLES_REPLY ||
				    m.a[2] > UINT32_MAX || m.a[3] == 0 || m.a[3] > UINT32_MAX || m.a[4] > UINT32_MAX ||
				    m.a[5] > UINT32_MAX) {
					out.ret = kBadArgument;
					break;
				}
				c->bytes = (uint32_t)m.a[1];
				c->surface[0] = (uint32_t)m.a[2];
				c->surface[1] = (uint32_t)m.a[3];
				c->surface[2] = (uint32_t)m.a[4];
				c->surface[3] = (uint32_t)m.a[5];
				const uint64_t t0 = now_ns();
				out.ret = ask(c, Context::SURFACE);
				c->calls++;
				c->call_ns += now_ns() - t0;
				out.nscalars = 3;
				out.a[0] = c->out[0];
				out.a[1] = c->out[1];
				out.a[2] = c->out[2];
				break;
			}
			default:
				out.ret = kUnsupported;
				break;
			}
			break;
		}
		default:
			continue;
		}
		(void)send(fd, &out, sizeof(out), MSG_NOSIGNAL);
	}
}

} // namespace

/*
 * The phone's OpenGL ES, where there is one of version 3: EGL's display, a configuration, a context made and its
 * renderer read (then let go), the region made. The region's memfd, or -1 (said why).
 */
int
gles_start(int channels)
{
	display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLint major = 0, minor = 0;
	if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor)) {
		say("no EGL display: %#x\n", eglGetError());
		return -1;
	}
	const char *ext = eglQueryString(display, EGL_EXTENSIONS);
	surfaceless = ext != nullptr && strstr(ext, "EGL_KHR_surfaceless_context") != nullptr;
	/* (the window server's frames in buffers of Android's: EGL_ANDROID_get_native_client_buffer, EGL_KHR_image_base,
	 * EGL_ANDROID_image_native_buffer and GL_OES_EGL_image -- each of Android's drivers has them) */
	if (ext != nullptr && strstr(ext, "EGL_ANDROID_image_native_buffer") != nullptr) {
		get_native_client_buffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress(
			"eglGetNativeClientBufferANDROID");
		create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
		destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
		image_target_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	}
	if (ext != nullptr && strstr(ext, "EGL_ANDROID_native_fence_sync") != nullptr) {
		create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
		destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
		dup_fence = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
	}
	const EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
	EGLint n = 0;
	if (!eglChooseConfig(display, ca, &config, 1, &n) || n < 1) {
		say("no EGL configuration of OpenGL ES 3\n");
		return -1;
	}
	/* a first context: which driver, and that it makes one */
	{
		Context probe;
		probe.version = 3;
		probe.slot = 0;
		static uint8_t scratch[GSI_GPU_GLES_SPAN - GSI_GPU_GLES_REPLY];
		probe.span = scratch - GSI_GPU_GLES_REPLY;
		if (!make(&probe)) {
			return -1;
		}
		snprintf(renderer, sizeof(renderer), "%s, %s", (const char *)glGetString(GL_RENDERER),
		    (const char *)glGetString(GL_VERSION));
		unmake(&probe);
	}
	region_fd = memfd_create("darwin-gles", MFD_CLOEXEC);
	const uint64_t bytes = (uint64_t)GSI_GPU_GLES_CONTEXTS * GSI_GPU_GLES_SPAN;
	if (region_fd < 0 || ftruncate(region_fd, (off_t)bytes) != 0) {
		say("the region: %s\n", strerror(errno));
		return -1;
	}
	void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, region_fd, 0);
	if (p == MAP_FAILED) {
		say("the region: %s\n", strerror(errno));
		return -1;
	}
	region = static_cast<uint8_t *>(p);
	for (int i = 0; i < channels; i++) {
		pthread_t t;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_create(&t, &attr, channel_main, (void *)(intptr_t)(GSI_GPU_GPUD_CHANNEL_FD + i));
		pthread_attr_destroy(&attr);
	}
	say("the phone's OpenGL ES: %s (EGL %d.%d%s); %u contexts of %u MB\n", renderer, major, minor,
	    surfaceless ? ", no surface" : ", a pbuffer each", GSI_GPU_GLES_CONTEXTS, GSI_GPU_GLES_SPAN >> 20);
	return region_fd;
}

uint64_t
gles_region_bytes()
{
	return (uint64_t)GSI_GPU_GLES_CONTEXTS * GSI_GPU_GLES_SPAN;
}
