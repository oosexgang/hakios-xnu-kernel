/*
 * Darwin arch/um: the cameras of the phone the kernel runs on, which Android drives (osfmk/um/um_camera.h).
 *
 * /dev/darwin-camera as on a phone of its own (bsd/dev/board/camera_darwin.c, sys/board/uapi/camera.h): Darwin's capture device
 * (components/camera/src/camera_device.c, in mediaserverd) reads frames from it -- each read the newest one it has not
 * had, its header then its bytes, waited for up to 3 s (15 s while a camera starts: then EAGAIN) -- and asks for the
 * other camera by writing DARWIN_CAMERA_SENSOR. Here the frames are darwin-camerad's (gsi/daemons/camerad): a read asks it
 * for the camera wanted (UMC_START) when that is not the one running, and the frames come as pictures Android's camera
 * made, NV12 in the memfd the launcher gave both (the device tree's /um-camera: "fd" the socket, "mem-fd" the memfd),
 * which this driver maps read only. A picture is copied from there into a buffer of the kernel's, and given from that:
 * copyout's source must be the kernel's own memory (copy_validate panics on any other address, and the memfd is mapped
 * where Linux puts it), and the copy is where a picture written over while it was taken is seen -- its place's two
 * sequence numbers differ afterwards -- and another taken instead. A frame is format 2 (DARWIN_CAMERA_NV12):
 * its exposure is told in microseconds (line_ns 1000) and its gain as Android's sensitivity (gain_unity 100, ISO);
 * the exposure and focus commands are taken and nothing comes of them -- Android's auto exposure and focus run as they
 * do for its own camera app.
 *
 * The last close stops the camera (UMC_STOP). Messages from darwin-camerad are read whenever a reader looks: no thread
 * of its own and no interrupt -- a reader waiting for a frame looks every 4 ms.
 *
 * Without /um-camera (no darwin-camerad) there is no /dev/darwin-camera, and Darwin has no camera, as on a phone
 * without one. While darwin-camerad has found none (Android's camera provider comes up late, or came back after a
 * crash without them), a read waits and then answers EAGAIN, "not yet": it keeps looking and says when it finds them.
 * Only darwin-camerad gone is EIO, which camera_device.c takes for a fault for good.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <string.h>
#include <sys/board/uapi/camera.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "../../../osfmk/um/um_camera.h"

extern long um_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern void delay(int usec);
void darwin_um_camera_init(void);

/* Linux's */
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_mmap                222
#define LNX_PROT_READ           1
#define LNX_MAP_SHARED          1
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

#define WAIT_MS                 3000            /* a camera running: no frame for this long, EAGAIN */
#define START_MS                15000           /* ... starting (Android's open takes a second or so; its first, more) */
#define LOOK_US                 4000
#define STOP_TRIES              50              /* a stop there was no room for is said again, LOOK_US later, so often */

static LCK_GRP_DECLARE(umc_lck_grp, "um-camera");
static LCK_MTX_DECLARE(umc_lock, &umc_lck_grp);
static LCK_MTX_DECLARE(umc_read_lock, &umc_lck_grp);    /* one reader at a time: the buffer is one */

static vm_offset_t umc_buffer;                  /* a picture's copy (UMC_SLOT_BYTES - UMC_SLOT_HEAD) */

static int32_t umc_fd = -1;
static const uint8_t *umc_mem;                  /* the memfd, read only */
static bool umc_gone, umc_told;                 /* darwin-camerad gone; it has said what cameras there are */
static uint32_t umc_cams, umc_back = UMC_NONE, umc_front = UMC_NONE, umc_upside;
static int umc_running = -1;                    /* the camera asked for, whose frames come */
static uint32_t umc_wanted;                     /* the camera Darwin wants (its last DARWIN_CAMERA_SENSOR) */
static uint64_t umc_given;                      /* the sequence number of the last frame read */
static uint64_t umc_started_at;                 /* when the running camera was asked for (ms) */
static bool umc_failed;                         /* darwin-camerad could not run it */
static bool umc_woken;                          /* DARWIN_CAMERA_WAKE: the read waiting, or the next, answers EAGAIN */
static uint64_t umc_frames, umc_torn;

static uint64_t
umc_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000;
}

