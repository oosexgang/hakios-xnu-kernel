/*
 * Darwin GSI: the cameras of the phone the kernel runs on, which Android drives, and what the launcher, the kernel
 * and the cameras' host say to each other.
 *
 * Darwin's capture device (userland/components/camera/src/camera_device.c, in mediaserverd) reads its frames from
 * /dev/darwin-camera and asks for the other camera there (sys/board/camera.h). On a phone of its own the frames are the
 * sensor's RAW10 and Darwin makes pictures of them itself; here the cameras are Android's, and what drives them is
 * darwin-camerad (gsi/daemons/camerad), a process of Android's that the launcher starts before the kernel. It opens a
 * camera through Android's camera NDK -- the camera server and the vendor's camera HAL under it, whatever their
 * version -- and takes its pictures as Android's own ISP makes them (exposed, white balanced, focused, YUV 4:2:0),
 * which it gives the kernel as NV12, format 2 of a frame's header: Darwin only crops, scales and turns them.
 *
 * They talk on one SOCK_SEQPACKET socket pair (struct gsi_camera_msg); the pictures are in a memfd the launcher makes
 * and gives both, GSI_CAMERA_SLOTS places of GSI_CAMERA_SLOT_BYTES, each a struct gsi_camera_slot then, from
 * GSI_CAMERA_SLOT_HEAD, the picture: its lines of luma, then its lines of interleaved Cb and Cr, both `stride' bytes
 * apart. darwin-camerad writes a place seqlock-wise (seq_begin first, seq_end last, the same number), the places in
 * turn, and says each (GSI_CAMERA_FRAME); the kernel copies the newest whole one to the reader -- one whose two numbers
 * differ was being written, and is left.
 *
 *   darwin-camerad                     (darwin-launcher's: fd 3 the socket, fd 4 the memfd)
 *   darwin-camerad -l                  (by hand, as root: the cameras Android has, and the size each would be taken at)
 *   darwin-camerad -t [N [SECONDS]]    (camera N opened and run, its frames counted, the last kept in
 *                                       /data/local/tmp/darwin-camera.nv12)
 */
#ifndef _GSI_CAMERA_H_
#define _GSI_CAMERA_H_

#include <stdint.h>

#define GSI_CAMERA_MAGIC        0x31435347u             /* "GSC1" */
#define GSI_CAMERA_CAMERAD_FD   3                       /* (darwin-camerad's) its end of the socket */
#define GSI_CAMERA_MEM_FD       4                       /* (darwin-camerad's) the pictures' memfd */
#define GSI_CAMERA_SLOTS        3
#define GSI_CAMERA_SLOT_BYTES   (8u << 20)              /* a picture of up to 2560x1920 and its place's header */
#define GSI_CAMERA_SLOT_HEAD    4096
#define GSI_CAMERA_MEM_BYTES    ((uint64_t)GSI_CAMERA_SLOTS * GSI_CAMERA_SLOT_BYTES)
#define GSI_CAMERA_CAMERAS_MOST 8
#define GSI_CAMERA_NONE         0xffu

enum {
	/* darwin-camerad -> launcher, at once: a[0] 1 (it runs; which cameras there are comes later) */
	GSI_CAMERA_HELLO = 1,
	/* darwin-camerad -> kernel: the cameras: a[0] how many, a[1] the back camera's index, a[2] the front one's
	 * (GSI_CAMERA_NONE: none), a[3] the bits of those whose pictures are upside down to Darwin */
	GSI_CAMERA_CAMERAS = 2,
	/* kernel -> darwin-camerad: camera a[0]'s frames, from now (another's stop) */
	GSI_CAMERA_START = 3,
	/* kernel -> darwin-camerad: no more frames */
	GSI_CAMERA_STOP = 4,
	/* darwin-camerad -> kernel: a picture in place a[0], its sequence number a[1] (low 32 bits) */
	GSI_CAMERA_FRAME = 5,
	/* darwin-camerad -> kernel: camera a[0] could not be opened or was lost (a[1]: Android's error) */
	GSI_CAMERA_FAILED = 6,
};

struct gsi_camera_msg {
	uint32_t        magic, op;
	uint32_t        a[4];
};

struct gsi_camera_slot {
	volatile uint64_t seq_begin;
	uint32_t        camera, width, height, stride;
	uint64_t        exposure_ns;    /* what Android's auto exposure took it with (0: not said) */
	uint32_t        iso;
	uint32_t        frame_ns;       /* the frame's duration */
	volatile uint64_t seq_end;
};

#endif /* _GSI_CAMERA_H_ */
