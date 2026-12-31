/*
 * Darwin GSI: darwin-gpud, the GPU's host: a process of Android's that has the phone's GPU and answers the kernel's
 * (osfmk/gsi/gsi_gpu.h says what each side says).
 *
 *   darwin-gpud RAM-FD RAM-PHYS RAM-BYTES CHANNELS PANEL-WIDTH PANEL-HEIGHT [SCANOUT-FD]
 *   darwin-gpud --try SCENES         whether Arcturus Engine can draw with this phone's Vulkan driver (vulkan.cpp)
 *
 * There are five ways to the GPU, a file each; here is which is taken. DARWIN_GPU (gsi/image/start.sh) asks for one:
 *
 *   arcturus   kgsl.cpp    an Adreno through kgsl, for Arcturus Engine
 *   mali       kbase.cpp   a Mali through kbase, the same way
 *   vulkan     vulkan.cpp  whatever GPU it is through the phone's Vulkan driver, for Arcturus Engine
 *   gles       gles.cpp    the phone's OpenGL ES, for CoreAnimation's own renderer of it
 *   reims      reims.cpp   reims-vgpu's device over the phone's Vulkan, and nothing where that is not to be had
 *
 * Unasked, or where the one asked for does not come about: reims-vgpu's if this gpud was built with it (build.sh,
 * REIMS=), and OpenGL ES after it. Licence: reims-vgpu's, GPL-2.0-or-later OR LGPL-3.0-or-later, which this was one file
 * with. It runs apart from the kernel, which has none of it.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gpud.h"
#include "gsi_gles.h"
#include "gsi_gpu.h"

static_assert(GSI_GPU_KIND_REIMS == 0, "gpud.h's default");

namespace {

void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		fprintf(stderr, "darwin-gpud: %s", line);
	}
}

/* until the launcher goes: its end of the setup socket closes */
void
wait_for_the_end()
{
	char c;
	while (recv(GSI_GPU_GPUD_SETUP_FD, &c, 1, 0) != 0 && errno == EINTR) {
	}
}

bool
wanted(const char *way)
{
	const char *want = getenv("DARWIN_GPU");
	return want != nullptr && strcmp(want, way) == 0;
}

} // namespace

void
gpud_tell(uint32_t op, uint64_t a0, uint64_t a1, int fd, uint64_t kind)
{
	gsi_gpu_msg m = {};
	m.magic = GSI_GPU_MAGIC;
	m.op = (uint16_t)op;
	m.a[0] = a0;
	m.a[1] = a1;
	m.a[2] = kind;
	struct iovec iov = { &m, sizeof(m) };
	union {
		struct cmsghdr h;
		char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct msghdr mh = {};
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&cm, 0, sizeof(cm));
		mh.msg_control = cm.buf;
		mh.msg_controllen = sizeof(cm.buf);
		struct cmsghdr *h = CMSG_FIRSTHDR(&mh);
		h->cmsg_level = SOL_SOCKET;
		h->cmsg_type = SCM_RIGHTS;
		h->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(h), &fd, sizeof(int));
	}
	if (sendmsg(GSI_GPU_GPUD_SETUP_FD, &mh, MSG_NOSIGNAL) != (ssize_t)sizeof(m)) {
		say("telling the launcher: %s\n", strerror(errno));
	}
}

[[noreturn]] void
gpud_gles_or_fail(int channels)
{
	const int fd = gles_start(channels);
	if (fd < 0) {
		gpud_tell(GSI_GPU_FAIL, 0, 0, -1);
		fflush(nullptr);
		_exit(1);
	}
	gpud_tell(GSI_GPU_HELLO, gles_region_bytes(), GSI_GPU_GLES_VERSION, fd, GSI_GPU_KIND_GLES);
	wait_for_the_end();
	fflush(nullptr);
	_exit(0);
}