/* whether it was sent: a socket darwin-camerad has not emptied has no room */
static bool
umc_send(uint32_t op, uint32_t a0)
{
	struct umc_msg m = { .magic = UMC_MAGIC, .op = op, .a = { a0, 0, 0, 0 } };
	long r;

	if (umc_gone) {
		return false;
	}
	do {
		r = um_linux_syscall(LNX_sendto, umc_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r != (long)sizeof(m) && r != -LNX_EAGAIN) {
		umc_gone = true;
		printf("um-camera: darwin-camerad is gone (%ld): no more frames\n", r);
	}
	return r == (long)sizeof(m);
}

/* (lock held) what darwin-camerad has said since the last look */
static void
umc_drain(void)
{
	struct umc_msg m;
	long r;

	while (!umc_gone) {
		r = um_linux_syscall(LNX_recvfrom, umc_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT, 0, 0);
		if (r == -LNX_EINTR) {
			continue;
		}
		if (r == -LNX_EAGAIN) {
			return;
		}
		if (r <= 0) {
			umc_gone = true;
			printf("um-camera: darwin-camerad is gone (%ld): no more frames\n", r);
			return;
		}
		if (r != (long)sizeof(m) || m.magic != UMC_MAGIC) {
			continue;
		}
		if (m.op == UMC_CAMERAS) {
			umc_told = true;
			umc_cams = m.a[0] < UMC_CAMERAS_MOST ? m.a[0] : UMC_CAMERAS_MOST;
			umc_back = m.a[1];
			umc_front = m.a[2];
			umc_upside = m.a[3];
			umc_wanted = umc_back != UMC_NONE ? umc_back : 0;
			printf("um-camera: %u cameras of Android's: the back one %d, the front one %d\n", umc_cams,
			    umc_back == UMC_NONE ? -1 : (int)umc_back, umc_front == UMC_NONE ? -1 : (int)umc_front);
		} else if (m.op == UMC_FAILED && (int)m.a[0] == umc_running) {
			umc_failed = true;
			printf("um-camera: Android's camera %u could not be run (%d)\n", m.a[0], (int)m.a[1]);
		}
		/* (UMC_FRAME: the places themselves say which is newest; the message only wakes a reader up sooner) */
	}
}

/* (lock held) the newest whole frame of the running camera after `after': its place, or -1 */
static int
umc_newest(uint64_t after, struct umc_slot *copy)
{
	int best = -1;
	uint64_t best_seq = after;

	for (int i = 0; i < (int)UMC_SLOTS; i++) {
		const struct umc_slot *s = (const struct umc_slot *)(umc_mem + (uint64_t)i * UMC_SLOT_BYTES);
		struct umc_slot c;

		c.seq_end = s->seq_end;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		c.camera = s->camera, c.width = s->width, c.height = s->height, c.stride = s->stride;
		c.exposure_ns = s->exposure_ns, c.iso = s->iso, c.frame_ns = s->frame_ns;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		c.seq_begin = s->seq_begin;
		if (c.seq_begin != c.seq_end || c.seq_end <= best_seq || (int)c.camera != umc_running || c.width == 0 ||
		    c.stride < c.width || UMC_SLOT_HEAD + (uint64_t)c.stride * c.height * 3 / 2 > UMC_SLOT_BYTES) {
			continue;
		}
		best = i;
		best_seq = c.seq_end;
		*copy = c;
	}
	return best;
}

static int
umc_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_camera_frame f;
	struct umc_slot s;
	uint64_t since = umc_ms(), bytes = 0;
	int p, error;

	lck_mtx_lock(&umc_read_lock);
	lck_mtx_lock(&umc_lock);
	for (;;) {
		umc_drain();
		if (umc_gone) {
			lck_mtx_unlock(&umc_lock);
			lck_mtx_unlock(&umc_read_lock);
			return EIO;
		}
		/* (not sent: asked again at the next look, LOOK_US later) */
		if (umc_told && umc_cams > 0 && umc_running != (int)umc_wanted && umc_send(UMC_START, umc_wanted)) {
			umc_running = (int)umc_wanted;
			umc_failed = false;
			umc_started_at = umc_ms();
		}
		if (umc_running >= 0 && (p = umc_newest(umc_given, &s)) >= 0) {
			const uint8_t *from = umc_mem + (uint64_t)p * UMC_SLOT_BYTES;

			bytes = (uint64_t)s.stride * s.height * 3 / 2;
			memcpy((void *)umc_buffer, from + UMC_SLOT_HEAD, (size_t)bytes);
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (((const struct umc_slot *)from)->seq_begin == s.seq_end) {
				break;
			}
			umc_torn++;     /* (written over while copied: a newer one is taken) */
			continue;
		}
		if (umc_woken) {
			/*
			 * (its reader is being stopped: camera_device.c's stop of the frames waits for this read, and the capture
			 * graph's stop for that -- past its time it ends the daemon, which a read waiting out a camera's start, or
			 * a phone whose Android has no camera, did: "_timedOutWaitingForOperationToComplete")
			 */
			umc_woken = false;
			lck_mtx_unlock(&umc_lock);
			lck_mtx_unlock(&umc_read_lock);
			return EAGAIN;
		}
		if (umc_failed) {
			/* (the next read asks for it again) */
			umc_running = -1;
			umc_failed = false;
			lck_mtx_unlock(&umc_lock);
			lck_mtx_unlock(&umc_read_lock);
			return EAGAIN;
		}
		const bool starting = !umc_told || umc_cams == 0 || umc_ms() - umc_started_at < START_MS;
		if (umc_ms() - since > (starting ? START_MS : WAIT_MS)) {
			lck_mtx_unlock(&umc_lock);
			lck_mtx_unlock(&umc_read_lock);
			return EAGAIN;
		}
		lck_mtx_unlock(&umc_lock);
		delay(LOOK_US);
		lck_mtx_lock(&umc_lock);
	}
	umc_given = s.seq_end;
	umc_frames++;
	bzero(&f, sizeof(f));
	memcpy(f.magic, DARWIN_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = s.width;
	f.height = s.height;
	f.stride = s.stride;
	f.format = DARWIN_CAMERA_NV12;
	f.sequence = s.seq_end;
	f.time = mach_absolute_time();
	f.line_ns = 1000;
	f.exposure_lines = (uint32_t)(s.exposure_ns / 1000);
	f.gain_unity = 100;
	f.gain = s.iso ? s.iso : 100;
	f.gain_max = f.gain > 3200 ? f.gain : 3200;
	f.frame_lines = s.frame_ns ? s.frame_ns / 1000 : 33333;
	f.frame_lines_min = f.frame_lines;
	f.frame_lines_max = f.frame_lines * 4;
	f.sensor = (uint32_t)umc_running;
	f.focus = DARWIN_CAMERA_NO_FOCUS;
	strlcpy(f.chip, "Android", sizeof(f.chip));
	f.upside_down = (umc_upside >> umc_running) & 1;
	f.darwin_back = (uint8_t)umc_back;
	f.darwin_front = (uint8_t)umc_front;
	lck_mtx_unlock(&umc_lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		error = uiomove((caddr_t)umc_buffer, (int)MIN(bytes, (uint64_t)uio_resid(uio)), uio);
	}
	lck_mtx_unlock(&umc_read_lock);
	return error;
}

static int
umc_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_camera_command c;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return error;
	}
	if (c.command == DARWIN_CAMERA_SENSOR) {
		lck_mtx_lock(&umc_lock);
		umc_drain();
		error = c.a < umc_cams ? 0 : EINVAL;
		if (error == 0) {
			umc_wanted = c.a;
		}
		lck_mtx_unlock(&umc_lock);
		return error;
	}
	if (c.command == DARWIN_CAMERA_EXPOSURE || c.command == DARWIN_CAMERA_FOCUS) {
		return 0;               /* (Android's own auto exposure and focus run) */
	}
	if (c.command == DARWIN_CAMERA_WAKE) {
		lck_mtx_lock(&umc_lock);
		umc_woken = true;       /* (a waiting read looks every LOOK_US) */
		lck_mtx_unlock(&umc_lock);
		return 0;
	}
	return c.command == DARWIN_CAMERA_KEEP ? ENOSPC : EINVAL;
}

