/*
 * Darwin GSI: OpenGL ES through darwin-gpud (GSI_GPU_KIND_GLES, gsi_gpu.h), for a phone whose Vulkan driver is below
 * what metal2vulkan asks (a Bifrost Mali's: Vulkan 1.1, no 64-bit integers, no descriptor indexing) and whose kernel
 * has no kgsl. CoreAnimation's window server then draws with its OpenGL ES renderer (CA::OGL::GLESContext), which
 * iOS 27 still has, behind EAGLContext: the window server's libdarwin-gl.dylib (userland/userland/src/eagl.c) puts
 * itself there, and the OpenGL ES library under it (gl_gpud.c) writes each call down as a command. The commands go to
 * gpud in batches, which carries them out on the phone's own OpenGL ES driver (gsi/gpud/gles.cpp), in a context
 * of its own for each of the window server's.
 *
 * A context is a client of the accelerator (IOServiceOpen of IOAcceleratorES, type GSI_GPU_GLES_CLIENT). Its calls go
 * to gpud whole (GsiGpu.cpp). gpud gives the context a span of its region, GSI_GPU_GLES_SPAN bytes, mapped into the
 * calling task at its creation: the commands are written at its start, what gpud answers (a string, a number, pixels)
 * is put from GSI_GPU_GLES_REPLY on. No pointer crosses: what a call reads from the caller's memory (pixels, vertices,
 * a shader's text) is in the command, after its numbers.
 *
 * The objects' names are the caller's: the library hands them out itself (glGenTextures needs no answer), and gpud
 * keeps which of the driver's each stands for. A sync object is a number of the caller's the same way.
 */
#ifndef _GSI_GLES_H_
#define _GSI_GLES_H_

#include <stdint.h>

#define GSI_GPU_GLES_CLIENT     0x48474c53u     /* 'HGLS': the client type of a context */
#define GSI_GPU_GLES_SPAN       (32u << 20)     /* a context's span of the region */
#define GSI_GPU_GLES_REPLY      (20u << 20)     /* where in it the answers go; the commands are before */
#define GSI_GPU_GLES_CONTEXTS   6               /* at most, at once: the region is as many spans */
#define GSI_GPU_GLES_VERSION    1

/*
 * The calls (IOConnectCallScalarMethod's selector):
 *
 *   CREATE   a[0] OpenGL ES's major version (2 or 3), a[1] GSI_GPU_GLES_VERSION. Out: a[0] the context, a[1] its span's
 *            address in the task, a[2] the span's bytes; at GSI_GPU_GLES_REPLY the driver's strings, each ended by a 0:
 *            vendor, renderer, version, the shading language's version, extensions.
 *   RUN      a[0] the context, a[1] the commands' bytes, from the span's start. Out: a[0] the driver's first error
 *            meanwhile (glGetError, 0: none), a[1] the commands carried out.
 *   DESTROY  a[0] the context.
 *   SURFACE  a[0] the context, a[1] the bytes of commands in its span (as RUN's), a[2] a texture's name (the
 *            caller's), a[3] an IOSurface's number; the kernel puts its width and height in a[4], a[5]: the commands
 *            run, then the texture made the picture of that surface -- one the window server draws its frames for the
 *            display into, else the kernel refuses (kIOReturnUnsupported) and nothing is run -- held by the GPU alone,
 *            in a buffer of Android's (an AHardwareBuffer) that the layer on SurfaceFlinger is given as it is
 *            (darwin-sfshow): the frame is neither read back nor copied. The surface's own memory is then not the
 *            picture: the kernel's display driver knows (GsiGpu.cpp marks the surface) and has the layer show the
 *            buffer. The same surface again: the same buffer. Out: a[0], a[1] as RUN's, a[2] 0 if the texture is the
 *            surface's buffer now, or why not (an IOReturn).
 */
enum {
	GSI_GPU_GLES_CREATE = 1,
	GSI_GPU_GLES_RUN = 2,
	GSI_GPU_GLES_DESTROY = 3,
	GSI_GPU_GLES_SURFACE = 4,
};

/*
 * gpud to darwin-sfshow (gsi/daemons/sfshow/sfshow.h's SFSHOW_GPU_FD; the launcher made the socket between them): a buffer
 * of a surface's, this, then the buffer itself (AHardwareBuffer_sendHandleToUnixSocket); or, surface 0, the GPU's
 * fence after a batch that drew (its descriptor with this, SCM_RIGHTS; none if the driver made none and the batch was
 * waited for instead): what is drawn is done once it signals, and SurfaceFlinger waits for it before it shows a frame.
 * The fence is made after the batch is answered: before the answer, surface 0 and width GSI_GPU_GLES_FENCE_COMING says
 * that one is on its way, which a frame then waits for.
 */
