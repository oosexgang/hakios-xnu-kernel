/*
 * Darwin arch/um: the cameras of the phone the kernel runs on, which Android drives, and what the launcher, the kernel
 * and the cameras' host say to each other.
 *
 * Darwin's capture device (components/camera/src/camera_device.c, in mediaserverd) reads its frames from
 * /dev/darwin-camera and asks for the other camera there (sys/board/camera.h). On a phone of its own the frames are the
 * sensor's RAW10 and Darwin makes pictures of them itself; here the cameras are Android's, and what drives them is
 * darwin-camerad (gsi/daemons/camerad), a process of Android's that the launcher starts before the kernel. It opens a
 * camera through Android's camera NDK -- the camera server and the vendor's camera HAL under it, whatever their
 * version -- and takes its pictures as Android's own ISP makes them (exposed, white balanced, focused, YUV 4:2:0),
 * which it gives the kernel as NV12, format 2 of a frame's header: Darwin only crops, scales and turns them.
 *
 * They talk on one SOCK_SEQPACKET socket pair (struct umc_msg); the pictures are in a memfd the launcher makes and
 * gives both, UMC_SLOTS places of UMC_SLOT_BYTES, each a struct umc_slot then, from UMC_SLOT_HEAD, the picture: its
 * lines of luma, then its lines of interleaved Cb and Cr, both `stride' bytes apart. darwin-camerad writes a place
 * seqlock-wise (seq_begin first, seq_end last, the same number), the places in turn, and says each (UMC_FRAME); the
 * kernel copies the newest whole one to the reader -- one whose two numbers differ was being written, and is left.
 *
 *   darwin-camerad                     (umk's: fd 3 the socket, fd 4 the memfd)
 *   darwin-camerad -l                  (by hand, as root: the cameras Android has, and the size each would be taken at)
 *   darwin-camerad -t [N [SECONDS]]    (camera N opened and run, its frames counted, the last kept in
 *                                       /data/local/tmp/darwin-camera.nv12)
 */
#ifndef _UM_UM_CAMERA_H_
#define _UM_UM_CAMERA_H_

#include <stdint.h>

#define UMC_MAGIC               0x31434d55u             /* "UMC1" */
#define UMC_CAMERAD_FD          3                       /* (darwin-camerad's) its end of the socket */
#define UMC_MEM_FD              4                       /* (darwin-camerad's) the pictures' memfd */
#define UMC_SLOTS               3
#define UMC_SLOT_BYTES          (8u << 20)              /* a picture of up to 2560x1920 and its place's header */
#define UMC_SLOT_HEAD           4096
#define UMC_MEM_BYTES           ((uint64_t)UMC_SLOTS * UMC_SLOT_BYTES)
#define UMC_CAMERAS_MOST        8
#define UMC_NONE                0xffu

enum {
	/* darwin-camerad -> launcher, at once: a[0] 1 (it runs; which cameras there are comes later) */
	UMC_HELLO       = 1,
	/* darwin-camerad -> kernel: the cameras: a[0] how many, a[1] the back camera's index, a[2] the front one's
	 * (UMC_NONE: none), a[3] the bits of those whose pictures are upside down to Darwin */
	UMC_CAMERAS     = 2,
	/* kernel -> darwin-camerad: camera a[0]'s frames, from now (another's stop) */
	UMC_START       = 3,
	/* kernel -> darwin-camerad: no more frames */
	UMC_STOP        = 4,
	/* darwin-camerad -> kernel: a picture in place a[0], its sequence number a[1] (low 32 bits) */
	UMC_FRAME       = 5,
	/* darwin-camerad -> kernel: camera a[0] could not be opened or was lost (a[1]: Android's error) */
	UMC_FAILED      = 6,
};

struct umc_msg {
	uint32_t        magic, op;
	uint32_t        a[4];
};

struct umc_slot {
	volatile uint64_t seq_begin;
	uint32_t        camera, width, height, stride;
	uint64_t        exposure_ns;    /* what Android's auto exposure took it with (0: not said) */
	uint32_t        iso;
	uint32_t        frame_ns;       /* the frame's duration */
	volatile uint64_t seq_end;
};

#endif /* _UM_UM_CAMERA_H_ */