int
main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "--try") == 0) {
		return vulkan_try(argv[2]);
	}
	if (argc != 7 && argc != 8) {
		fprintf(stderr, "usage: darwin-gpud RAM-FD RAM-PHYS RAM-BYTES CHANNELS PANEL-WIDTH PANEL-HEIGHT [SCANOUT-FD]\n"
		    "       darwin-gpud --try SCENES\n");
		return 2;
	}
	/* the display's memory (gsi_gpu.h): the GPU's for good where it is kgsl's or kbase's, else of no use here */
	const int scan_fd = argc == 8 ? atoi(argv[7]) : -1;
	const int ram_fd = atoi(argv[1]);
	const uint64_t ram_phys = strtoull(argv[2], nullptr, 0), ram_bytes = strtoull(argv[3], nullptr, 0);
	const int channels = atoi(argv[4]);

	void *ram = mmap(nullptr, ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
	if (ram == MAP_FAILED) {
		say("the machine's memory (%llu bytes): %s\n", (unsigned long long)ram_bytes, strerror(errno));
		gpud_tell(GSI_GPU_FAIL, 0, 0, -1);
		return 1;
	}
	/* where kgsl has the phone's Adreno and gpud's table the chip (kgsl.cpp); otherwise cascade to Vulkan 1.1+
	 * (Adreno 7xx/8xx/non-A635, Mali, PowerVR, Xclipse), and if neither is available, let MiniIOAccelerator fall
	 * back to ArcturusEngine's multi-threaded CPU Metal instead of forcing OpenGL ES. (hacki-oss-distributions) */
	if (wanted("arcturus")) {
		const int fd = kgsl_start(ram_fd, ram, ram_phys, ram_bytes, channels, scan_fd);

		if (fd >= 0) {
			gpud_tell(GSI_GPU_HELLO, 16384, GSI_GPU_KGSL_VERSION, fd, GSI_GPU_KIND_KGSL);
			wait_for_the_end();
			kgsl_end();
			fflush(nullptr);
			_exit(0);
		}
		say("the phone's Adreno through kgsl is not to be had; trying Vulkan\n");
		uint64_t region_size = 0;
		const int vfd = vulkan_start(channels, &region_size);
		if (vfd >= 0) {
			gpud_tell(GSI_GPU_HELLO, region_size, GSI_GPU_VULKAN_VERSION, vfd, GSI_GPU_KIND_VULKAN);
			wait_for_the_end();
			fflush(nullptr);
			_exit(0);
		}
		say("Vulkan unavailable under arcturus fallback; letting ArcturusEngine use CPU Metal\n");
		if (!wanted("gles") && getenv("DARWIN_GPU_ALLOW_GLES") == nullptr) {
			gpud_tell(GSI_GPU_FAIL, 0, 0, -1);
			fflush(nullptr);
			_exit(0);
		}
	}
	/* the region the memory of the GPU's and every process's, the job chains the kernel's (kbase.cpp) */
	if (wanted("mali")) {
		uint64_t region_size = 0;
		const int fd = kbase_start(ram, ram_phys, ram_bytes, channels, scan_fd, &region_size);

		if (fd >= 0) {
			gpud_tell(GSI_GPU_HELLO, region_size, GSI_GPU_KBASE_VERSION, fd, GSI_GPU_KIND_KBASE);
			wait_for_the_end();
			kbase_end();
			fflush(nullptr);
			_exit(0);
		}
		say("the phone's Mali through kbase is not to be had\n");
	}
	if (scan_fd >= 0) {
		close(scan_fd);
	}
	/* each process's streams of Arcturus Engine's played on a device of its own (vulkan.cpp) */
	if (wanted("vulkan")) {
		uint64_t region_size = 0;
		const int fd = vulkan_start(channels, &region_size);

		if (fd >= 0) {
			gpud_tell(GSI_GPU_HELLO, region_size, GSI_GPU_VULKAN_VERSION, fd, GSI_GPU_KIND_VULKAN);
			wait_for_the_end();
			fflush(nullptr);
			_exit(0);
		}
		say("Arcturus Engine cannot draw with the phone's Vulkan driver\n");
	}
	if (wanted("gles")) {
		gpud_gles_or_fail(channels);
	}
#if DARWIN_GPUD_REIMS
	return reims_run(ram_fd, ram, ram_phys, ram_bytes, channels, (unsigned)strtoul(argv[5], nullptr, 0),
	           (unsigned)strtoul(argv[6], nullptr, 0));
#else
	if (wanted("reims")) {
		say("built without reims-vgpu: no GPU\n");
		gpud_tell(GSI_GPU_FAIL, 0, 0, -1);
		return 1;
	}
	say("built without reims-vgpu: the phone's OpenGL ES, for CoreAnimation's renderer of it\n");
	gpud_gles_or_fail(channels);
#endif
}