#define GSI_GPU_GLES_FENCE_COMING 1
struct gsi_gpu_gles_buffer {
	uint32_t        magic;          /* GSI_GPU_GLES_CLIENT */
	uint32_t        surface;        /* the IOSurface's number */
	uint32_t        width, height;
};

/* a command: its header, then 32-bit words (its numbers), then its bytes; each command a multiple of 8 bytes */
struct gsi_gpu_gl_cmd {
	uint32_t        op;             /* GSI_GPU_GL_* */
	uint32_t        bytes;          /* the whole command's, the header with it */
};

/*
 * The commands, by what follows the header: the words in the order of the function's arguments (names the caller's,
 * floats as their bits), then, for some, bytes. A command that answers has the offset its answer goes to, from the
 * span's start, as its last word; the library runs the batch at once after it.
 */
enum {
	GSI_GPU_GL_ACTIVE_TEXTURE = 1,  /* texture */
	GSI_GPU_GL_BIND_TEXTURE,        /* target, texture */
	GSI_GPU_GL_BLEND_FUNC,          /* sfactor, dfactor */
	GSI_GPU_GL_BLEND_FUNC_SEPARATE, /* srcRGB, dstRGB, srcAlpha, dstAlpha */
	GSI_GPU_GL_BLEND_EQUATION,      /* mode */
	GSI_GPU_GL_CLEAR,               /* mask */
	GSI_GPU_GL_CLEAR_COLOR,         /* r, g, b, a */
	GSI_GPU_GL_CLEAR_STENCIL,       /* s */
	GSI_GPU_GL_COPY_TEX_SUB_IMAGE_2D, /* target, level, xoffset, yoffset, x, y, width, height */
	GSI_GPU_GL_DELETE_TEXTURES,     /* n, textures... */
	GSI_GPU_GL_DISABLE,             /* cap */
	GSI_GPU_GL_ENABLE,              /* cap */
	GSI_GPU_GL_DISABLE_VERTEX_ATTRIB_ARRAY, /* index */
	GSI_GPU_GL_ENABLE_VERTEX_ATTRIB_ARRAY,  /* index */
	/*
	 * mode, first, count, arrays; then `arrays` of struct gsi_gpu_gl_array; then the vertices' bytes. The vertices
	 * are those from `first` to first + count, each array's packed (no stride).
	 */
	GSI_GPU_GL_DRAW_ARRAYS,
	/*
	 * mode, count, type, arrays; then struct gsi_gpu_gl_array..., then the indices (count of type, made to count from the
	 * lowest index used, 0), then the vertices' bytes from that lowest index to the highest
	 */
	GSI_GPU_GL_DRAW_ELEMENTS,
	GSI_GPU_GL_FINISH,
	GSI_GPU_GL_FLUSH,
	GSI_GPU_GL_GEN_TEXTURES,        /* n, textures... (the caller's names: the driver's are made now) */
	GSI_GPU_GL_SCISSOR,             /* x, y, width, height */
	/* target, level, internalformat, width, height, border, format, type, has-pixels; the pixels, rows packed */
	GSI_GPU_GL_TEX_IMAGE_2D,
	GSI_GPU_GL_TEX_PARAMETER_I,     /* target, pname, param */
	GSI_GPU_GL_TEX_PARAMETER_F,     /* target, pname, param */
	/* target, level, xoffset, yoffset, width, height, format, type; the pixels, rows packed */
	GSI_GPU_GL_TEX_SUB_IMAGE_2D,
	GSI_GPU_GL_VIEWPORT,            /* x, y, width, height */
	/* target, level, internalformat, width, height, border, imageSize; the data */
	GSI_GPU_GL_COMPRESSED_TEX_IMAGE_2D,
	GSI_GPU_GL_CREATE_SHADER,       /* type, the caller's name */
	GSI_GPU_GL_SHADER_SOURCE,       /* shader, length; the text */
	GSI_GPU_GL_COMPILE_SHADER,      /* shader */
	GSI_GPU_GL_CREATE_PROGRAM,      /* the caller's name */
	GSI_GPU_GL_ATTACH_SHADER,       /* program, shader */
	GSI_GPU_GL_LINK_PROGRAM,        /* program */
	GSI_GPU_GL_USE_PROGRAM,         /* program */
	GSI_GPU_GL_DELETE_PROGRAM,      /* program */
	GSI_GPU_GL_DELETE_SHADER,       /* shader */
	GSI_GPU_GL_UNIFORM_1F,          /* location, v0 */
	GSI_GPU_GL_UNIFORM_2F,          /* location, v0, v1 */
	GSI_GPU_GL_UNIFORM_4F,          /* location, v0, v1, v2, v3 */
	GSI_GPU_GL_UNIFORM_1I,          /* location, v0 */
	GSI_GPU_GL_UNIFORM_FV,          /* location, components (1 to 4), count; the floats */
	GSI_GPU_GL_UNIFORM_MATRIX_FV,   /* location, columns (2 to 4), count, transpose; the floats */
	GSI_GPU_GL_BIND_ATTRIB_LOCATION, /* program, index, length; the name */
	GSI_GPU_GL_BIND_FRAMEBUFFER,    /* target, framebuffer */
	GSI_GPU_GL_DELETE_FRAMEBUFFERS, /* n, framebuffers... */
	GSI_GPU_GL_GEN_FRAMEBUFFERS,    /* n, framebuffers... */
	GSI_GPU_GL_FRAMEBUFFER_TEXTURE_2D, /* target, attachment, textarget, texture, level */
	GSI_GPU_GL_GENERATE_MIPMAP,     /* target */
	GSI_GPU_GL_FENCE_SYNC,          /* the caller's sync */
	GSI_GPU_GL_DELETE_SYNC,         /* sync */
	GSI_GPU_GL_BLIT_FRAMEBUFFER,    /* srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter */
	GSI_GPU_GL_UNIFORM_1IV,         /* location, count; the ints */
	GSI_GPU_GL_COLOR_MASK,          /* r, g, b, a */
	GSI_GPU_GL_STENCIL_FUNC,        /* func, ref, mask */
	GSI_GPU_GL_STENCIL_OP,          /* fail, zfail, zpass */
	GSI_GPU_GL_STENCIL_MASK,        /* mask */
	GSI_GPU_GL_DEPTH_MASK,          /* flag */
	GSI_GPU_GL_DEPTH_FUNC,          /* func */
	GSI_GPU_GL_LINE_WIDTH,          /* width */
	GSI_GPU_GL_HINT,                /* target, mode */
	GSI_GPU_GL_INVALIDATE_FRAMEBUFFER, /* target, n, attachments... */
	/*
	 * texture, surface: the texture made the buffer of a surface SURFACE has already made one of, for this client
	 * (gpud knows the surface held and by whom) -- as SURFACE again, without a call of its own: the window server
	 * attaches its frame's surface to a new texture every frame
	 */
	GSI_GPU_GL_SURFACE_TEXTURE,