static int
umc_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return umc_gone ? EIO : 0;
}

/* (the last close) */
static int
umc_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&umc_lock);
	if (umc_running >= 0) {
		bool sent = umc_send(UMC_STOP, 0);

		for (unsigned tries = 0; !sent && !umc_gone && tries < STOP_TRIES; tries++) {
			delay(LOOK_US);
			sent = umc_send(UMC_STOP, 0);
		}
		if (!sent && !umc_gone) {
			printf("um-camera: darwin-camerad takes no message: camera %d may still run\n", umc_running);
		}
		printf("um-camera: camera %d stopped: %llu frames read so far, %llu written over while copied\n", umc_running,
		    umc_frames, umc_torn);
		umc_running = -1;
	}
	umc_woken = false;      /* (a wake no read took: the next opener's reads wait as they should) */
	lck_mtx_unlock(&umc_lock);
	return 0;
}

static const struct cdevsw umc_cdevsw = {
	.d_open = umc_open, .d_close = umc_close, .d_read = umc_read, .d_write = umc_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
darwin_um_camera_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	int32_t mem_fd;
	long at;
	int major;

	if (SecureDTLookupEntry(NULL, "/um-camera", &node) != kSuccess) {
		printf("um-camera: the launcher gave no cameras (no darwin-camerad)\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		return;
	}
	umc_fd = *(const int32_t *)value;
	if (SecureDTGetProperty(node, "mem-fd", &value, &size) != kSuccess || size < 4) {
		return;
	}
	mem_fd = *(const int32_t *)value;
	at = um_linux_syscall(LNX_mmap, 0, (long)UMC_MEM_BYTES, LNX_PROT_READ, LNX_MAP_SHARED, mem_fd, 0);
	if (at < 0 && at > -4096) {
		printf("um-camera: the pictures' memory cannot be mapped (%ld): no cameras\n", at);
		return;
	}
	umc_mem = (const uint8_t *)at;
	if (kmem_alloc(kernel_map, &umc_buffer, UMC_SLOT_BYTES - UMC_SLOT_HEAD, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		printf("um-camera: no memory for a picture's copy: no cameras\n");
		return;
	}
	major = cdevsw_add(-1, &umc_cdevsw);
	if (major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-camera") == NULL) {
		printf("um-camera: /dev/darwin-camera cannot be made: no cameras\n");
		return;
	}
	printf("um-camera: Android's cameras (darwin-camerad), pictures through %llu MB at 0x%lx\n",
	    UMC_MEM_BYTES >> 20, at);
}