	/* those that answer: their offset last */
	GSI_GPU_GL_GET_UNIFORM_LOCATION = 100,  /* program, length, at; the name -> GLint */
	GSI_GPU_GL_GET_INTEGERV,        /* pname, at -> 16 GLint */
	GSI_GPU_GL_GET_FLOATV,          /* pname, at -> 16 GLfloat */
	GSI_GPU_GL_GET_SHADERIV,        /* shader, pname, at -> GLint */
	GSI_GPU_GL_GET_PROGRAMIV,       /* program, pname, at -> GLint */
	GSI_GPU_GL_GET_SHADER_INFO_LOG, /* shader, bufSize, at -> GLsizei length, then the text */
	GSI_GPU_GL_GET_PROGRAM_INFO_LOG, /* program, bufSize, at -> GLsizei length, then the text */
	GSI_GPU_GL_READ_PIXELS,         /* x, y, width, height, format, type, at -> the pixels, rows packed */
	GSI_GPU_GL_CLIENT_WAIT_SYNC,    /* sync, flags, timeout (low, high), at -> GLenum */
	GSI_GPU_GL_IS_ENABLED,          /* cap, at -> GLint */
	GSI_GPU_GL_IS_PROGRAM,          /* program, at -> GLint */
	GSI_GPU_GL_IS_TEXTURE,          /* texture, at -> GLint */
	GSI_GPU_GL_GET_TEX_PARAMETER_IV, /* target, pname, at -> 4 GLint */
	GSI_GPU_GL_GET_TEX_LEVEL_PARAMETER_IV,  /* target, level, pname, at -> GLint */
	GSI_GPU_GL_GET_FRAMEBUFFER_ATTACHMENT_PARAMETER_IV, /* target, attachment, pname, at -> GLint (a name: the caller's) */
	GSI_GPU_GL_GET_VERTEX_ATTRIB_IV, /* index, pname, at -> 4 GLint */
	GSI_GPU_GL_GET_ACTIVE_UNIFORM,  /* program, index, bufSize, at -> GLsizei length, GLint size, GLenum type, the name */
	GSI_GPU_GL_GET_ATTACHED_SHADERS, /* program, maxCount, at -> GLsizei count, the shaders (the caller's) */
	GSI_GPU_GL_GET_UNIFORM_FV,      /* program, location, at -> 16 GLfloat */
	GSI_GPU_GL_GET_UNIFORM_IV,      /* program, location, at -> 16 GLint */
	GSI_GPU_GL_GET_ERROR,           /* at -> GLenum */
};

/* an array of vertices in a draw */
struct gsi_gpu_gl_array {
	uint32_t        index;          /* the attribute */
	uint32_t        size;           /* components */
	uint32_t        type;
	uint32_t        normalized;
	uint32_t        offset;         /* its bytes, from the command's start */
	uint32_t        reserved;
};

#endif /* _GSI_GLES_H_ */
